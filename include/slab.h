#pragma once
/**
 * @file slab.h
 * @brief ANB_Slab public API — slab allocator with item tracking.
 */

/**
 * @defgroup ANB_Slab ANB_Slab
 * @brief Slab allocator / buffer queue with item tracking.
 */
#include <stdint.h>
#include <stdlib.h>

/**
 * @ingroup ANB_Slab
 * @brief Opaque slab allocator / buffer queue with item tracking.
 *
 * All pushed data is padded to max_align_t alignment. Sizes reported by
 * peek_item and pop_item reflect the original data_len passed to
 * push_item, not the aligned size.
 */
typedef struct ANB_Slab ANB_Slab_t;

/**
 * @ingroup ANB_Slab
 * @brief Default garbage-collection threshold in bytes (64 KiB).
 */
#define ANB_SLAB_DEFAULT_GC_BYTES ((size_t)65536)

/**
 * @ingroup ANB_Slab
 * @brief Create a new buffer queue.
 * @param initial_size Initial capacity in bytes. Must be > 0.
 * @return Pointer to the new queue. Aborts on allocation failure.
 * @note The queue starts with an ANB_SLAB_DEFAULT_GC_BYTES garbage-collection
 *       threshold; see ANB_slab_set_gc_threshold_bytes().
 */
ANB_Slab_t* ANB_slab_create(size_t initial_size);

/**
 * @ingroup ANB_Slab
 * @brief Set the garbage-collection (defragmentation) threshold.
 * @param queue The queue. Must not be NULL.
 * @param gc_bytes Threshold in aligned deleted bytes. Must be > 0.
 * @note When the aligned bytes of popped items exceed this threshold, the next
 *       successful pop compacts live items into a fresh buffer. The default is
 *       ANB_SLAB_DEFAULT_GC_BYTES. Pass SIZE_MAX to effectively disable
 *       defragmentation: tombstones then accumulate until the queue drains.
 * @note Setting the threshold does not compact immediately or invalidate
 *       iterators/data. If the queue already has more deleted bytes than the
 *       new threshold, defragmentation happens on the next successful pop.
 */
void ANB_slab_set_gc_threshold_bytes(ANB_Slab_t* queue, size_t gc_bytes);

/**
 * @ingroup ANB_Slab
 * @brief Destroy a buffer queue and free its memory.
 * @param queue The queue to destroy. Safe to pass NULL.
 */
void ANB_slab_destroy(ANB_Slab_t* queue);

/**
 * @ingroup ANB_Slab
 * @brief Allocate space for an item without copying data.
 * @param queue The queue. Must not be NULL.
 * @param data_len Number of bytes to reserve.
 * @return Pointer to the allocated region (at least data_len bytes, aligned
 *         to max_align_t). The caller is responsible for filling the memory.
 * @note The item is immediately tracked (counted, indexed). Buffer and metadata
 *       storage grow automatically if needed. Padding bytes are uninitialized.
 * @warning Any data pointer previously returned by peek_item_iter may be
 *          invalidated by a push/alloc that grows the buffer.
 */
uint8_t *ANB_slab_alloc_item(ANB_Slab_t* queue, size_t data_len);

/**
 * @ingroup ANB_Slab
 * @brief Push data onto the end of the queue as a discrete item.
 * @param queue The queue. Must not be NULL.
 * @param data Pointer to data to copy. Must not be NULL.
 * @param data_len Number of bytes to copy.
 * @note Data is stored with max_align_t alignment padding. The buffer
 *       consumes ALIGN_UP(data_len) bytes internally. Padding bytes are
 *       uninitialized. Buffer and metadata storage grow automatically if needed.
 * @note data must not point into this slab's data allocation. That aborts.
 *       A growing push may reallocate the buffer, so copy the bytes out
 *       first if a duplicate is needed.
 */
void ANB_slab_push_item(ANB_Slab_t* queue, const uint8_t* data, size_t data_len);

/**
 * @ingroup ANB_Slab
 * @brief Get the total number of bytes currently occupied (including alignment
 *        padding and deleted items not yet reclaimed by defragmentation).
 * @param queue The queue. Must not be NULL.
 * @return Bytes occupied up to the current write position. Live bytes are
 *         ANB_slab_size(queue) - ANB_slab_deleted_size(queue).
 */
size_t ANB_slab_size(ANB_Slab_t* queue);

/**
 * @ingroup ANB_Slab
 * @brief Get the number of discrete items in the queue.
 * @param queue The queue. Must not be NULL.
 * @return Number of items available (each push counts as one item).
 */
size_t ANB_slab_item_count(ANB_Slab_t* queue);

/**
 * @ingroup ANB_Slab
 * @brief Get the number of aligned bytes (including padding) of popped items
 *        since the last defragmentation or reset.
 * @param queue The queue. Must not be NULL.
 * @return Deleted bytes currently reclaimable by defragmentation. Live bytes
 *         are ANB_slab_size(queue) - ANB_slab_deleted_size(queue).
 */
