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

CMake produces both static (`allocnbuffer_static`) and shared (`allocnbuffer_shared`) libraries from a single object library. Source files are collected via `GLOB_RECURSE` on `src/*.c`, so new `.c` files are auto-included.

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
| `ANB_slab_peek_item_iter(q, &iter, &sz)` | Iterate in FIFO order, skipping deleted items; `sz` receives original data_len. Live-list fast path with physical fallback |
| `ANB_slab_pop_item(q, &iter)` | Mark current iterator item as deleted. Ordinary pops leave other iterators valid; defrag/reset bumps the generation. Pass NULL to pop first non-deleted item. Returns 0 on success, -1 on failure |
| `ANB_slab_iter_invalid(q, &iter)` | Return 1 if the iterator generation differs from the queue generation, 0 otherwise; this does not check item liveness |

### Iterator usage

Use `ANB_SlabIter_t` (zero-initialize) to iterate items. The iterator tracks a metadata index, state, and generation internally; offsets are derived from metadata.

- **Popping while iterating is safe.** Ordinary pops do not bump the generation. `pop_item` leaves the passed iterator on the deleted item, so `ANB_slab_item_valid` is 0 and `ANB_slab_peek_item` is NULL until the next `peek_item_iter`; other saved iterators remain usable and skip tombstones. A pop may trigger defragmentation once aligned deleted bytes exceed the configured GC threshold (64 KiB by default, adjustable with `ANB_slab_set_gc_threshold_bytes`): live items are copied in order into a fresh same-capacity buffer, free space is at the tail, and the old buffers are freed. The iterator passed to that pop is repaired so the next peek continues with the next live item. Other saved non-fresh iterators go stale (version bump) and continued peeks return NULL; fresh iterators can be reused to restart. Data pointers must not be used across a pop that defragments. `ANB_slab_deleted_size(q)` reports deleted aligned bytes since the last defrag/reset.
- **Pushing while iterating is safe for the iterator state** (metadata indices remain valid across realloc growth), but any data pointer previously returned by peek may be invalidated by a push that grows the buffer.
- When all items are deleted, the logical write position and physical slot count reset to 0 for buffer reuse. A subsequent `peek_item_iter` call returns NULL.
- The iterator can be saved and reused as a read cursor for queue-like consumption patterns.

### Performance notes

Data and metadata are stored in contiguous arrays, so cache locality is excellent compared to a linked list. No per-item heap allocations. Live-list links provide a fast iteration path, while tombstoned cursors use a physical-scan fallback for correctness.

- `peek_item_iter`: O(1) fast path for a live cursor with a valid next link; a tombstoned cursor may scan forward (O(n) worst case)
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
- **Error handling**: `abort()` on precondition violations (NULL pointers, zero initial sizes, zero GC threshold, overflow, push from the slab's own data allocation). `pop_item` returns -1 on failure (empty, already deleted).
- **Doxygen**: All public API functions and types have Doxygen comments with `@file`, `@defgroup`, `@ingroup`, `@brief`, `@param`, `@return`, `@note`, `@warning`.
- **Types**: Opaque types use `typedef struct ANB_Xxx ANB_Xxx_t;` pattern.
- **NULL safety**: Destroy functions are NULL-safe. All other functions assert non-NULL.

## Using as a dependency

```cmake
add_subdirectory(path/to/Alloc-N-Buffer)
target_link_libraries(your_target allocnbuffer_static)
```

The `include/` directory is exported via `BUILD_INTERFACE`, so `#include "slab.h"` and `#include "blob.h"` work automatically.

## Development workflow

- **Add new source**: Place `.c` in `src/` (auto-included by GLOB). Add header to `include/`.
- **Add tests**: Place in `tests/test_*.c`, add to `anb_tests` executable in `CMakeLists.txt`.
- **Run tests**: `cmake -B build -DBUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure`
- **Regenerate docs**: `doxygen Doxyfile` (output goes to `docs/`)
