#include "unity.h"
#include "slab.h"
#include <string.h>
#include <stddef.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

/* Mirrors the alignment macro used internally by ANB_Slab. */
#define ALIGN_UP(x) (((x) + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1))

/*
 * abort() cannot be caught in-process, so run the statement in a forked child
 * and assert SIGABRT. The child uses a copy-on-write snapshot, leaving the
 * parent's queue untouched. This helper is POSIX-only.
 */
#define TEST_ASSERT_ABORTS(stmt)                                     \
    do {                                                             \
        pid_t _pid = fork();                                         \
        TEST_ASSERT_TRUE_MESSAGE(_pid != (pid_t)-1, "fork failed");  \
        if (_pid == 0) {                                             \
            stmt;                                                    \
            _exit(127);                                              \
        }                                                            \
        int _status = 0;                                             \
        waitpid(_pid, &_status, 0);                                  \
        TEST_ASSERT_TRUE_MESSAGE(                                    \
            WIFSIGNALED(_status) && WTERMSIG(_status) == SIGABRT,    \
            "expected abort()");                                     \
    } while (0)

void setUp(void) {}
void tearDown(void) {}

/* ------------------------------------------------------------------ */
/* 1. Push / iterate / pop with C strings                             */
/* ------------------------------------------------------------------ */
void test_push_iterate_pop_strings(void) {
    const char *strings[] = {"alpha", "bravo", "charlie", "delta", "echo"};
    const size_t count = sizeof(strings) / sizeof(strings[0]);

    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < count; i++) {
        size_t len = strlen(strings[i]) + 1;
        ANB_slab_push_item(q, (const uint8_t *)strings[i], len);
    }

    TEST_ASSERT_EQUAL_size_t(count, ANB_slab_item_count(q));

    /* Iterate all items, verify content */
    ANB_SlabIter_t iter = {0};
    size_t item_size;
    uint8_t *data;
    size_t i = 0;

    while ((data = ANB_slab_peek_item_iter(q, &iter, &item_size)) != NULL) {
        TEST_ASSERT_LESS_THAN(count, i);
        TEST_ASSERT_EQUAL_size_t(strlen(strings[i]) + 1, item_size);
        TEST_ASSERT_EQUAL_INT(0, memcmp(data, strings[i], strlen(strings[i]) + 1));
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(count, i);

    /* Pop items one by one using NULL iter (pops first non-deleted) */
    for (i = 0; i < count; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
        TEST_ASSERT_EQUAL_size_t(count - i - 1, ANB_slab_item_count(q));
    }

    /* Pop on empty returns -1 */
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_pop_item(q, NULL));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 2. Struct + trailing string composite blobs                        */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t id;
    float    value;
    uint16_t flags;
} TestRecord;

#define MAX_LABEL 32

