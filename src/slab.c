#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "slab.h"

#define ANB_S_INITIAL_SLOT_CAP 64
#define ANB_S_NIL SIZE_MAX
#define ANB_S_FLAG_DELETED 0x01u
#define ANB_S_ALIGN_UP(x) (((x) + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1))

typedef struct {
    size_t offset;   // Byte offset of the item in the data buffer
    size_t data_len; // Original item length, excluding alignment padding
    size_t prev;     // Previous live metadata index (ANB_S_NIL if none)
    size_t next;     // Next live metadata index (ANB_S_NIL if none)
    uint8_t flags;   // Item state flags, including ANB_S_FLAG_DELETED
} ANB_S_SlabMeta;

struct ANB_Slab {
    uint8_t *data;        // Contiguous block of buffer data
    size_t write_pos;     // Current write position
    size_t size;          // Total allocated buffer size
    size_t count;         // Number of live items

    ANB_S_SlabMeta *meta; // Per-item metadata array
    size_t slot_write;    // Number of metadata slots written
    size_t slot_cap;      // Metadata array capacity
    size_t head;          // First live metadata index
    size_t tail;          // Last live metadata index

    size_t deleted_bytes;      // Aligned bytes of popped items since last defrag/reset
    size_t gc_threshold_bytes; // Deleted bytes that trigger defragmentation
    uint64_t version;          // Incremented on defrag/reset
};

/* Return whether idx is an in-range live slot. */
static int slab_live_(const ANB_Slab_t *queue, size_t idx) {
    return idx < queue->slot_write &&
           !(queue->meta[idx].flags & ANB_S_FLAG_DELETED);
}

/* Put the cursor in unpositioned (fresh-equivalent) state at the current
 * generation: the next advancing peek starts at the first live item. */
static void slab_set_fresh_(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    iter->_pos = 0;
    iter->_version = queue->version;
}

/* Mark the cursor as having just returned item idx (resume at idx + 1),
 * stamp the generation, and return the item pointer. */
static uint8_t *slab_set_item_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                               size_t idx, size_t *out_size) {
    iter->_pos = idx + 1;
    iter->_version = queue->version;
    if (out_size) *out_size = queue->meta[idx].data_len;
    return queue->data + queue->meta[idx].offset;
}

/* Return the first live slot at or after start, else park the cursor at the
 * physical end (resume position == slot_write) and return NULL. A later push
 * reanimates the parked cursor because scanning continues from the resume
 * position. */
static uint8_t *slab_scan_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                           size_t start, size_t *out_size) {
    if (start > queue->slot_write) start = queue->slot_write;
    for (size_t idx = start; idx < queue->slot_write; ++idx) {
        if (slab_live_(queue, idx)) {
            return slab_set_item_(queue, iter, idx, out_size);
        }
    }

    iter->_pos = queue->slot_write;
    iter->_version = queue->version;
    return NULL;
}

/* Initialize a fresh (unpositioned) cursor: adopt the current generation
 * and commit onto the first live item, exactly like the first advancing
 * peek. Returns the delivered item, or NULL when the queue holds none.
 * peek_item and peek_item_iter share this so both views agree on which
 * item a fresh cursor delivers. */
static uint8_t *slab_iter_init_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                                size_t *out_size) {
    iter->_version = queue->version;
    if (slab_live_(queue, queue->head)) {
        return slab_set_item_(queue, iter, queue->head, out_size);
    }
    return slab_scan_(queue, iter, 0, out_size);
}

/* Return the first live slot, using head then a defensive scan. */
static size_t slab_first_live_(const ANB_Slab_t *queue) {
    if (slab_live_(queue, queue->head)) return queue->head;

    /* Defensive fallback; the live-list invariant normally makes this
     * unnecessary. */
    for (size_t idx = 0; idx < queue->slot_write; ++idx) {
        if (slab_live_(queue, idx)) return idx;
    }
    return ANB_S_NIL;
}

/* Resolve the cursor's current item for the sensor and pop APIs. An
 * unpositioned (fresh) cursor faces the front of the queue: its effective
 * current item is the first live slot, resolved WITHOUT mutating the cursor
 * (peek_item handles fresh cursors through slab_iter_init_ instead, which
 * commits like the first advancing peek). A positioned cursor's current is
 * the live slot before its resume position. Returns 0 when there is no
 * current item (empty queue, or tombstoned/parked on a dead slot); ABORTS
 * when the cursor is positioned on a stale generation (precondition
 * violation, see decisions.md D1). */
