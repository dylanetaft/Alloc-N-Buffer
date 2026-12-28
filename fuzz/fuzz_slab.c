#include "slab.h"
#include <stdint.h>
#include <stddef.h>

/*
 * libFuzzer harness for ANB_Slab.
 *
 * Interprets fuzz input as a stream of commands:
 *   0 = push_item   (next 2 bytes = length LE, then that many bytes = data)
 *   1 = pop_item with NULL iter (pops first live item)
 *   2 = peek_item_iter (iterate all items with a throwaway cursor)
 *   3 = item_count
 *   4 = pop_item via iterator (iterate to Nth item with a throwaway, pop it)
 *   5 = size
 *   6 = set_gc_threshold_bytes (next 2 bytes = threshold LE; 0 means SIZE_MAX,
 *       i.e. defrag disabled)
 *   7 = securepop_item with NULL iter
 *   8 = persistent cursor A: advance with peek_item_iter
 *   9 = persistent cursor B: pop current item
 *  10 = persistent cursor A: securepop current item
 *  11 = deleted_size / iter_invalid probes on both persistent cursors
 *
 * The persistent cursors exercise the iterator contract: a cursor is kept
 * across commands and, per the documented protocol, re-zeroed whenever
 * ANB_slab_iter_invalid reports it stale before any use, and popped only
 * when ANB_slab_item_valid says it sits on a live item. Following that
 * protocol must never abort: defrag/reset invalidation (healing of the
 * popping cursor, Case-A tombstone skips, GC-off aging) all stay inside the
 * sensors' coverage.
 *
 * Goal: no crashes, no aborts, no ASAN/UBSAN violations under any input.
 */

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

#define ANB_FZ_NCURSORS 2
static ANB_SlabIter_t g_cursors[ANB_FZ_NCURSORS];

/* Apply the documented recovery protocol to cursor k: it is safe to use
 * afterwards (unpositioned or positioned on a live item of the current
 * generation is decided by the caller's checks). */
static void revalidate(ANB_Slab_t *q, int k) {
    if (ANB_slab_iter_invalid(q, &g_cursors[k])) {
        g_cursors[k] = (ANB_SlabIter_t){0};
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ANB_Slab_t *q = ANB_slab_create(64);

    for (int i = 0; i < ANB_FZ_NCURSORS; i++) {
        g_cursors[i] = (ANB_SlabIter_t){0};
    }

    size_t i = 0;
    while (i < size) {
        uint8_t cmd = data[i++] % 12;

        switch (cmd) {
        case 0: { /* push_item */
            if (i + 2 > size) goto done;
            uint16_t len = read_u16(data + i);
            i += 2;
            /* Cap push size to avoid OOM killing the fuzzer */
            if (len > 4096) len = 4096;
            if (len == 0) break;
            if (i + len > size) len = (uint16_t)(size - i);
            ANB_slab_push_item(q, data + i, len);
            i += len;
            break;
        }
        case 1: { /* pop_item with NULL iter */
            ANB_slab_pop_item(q, NULL);
            break;
        }
        case 2: { /* peek_item_iter — iterate all items with a fresh cursor */
            ANB_SlabIter_t iter = {0};
            size_t item_size = 0;
            volatile uint8_t *p;
            while ((p = ANB_slab_peek_item_iter(q, &iter, &item_size)) != NULL) {
                (void)*p;
            }
            break;
        }
        case 3: { /* item_count */
            ANB_slab_item_count(q);
            break;
        }
        case 4: { /* pop via throwaway iterator — iterate to Nth item */
            if (i + 1 > size) goto done;
            uint8_t n = data[i++];
            ANB_SlabIter_t iter = {0};
            size_t item_size = 0;
            uint8_t *p;
            uint8_t seen = 0;
            while ((p = ANB_slab_peek_item_iter(q, &iter, &item_size)) != NULL) {
                if (seen == n) {
                    ANB_slab_pop_item(q, &iter);
                    break;
                }
                seen++;
            }
            break;
        }
        case 5: { /* size */
            ANB_slab_size(q);
            break;
        }
        case 6: { /* set_gc_threshold_bytes; 0 = GC disabled (SIZE_MAX) */
            if (i + 2 > size) goto done;
            uint16_t threshold = read_u16(data + i);
            i += 2;
            if (threshold == 0) threshold = (uint16_t)-1; /* keep > 0 */
            if ((data[i - 2] & 0x80u) && threshold < 64) {
                ANB_slab_set_gc_threshold_bytes(q, SIZE_MAX);
            } else {
                ANB_slab_set_gc_threshold_bytes(q, threshold);
            }
            break;
        }
        case 7: { /* securepop_item with NULL iter */
            ANB_slab_securepop_item(q, NULL);
            break;
        }
        case 8: { /* persistent cursor A: advance */
            revalidate(q, 0);
            size_t item_size = 0;
            volatile uint8_t *p =
                ANB_slab_peek_item_iter(q, &g_cursors[0], &item_size);
            (void)p;
            break;
        }
        case 9: { /* persistent cursor B: pop only when positioned-live */
            revalidate(q, 1);
            if (ANB_slab_item_valid(q, &g_cursors[1])) {
                ANB_slab_pop_item(q, &g_cursors[1]);
            } else {
                /* Case A / unpositioned: advance to stay a live cursor */
                ANB_slab_peek_item_iter(q, &g_cursors[1], NULL);
            }
            break;
        }
        case 10: { /* persistent cursor A: securepop only when positioned-live */
            revalidate(q, 0);
            if (ANB_slab_item_valid(q, &g_cursors[0])) {
                ANB_slab_securepop_item(q, &g_cursors[0]);
            }
            break;
        }
        case 11: { /* invariant checks + probes; peek_item may commit a fresh
                    * cursor onto the head (shared initializer) — the gating
                    * below still keeps every later use legal */
            volatile size_t sink = ANB_slab_deleted_size(q);
            (void)sink;
            revalidate(q, 0);
            revalidate(q, 1);
            sink = (size_t)ANB_slab_item_valid(q, &g_cursors[0]);
            sink += (size_t)ANB_slab_item_valid(q, &g_cursors[1]);
            (void)ANB_slab_peek_item(q, &g_cursors[0], NULL);
            (void)ANB_slab_peek_item(q, &g_cursors[1], NULL);
            (void)sink;
            break;
        }
        }
    }

done:
    ANB_slab_destroy(q);
    return 0;
}