void test_aligned_struct_with_trailing_string(void) {
    TestRecord records[] = {
        {1, 3.14f, 0x00FF},
        {2, 2.72f, 0x0F0F},
        {3, 1.41f, 0xAAAA},
    };
    const char *labels[] = {"sensor-a", "sensor-b", "sensor-c"};
    const size_t count = sizeof(records) / sizeof(records[0]);

    ANB_Slab_t *q = ANB_slab_create(512);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < count; i++) {
        size_t label_len = strlen(labels[i]) + 1;
        size_t blob_size = sizeof(TestRecord) + label_len;
        uint8_t buf[sizeof(TestRecord) + MAX_LABEL];

        memcpy(buf, &records[i], sizeof(TestRecord));
        memcpy(buf + sizeof(TestRecord), labels[i], label_len);

        ANB_slab_push_item(q, buf, blob_size);
    }

    TEST_ASSERT_EQUAL_size_t(count, ANB_slab_item_count(q));

    /* Iterate and verify struct fields and trailing label */
    ANB_SlabIter_t iter = {0};
    size_t item_size;
    uint8_t *data;
    size_t i = 0;

    while ((data = ANB_slab_peek_item_iter(q, &iter, &item_size)) != NULL) {
        TestRecord r;
        memcpy(&r, data, sizeof(TestRecord));
        TEST_ASSERT_EQUAL_UINT32(records[i].id, r.id);
        TEST_ASSERT_EQUAL_FLOAT(records[i].value, r.value);
        TEST_ASSERT_EQUAL_UINT16(records[i].flags, r.flags);

        const char *label = (const char *)(data + sizeof(TestRecord));
        TEST_ASSERT_EQUAL_STRING(labels[i], label);
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(count, i);

    /* Pop all via NULL iter */
    for (i = 0; i < count; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 3. Iterator skips deleted items                                    */
/* ------------------------------------------------------------------ */
void test_iter_skips_deleted(void) {
    const char *strings[] = {"alpha", "bravo", "charlie", "delta", "echo"};
    const size_t count = sizeof(strings) / sizeof(strings[0]);

    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < count; i++) {
        size_t len = strlen(strings[i]) + 1;
        ANB_slab_push_item(q, (const uint8_t *)strings[i], len);
    }

    /* Delete "bravo" (index 1) and "delta" (index 3) via iterator */
    ANB_SlabIter_t iter = {0};
    size_t item_size;
    size_t i = 0;
    while (ANB_slab_peek_item_iter(q, &iter, &item_size) != NULL) {
        if (i == 1 || i == 3) {
            TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
        }
        i++;
    }

    TEST_ASSERT_EQUAL_size_t(3, ANB_slab_item_count(q));

    /* Iterate again — should only see alpha, charlie, echo */
    const char *expected[] = {"alpha", "charlie", "echo"};
    ANB_SlabIter_t iter2 = {0};
    uint8_t *data;
    i = 0;
    while ((data = ANB_slab_peek_item_iter(q, &iter2, &item_size)) != NULL) {
        TEST_ASSERT_EQUAL_STRING(expected[i], (const char *)data);
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(3, i);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 4. Pop with NULL iter pops first non-deleted                       */
/* ------------------------------------------------------------------ */
void test_pop_null_iter(void) {
    ANB_Slab_t *q = ANB_slab_create(256);

    ANB_slab_push_item(q, (const uint8_t *)"aaa", 4);
    ANB_slab_push_item(q, (const uint8_t *)"bbb", 4);
    ANB_slab_push_item(q, (const uint8_t *)"ccc", 4);

    /* Pop first (aaa) */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_size_t(2, ANB_slab_item_count(q));

    /* Iterate — should see bbb, ccc */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("bbb", (const char *)data);

    data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("ccc", (const char *)data);

    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 5. Pop on empty returns -1 and resets the cursor                   */
/* ------------------------------------------------------------------ */
void test_double_delete(void) {
    ANB_Slab_t *q = ANB_slab_create(256);

    ANB_slab_push_item(q, (const uint8_t *)"test", 5);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    ANB_slab_peek_item_iter(q, &iter, &sz);

    /* The pop drains the queue: reset heals the cursor to fresh state. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    /* The queue is now empty: -1 (recoverable) instead of an abort. */
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 6. Size reports total write_pos                                    */
/* ------------------------------------------------------------------ */
void test_size(void) {
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_size(q));

    const char *a = "hello";
    const char *b = "world!!";
    size_t a_len = strlen(a) + 1;
    size_t b_len = strlen(b) + 1;

    ANB_slab_push_item(q, (const uint8_t *)a, a_len);
    TEST_ASSERT_EQUAL_size_t(ALIGN_UP(a_len), ANB_slab_size(q));

    ANB_slab_push_item(q, (const uint8_t *)b, b_len);
    TEST_ASSERT_EQUAL_size_t(ALIGN_UP(a_len) + ALIGN_UP(b_len), ANB_slab_size(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 7. Reset when all items consumed                                   */
/* ------------------------------------------------------------------ */
void test_reset_on_empty(void) {
    ANB_Slab_t *q = ANB_slab_create(256);

    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    ANB_slab_push_item(q, (const uint8_t *)"b", 2);

    ANB_slab_pop_item(q, NULL);
    ANB_slab_pop_item(q, NULL);

    /* After all consumed, size and count should be 0 */
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_size(q));

    /* Can push again after reset */
    ANB_slab_push_item(q, (const uint8_t *)"c", 2);
    TEST_ASSERT_EQUAL_size_t(1, ANB_slab_item_count(q));

    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_size_t(2, sz);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 8. Iterator version validity                                       */
/* ------------------------------------------------------------------ */
void test_iter_valid(void) {
    ANB_Slab_t *q = ANB_slab_create(256);

    ANB_slab_push_item(q, (const uint8_t *)"aaa", 4);
    ANB_slab_push_item(q, (const uint8_t *)"bbb", 4);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    ANB_slab_peek_item_iter(q, &iter, &sz);

    /* Iterator is valid while items exist */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));

    /* Pop all items — triggers reset and version increment */
    ANB_slab_pop_item(q, NULL);
    ANB_slab_pop_item(q, NULL);

    /* The old iterator is stale, but the queue is empty: emptiness outranks
     * staleness, so pop/securepop reset the cursor and report -1. */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &iter));
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_securepop_item(q, &iter));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));

    /* The reset cursor restarts against the new generation. */
    ANB_SlabIter_t iter2 = {0};
    ANB_slab_push_item(q, (const uint8_t *)"ccc", 4);
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_STRING("ccc", (const char *)ANB_slab_peek_item(q, &iter, NULL));
    /* A still-fresh iterator faces the head: valid senses it without
     * committing; peek_item delivers "ccc" and initializes the cursor. */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter2));
    TEST_ASSERT_EQUAL_STRING("ccc", (const char *)ANB_slab_peek_item(q, &iter2, NULL));

    /* A positioned, generation-stale cursor aborts on every use once there
     * is a live item it could mis-pop. (iter2 was already positioned past
     * the delivered ccc; this failed advance leaves it there.) */
    ANB_slab_peek_item_iter(q, &iter2, &sz);
    ANB_slab_pop_item(q, NULL);              /* drain: reset bumps the version */
    ANB_slab_push_item(q, (const uint8_t *)"ddd", 4);
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &iter2));
    TEST_ASSERT_ABORTS((void)ANB_slab_item_valid(q, &iter2));
    TEST_ASSERT_ABORTS((void)ANB_slab_peek_item(q, &iter2, NULL));
    TEST_ASSERT_ABORTS((void)ANB_slab_peek_item_iter(q, &iter2, &sz));
    TEST_ASSERT_ABORTS((void)ANB_slab_pop_item(q, &iter2));
    TEST_ASSERT_ABORTS((void)ANB_slab_securepop_item(q, &iter2));

    /* Zero-init iterator on empty queue is not valid and never invalid. */
    ANB_Slab_t *q2 = ANB_slab_create(256);
    ANB_SlabIter_t iter3 = {0};
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q2, &iter3));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q2, &iter3));
    ANB_slab_destroy(q2);

    /* Pop rewinds the cursor to the predecessor (here: none, so fresh,
     * which now faces the new head). */
    ANB_Slab_t *q3 = ANB_slab_create(256);
    ANB_slab_push_item(q3, (const uint8_t *)"xxx", 4);
    ANB_slab_push_item(q3, (const uint8_t *)"yyy", 4);
    ANB_SlabIter_t iter4 = {0};
    ANB_slab_peek_item_iter(q3, &iter4, &sz);
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q3, &iter4));
    ANB_slab_pop_item(q3, &iter4);
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q3, &iter4));
    TEST_ASSERT_EQUAL_STRING("yyy", (const char *)ANB_slab_peek_item(q3, &iter4, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q3, &iter4));
    ANB_slab_destroy(q3);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 9. Peek item without advancing                                     */