static int slab_anchor_(const ANB_Slab_t *queue, const ANB_SlabIter_t *iter,
                        size_t *idx) {
    if (iter->_pos == 0) {
        size_t first = slab_first_live_(queue);
        if (first == ANB_S_NIL) return 0;
        *idx = first;
        return 1;
    }

    if (iter->_version != queue->version) abort();
    size_t anchor = iter->_pos - 1;
    if (!slab_live_(queue, anchor)) return 0;

    *idx = anchor;
    return 1;
}

/* Resolve the cursor's current item for pop APIs: aborts unless the cursor
 * resolves to a live item of the current generation (decisions.md D1/D2).
 * A fresh cursor on a non-empty queue pops the head and, via the rewind
 * rule's NIL case, lands back fresh. */
static size_t slab_current_(const ANB_Slab_t *queue,
                            const ANB_SlabIter_t *iter) {
    size_t idx;
    if (!slab_anchor_(queue, iter, &idx)) abort();
    return idx;
}

/* Grow the metadata array to hold at least needed slots. */
static void slab_reserve_slots_(ANB_Slab_t *queue, size_t needed) {
    if (needed <= queue->slot_cap) return;

    size_t new_cap = queue->slot_cap;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap > SIZE_MAX / sizeof(*queue->meta)) abort();

    ANB_S_SlabMeta *meta =
        (ANB_S_SlabMeta *)realloc(queue->meta, new_cap * sizeof(*meta));
    if (!meta) abort();
    queue->meta = meta;
    queue->slot_cap = new_cap;
}

ANB_Slab_t *ANB_slab_create(size_t initial_size) {
    if (initial_size == 0) abort();

    ANB_Slab_t *queue = (ANB_Slab_t *)calloc(1, sizeof(ANB_Slab_t));
    if (!queue) abort();

    queue->data = (uint8_t *)malloc(initial_size);
    if (!queue->data) abort();
    queue->size = initial_size;

    queue->meta = (ANB_S_SlabMeta *)calloc(ANB_S_INITIAL_SLOT_CAP,
                                           sizeof(*queue->meta));
    if (!queue->meta) abort();
    queue->slot_cap = ANB_S_INITIAL_SLOT_CAP;
    queue->head = ANB_S_NIL;
    queue->tail = ANB_S_NIL;
    queue->gc_threshold_bytes = ANB_SLAB_DEFAULT_GC_BYTES;

    return queue;
}

void ANB_slab_set_gc_threshold_bytes(ANB_Slab_t *queue, size_t gc_bytes) {
    if (!queue) abort();
    if (gc_bytes == 0) abort();
    queue->gc_threshold_bytes = gc_bytes;
}

void ANB_slab_destroy(ANB_Slab_t *queue) {
    if (queue) {
        free(queue->data);
        free(queue->meta);
        free(queue);
    }
}

uint8_t *ANB_slab_alloc_item(ANB_Slab_t *queue, size_t data_len) {
    if (!queue) abort();

    /* ANB_S_ALIGN_UP adds alignment - 1 before rounding. */
    if (data_len > SIZE_MAX - (_Alignof(max_align_t) - 1)) abort();
    size_t aligned_len = ANB_S_ALIGN_UP(data_len);
    if (aligned_len > SIZE_MAX - queue->write_pos) abort();
    size_t required = queue->write_pos + aligned_len;

    if (required > queue->size) {
        size_t new_size = queue->size;
        while (new_size < required) {
            if (new_size > SIZE_MAX / 2) {
                new_size = required;
                break;
            }
            new_size *= 2;
        }

        uint8_t *data = (uint8_t *)realloc(queue->data, new_size);
        if (!data) abort();
        queue->data = data;
        queue->size = new_size;
    }

    if (queue->slot_write == SIZE_MAX) abort();
    slab_reserve_slots_(queue, queue->slot_write + 1);

    size_t idx = queue->slot_write;
    uint8_t *ptr = queue->data + queue->write_pos;

    queue->meta[idx].offset = queue->write_pos;
    queue->meta[idx].data_len = data_len;
    queue->meta[idx].prev = queue->tail;
    queue->meta[idx].next = ANB_S_NIL;
    queue->meta[idx].flags = 0;

    if (queue->tail != ANB_S_NIL) {
        queue->meta[queue->tail].next = idx;
    } else {
        queue->head = idx;
    }
    queue->tail = idx;

    queue->slot_write++;
    queue->write_pos = required;
    queue->count++;
    return ptr;
}

