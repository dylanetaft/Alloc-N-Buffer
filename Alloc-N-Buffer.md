# Alloc-N-Buffer

A C library providing two buffer types:
- `ANB_Slab` — a slab allocator that doubles as a buffer queue with item tracking.
- `ANB_Blob` — a simple contiguous byte buffer with position tracking.

## What it does

`ANB_Slab` is a growable, contiguous byte buffer with internal tracking of each push as indexed offsets to the item data.
It supports pushing arbitrary byte arrays, and iterating/deleting them. The internal buffer grows as needed,
and when all items are deleted, it resets to offset 0 for reuse. Per-item metadata stores data offsets,
original lengths, tombstone state, and live-list links.

All data is stored with `max_align_t` alignment padding, so structs can be pushed and read back without alignment concerns.
You can also store structs as headers next to variable-length binary data within a single item.


## Quick start

```c
#include "slab.h"
#include <stdio.h>

ANB_Slab_t *q = ANB_slab_create(1024);

// Optional: compact sooner than the 64 KiB default GC threshold
ANB_slab_set_gc_threshold_bytes(q, 16 * 1024);

// Push some items
ANB_slab_push_item(q, (const uint8_t *)"hello", 6);
ANB_slab_push_item(q, (const uint8_t *)"world", 6);

// Iterate items
ANB_SlabIter_t iter = {0};
size_t item_size;
uint8_t *data;
while ((data = ANB_slab_peek_item_iter(q, &iter, &item_size)) != NULL) {
    if (item_size > 0) {
        fwrite(data, 1, item_size, stdout);
    }
    putchar('\n');
}

// Pop first non-deleted item
ANB_slab_pop_item(q, NULL);

// Or pop via iterator
ANB_SlabIter_t iter2 = {0};
ANB_slab_peek_item_iter(q, &iter2, &item_size);  // advance to first item
ANB_slab_pop_item(q, &iter2);                     // delete it

ANB_slab_destroy(q);
```

## Building

```sh
cmake -B build
cmake --build build
```

With tests:
```sh
cmake -B build -DBUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

With fuzzing (requires clang):
```sh
cmake -B build -DBUILD_FUZZ=ON
cmake --build build --target fuzz_slab
./build/fuzz_slab -max_total_time=60
```

## Alignment and size tracking

Every push pads the data up to the next `max_align_t` boundary (typically 16 bytes on 64-bit systems). This means the buffer may store **more bytes than you pushed** internally. However, the original `data_len` is preserved and returned by the iterator:

- `peek_item_iter` writes the original `data_len` to `*out_size`
- `size()` returns total bytes written (includes alignment padding and deleted items)

For example, pushing a 7-byte `uint8_t[]` consumes 16 bytes in the buffer, but `peek_item_iter` will report `out_size = 7`.

```c
uint8_t blob[7] = { ... };
ANB_slab_push_item(q, blob, 7);