/* ------------------------------------------------------------------ */
void test_peek_item(void) {
    ANB_Slab_t *q = ANB_slab_create(256);

    ANB_slab_push_item(q, (const uint8_t *)"hello", 6);
    ANB_slab_push_item(q, (const uint8_t *)"world", 6);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_EQUAL_STRING("hello", (const char *)data);

    /* peek_item returns same item without advancing */
    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("hello", (const char *)data);
    TEST_ASSERT_EQUAL_size_t(6, sz);

    /* calling peek_item again still returns the same item */
    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("hello", (const char *)data);

    /* advance, then peek_item returns the next one */
    ANB_slab_peek_item_iter(q, &iter, &sz);
    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("world", (const char *)data);

    /* pop the item: the cursor rewinds onto its live predecessor */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    data = ANB_slab_peek_item(q, &iter, NULL);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("hello", (const char *)data);

    /* popping again consumes the predecessor (defined behavior); the queue
     * drains and the cursor resets to fresh */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_NULL(ANB_slab_peek_item(q, &iter, NULL));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 10. Pop-triggered defrag: NULL-iter pops compact the buffer         */
/* ------------------------------------------------------------------ */
static void _make_item(char *buf, size_t idx, size_t len) {
    memset(buf, 0, len);
    int n = snprintf(buf, len, "item-%04zu", idx);
    if (n > 0 && (size_t)n < len) memset(buf + n, '.', len - (size_t)n);
}

void test_defrag_on_pop_null_iter(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }
    TEST_ASSERT_EQUAL_size_t(N * LEN, ANB_slab_size(q));

    /* Pop the first 2200 via NULL iter. Deleted bytes exceed the 64 KiB
     * threshold at pop 2049 (2049*32 = 65568), triggering defrag. */
    for (size_t i = 0; i < 2200; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(N - 2200, ANB_slab_item_count(q));
    TEST_ASSERT_LESS_THAN(N * LEN, ANB_slab_size(q)); /* defrag compacted */

    /* Remaining items intact, in order */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data;
    size_t i = 2200;
    while ((data = ANB_slab_peek_item_iter(q, &iter, &sz)) != NULL) {
        _make_item(expected, i, LEN);
        TEST_ASSERT_EQUAL_size_t(LEN, sz);
        TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(N, i);

    /* Pushes after defrag work, including varied sizes */
    ANB_slab_push_item(q, (const uint8_t *)"x", 2);
    char big[100];
    _make_item(big, 9999, sizeof(big));
    ANB_slab_push_item(q, (const uint8_t *)big, sizeof(big));

    ANB_SlabIter_t iter2 = {0};
    uint8_t *tail[2] = {0};
    size_t tail_sz[2] = {0};
    size_t seen = 0;
    while ((data = ANB_slab_peek_item_iter(q, &iter2, &sz)) != NULL) {
        if (seen >= N - 2200) {
            tail[seen - (N - 2200)] = data;
            tail_sz[seen - (N - 2200)] = sz;
        }
        seen++;
    }
    TEST_ASSERT_EQUAL_size_t(N - 2200 + 2, seen);
    TEST_ASSERT_EQUAL_size_t(2, tail_sz[0]);
    TEST_ASSERT_EQUAL_INT(0, memcmp(tail[0], "x", 2));
    TEST_ASSERT_EQUAL_size_t(sizeof(big), tail_sz[1]);
    TEST_ASSERT_EQUAL_INT(0, memcmp(tail[1], big, sizeof(big)));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 11. Pop-triggered defrag updates the popping iterator               */
/* ------------------------------------------------------------------ */
void test_defrag_updates_popping_iterator(void) {
    enum { N = 3000, LEN = 32, POP_FIRST = 2200 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    /* Iterate, popping the first POP_FIRST items as we go. A defrag fires
     * mid-scan; the passed cursor is healed (here always rewound to
     * unpositioned, since each popped item is the head), so the next peek
     * continues with the next live item. */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data;
    size_t i = 0;
    while ((data = ANB_slab_peek_item_iter(q, &iter, &sz)) != NULL) {
        _make_item(expected, i, LEN);
        TEST_ASSERT_EQUAL_size_t(LEN, sz);
        TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));
        if (i < POP_FIRST) {
            TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
        }
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(N, i);
    TEST_ASSERT_EQUAL_size_t(N - POP_FIRST, ANB_slab_item_count(q));
    TEST_ASSERT_LESS_THAN(N * LEN, ANB_slab_size(q)); /* defrag compacted */

    /* Remaining items intact, in order */
    ANB_SlabIter_t iter2 = {0};
    i = POP_FIRST;
    while ((data = ANB_slab_peek_item_iter(q, &iter2, &sz)) != NULL) {
        _make_item(expected, i, LEN);
        TEST_ASSERT_EQUAL_size_t(LEN, sz);
        TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));
        i++;
    }
    TEST_ASSERT_EQUAL_size_t(N, i);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 12. Deleted-size accounting (aligned bytes incl. padding)          */
/* ------------------------------------------------------------------ */
void test_deleted_size_accounting(void) {
    const size_t lens[] = {1, 15, 16, 17, 100, 3};
    enum { MAXL = 128 };
    char buf[MAXL];

    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    size_t total = 0;
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        memset(buf, 'a' + (int)i, lens[i]);
        ANB_slab_push_item(q, (const uint8_t *)buf, lens[i]);
        total += ALIGN_UP(lens[i]);
    }
    TEST_ASSERT_EQUAL_size_t(total, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));

    /* Pop first two: deleted counts aligned bytes incl. padding */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    size_t deleted = ALIGN_UP(lens[0]) + ALIGN_UP(lens[1]);
    TEST_ASSERT_EQUAL_size_t(deleted, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(total - deleted,
                             ANB_slab_size(q) - ANB_slab_deleted_size(q));

    /* Securepop counts exactly once (it delegates to pop_item) */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_securepop_item(q, NULL));
    deleted += ALIGN_UP(lens[2]);
    TEST_ASSERT_EQUAL_size_t(deleted, ANB_slab_deleted_size(q));

    /* Pop rewinds the cursor off the deleted item (here: to none, since
     * slot 3 was the first live item). Fresh faces the new head: peek_item
     * initializes the cursor like the first advancing peek does — it
     * delivers slot 4 and commits onto it, so advancing continues at
     * slot 5. item_valid resolves the front without committing. */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_size_t(lens[3], sz);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    deleted += ALIGN_UP(lens[3]);
    TEST_ASSERT_EQUAL_size_t(deleted, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item(q, &iter, &sz));
    TEST_ASSERT_EQUAL_size_t(lens[4], sz);
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_size_t(lens[5], sz);

    /* Another cursor sitting on the slot a just deleted is Case A: still
     * generation-current, reported invalid, and popping it aborts without
     * recounting (or moving). */
    ANB_SlabIter_t a = {0};
    ANB_SlabIter_t b = {0};
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &a, NULL));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &b, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &a));
    deleted += ALIGN_UP(lens[4]);
    size_t count_before = ANB_slab_item_count(q);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q, &b));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &b));
    TEST_ASSERT_ABORTS((void)ANB_slab_pop_item(q, &b));
    TEST_ASSERT_EQUAL_size_t(deleted, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(count_before, ANB_slab_item_count(q));

    /* The healed b cursor advances past the tombstone it lost. */
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &b, &sz));
    TEST_ASSERT_EQUAL_size_t(lens[5], sz);

    /* Popping everything resets, clearing the deleted counter */
    while (ANB_slab_item_count(q) > 0) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_size(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 13. Defrag threshold boundary: fires only past 64 KiB deleted      */
/* ------------------------------------------------------------------ */
void test_deleted_threshold_boundary(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    /* 2048 pops * 32 = exactly 65536 deleted: no defrag yet */
    for (size_t i = 0; i < 2048; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(65536, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(N * LEN, ANB_slab_size(q));

    /* One more pop crosses the threshold and compacts */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t((N - 2049) * LEN, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(N - 2049, ANB_slab_item_count(q));

    /* Remaining items intact, starting with item 2049 */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 2049, LEN);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 14. Pop rewinds the cursor; the next peek advances                 */
/* ------------------------------------------------------------------ */
void test_pop_rewinds_cursor_to_predecessor(void) {
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    ANB_slab_push_item(q, (const uint8_t *)"aa", 2);
    ANB_slab_push_item(q, (const uint8_t *)"bbb", 3);
    ANB_slab_push_item(q, (const uint8_t *)"c", 1);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_size_t(2, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, "aa", 2));

    /* Popping the first live item rewinds the cursor to unpositioned, which
     * faces the new head: peek_item delivers "bbb" AND commits onto it (the
     * shared initializer), so the head is never double-delivered by a later
     * advancing peek. item_valid only resolves the front, never commits. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));
    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_size_t(3, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, "bbb", 3));
    TEST_ASSERT_EQUAL_size_t(2, ANB_slab_item_count(q));

    /* The peeked "bbb" is the cursor's current item now: popping it removes
     * bbb and rewinds to fresh again (bbb was the head). */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_size_t(1, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, "c", 1));

    /* The final pop drains and resets the queue. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 15. Stale saved iterator aborts after defrag                       */
/* ------------------------------------------------------------------ */
void test_defrag_stale_iterator_aborts(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    /* Zero-length first item: a cursor positioned on it has _pos 1, not 0,
     * so a defrag must not mistake it for a fresh iterator. */
    ANB_slab_push_item(q, (const uint8_t *)"", 0);
    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    ANB_SlabIter_t saved = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &saved, &sz));
    TEST_ASSERT_EQUAL_size_t(0, sz);

    /* Pop the zero-length item, then enough 32-byte items to defrag. */
    for (size_t i = 0; i < 2100; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }

    /* saved is positioned on a previous generation: detected by
     * iter_invalid, and any use aborts (the forked children leave the
     * parent queue untouched). */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &saved));
    TEST_ASSERT_ABORTS((void)ANB_slab_peek_item_iter(q, &saved, &sz));
    TEST_ASSERT_ABORTS((void)ANB_slab_pop_item(q, &saved));

    /* The remaining queue is intact and starts at item 2099. */
    ANB_SlabIter_t iter = {0};
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 2099, LEN);
    TEST_ASSERT_EQUAL_size_t(LEN, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 16. Securepop aborts a stale iterator before zeroing anything      */
/* ------------------------------------------------------------------ */
void test_securepop_aborts_stale_iterator(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    ANB_SlabIter_t saved = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &saved, &sz));
    _make_item(expected, 0, LEN);
    uint8_t *first = ANB_slab_peek_item(q, &saved, &sz);
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_EQUAL_INT(0, memcmp(first, expected, LEN));

    /* Defrag via NULL pops: saved is now from the previous generation. */
    for (size_t i = 0; i < 2100; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }

    /* A stale securepop aborts before zeroing any data. */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &saved));
    TEST_ASSERT_ABORTS((void)ANB_slab_securepop_item(q, &saved));

    /* Front item was not zeroed: it is the original item 2100. */
    ANB_SlabIter_t iter = {0};
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 2100, LEN);
    TEST_ASSERT_EQUAL_size_t(LEN, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));
    TEST_ASSERT_EQUAL_size_t(N - 2100, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 17. A zeroed iterator restarts from the front after a defrag       */
/* ------------------------------------------------------------------ */
void test_reset_iterator_after_defrag(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    /* Pop across the defrag threshold, then reset the cursor the way
     * _drain_stream_rx does after delivering a chunk. (The cursor is actually
     * kept current by pop's heal; zeroing is still a legal restart.) */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    for (size_t i = 0; i < 2100; i++) {
        TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    }
    iter = (ANB_SlabIter_t){0};

    /* The zeroed cursor is accepted despite the defrag version bump. */
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 2100, LEN);
    TEST_ASSERT_EQUAL_size_t(LEN, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 18. Rewind-to-fresh skips tombstones; tombstone-sitting pop aborts  */
/* ------------------------------------------------------------------ */
void test_pop_then_peek_skips_tombstone(void) {
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    ANB_slab_push_item(q, (const uint8_t *)"aa", 2);
    ANB_slab_push_item(q, (const uint8_t *)"bbb", 3);
    ANB_slab_push_item(q, (const uint8_t *)"c", 1);

    /* Pop slot 1 first, via its own cursor; it rewinds onto slot 0. */
    ANB_SlabIter_t ib = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &ib, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &ib, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &ib));

    /* Pop slot 0 via ia: slot 0 was the first live item, so ia rewinds to
     * unpositioned — and unpositioned now faces the new head, slot 2: both
     * tombstones are skipped by the resolver itself. */
    ANB_SlabIter_t ia = {0};
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &ia, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &ia));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &ia));
    uint8_t *data = ANB_slab_peek_item(q, &ia, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_size_t(1, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, "c", 1));

    /* peek_item delivered "c" and committed the cursor onto it (shared
     * initializer): the advancing peek continues past it and finds none;
     * the failed advance leaves the cursor anchored on "c" and
     * generation-current. */
    data = ANB_slab_peek_item_iter(q, &ia, &sz);
    TEST_ASSERT_NULL(data);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &ia));

    /* ib is positioned on the now-dead slot 0 (Case A): reported invalid,
     * and popping it is still misuse -> abort. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q, &ib));
    TEST_ASSERT_ABORTS((void)ANB_slab_pop_item(q, &ib));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 19. Custom GC threshold: defrag fires at the configured boundary   */