size_t ANB_slab_deleted_size(ANB_Slab_t* queue);

/**
 * @ingroup ANB_Slab
 * @brief Iterator state for item traversal. Use peek_item_iter to iterate in FIFO order.
 *
 * Initialize to zero before first use:
 *   ANB_SlabIter_t iter = {0};
 *
 * A zero-initialized (fresh) iterator is *unpositioned*: it is never stale
 * and never aborts. Both peeks initialize it the same way through a shared
 * helper: the first ANB_slab_peek_item or ANB_slab_peek_item_iter adopts the
 * current generation and commits the cursor onto the first live item,
 * delivering it once — neither call redelivers what the other already
 * delivered. ANB_slab_item_valid senses that same front item (1 while any
 * item is live) and ANB_slab_pop_item removes it without ever committing a
 * fresh cursor, so a raw cursor gated on those two stays a stable
 * "front of queue" drain view. Once positioned, the cursor's "current item"
 * is the one most recently returned, visible via ANB_slab_peek_item and
 * popped by ANB_slab_pop_item. A failed advance (peek_item_iter returning
 * NULL) never moves the cursor: its current item stays the last delivered
 * one, and while that item is live it is the queue's tail — peek_item still
 * reports it and ANB_slab_pop_item can still pop it.
 *
 * Popping repositions the passed cursor on the popped item's live-list
 * predecessor (or makes it unpositioned when the popped item was the first
 * live item), so the next peek_item_iter continues with the item that
 * followed the popped one, and the cursor's generation stays current.
 * Ordinary pops do not bump the generation; other positioned cursors survive
 * them and skip the new tombstones when next advanced (ANB_slab_item_valid
 * reports 0 meanwhile).
 *
 * Defragmentation (a pop that crosses the GC threshold) and the
 * all-items-consumed reset bump the generation. Only the iterator passed to
 * that pop is healed; every other positioned iterator becomes stale:
 * ANB_slab_iter_invalid reports 1 and any other use of it ABORTS. Recreate
 * (zero) stale iterators and restart; already-delivered-but-unpopped items
 * are then re-visited (at-least-once). If other code may pop while you hold
 * a cursor (nested/reentrant calls), check ANB_slab_iter_invalid before each
 * use. ANB_slab_pop_item / ANB_slab_securepop_item on an empty queue are the
 * exception: they return -1 and reset the passed cursor instead of aborting.
 *
 * Pushing while iterating is safe for the cursor, but any data pointer
 * previously returned by peek_item_iter may be invalidated by a push that
 * grows the data buffer.
 */
typedef struct ANB_SlabIter {
    size_t _pos;       /* resume index; 0 = unpositioned (fresh) */
    uint64_t _version; /* buffer generation when the cursor was positioned */
} ANB_SlabIter_t;

/**
 * @ingroup ANB_Slab
 * @brief Iterate items in FIFO order.
 * @param queue The queue. Must not be NULL.
 * @param iter  Iterator state. Must not be NULL. Zero-initialize before first use.
 * @param out_size If non-NULL, receives the item's original size in bytes.
 * @return Pointer to the current item's data, or NULL if no more items.
 * @note Advances iter past the next live item on each call. Live-list links
 *       provide a fast path; a cursor whose current item was deleted by
 *       another cursor scans forward and heals.
 * @note If no next live item exists, returns NULL without changing the
 *       cursor's resume position; a later push can be found by advancing again.
 *       A NULL return is the end-of-iteration signal (not ANB_slab_item_valid):
 *       after it, a cursor that is neither stale nor tombstone-sitting is
 *       anchored on the queue's tail item, which ANB_slab_peek_item reports
 *       and a pop may still remove. The next pushed item is reachable through
 *       the tail's live-list link, so no rescan is needed.
 * @note A fresh iterator is initialized through the same helper used by
 *       ANB_slab_peek_item: it adopts the current generation and commits
 *       onto the head item. Since both peeks share that initialization, an
 *       item is never delivered twice by a peek_item-then-peek_item_iter
 *       sequence. A positioned iterator with a stale generation
 *       (defrag/reset not passed through it) ABORTS: check
 *       ANB_slab_iter_invalid after any call that might have popped, and
 *       re-zero the iterator to restart.
 */
uint8_t *ANB_slab_peek_item_iter(ANB_Slab_t* queue, ANB_SlabIter_t *iter, size_t *out_size);