ANB_SlabIter_t iter = {0};
size_t sz;
uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);  // sz == 7, data is 16-byte aligned
```

As bytes are aligned, you may directly cast the returned pointer to a struct type if you know the layout, or use it as a header for variable-length data.

## Key behaviors

- Buffer and metadata storage grow automatically (doubling strategy).
- Pushing from slab-owned memory aborts. Copy the bytes out first if a duplicate is needed; a growing push may reallocate the buffer.
- When all items are deleted, internal positions reset to offset 0, reusing the buffer without reallocation. The iterator passed to the draining pop is healed (unpositioned, generation-current) and keeps working after future pushes, so one saved cursor survives repeated drain/refill cycles.
- Items are deleted by marking them in per-item metadata; the iterator skips deleted items automatically. Ordinary pops do not bump the generation: a cursor whose current item another cursor deleted reports `ANB_slab_item_valid == 0` and heals on its next `ANB_slab_peek_item_iter` scan.
- `pop_item`/`securepop_item` rewind the passed cursor onto the popped item's live-list predecessor, so the next peek continues with the item that followed the popped one; `-1` means exactly "queue empty" (and resets the passed cursor to fresh). A fresh (zero-initialized) cursor faces the queue front: `peek_item` and `peek_item_iter` share one initializer (the head is delivered by exactly one of them), `item_valid` senses the front without committing, and a raw pop dequeues the head without ever aborting. Popping with a stale or tombstone-sitting cursor aborts — check `ANB_slab_iter_invalid` first, then `ANB_slab_item_valid`.
- `ANB_slab_iter_invalid` reports whether a positioned iterator's generation differs from the queue's (and is the only stale-tolerant function; unpositioned/fresh iterators are exempt); `ANB_slab_item_valid` checks the current item's liveness instead but aborts on stale cursors.
- Deleted items are reclaimed by defragmentation once aligned deleted bytes exceed a configurable GC threshold (default 64 KiB, adjustable with `ANB_slab_set_gc_threshold_bytes`; pass `SIZE_MAX` to effectively disable it). The setter itself does not compact; the next successful pop does. Defragmentation/reset bumps the iterator generation; only the iterator passed to that pop is healed, every other positioned iterator goes stale and aborts on use until re-zeroed (restart delivery is at-least-once). The `ANB_SlabIter_t` doc block in `include/slab.h` carries the full contract.
- Popping and pushing while iterating are safe for cursor state. Data pointers returned by peek may be invalidated by a push that grows the buffer or by defragmentation.
- Allocation failures abort via `abort()`.

## Edge case behaviors

Cursor corner cases that callers hit in practice:

- **End of iteration is a NULL from `peek_item_iter`, not `item_valid == 0`.** The canonical loop is `while ((data = ANB_slab_peek_item_iter(q, &iter, &sz)) != NULL)`; NULL means "no live item after the cursor's resume position."
- **A failed advance does not move the cursor.** After that NULL, as long as the cursor is neither stale nor sitting on a tombstone, its current item is still the last delivered one — by invariant the queue's tail item while it is live. `ANB_slab_peek_item` reports it, `item_valid` returns 1, and it can still be popped.
- **A fresh (zero-initialized) iterator delivers the head first.** Its first `peek_item_iter` returns the first live item and commits the cursor onto it; each later call returns the next live item and commits onto that one. Calling `ANB_slab_peek_item` on a fresh cursor instead commits it onto the head as well (shared initializer) — exactly one of the two peeks delivers the head, so nothing is skipped or delivered twice.
- **Popping rewinds the cursor to the live predecessor.** `ANB_slab_pop_item(q, &iter)` removes the cursor's current item and repositions it on the popped item's *live* predecessor (which may be several slots back, skipping tombstones), so the next `peek_item_iter` continues with the item that followed the popped one. Popping the first live item leaves the cursor unpositioned, facing the new head. Consecutive pops without re-advancing consume predecessor items, then head items — defined behavior, not corruption.
- **When a pop happens with more than one cursor in scope, only the cursor passed to the pop is healed.** Treat the others as suspect until checked — and skip this whole bullet whenever you only have one cursor, which is the common case.
  - Probe first with `ANB_slab_iter_invalid(q, &other)`. If it returns 1, the pop defragmented or fully drained the queue and renumbered the slots: that cursor is stale and **every** call on it now aborts — even an advancing `peek_item_iter` parked at the end will abort rather than return NULL. Discard it (zero it) and start a fresh cursor from the beginning; already-delivered-but-unpopped items may be delivered again (at-least-once).
  - If `iter_invalid` returns 0, gate any pop with `ANB_slab_item_valid(q, &other)` — if it returns 0, the other cursor already popped *your* current item, so popping through `other` would abort. Don't pop: just keep advancing with `peek_item_iter` and the cursor heals itself.
  - Ordinary pops never stale other cursors; a cursor that survives the `iter_invalid` check stays usable and only needs the `item_valid` gate. The staleness risk comes solely from defrag and all-items-drained pops.
- **Empty is the only recoverable pop failure.** `pop_item`/`securepop_item` return -1 and reset the passed iterator to fresh — even a stale one; emptiness outranks staleness.
- **Fresh cursors never abort.** An unpositioned (zero-initialized or reset) cursor is exempt from the staleness gate on every call, and `iter_invalid` never reports it. `item_valid` senses the queue head without committing the cursor, so `while (ANB_slab_item_valid(q, &it)) ANB_slab_pop_item(q, &it);` is a legal front-drain loop.
- **A cursor parked at the tail finds later pushes.** After an exhausted iteration, the next pushed item is reachable on the following advance through the tail's live-list link — O(1), no rescan.
- **One saved cursor can outlive the queue.** The iterator passed to a draining pop is healed (unpositioned, generation-current), so it simply resumes after future pushes and survives repeated empty-and-refill cycles.

---

## ANB_Blob — Simple contiguous byte buffer

`ANB_Blob` is a raw byte buffer with an internal write position. Unlike `ANB_Slab`, it has no item tracking, alignment padding, or queue semantics. Think of it as a managed `uint8_t*` that you can either control directly or use as a byte buffer with push/position tracking.

### Quick start

```c
#include "blob.h"
#include <stdio.h>

ANB_Blob_t *b = ANB_blob_create(1024);

// Push bytes (auto-tracks position, auto-grows if needed)
ANB_blob_push(b, (const uint8_t *)"hello", 6);
ANB_blob_push(b, (const uint8_t *)"world", 6);

printf("bytes written: %zu\n", ANB_blob_data_len(b));  // 12

// Read the data
uint8_t *data = ANB_blob_data(b);
fwrite(data, 1, ANB_blob_data_len(b), stdout);
putchar('\n');

// Reset position to 0 (data remains in buffer)
ANB_blob_reset(b);
printf("after reset: %zu\n", ANB_blob_data_len(b));  // 0

// Or clear everything (zeros buffer and resets position)
ANB_blob_clear(b);

// You can also write directly into the buffer
data = ANB_blob_data(b);
memcpy(data, "manual write", 13);

// Grow by adding bytes
ANB_blob_alloc(b, 512);   // capacity is now 1536

// Or double the capacity
ANB_blob_alloc(b, 0);     // capacity is now 3072

// Set exact capacity (shrink or grow)
ANB_blob_realloc(b, 2048);

printf("capacity: %zu\n", ANB_blob_capacity(b));

ANB_blob_destroy(b);
```

### API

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

- **Position tracking** — internal counter tracks bytes written via `ANB_blob_push`. `ANB_blob_data_len` returns this position.
- **`ANB_blob_push(b, bytes, len)`** appends bytes at the current position and increments it. Auto-grows (doubling) if needed.
- **`ANB_blob_reset(b)`** sets position to 0 without clearing buffer contents. Subsequent pushes overwrite existing data.
- **`ANB_blob_clear(b)`** zeros the entire buffer and resets position to 0.
- **`ANB_blob_alloc(b, bytes)`** adds `bytes` to current capacity. Passing `0` doubles.
- **`ANB_blob_realloc(b, size)`** sets capacity to exactly `size`, reallocating the buffer. Shrinking may lose data beyond the new size.
- **Data pointers are invalidated** by `ANB_blob_push` (if it grows), `ANB_blob_alloc`, and `ANB_blob_realloc` (realloc may move the buffer).
- **Allocation failures** abort via `abort()`.