/* ------------------------------------------------------------------ */
void test_set_gc_threshold_early(void) {
    enum { N = 100, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_set_gc_threshold_bytes(q, 1024);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    /* 32 pops * 32 = exactly 1024 deleted: no defrag yet */
    for (size_t i = 0; i < 32; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(1024, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(N * LEN, ANB_slab_size(q));

    /* One more pop crosses the configured threshold and compacts */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t((N - 33) * LEN, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(N - 33, ANB_slab_item_count(q));

    /* Remaining items intact, starting with item 33 */
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 33, LEN);
    TEST_ASSERT_EQUAL_size_t(LEN, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 20. Raising the GC threshold defers defrag; lowering applies on pop */
/* ------------------------------------------------------------------ */
void test_set_gc_threshold_late(void) {
    enum { N = 3000, LEN = 32 };
    char buf[LEN];
    char expected[LEN];

    ANB_Slab_t *q = ANB_slab_create(4096);
    TEST_ASSERT_NOT_NULL(q);

    /* Above the total deleted bytes, so no defrag during the pops. */
    ANB_slab_set_gc_threshold_bytes(q, 128 * 1024);

    for (size_t i = 0; i < N; i++) {
        _make_item(buf, i, LEN);
        ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    }

    for (size_t i = 0; i < N - 1; i++) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t((N - 1) * LEN, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(N * LEN, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(1, ANB_slab_item_count(q));

    /* The setter alone does not compact or change the accounting. */
    ANB_slab_set_gc_threshold_bytes(q, 1024);
    TEST_ASSERT_EQUAL_size_t((N - 1) * LEN, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(N * LEN, ANB_slab_size(q));

    /* Add a second live item, then pop the old one: the next pop observes
     * deleted_bytes > threshold and defrags. */
    _make_item(buf, 9999, LEN);
    ANB_slab_push_item(q, (const uint8_t *)buf, LEN);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));

    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));
    TEST_ASSERT_EQUAL_size_t(LEN, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(1, ANB_slab_item_count(q));

    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    _make_item(expected, 9999, LEN);
    TEST_ASSERT_EQUAL_size_t(LEN, sz);
    TEST_ASSERT_EQUAL_INT(0, memcmp(data, expected, LEN));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 21. Ordinary pops preserve other saved iterators                   */
/* ------------------------------------------------------------------ */
void test_ordinary_pops_keep_saved_iterators(void) {
    const char *items[] = {"zero", "one", "two", "three", "four"};
    const size_t count = sizeof(items) / sizeof(items[0]);
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < count; ++i) {
        ANB_slab_push_item(q, (const uint8_t *)items[i], strlen(items[i]) + 1);
    }

    ANB_SlabIter_t first = {0};
    ANB_SlabIter_t second = {0};
    ANB_SlabIter_t third = {0};
    size_t sz;

    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &first, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &second, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &second, &sz));
    TEST_ASSERT_EQUAL_STRING("one", (const char *)ANB_slab_peek_item(q, &second, NULL));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &third, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &third, &sz));

    /* Delete slot 1 through second: second rewinds onto slot 0 (the live
     * predecessor) and stays generation-current. first remains on slot 0.
     * third is sitting on the deleted slot (Case A) and cannot pop it. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &second));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &first));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &second));
    TEST_ASSERT_EQUAL_STRING("zero", (const char *)ANB_slab_peek_item(q, &second, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q, &third));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &third));
    TEST_ASSERT_ABORTS((void)ANB_slab_pop_item(q, &third));

    uint8_t *data = ANB_slab_peek_item_iter(q, &first, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("two", (const char *)data);
    data = ANB_slab_peek_item_iter(q, &second, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("two", (const char *)data);

    /* Delete slot 2 through first. second must skip it on its next peek. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &first));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q, &second));
    data = ANB_slab_peek_item_iter(q, &second, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("three", (const char *)data);

    const char *expected[] = {"zero", "three", "four"};
    ANB_SlabIter_t fresh = {0};
    size_t seen = 0;
    while ((data = ANB_slab_peek_item_iter(q, &fresh, &sz)) != NULL) {
        TEST_ASSERT_TRUE(seen < 3);
        TEST_ASSERT_EQUAL_STRING(expected[seen], (const char *)data);
        ++seen;
    }
    TEST_ASSERT_EQUAL_size_t(3, seen);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 22. Push after an iterator reaches the end                         */
/* ------------------------------------------------------------------ */
void test_push_after_iterator_end(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    ANB_slab_push_item(q, (const uint8_t *)"b", 2);

    ANB_SlabIter_t end = {0};
    ANB_SlabIter_t tail = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &end, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &end, &sz));
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &end, &sz));

    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &tail, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &tail, &sz));

    ANB_slab_push_item(q, (const uint8_t *)"c", 2);
    uint8_t *data = ANB_slab_peek_item_iter(q, &end, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);
    data = ANB_slab_peek_item_iter(q, &tail, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &end, &sz));
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &tail, &sz));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 23. Defrag heals only the passed iterator                          */
/* ------------------------------------------------------------------ */
void test_defrag_heals_only_passed_iterator(void) {
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);
    size_t unit = ALIGN_UP(1);
    ANB_slab_set_gc_threshold_bytes(q, unit);

    ANB_slab_push_item(q, (const uint8_t *)"a", 1);
    ANB_slab_push_item(q, (const uint8_t *)"b", 1);
    ANB_slab_push_item(q, (const uint8_t *)"c", 1);
    ANB_slab_push_item(q, (const uint8_t *)"d", 1);

    ANB_SlabIter_t popper = {0};
    ANB_SlabIter_t saved = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &popper, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &saved, &sz));

    /* The first pop is exactly at the threshold and does not defrag. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &popper));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &saved, &sz));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &popper, &sz));

    /* The second pop crosses the threshold and compacts b out of the queue.
     * Both popped items were the first live item, so the popper heals to
     * unpositioned-but-current; saved is from the previous generation. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &popper));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &saved));
    TEST_ASSERT_ABORTS((void)ANB_slab_peek_item_iter(q, &saved, &sz));
    /* The popper healed to fresh and faces the new head: item_valid is a
     * pure sensor (no commit); peek_item delivers c AND commits onto it,
     * so the advancing loop continues with d. */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &popper));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &popper));
    uint8_t *data = ANB_slab_peek_item(q, &popper, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT('c', data[0]);

    data = ANB_slab_peek_item_iter(q, &popper, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT('d', data[0]);
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &popper, &sz));
    TEST_ASSERT_EQUAL_size_t(2 * unit, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 24. Final-pop reset heals the cursor it was passed                 */
/* ------------------------------------------------------------------ */
void test_final_pop_reset_heals_passed_iterator(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_push_item(q, (const uint8_t *)"old", 4);

    ANB_SlabIter_t saved = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &saved, &sz));

    /* A bystander cursor that never pops will not survive the reset. */
    ANB_SlabIter_t bystander = {0};
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &bystander, &sz));

    /* Draining the queue via saved resets it and heals saved in one step. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &saved));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &saved));

    ANB_slab_push_item(q, (const uint8_t *)"new", 4);
    /* The healed cursor is fresh, and fresh faces the front: item_valid
     * senses "new" without committing, and peek_item delivers it while
     * initializing the cursor onto it (the shared first-delivery). */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &saved));
    uint8_t *data = ANB_slab_peek_item(q, &saved, NULL);
    TEST_ASSERT_EQUAL_STRING("new", (const char *)data);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &saved));

    /* bystander was positioned when the reset bumped the generation. */
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &bystander));

    ANB_SlabIter_t fresh = {0};
    data = ANB_slab_peek_item_iter(q, &fresh, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("new", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 25. Zero-length items and metadata growth                          */
/* ------------------------------------------------------------------ */
void test_zero_length_items_and_metadata_growth(void) {
    enum { N = 70 };
    ANB_Slab_t *q = ANB_slab_create(1);
    TEST_ASSERT_NOT_NULL(q);

    for (size_t i = 0; i < N; ++i) {
        if (i & 1) {
            ANB_slab_push_item(q, (const uint8_t *)"x", 1);
        } else {
            ANB_slab_push_item(q, (const uint8_t *)"", 0);
        }
    }
    TEST_ASSERT_EQUAL_size_t(N, ANB_slab_item_count(q));

    ANB_SlabIter_t iter = {0};
    size_t sz;
    size_t seen = 0;
    uint8_t *data;
    while ((data = ANB_slab_peek_item_iter(q, &iter, &sz)) != NULL) {
        TEST_ASSERT_TRUE(seen < N);
        if (seen & 1) {
            TEST_ASSERT_EQUAL_size_t(1, sz);
            TEST_ASSERT_EQUAL_INT('x', data[0]);
        } else {
            TEST_ASSERT_EQUAL_size_t(0, sz);
        }
        ++seen;
    }
    TEST_ASSERT_EQUAL_size_t(N, seen);

    for (size_t i = 0; i < N; ++i) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_size(q));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_deleted_size(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 26. Raw pop drains the head; the healed cursor survives the reset   */
/* ------------------------------------------------------------------ */
void test_healed_cursor_survives_reset(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    ANB_slab_push_item(q, (const uint8_t *)"b", 2);

    /* A fresh (zero-init) cursor faces the queue front: raw pop takes "a"
     * and lands back fresh; securepop takes "b", drains, and the reset
     * heals the cursor to generation-current unpositioned state. */
    ANB_SlabIter_t raw = {0};
    size_t sz;
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &raw));
    TEST_ASSERT_EQUAL_STRING("a", (const char *)ANB_slab_peek_item(q, &raw, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &raw));
    TEST_ASSERT_EQUAL_size_t(1, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_securepop_item(q, &raw));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &raw));

    /* Empty is the recoverable -1, never an abort, for raw cursors too. */
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_pop_item(q, &raw));
    TEST_ASSERT_EQUAL_INT(-1, ANB_slab_securepop_item(q, &raw));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &raw));

    /* Refill: the same cursor restarts against the new generation. */
    ANB_slab_push_item(q, (const uint8_t *)"c", 2);
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &raw));
    uint8_t *data = ANB_slab_peek_item_iter(q, &raw, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 27. Healed defrag cursor survives later deletion of its resume     */
/* ------------------------------------------------------------------ */
void test_healed_cursor_survives_resume_deletion(void) {
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_set_gc_threshold_bytes(q, 1);

    ANB_slab_push_item(q, (const uint8_t *)"a", 1);
    ANB_slab_push_item(q, (const uint8_t *)"b", 1);
    ANB_slab_push_item(q, (const uint8_t *)"c", 1);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));

    /* Pop a: crosses the threshold, defrags, and heals iter to
     * unpositioned (a was the first live item). */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));

    /* Prevent a second defrag, then delete what would be the resume item. */
    ANB_slab_set_gc_threshold_bytes(q, SIZE_MAX);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));

    uint8_t *data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT('c', data[0]);
    TEST_ASSERT_EQUAL_size_t(1, sz);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 28. Iterator generation-invalid query                              */
