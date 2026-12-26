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

/* Mark iter at the physical end and stamp the current generation. */
static void slab_set_end_(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    iter->_idx = queue->slot_write;
    iter->_state = ANB_SLAB_ITER_END;
    iter->_version = queue->version;
}

/* Mark iter current at idx, stamp generation, and return the item pointer. */
static uint8_t *slab_set_current_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                              size_t idx, size_t *out_size) {
    iter->_idx = idx;
    iter->_state = ANB_SLAB_ITER_CURRENT;
    iter->_version = queue->version;
    if (out_size) *out_size = queue->meta[idx].data_len;
    return queue->data + queue->meta[idx].offset;
}

/* Return the first live slot at or after start, or mark the iterator END. */
static uint8_t *slab_scan_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                           size_t start, size_t *out_size) {
    for (size_t idx = start; idx < queue->slot_write; ++idx) {
        if (slab_live_(queue, idx)) {
            return slab_set_current_(queue, iter, idx, out_size);
        }
    }

    slab_set_end_(queue, iter);
    return NULL;
}

/* Get the live metadata index for a CURRENT or FRESH iterator. */
static int slab_iter_index_(const ANB_Slab_t *queue, const ANB_SlabIter_t *iter,
                            size_t *idx) {
    if (iter->_version != queue->version) return 0;
    if (iter->_state != ANB_SLAB_ITER_CURRENT &&
        iter->_state != ANB_SLAB_ITER_FRESH) return 0;
    if (!slab_live_(queue, iter->_idx)) return 0;

    *idx = iter->_idx;
    return 1;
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

    if (iter->_state == ANB_SLAB_ITER_FRESH) {
        iter->_version = queue->version;
        iter->_idx = 0;
        if (queue->slot_write == 0) return NULL;

        if (slab_live_(queue, queue->head)) {
            return slab_set_current_(queue, iter, queue->head, out_size);
        }
        return slab_scan_(queue, iter, 0, out_size);
    }

    if (iter->_version != queue->version) return NULL;

    switch (iter->_state) {
    case ANB_SLAB_ITER_CURRENT: {
        size_t idx = iter->_idx;
        if (idx >= queue->slot_write) {
            slab_set_end_(queue, iter);
            return NULL;
        }
        if (!slab_live_(queue, idx)) {
            return slab_scan_(queue, iter, idx + 1, out_size);
        }

        size_t next = queue->meta[idx].next;
        if (next != ANB_S_NIL && next > idx && slab_live_(queue, next)) {
            return slab_set_current_(queue, iter, next, out_size);
        }

        /* The link may be stale after another cursor popped the target.
         * Physical scanning is the correctness fallback. */
        return slab_scan_(queue, iter, idx + 1, out_size);
    }
    case ANB_SLAB_ITER_DELETED: {
        size_t idx = iter->_idx;
        if (idx >= queue->slot_write) {
            slab_set_end_(queue, iter);
            return NULL;
        }
        return slab_scan_(queue, iter, idx + 1, out_size);
    }
    case ANB_SLAB_ITER_PENDING: {
        size_t idx = iter->_idx;
        if (slab_live_(queue, idx)) {
            return slab_set_current_(queue, iter, idx, out_size);
        }
        if (idx < queue->slot_write) {
            return slab_scan_(queue, iter, idx + 1, out_size);
        }
        slab_set_end_(queue, iter);
        return NULL;
    }
    case ANB_SLAB_ITER_END: {
        size_t idx = iter->_idx;
        if (idx < queue->slot_write) {
            /* A push may have appended items since this iterator reached
             * the end without changing the generation. */
            return slab_scan_(queue, iter, idx, out_size);
        }
        slab_set_end_(queue, iter);
        return NULL;
    }
    default:
        return NULL;
    }
}

/* Compact live items, rebuild metadata links, and heal the passed iterator. */
static void slab_defrag_(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                         size_t next_old_idx) {
    uint8_t *new_data = (uint8_t *)malloc(queue->size);
    if (!new_data) abort();
    if (queue->slot_cap > SIZE_MAX / sizeof(ANB_S_SlabMeta)) abort();
    ANB_S_SlabMeta *new_meta = (ANB_S_SlabMeta *)malloc(
        queue->slot_cap * sizeof(*new_meta));
    if (!new_meta) abort();

    size_t next_new_idx = ANB_S_NIL;
    size_t write_idx = 0;
    size_t write_off = 0;

    for (size_t read_idx = 0; read_idx < queue->slot_write; ++read_idx) {
        if (!slab_live_(queue, read_idx)) continue;

        size_t aligned = ANB_S_ALIGN_UP(queue->meta[read_idx].data_len);
        if (next_old_idx != ANB_S_NIL && read_idx == next_old_idx) {
            next_new_idx = write_idx;
        }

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
        iter->_version = queue->version;
        if (next_new_idx != ANB_S_NIL) {
            iter->_idx = next_new_idx;
            iter->_state = ANB_SLAB_ITER_PENDING;
        } else {
            iter->_idx = queue->slot_write;
            iter->_state = ANB_SLAB_ITER_END;
        }
    }
}

int ANB_slab_pop_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();
    if (queue->count == 0) return -1;

    size_t idx;
    if (iter) {
        if (!slab_iter_index_(queue, iter, &idx)) return -1;
    } else {
        idx = slab_first_live_(queue);
        if (idx == ANB_S_NIL) return -1;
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
        /* Leave a passed iterator untouched. A fresh iterator can restart;
         * a previously current iterator becomes stale via the version. */
        return 0;
    }

    if (queue->deleted_bytes > queue->gc_threshold_bytes) {
        slab_defrag_(queue, iter, next);
    } else if (iter) {
        iter->_idx = idx;
        /* A fresh-origin iterator stays FRESH so a later reset can restart
         * it. Its tombstone still makes item_valid/peek_item fail. */
        if (iter->_state != ANB_SLAB_ITER_FRESH) {
            iter->_state = ANB_SLAB_ITER_DELETED;
        }
    }

    return 0;
}

int ANB_slab_securepop_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();

    size_t idx;
    uint8_t *ptr;
    if (iter) {
        if (!slab_iter_index_(queue, iter, &idx)) return -1;
        ptr = queue->data + queue->meta[idx].offset;
    } else {
        idx = slab_first_live_(queue);
        if (idx == ANB_S_NIL) return -1;
        ptr = queue->data + queue->meta[idx].offset;
    }

    volatile uint8_t *p = (volatile uint8_t *)ptr;
    size_t len = ANB_S_ALIGN_UP(queue->meta[idx].data_len);
    while (len--) *p++ = 0;

    return ANB_slab_pop_item(queue, iter);
}

int ANB_slab_item_valid(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();
    if (!iter) abort();

    size_t idx;
    return slab_iter_index_(queue, iter, &idx) ? 1 : 0;
}

int ANB_slab_iter_invalid(ANB_Slab_t *queue, ANB_SlabIter_t *iter) {
    if (!queue) abort();
    if (!iter) abort();

    return iter->_version != queue->version;
}

uint8_t *ANB_slab_peek_item(ANB_Slab_t *queue, ANB_SlabIter_t *iter,
                            size_t *out_size) {
    if (!queue) abort();
    if (!iter) abort();

    size_t idx;
    if (!slab_iter_index_(queue, iter, &idx)) return NULL;
    if (out_size) *out_size = queue->meta[idx].data_len;
    return queue->data + queue->meta[idx].offset;
}
