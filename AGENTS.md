# AGENTS.md -- Alloc-N-Buffer

## Project overview

C library providing two buffer types:
- **`ANB_Slab`** — slab allocator / buffer queue with item tracking, alignment, and deletion.
- **`ANB_Blob`** — simple contiguous byte buffer, externally managed (like a managed `uint8_t*`).

## Build

```sh
cmake -B build -DBUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure
```

Fuzzer (clang only):
```sh
cmake -B build -DBUILD_FUZZ=ON && cmake --build build --target fuzz_slab
```

## Architecture

- **Headers**: `include/slab.h`, `include/blob.h` -- public APIs, opaque types
- **Implementation**: `src/slab.c`, `src/blob.c` -- struct definitions, all functions
- **Tests**: `tests/test_slab.c`, `tests/test_blob.c` -- Unity framework tests
- **Fuzzer**: `fuzz/fuzz_slab.c` -- libFuzzer harness
- **Design record**: the `ANB_SlabIter_t` doc block in `include/slab.h` -- the living slab iterator/GC contract; consult before changing iterator or abort semantics

CMake produces one library, `allocnbuffer`. Linkage follows `BUILD_SHARED_LIBS` and defaults to static. Source files are collected via `GLOB_RECURSE` on `src/*.c`, so new `.c` files are auto-included.

## ANB_Slab

### Critical alignment behavior

All pushed data is padded to `max_align_t` alignment (typically 16 bytes on 64-bit). Data pointers returned by peek are always aligned. However, the original `data_len` is preserved:

- `peek_item_iter(q, &iter, &size)` writes the **original** `data_len` to `*size`
- `size()` returns total bytes written (`write_pos`) — this includes aligned padding and deleted items

Use `ALIGN_UP(x) = ((x + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1))` to compute aligned sizes from original data lengths if needed.

Internally, a single `ANB_SlabMeta[]` array tracks each slot's data offset, original item length, live/tombstone flag, and live-list `prev`/`next` indices. The queue maintains `head`/`tail` for the live list. Aligned lengths are derived from the original lengths when needed.

### API at a glance

| Function | Purpose |
|---|---|
| `ANB_slab_create(size)` | Allocate queue with initial capacity and the default 64 KiB GC threshold (aborts on failure) |
| `ANB_slab_set_gc_threshold_bytes(q, bytes)` | Set the deleted-bytes threshold that triggers defrag; `bytes` must be > 0 |
| `ANB_slab_destroy(q)` | Free queue (NULL-safe) |
| `ANB_slab_push_item(q, data, len)` | Append data as a discrete item (auto-grows, pads to alignment) |
| `ANB_slab_size(q)` | Total bytes written (includes padding and deleted items) |
| `ANB_slab_deleted_size(q)` | Aligned bytes of popped items since the last defrag/reset; live = `size() - deleted_size()` |
| `ANB_slab_item_count(q)` | Number of non-deleted items |
| `ANB_slab_peek_item_iter(q, &iter, &sz)` | Iterate in FIFO order, skipping deleted items; `sz` receives original data_len. Live-list fast path with physical fallback. Fresh iterators always restart; positioned-but-stale iterators abort |
| `ANB_slab_pop_item(q, &iter)` | Remove the iterator's current item and rewind the cursor to its live predecessor. Ordinary pops leave other iterators valid; defrag/reset bumps the generation. Pass NULL to pop first live item. A fresh cursor pops the head (and lands back fresh). Returns 0 on success, -1 only on empty queue (resets `iter`); stale/tombstone-sitting cursors abort |
| `ANB_slab_iter_invalid(q, &iter)` | Return 1 if the iterator is positioned and its generation differs from the queue, 0 otherwise; never aborts, unpositioned (incl. zero-init) iterators are exempt; does not check item liveness |

### Iterator usage