/* ------------------------------------------------------------------ */
void test_iter_invalid(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    ANB_slab_push_item(q, (const uint8_t *)"b", 2);

    ANB_SlabIter_t iter = {0};
    size_t sz;
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));

    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    /* The item is deleted, but the iterator generation is unchanged; the
     * rewind left the cursor fresh, and fresh faces the remaining "b". */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));

    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &iter));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &iter));

    ANB_slab_push_item(q, (const uint8_t *)"c", 2);
    ANB_SlabIter_t fresh = {0};
    /* Zero-init is unpositioned: exempt from the generation gate, never
     * invalid even though its stamp predates the queue. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &fresh));
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &fresh, &sz));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &fresh));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 29. Consecutive drains keep one cursor working across every reset  */
/* ------------------------------------------------------------------ */
void test_single_cursor_survives_repeated_drains(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_SlabIter_t cur = {0};
    size_t sz;

    for (int round = 0; round < 3; ++round) {
        char tag = (char)('a' + round);
        for (int i = 0; i < 4; ++i) {
            char item[2] = {tag, 0};
            ANB_slab_push_item(q, (const uint8_t *)item, 2);
        }
        int seen = 0;
        uint8_t *data;
        while ((data = ANB_slab_peek_item_iter(q, &cur, &sz)) != NULL) {
            TEST_ASSERT_EQUAL_INT(tag, data[0]);
            TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &cur));
            ++seen;
        }
        TEST_ASSERT_EQUAL_INT(4, seen);
        /* Drained: the cursor stayed current through the reset. */
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &cur));
    }

    /* One more round: the same cursor resumes at the head again. */
    ANB_slab_push_item(q, (const uint8_t *)"x", 2);
    uint8_t *data = ANB_slab_peek_item_iter(q, &cur, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("x", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 30. A second pop without re-advancing consumes the predecessor     */
/* ------------------------------------------------------------------ */
void test_second_pop_consumes_predecessor(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    ANB_slab_push_item(q, (const uint8_t *)"b", 2);
    ANB_slab_push_item(q, (const uint8_t *)"c", 2);

    ANB_SlabIter_t it = {0};
    size_t sz;
    ANB_slab_peek_item_iter(q, &it, &sz); /* a */
    ANB_slab_peek_item_iter(q, &it, &sz); /* b */

    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &it)); /* pops b, lands on a */
    TEST_ASSERT_EQUAL_STRING("a", (const char *)ANB_slab_peek_item(q, &it, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &it)); /* defined: pops a */
    TEST_ASSERT_EQUAL_size_t(1, ANB_slab_item_count(q));

    uint8_t *data = ANB_slab_peek_item_iter(q, &it, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 31. Defrag off: cursors only ever age through recoverable Case A   */
/* ------------------------------------------------------------------ */
void test_gc_off_cursor_recovery(void) {
    enum { N = 40 };
    ANB_Slab_t *q = ANB_slab_create(1024);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_set_gc_threshold_bytes(q, SIZE_MAX);

    for (int i = 0; i < N; ++i) {
        uint8_t byte = (uint8_t)i;
        ANB_slab_push_item(q, &byte, 1);
    }

    /* A second cursor eats the first half of the queue. */
    ANB_SlabIter_t eater = {0};
    size_t sz;
    for (int i = 0; i < N / 2; ++i) {
        TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &eater, &sz));
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &eater));
    }
    TEST_ASSERT_EQUAL_size_t(N / 2, ANB_slab_item_count(q));
    /* With GC off and the queue not drained, no generation change happened:
     * untouched cursors stay current (Case A only). */
    ANB_SlabIter_t outer = {0};
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &outer));

    uint8_t *data = ANB_slab_peek_item_iter(q, &outer, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT(N / 2, data[0]); /* first survivor: item 20 */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL)); /* eats 20 behind it */

    /* outer is now Case A: tombstoned anchor, same generation. The scan
     * heals it onto item 21. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &outer));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_item_valid(q, &outer));
    data = ANB_slab_peek_item_iter(q, &outer, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT(21, data[0]);

    /* Two more eaten from ahead: the forward scan skips both tombstones. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    data = ANB_slab_peek_item_iter(q, &outer, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT(23, data[0]);

    /* Drain the rest; the reset bump is now visible via iter_invalid. */
    while (ANB_slab_item_count(q) > 0) {
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    }
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_iter_invalid(q, &outer));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 32. Reentrant popping: outer cursor recovers via iter_invalid      */
/* ------------------------------------------------------------------ */
void test_reentrant_pop_defrag_recovery(void) {
    enum { TOTAL = 40, INNER_POPS = 30 };
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);
    ANB_slab_set_gc_threshold_bytes(q, 1); /* every pop defrags */

    for (int i = 0; i < TOTAL; ++i) {
        uint8_t byte = (uint8_t)i;
        ANB_slab_push_item(q, &byte, 1);
    }

    /* Outer takes one item, then calls "inner" code that pops with another
     * cursor until the queue shrinks, defragmenting as it goes. */
    ANB_SlabIter_t outer = {0};
    size_t sz;
    uint8_t *data = ANB_slab_peek_item_iter(q, &outer, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_INT(0, data[0]);

    ANB_SlabIter_t inner = {0};
    for (int i = 0; i < INNER_POPS; ++i) {
        TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &inner, &sz));
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &inner));
    }

    /* Documented recovery: check, re-zero, restart (at-least-once). */
    if (ANB_slab_iter_invalid(q, &outer)) {
        outer = (ANB_SlabIter_t){0};
    }
    int seen = 0, prev = -1, ordered = 1;
    while ((data = ANB_slab_peek_item_iter(q, &outer, &sz)) != NULL) {
        int v = data[0];
        if (prev >= 0 && v <= prev) ordered = 0; /* no repeats, no skips */
        prev = v;
        ++seen;
    }
    TEST_ASSERT_EQUAL_INT(1, ordered);
    TEST_ASSERT_EQUAL_size_t(TOTAL - INNER_POPS, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_INT(TOTAL - INNER_POPS, seen);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 33. Defrag heals a mid-queue cursor onto its remapped predecessor  */
/* ------------------------------------------------------------------ */
void test_defrag_heals_to_remapped_predecessor(void) {
    enum { N = 8 };
    ANB_Slab_t *q = ANB_slab_create(512);
    TEST_ASSERT_NOT_NULL(q);

    uint8_t *ptrs[N];
    for (int i = 0; i < N; ++i) {
        uint8_t byte = (uint8_t)i;
        ptrs[i] = ANB_slab_alloc_item(q, 1);
        *ptrs[i] = byte;
    }

    /* Eat items 0 and 1 with a third cursor so tombstones exist at low
     * indices; the healer's predecessor (item 3) then shifts under GC. */
    ANB_SlabIter_t eater = {0};
    size_t sz;
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, NULL));
    (void)eater;

    ANB_SlabIter_t healer = {0};
    uint8_t *data = ANB_slab_peek_item_iter(q, &healer, &sz); /* item 2 */
    TEST_ASSERT_EQUAL_INT(2, data[0]);
    data = ANB_slab_peek_item_iter(q, &healer, &sz); /* item 3, predecessor */
    TEST_ASSERT_EQUAL_INT(3, data[0]);
    data = ANB_slab_peek_item_iter(q, &healer, &sz); /* item 4, to be popped */
    TEST_ASSERT_EQUAL_INT(4, data[0]);

    /* Pop item 4 with a low threshold so the defrag fires; the healer must
     * land on item 3's NEW slot (two tombstones ahead of it were removed). */
    ANB_slab_set_gc_threshold_bytes(q, 1);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &healer));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &healer));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &healer));
    data = ANB_slab_peek_item(q, &healer, &sz);
    TEST_ASSERT_EQUAL_INT(3, data[0]); /* current == predecessor */

    /* Advancing continues with item 5 and the rest, in order, no dupes. */
    int expected = 5;
    while ((data = ANB_slab_peek_item_iter(q, &healer, &sz)) != NULL) {
        TEST_ASSERT_EQUAL_INT(expected, data[0]);
        ++expected;
    }
    TEST_ASSERT_EQUAL_INT(N, expected);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 34. Fresh cursor is a stable front-of-queue view                   */