void ANB_slab_push_item(ANB_Slab_t *queue, const uint8_t *data, size_t data_len) {
    if (!queue) abort();
    if (!data) abort();
    if (data_len == 0) {
        (void)ANB_slab_alloc_item(queue, 0);
        return;
    }

    /* A source inside this allocation is dangling if alloc_item grows.
     * Callers must copy out before duplicating an item. One-past-end is
     * not interior, so it is left to the caller like any other pointer. */
    uintptr_t base = (uintptr_t)queue->data;
    uintptr_t source = (uintptr_t)data;
    if (source >= base && (source - base) < queue->size) abort();

    uint8_t *ptr = ANB_slab_alloc_item(queue, data_len);
    memcpy(ptr, data, data_len);
}

size_t ANB_slab_size(ANB_Slab_t *queue) {
    if (!queue) abort();
    return queue->write_pos;
}

size_t ANB_slab_item_count(ANB_Slab_t *queue) {
    if (!queue) abort();
    return queue->count;
}

size_t ANB_slab_deleted_size(ANB_Slab_t *queue) {
    if (!queue) abort();
    return queue->deleted_bytes;
}

uint8_t *ANB_slab_peek_item_iter(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                                 size_t *out_size) {
    if (!queue) abort();
    if (!iter) abort();

    /* Unpositioned (fresh) cursors are exempt from the generation gate:
     * the shared initializer adopts the current generation and commits
     * onto the first live item. */
    if (iter->_pos == 0) {
        return slab_iter_init_(queue, iter, out_size);
    }

    if (iter->_version != queue->version) abort(); /* stale: restart via
                                                    * ANB_slab_iter_invalid */

    size_t anchor = iter->_pos - 1;
    if (slab_live_(queue, anchor)) {
        /* Fast path: the live list's next link is the first live slot after
         * the anchor by invariant. */
        size_t next = queue->meta[anchor].next;
        if (next != ANB_S_NIL && next > anchor && next < queue->slot_write &&
            slab_live_(queue, next)) {
            return slab_set_item_(queue, iter, next, out_size);
        }
        return slab_scan_(queue, iter, anchor + 1, out_size);
    }

    /* Case A: another cursor deleted the anchor item; the resume position
     * is untouched and scanning forward heals the cursor. */
    return slab_scan_(queue, iter, iter->_pos, out_size);
}

/* Compact live items, rebuild metadata links, and heal the popping cursor:
 * park it on the (remapped) live predecessor of the popped item, or make it
 * unpositioned when the popped item was the first live item. Other cursors
 * go stale via the version bump (decisions.md D2/D5). */
static void slab_defrag_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                         size_t heal_old_idx) {
    uint8_t *new_data = (uint8_t *)malloc(queue->size);
    if (!new_data) abort();
    if (queue->slot_cap > SIZE_MAX / sizeof(ANB_S_SlabMeta)) abort();
    ANB_S_SlabMeta *new_meta = (ANB_S_SlabMeta *)malloc(
        queue->slot_cap * sizeof(*new_meta));
    if (!new_meta) abort();

    size_t heal_new_idx = ANB_S_NIL;
    size_t write_idx = 0;
    size_t write_off = 0;

    for (size_t read_idx = 0; read_idx < queue->slot_write; ++read_idx) {
        if (!slab_live_(queue, read_idx)) continue;

        if (read_idx == heal_old_idx) heal_new_idx = write_idx;

        size_t aligned = ANB_S_ALIGN_UP(queue->meta[read_idx].data_len);
        if (aligned) {
            memcpy(new_data + write_off, queue->data + queue->meta[read_idx].offset,
                   aligned);
        }

        new_meta[write_idx].offset = write_off;
        new_meta[write_idx].data_len = queue->meta[read_idx].data_len;
        new_meta[write_idx].prev =
            write_idx == 0 ? ANB_S_NIL : write_idx - 1;
        new_meta[write_idx].next = ANB_S_NIL;
        new_meta[write_idx].flags = 0;
        if (write_idx > 0) new_meta[write_idx - 1].next = write_idx;

        ++write_idx;
        write_off += aligned;
    }

    free(queue->data);
    free(queue->meta);
    queue->data = new_data;
    queue->meta = new_meta;
    queue->write_pos = write_off;
    queue->slot_write = write_idx;
    queue->deleted_bytes = 0;
    queue->head = write_idx ? 0 : ANB_S_NIL;
    queue->tail = write_idx ? write_idx - 1 : ANB_S_NIL;
    queue->version++;

    if (iter) {
        if (heal_old_idx == ANB_S_NIL) {
            /* The popped item was the first live item: the predecessor is
             * "before the head", which is the unpositioned state. */
            slab_set_fresh_(queue, iter);
        } else {
            /* heal_old_idx was live when captured, so it survived compaction
             * and its remapped slot is found above. */
            iter->_pos = heal_new_idx + 1;
            iter->_version = queue->version;
        }
    }
}