Use `ANB_SlabIter_t` (zero-initialize) to iterate items. Internally the cursor stores a resume position (`_pos`, 0 = unpositioned) and a generation stamp; its "current item" is the slot before the resume position. The full contract lives in the `ANB_SlabIter_t` doc block in `include/slab.h`.

- **Sensor roles.** `item_valid` answers "did another cursor pop the item I am sitting on?" (a cursor positioned on a tombstone reports 0, and popping it aborts); `iter_invalid` answers "did a defrag/reset remap the slot indices under me?" (generation changed → re-zero and restart, at-least-once). The end-of-iteration signal is `peek_item_iter` returning NULL, not `item_valid == 0`: after that NULL, a cursor that is neither stale nor tombstone-sitting is anchored on the queue's tail item, which `peek_item` still reports and `pop_item` can legally remove.

- **Fresh is exempt and faces the front.** A zero-initialized iterator is unpositioned: it never aborts and never reports stale. Both peeks initialize it through the shared `slab_iter_init_` helper — the first `peek_item` or `peek_item_iter` adopts the current generation and commits onto the first live item, so exactly one of them delivers the head (no double-delivery, no skip). `item_valid` senses the front item without committing (1 while any item is live), and `pop`/`securepop` dequeue the head and land back fresh, so `while (ANB_slab_item_valid(q, &it)) ANB_slab_pop_item(q, &it);` drains from a raw cursor forever. A *positioned* iterator whose generation no longer matches the queue (a defrag/reset it was not passed to) ABORTS on any use — peek_item_iter, pop, securepop, peek_item, item_valid. `ANB_slab_iter_invalid` is the only stale-tolerant probe: after any call that might have popped (including nested/reentrant pops), check it and re-zero the iterator to restart. Redelivery is at-least-once.
- **Popping while iterating is safe and rewinds the cursor.** `pop_item` removes the current item and repositions the passed cursor on the popped item's live-list predecessor (or back to unpositioned when it popped the first live item — a fresh cursor then simply faces the new head), so the next `peek_item_iter` continues with the item that followed the popped one. Popping an empty queue is the only `-1` (it also resets the passed cursor to fresh); popping with a stale or tombstone-sitting cursor aborts (check `iter_invalid` then `item_valid` first). A raw cursor gated on `item_valid` is a legal drain loop: `while (ANB_slab_item_valid(q, &it)) ANB_slab_pop_item(q, &it);`. Consecutive pops without re-advancing consume predecessor items, then head items once the cursor lands fresh — that is defined behavior, not corruption. Ordinary pops do not bump the generation; other cursors survive them, report `item_valid == 0` while sitting on the new tombstone, and heal on their next `peek_item_iter` scan (Case A, e.g. with GC disabled via threshold `SIZE_MAX`).
- **Defragmentation** fires on a pop once aligned deleted bytes exceed the GC threshold (64 KiB default; `ANB_slab_set_gc_threshold_bytes`, `SIZE_MAX` disables it): live items are copied in order into a fresh same-capacity buffer, free space is at the tail, and the old buffers are freed. The generation bumps; only the iterator passed to that pop is healed (its predecessor remapped). Data pointers must not be used across a pop that defragments. `ANB_slab_deleted_size(q)` reports deleted aligned bytes since the last defrag/reset.
- **Pushing while iterating is safe for the cursor** (metadata indices remain valid across realloc growth), but any data pointer previously returned by peek may be invalidated by a push that grows the buffer.
- When all items are deleted, the logical write position and physical slot count reset to 0 for buffer reuse and the generation bumps. The iterator passed to the draining pop is healed (unpositioned, generation-current) and simply resumes after future pushes — one saved cursor survives every empty/refill cycle.
- The iterator can be saved and reused as a read cursor for queue-like consumption patterns; the canonical health check before acting on a possibly-affected cursor is: `iter_invalid` → re-zero; `item_valid` → only then pop.

### Performance notes