/* ------------------------------------------------------------------ */
void test_fresh_cursor_front_of_queue_view(void) {
    enum { N = 6 };
    ANB_Slab_t *q = ANB_slab_create(256);
    TEST_ASSERT_NOT_NULL(q);
    for (int i = 0; i < N; ++i) {
        uint8_t byte = (uint8_t)i;
        ANB_slab_push_item(q, &byte, 1);
    }

    ANB_SlabIter_t cur = {0};
    size_t sz;

    /* Probing is idempotent after the first call: the first peek_item
     * initializes the fresh cursor exactly like the first advancing peek
     * (adopting the generation, committing onto the head), so repeated
     * probes keep reporting the current head item 0. */
    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &cur));
        uint8_t *item = ANB_slab_peek_item(q, &cur, &sz);
        TEST_ASSERT_NOT_NULL(item);
        TEST_ASSERT_EQUAL_INT(0, item[0]);
        TEST_ASSERT_EQUAL_size_t(1, sz);
    }

    /* Item 0 was delivered by the probe, so advancing continues at item 1.
     * Pop it and the cursor rewinds onto its live predecessor, item 0. */
    uint8_t *data = ANB_slab_peek_item_iter(q, &cur, &sz);
    TEST_ASSERT_EQUAL_INT(1, data[0]);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &cur));
    data = ANB_slab_peek_item(q, &cur, &sz);
    TEST_ASSERT_EQUAL_INT(0, data[0]); /* current == predecessor */

    /* Re-zero restores the front view; the gated raw drain then consumes
     * every survivor (0, 2, 3, 4, 5) in order without ever advancing. */
    cur = (ANB_SlabIter_t){0};
    int drained = 0, prev_val = -1;
    while (ANB_slab_item_valid(q, &cur)) {
        uint8_t *item = ANB_slab_peek_item(q, &cur, &sz);
        TEST_ASSERT_TRUE((int)item[0] > prev_val);
        prev_val = (int)item[0];
        TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &cur));
        ++drained;
    }
    TEST_ASSERT_EQUAL_INT(N - 1, drained);
    TEST_ASSERT_EQUAL_INT(5, prev_val);
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_iter_invalid(q, &cur));

    /* The drained cursor stays usable across the reset. */
    ANB_slab_push_item(q, (const uint8_t *)"again", 6);
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &cur));
    data = ANB_slab_peek_item(q, &cur, &sz);
    TEST_ASSERT_EQUAL_STRING("again", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 35. A failed advance preserves a clean tail cursor                  */
/* ------------------------------------------------------------------ */
void test_failed_advance_preserves_tail_item(void) {
    ANB_Slab_t *q = ANB_slab_create(64);
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data;

    ANB_slab_push_item(q, (const uint8_t *)"a", 2);
    TEST_ASSERT_NOT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));

    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("a", (const char *)data);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_EQUAL_size_t(0, ANB_slab_item_count(q));

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* 36. A failed advance preserves a live predecessor                   */
/* ------------------------------------------------------------------ */
void test_failed_advance_preserves_predecessor(void) {
    const char *items[] = {"a", "b", "c", "d"};
    ANB_Slab_t *q = ANB_slab_create(64);
    ANB_SlabIter_t iter = {0};
    size_t sz;
    uint8_t *data;

    ANB_slab_set_gc_threshold_bytes(q, SIZE_MAX);
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
        ANB_slab_push_item(q, (const uint8_t *)items[i], 2);
    }

    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
        data = ANB_slab_peek_item_iter(q, &iter, &sz);
        TEST_ASSERT_NOT_NULL(data);
        TEST_ASSERT_EQUAL_STRING(items[i], (const char *)data);
    }

    /* Pop d and rewind to c, then scan across d's tombstone. */
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));
    TEST_ASSERT_NULL(ANB_slab_peek_item_iter(q, &iter, &sz));
    TEST_ASSERT_EQUAL_INT(1, ANB_slab_item_valid(q, &iter));

    data = ANB_slab_peek_item(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("c", (const char *)data);
    TEST_ASSERT_EQUAL_INT(0, ANB_slab_pop_item(q, &iter));

    /* A failed advance does not prevent a later push from being found. */
    ANB_slab_push_item(q, (const uint8_t *)"e", 2);
    data = ANB_slab_peek_item_iter(q, &iter, &sz);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL_STRING("e", (const char *)data);

    ANB_slab_destroy(q);
}