/**
 * @ingroup ANB_Slab
 * @brief Pop the iterator's current item from the queue, or the first.
 * @param queue The queue. Must not be NULL.
 * @param iter Optional iterator positioned on the item to pop (i.e. the item
 *             most recently returned by ANB_slab_peek_item_iter, the same one
 *             ANB_slab_peek_item reports). A fresh (zero-initialized) cursor
 *             pops the head. On success the cursor is repositioned on the
 *             popped item's live-list predecessor, so the next peek_item_iter
 *             continues with the item that followed the popped one. If iter
 *             is NULL, no iterator is used and the first live item is popped.
 * @return 0 on success; -1 if the queue is empty, in which case the queue is
 *         unchanged and a non-NULL iter is reset to fresh (zero) state.
 * @note ABORTS (recoverable misuse only via the -1 empty case above) if iter
 *       is positioned but stale, or sits on an item another cursor has
 *       already deleted. Check ANB_slab_iter_invalid and
 *       ANB_slab_item_valid before popping; with those two gates, any
 *       non-NULL cursor is safe to pass.
 * @note When all items are consumed, internal positions reset to reuse buffer
 *       space and the healing rule leaves the passed iterator unpositioned but
 *       generation-current: keep using it after future pushes.
 * @note Popping may trigger defragmentation when the aligned size of deleted
 *       items exceeds the configured garbage-collection threshold (see
 *       ANB_slab_set_gc_threshold_bytes): live items are copied in order into
 *       a freshly allocated buffer of the same capacity (preserving order,
 *       sizes and capacity, with free space at the tail), the old buffer is
 *       freed, and the version bumps. The passed iterator is healed (its
 *       predecessor remapped); any other positioned iterator goes stale and
 *       aborts on next use — see ANB_slab_iter_invalid. Fresh iterators
 *       restart. Previously returned data pointers must not be used across a
 *       pop that defragments.
 */
int ANB_slab_pop_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Pop an item and securely zero its data to prevent sensitive data from lingering in memory.
 * @param queue The queue. Must not be NULL.
 * @param iter Optional iterator positioned on the item to pop. If NULL, pops
 *             the first live item. A fresh (zero-initialized) cursor securely
 *             pops the head, like ANB_slab_pop_item.
 * @return 0 on success; -1 if the queue is empty (nothing is zeroed, and a
 *         non-NULL iter is reset to fresh state).
 * @note Same iterator contract as ANB_slab_pop_item: stale or
 *       tombstone-sitting iterators ABORT before any byte is zeroed.
 * @note Uses volatile writes to prevent the compiler from optimizing out the zeroing.
 *       The zeroed region covers the item's aligned size (including padding).
 */
int ANB_slab_securepop_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Check whether an iterator's current item is live.
 * @param queue The queue. Must not be NULL.
 * @param iter The iterator to check. Must not be NULL.
 * @return 1 if the cursor resolves to a live item of the current generation:
 *         positioned on one, or unpositioned (fresh) while the queue is
 *         non-empty (it faces the head). Returns 0 only if the queue is
 *         empty or the cursor sits on an item another cursor deleted.
 * @note Pure sensor: it never commits or otherwise mutates a fresh cursor,
 *       so following this with ANB_slab_pop_item drains the front.
 * @note ABORTS if iter is positioned with a stale generation. Call
 *       ANB_slab_iter_invalid first when staleness is possible.
 */
int ANB_slab_item_valid(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Check whether an iterator's generation is stale.
 * @param queue The queue. Must not be NULL.
 * @param iter The iterator to check. Must not be NULL.
 * @return 1 if iter is positioned and iter->_version != queue->version,
 *         meaning any use except pop/securepop-to-empty would abort; 0 if the
 *         iterator is unpositioned (never stale) or current.
 * @note This is the only stale-tolerant function and never aborts; pair it
 *       with ANB_slab_item_valid for the full cursor health check: first
 *       re-zero the iterator when iter_invalid returns 1, then only pop when
 *       ANB_slab_item_valid returns 1. iter_invalid alone does not check
 *       item liveness; a 0 return still allows item_valid 0 when another
 *       cursor deleted the current item.
 */
int ANB_slab_iter_invalid(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Return the item the iterator currently points at.
 * @param queue The queue. Must not be NULL.
 * @param iter The iterator. Must not be NULL.
 * @param out_size If non-NULL, receives the item's original size in bytes.
 * @return Pointer to the current item's data, or NULL if the queue holds no
 *         live item or the positioned cursor sits on one another cursor
 *         deleted. A fresh (unpositioned) cursor is initialized here exactly
 *         as the first ANB_slab_peek_item_iter would: it adopts the current
 *         generation, commits onto the head item, and returns it.
 * @note A positioned cursor is not advanced. A fresh cursor IS committed by
 *       this call, so a later peek_item_iter continues with the item after
 *       the delivered head — the shared initialization guarantees each item
 *       is delivered once and none skipped across a fresh-cursor handoff.
 * @note After an exhausted advancing peek (peek_item_iter returned NULL),
 *       this call intentionally re-reports the tail item the cursor still
 *       anchors, so it can be popped; that is the "iteration finished,
 *       sitting on a poppable item" state, not a redelivery bug.
 * @note ABORTS if iter is positioned with a stale generation. See
 *       ANB_slab_iter_invalid.
 */
uint8_t *ANB_slab_peek_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter, size_t *out_size);