Data and metadata are stored in contiguous arrays, so cache locality is excellent compared to a linked list. No per-item heap allocations. Live-list links provide a fast iteration path, while tombstoned cursors use a physical-scan fallback for correctness.

- `peek_item_iter`: O(1) fast path for a live cursor with a valid next link; a tombstoned cursor may scan forward (O(n) worst case). A cursor parked on the tail by a failed advance still picks up the next pushed item in O(1) via the tail's next link
- `pop_item` with iter: O(1) for an ordinary pop; defragmentation is O(n)
- `pop_item` with NULL: O(1) for an ordinary pop using `head`; defragmentation is O(n)

## ANB_Blob

### API at a glance

| Function | Purpose |
|---|---|
| `ANB_blob_create(size)` | Allocate blob with initial capacity (aborts on failure) |
| `ANB_blob_destroy(b)` | Free memory (NULL-safe) |
| `ANB_blob_data(b)` | Return `uint8_t*` to internal buffer |
| `ANB_blob_capacity(b)` | Return total allocated bytes |
| `ANB_blob_data_len(b)` | Return current write position (bytes pushed) |
| `ANB_blob_push(b, bytes, len)` | Append bytes at write position, auto-grows (doubling) if needed |
| `ANB_blob_alloc(b, bytes)` | Grow buffer; `bytes == 0` doubles capacity |
| `ANB_blob_realloc(b, size)` | Set exact capacity (shrink or grow) |
| `ANB_blob_clear(b)` | `memset` entire buffer to 0, reset write position to 0 |
| `ANB_blob_reset(b)` | Reset write position to 0 without clearing buffer contents |

### Key behaviors

- No item tracking, no alignment padding, no queue semantics.
- Internal position counter tracks bytes written via `ANB_blob_push`.
- `ANB_blob_alloc(b, bytes)` adds `bytes` to current capacity. Passing `0` doubles.
- `ANB_blob_realloc(b, size)` sets capacity to exactly `size`.
- Data pointers are invalidated by `ANB_blob_alloc` and `ANB_blob_realloc`.

## Conventions

- **Prefix**: `ANB_slab_` for Slab functions, `ANB_blob_` for Blob functions
- **Internal macros**: `ANB_S_` prefix (Slab internals)
- **Error handling**: `abort()` on precondition violations (NULL pointers, zero initial sizes, zero GC threshold, overflow, push from the slab's own data allocation, and any use of a stale or tombstone-sitting *positioned* iterator by pop, securepop, peek_item, item_valid, or peek_item_iter — unpositioned iterators face the queue front and `ANB_slab_iter_invalid` is the only stale-tolerant probe). `pop_item`/`securepop_item` return -1 only on an empty queue, and then reset the passed iterator to fresh state.
- **Doxygen**: All public API functions and types have Doxygen comments with `@file`, `@defgroup`, `@ingroup`, `@brief`, `@param`, `@return`, `@note`, `@warning`.
- **Types**: Opaque types use `typedef struct ANB_Xxx ANB_Xxx_t;` pattern.
- **NULL safety**: Destroy functions are NULL-safe. All other functions assert non-NULL.

## Using as a dependency

```cmake
add_subdirectory(path/to/Alloc-N-Buffer)
target_link_libraries(your_target allocnbuffer::allocnbuffer)
```

An installed package exports the same target through `find_package(allocnbuffer CONFIG REQUIRED)`.

The `include/` directory is exported via `BUILD_INTERFACE`, so `#include "slab.h"` and `#include "blob.h"` work automatically.

## Development workflow

- **Add new source**: Place `.c` in `src/` (auto-included by GLOB). Add header to `include/`.
- **Add tests**: Place in `tests/test_*.c`, add to `anb_tests` executable in `CMakeLists.txt`.
- **Run tests**: `cmake -B build -DBUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure`
- **Regenerate docs**: `doxygen Doxyfile` (output goes to `docs/`)