/* ------------------------------------------------------------------ */
/* Blob test declarations                                             */
/* ------------------------------------------------------------------ */
void test_create_destroy(void);
void test_data_usable(void);
void test_alloc_explicit(void);
void test_alloc_double(void);
void test_realloc_exact(void);
void test_data_after_alloc(void);
void test_clear(void);
void test_clear_after_alloc(void);
void test_push_basic(void);
void test_push_auto_grow(void);
void test_reset(void);
void test_clear_resets_pos(void);
void test_push_multiple(void);

/* ------------------------------------------------------------------ */
int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_push_iterate_pop_strings);
    RUN_TEST(test_aligned_struct_with_trailing_string);
    RUN_TEST(test_iter_skips_deleted);
    RUN_TEST(test_pop_null_iter);
    RUN_TEST(test_double_delete);
    RUN_TEST(test_size);
    RUN_TEST(test_reset_on_empty);
    RUN_TEST(test_iter_valid);
    RUN_TEST(test_peek_item);
    RUN_TEST(test_defrag_on_pop_null_iter);
    RUN_TEST(test_defrag_updates_popping_iterator);
    RUN_TEST(test_deleted_size_accounting);
    RUN_TEST(test_deleted_threshold_boundary);
    RUN_TEST(test_pop_rewinds_cursor_to_predecessor);
    RUN_TEST(test_defrag_stale_iterator_aborts);
    RUN_TEST(test_securepop_aborts_stale_iterator);
    RUN_TEST(test_reset_iterator_after_defrag);
    RUN_TEST(test_pop_then_peek_skips_tombstone);
    RUN_TEST(test_set_gc_threshold_early);
    RUN_TEST(test_set_gc_threshold_late);
    RUN_TEST(test_ordinary_pops_keep_saved_iterators);
    RUN_TEST(test_push_after_iterator_end);
    RUN_TEST(test_defrag_heals_only_passed_iterator);
    RUN_TEST(test_final_pop_reset_heals_passed_iterator);
    RUN_TEST(test_zero_length_items_and_metadata_growth);
    RUN_TEST(test_healed_cursor_survives_reset);
    RUN_TEST(test_healed_cursor_survives_resume_deletion);
    RUN_TEST(test_iter_invalid);
    RUN_TEST(test_single_cursor_survives_repeated_drains);
    RUN_TEST(test_second_pop_consumes_predecessor);
    RUN_TEST(test_gc_off_cursor_recovery);
    RUN_TEST(test_reentrant_pop_defrag_recovery);
    RUN_TEST(test_defrag_heals_to_remapped_predecessor);
    RUN_TEST(test_fresh_cursor_front_of_queue_view);
    RUN_TEST(test_failed_advance_preserves_tail_item);
    RUN_TEST(test_failed_advance_preserves_predecessor);
    RUN_TEST(test_create_destroy);
    RUN_TEST(test_data_usable);
    RUN_TEST(test_alloc_explicit);
    RUN_TEST(test_alloc_double);
    RUN_TEST(test_realloc_exact);
    RUN_TEST(test_data_after_alloc);
    RUN_TEST(test_clear);
    RUN_TEST(test_clear_after_alloc);
    RUN_TEST(test_push_basic);
    RUN_TEST(test_push_auto_grow);
    RUN_TEST(test_reset);
    RUN_TEST(test_clear_resets_pos);
    RUN_TEST(test_push_multiple);
    return UNITY_END();
}