int ANB_slab_pop_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();

    /* Empty queue: the only recoverable pop failure. Reset the cursor so a
     * long-lived queue loop can continue; emptiness outranks staleness
     * because there is no live item to misuse (decisions.md D3). */
    if (queue->count == 0) {
        if (iter) {
            iter->_pos = 0;
            iter->_version = 0;
        }
        return -1;
    }

    size_t idx;
    if (iter) {
        /* Aborts unless the cursor resolves to a live item: positioned-live,
         * or fresh and facing the head of a non-empty queue. */
        idx = slab_current_(queue, iter);
    } else {
        idx = slab_first_live_(queue);
        if (idx == ANB_S_NIL) return -1; /* defensive; count > 0 says no */
    }

    size_t prev = queue->meta[idx].prev;
    size_t next = queue->meta[idx].next;
    size_t aligned = ANB_S_ALIGN_UP(queue->meta[idx].data_len);

    if (prev != ANB_S_NIL) {
        queue->meta[prev].next = next;
    } else {
        queue->head = next;
    }
    if (next != ANB_S_NIL) {
        queue->meta[next].prev = prev;
    } else {
        queue->tail = prev;
    }

    queue->meta[idx].flags = ANB_S_FLAG_DELETED;
    queue->meta[idx].prev = ANB_S_NIL;
    queue->meta[idx].next = ANB_S_NIL;

    if (aligned > SIZE_MAX - queue->deleted_bytes) abort();
    queue->deleted_bytes += aligned;
    queue->count--;

    if (queue->count == 0) {
        queue->write_pos = 0;
        queue->slot_write = 0;
        queue->deleted_bytes = 0;
        queue->head = ANB_S_NIL;
        queue->tail = ANB_S_NIL;
        queue->version++;
        /* The drain-reset heal is the rewind rule's NIL case: the popping
         * cursor restarts with the queue. */
        if (iter) slab_set_fresh_(queue, iter);
        return 0;
    }

    if (queue->deleted_bytes > queue->gc_threshold_bytes) {
        slab_defrag_(queue, iter, prev);
    } else if (iter) {
        /* Rewind onto the live predecessor so the next peek continues with
         * the item that followed the popped one. The predecessor is live, so
         * the generation is untouched. */
        iter->_pos = (prev == ANB_S_NIL) ? 0 : prev + 1;
    }

    return 0;
}

int ANB_slab_securepop_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();

    /* Same gate as pop_item, before any bytes are touched (decisions.md D6):
     * empty -> -1 + cursor reset; stale/tombstoned -> abort. A fresh cursor
     * zero-resolves to the head and the pop below re-resolves identically. */
    if (queue->count == 0) {
        if (iter) {
            iter->_pos = 0;
            iter->_version = 0;
        }
        return -1;
    }

    size_t idx;
    uint8_t *ptr;
    if (iter) {
        idx = slab_current_(queue, iter);
        ptr = queue->data + queue->meta[idx].offset;
    } else {
        idx = slab_first_live_(queue);
        if (idx == ANB_S_NIL) return -1; /* defensive; count > 0 says no */
        ptr = queue->data + queue->meta[idx].offset;
    }

    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t len = ANB_S_ALIGN_UP(queue->meta[idx].data_len);
    while (len--) *p++ = 0;

    /* Re-validation below is deterministic; pop performs the rewind heal,
     * including through a defrag it triggers. */
    return ANB_slab_pop_item(queue, iter);
}

int ANB_slab_item_valid(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();
    if (!iter) abort();

    size_t idx;
    return slab_anchor_(queue, iter, &idx) ? 1 : 0;
}

int ANB_slab_iter_invalid(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();
    if (!iter) abort();

    /* Unpositioned cursors (including zero-initialized) are exempt: they
     * adopt the generation on next use and never abort. */
    return iter->_pos != 0 && iter->_version != queue->version;
}

uint8_t *ANB_slab_peek_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                            size_t *out_size) {
    if (!queue) abort();
    if (!iter) abort();

    /* A fresh cursor initializes the same way peek_item_iter does: the
     * shared helper commits it onto the head item, which this call then
     * delivers. Positioned cursors report their current item unchanged. */
    if (iter->_pos == 0) {
        return slab_iter_init_(queue, iter, out_size);
    }

    size_t idx;
    if (!slab_anchor_(queue, iter, &idx)) return NULL;
    if (out_size) *out_size = queue->meta[idx].data_len;
    return queue->data + queue->meta[idx].offset;
}
