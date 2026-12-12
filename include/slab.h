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
 *       ANB_SLAB_DEFAULT_GC_BYTES.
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
 * @note The item is immediately tracked (counted, indexed). Buffer and item
 *       index grow automatically if needed. Padding bytes are uninitialized.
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
 *       uninitialized. Buffer and item index grow automatically if needed.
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
 * @brief Iterator state for O(1)-per-step item traversal. Use peek_item_iter if you need to iterate through all items in order without random access.
 *
 * Initialize to zero before first use:
 *   ANB_SlabIter_t iter = {0};
 *
 * Popping while iterating is safe — deleted items are skipped by the next
 * peek_item_iter call. pop_item marks the current item deleted but does not
 * advance the iterator; ANB_slab_item_valid returns 0 and ANB_slab_peek_item
 * returns NULL while it sits on the deleted item.
 * Pushing while iterating is safe for the iterator state (offsets survive
 * realloc), but any data pointer previously returned by peek_item_iter
 * may be invalidated by a push that grows the buffer.
 */
typedef struct ANB_SlabIter {
    size_t _idx;     /* current item index */
    size_t _off;     /* byte offset of current item from buffer base */
    size_t _n_idx;   /* next item index */
    size_t _n_off;   /* byte offset of next item from buffer base */
    uint64_t _version; /* buffer generation when this iterator was created */
} ANB_SlabIter_t;

/**
 * @ingroup ANB_Slab
 * @brief Iterate items in FIFO order, O(1) per call.
 * @param queue The queue. Must not be NULL.
 * @param iter  Iterator state. Zero-initialize before first call.  If null,
 * return the first item
 * @param out_size If non-NULL, receives the item's original size in bytes.
 * @return Pointer to the current item's data, or NULL if no more items.
 * @note Advances iter to the next item on each call. OK to pop items while iterating.
 * @note If the queue is defragmented or reset (version change) while a saved
 *       iterator not passed to the pop is outstanding, continued peeks with
 *       that iterator return NULL instead of stale items.
 */
uint8_t *ANB_slab_peek_item_iter(ANB_Slab_t* queue, ANB_SlabIter_t *iter, size_t *out_size);

/**
 * @ingroup ANB_Slab
 * @brief Pop an item at the iterator position from the queue, or the first.
 * @param queue The queue. Must not be NULL.
 * @param iter Optional iterator state at the popped item. If non-NULL, iter
 *             must be currently at the popped item (i.e. the next
 *             peek_item_iter call would return the popped item). pop marks
 *             that item deleted but does not advance iter; the next
 *             peek_item_iter call advances past it and any deleted slots and
 *             returns the next live item. If iter is NULL, no iterator is
 *             used.
 * @return 0 if success, -1 if fail.
 * @note When all items are consumed, internal positions reset to reuse buffer space.
 * @note Popping may trigger defragmentation when the aligned size of deleted
 *       items exceeds the configured garbage-collection threshold (see
 *       ANB_slab_set_gc_threshold_bytes): live items are copied in order into
 *       a freshly allocated buffer of the same capacity (preserving order,
 *       sizes and capacity, with free space at the tail), the old buffer is
 *       freed, and the version bumps. If iter was passed, it is repaired so
 *       the next peek_item_iter continues with the next live item; any other
 *       saved iterators go stale (continued peeks return NULL), and
 *       previously returned data pointers must not be used across the pop.
 */
int ANB_slab_pop_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Pop an item and securely zero its data to prevent sensitive data from lingering in memory.
 * @param queue The queue. Must not be NULL.
 * @param iter Optional iterator pointing to the item to pop. If NULL, pops the first non-deleted item.
 * @return 0 on success, -1 on failure (empty queue or already deleted).
 * @note When iter is non-NULL it must point at a live item. A stale iterator
 *       (version mismatch after a defrag/reset, out of range, or already
 *       deleted) returns -1 without zeroing anything.
 * @note Uses volatile writes to prevent the compiler from optimizing out the zeroing.
 */
int ANB_slab_securepop_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Check whether an iterator is still valid for the current buffer generation.
 * @param queue The queue. Must not be NULL.
 * @param iter The iterator to check. Must not be NULL.
 * @return 1 if the iterator points to a live item (version matches, index in bounds,
 *         item not deleted), 0 otherwise.
 */
int ANB_slab_item_valid(ANB_Slab_t* queue, ANB_SlabIter_t *iter);

/**
 * @ingroup ANB_Slab
 * @brief Return the item the iterator currently points at without advancing.
 * @param queue The queue. Must not be NULL.
 * @param iter The iterator. Must not be NULL.
 * @param out_size If non-NULL, receives the item's original size in bytes.
 * @return Pointer to the item's data, or NULL if the iterator is invalid.
 */
uint8_t *ANB_slab_peek_item(ANB_Slab_t* queue, ANB_SlabIter_t *iter, size_t *out_size);
