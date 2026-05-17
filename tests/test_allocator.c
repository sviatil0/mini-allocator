/*
 * Unit tests for mini-allocator.
 *
 * The harness is intentionally hand-rolled: no external test framework,
 * just an EXPECT macro that records failures and a main() that runs
 * each case. Exit code is 0 on full pass, 1 otherwise.
 */

#include "allocator.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failed;
static int g_passed;

#define EXPECT(cond) do {                                           \
    if (!(cond)) {                                                  \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                #cond);                                             \
        g_failed++;                                                 \
    } else {                                                        \
        g_passed++;                                                 \
    }                                                               \
} while (0)

#define RUN(test) do {                                              \
    fprintf(stdout, "  -> %s\n", #test);                            \
    test();                                                         \
} while (0)

/* ---------- individual tests ---------- */

static void test_small_alloc(void) {
    void *p = xmalloc(8);
    EXPECT(p != NULL);
    EXPECT(((uintptr_t)p % 16) == 0);
    memset(p, 0xAB, 8);
    xfree(p);
}

static void test_zero_alloc(void) {
    EXPECT(xmalloc(0) == NULL);
}

static void test_large_alloc(void) {
    size_t big = 1024 * 1024; /* 1 MiB */
    char *p = xmalloc(big);
    EXPECT(p != NULL);
    /* write the whole region to catch bad sizing */
    memset(p, 0x5A, big);
    EXPECT(p[0] == 0x5A);
    EXPECT(p[big - 1] == 0x5A);
    xfree(p);
}

static void test_many_small(void) {
    enum { N = 256 };
    void *blocks[N];
    for (int i = 0; i < N; i++) {
        blocks[i] = xmalloc(32 + (i % 8) * 16);
        EXPECT(blocks[i] != NULL);
        memset(blocks[i], i & 0xFF, 32);
    }
    /* verify no two blocks overlap */
    for (int i = 0; i < N; i++) {
        unsigned char *b = blocks[i];
        EXPECT(b[0] == (i & 0xFF));
    }
    for (int i = 0; i < N; i++) xfree(blocks[i]);
}

static void test_coalesce(void) {
    /* allocate three adjacent-ish blocks, free middle then neighbors,
     * then ask for a block as big as all three. If coalescing works
     * we should be able to satisfy it without growing much. */
    void *a = xmalloc(256);
    void *b = xmalloc(256);
    void *c = xmalloc(256);
    EXPECT(a && b && c);
    xfree(a);
    xfree(c);
    xfree(b);
    void *big = xmalloc(700);
    EXPECT(big != NULL);
    xfree(big);
}

static void test_fragmentation(void) {
    /* free every other block, then realloc growth should still work */
    enum { N = 64 };
    void *blocks[N];
    for (int i = 0; i < N; i++) blocks[i] = xmalloc(128);
    for (int i = 0; i < N; i += 2) {
        xfree(blocks[i]);
        blocks[i] = NULL;
    }
    /* now allocate something that exactly fits a freed slot */
    void *p = xmalloc(100);
    EXPECT(p != NULL);
    xfree(p);
    for (int i = 1; i < N; i += 2) xfree(blocks[i]);
}

static void test_realloc_grow(void) {
    char *p = xmalloc(32);
    EXPECT(p != NULL);
    for (int i = 0; i < 32; i++) p[i] = (char)i;
    p = xrealloc(p, 512);
    EXPECT(p != NULL);
    for (int i = 0; i < 32; i++) EXPECT(p[i] == (char)i);
    xfree(p);
}

static void test_realloc_shrink(void) {
    char *p = xmalloc(1024);
    EXPECT(p != NULL);
    memset(p, 0x77, 1024);
    p = xrealloc(p, 64);
    EXPECT(p != NULL);
    for (int i = 0; i < 64; i++) EXPECT((unsigned char)p[i] == 0x77);
    xfree(p);
}

static void test_realloc_null(void) {
    void *p = xrealloc(NULL, 128);
    EXPECT(p != NULL);
    xfree(p);
}

static void test_realloc_zero(void) {
    void *p = xmalloc(64);
    EXPECT(p != NULL);
    EXPECT(xrealloc(p, 0) == NULL);
}

static void test_calloc_zeroing(void) {
    size_t n = 257;
    unsigned char *p = xcalloc(n, sizeof(*p));
    EXPECT(p != NULL);
    for (size_t i = 0; i < n; i++) EXPECT(p[i] == 0);
    xfree(p);
}

static void test_calloc_overflow(void) {
    /* SIZE_MAX * 2 must trip the overflow guard */
    EXPECT(xcalloc((size_t)-1, 2) == NULL);
}

/* Pseudo-random op stream. We track live allocations and verify the
 * contents survive each op. */
static void test_stress(void) {
    enum { SLOTS = 512, OPS = 10000 };
    typedef struct {
        unsigned char *ptr;
        size_t size;
        unsigned char tag;
    } slot_t;
    slot_t slots[SLOTS];
    memset(slots, 0, sizeof(slots));

    /* deterministic seed so the test is reproducible */
    unsigned int state = 0xC0FFEEu;
    #define RND() (state = state * 1103515245u + 12345u, (state >> 16) & 0x7FFFu)

    for (int i = 0; i < OPS; i++) {
        int idx = RND() % SLOTS;
        int op  = RND() % 4;

        if (op == 0 && slots[idx].ptr == NULL) {
            size_t sz = 8 + (RND() % 2048);
            unsigned char tag = (unsigned char)(RND() & 0xFF);
            slots[idx].ptr  = xmalloc(sz);
            slots[idx].size = sz;
            slots[idx].tag  = tag;
            if (slots[idx].ptr) memset(slots[idx].ptr, tag, sz);
        } else if (op == 1 && slots[idx].ptr != NULL) {
            /* validate then free */
            for (size_t k = 0; k < slots[idx].size; k++) {
                if (slots[idx].ptr[k] != slots[idx].tag) {
                    fprintf(stderr, "stress: tag mismatch at op %d\n", i);
                    g_failed++;
                    break;
                }
            }
            xfree(slots[idx].ptr);
            slots[idx].ptr = NULL;
        } else if (op == 2 && slots[idx].ptr != NULL) {
            size_t newsz = 8 + (RND() % 2048);
            size_t keep = slots[idx].size < newsz ? slots[idx].size : newsz;
            unsigned char *np = xrealloc(slots[idx].ptr, newsz);
            if (!np) continue;
            /* contents up to `keep` must survive */
            for (size_t k = 0; k < keep; k++) {
                if (np[k] != slots[idx].tag) {
                    fprintf(stderr, "stress: realloc lost data at op %d\n", i);
                    g_failed++;
                    break;
                }
            }
            /* re-tag the whole new region for future verification */
            memset(np, slots[idx].tag, newsz);
            slots[idx].ptr  = np;
            slots[idx].size = newsz;
        } else if (op == 3 && slots[idx].ptr == NULL) {
            size_t n = 1 + (RND() % 64);
            slots[idx].ptr  = xcalloc(n, 16);
            slots[idx].size = n * 16;
            slots[idx].tag  = 0;
            if (slots[idx].ptr) {
                /* must already be zero */
                for (size_t k = 0; k < slots[idx].size; k++) {
                    if (slots[idx].ptr[k] != 0) {
                        fprintf(stderr, "stress: calloc not zero at op %d\n", i);
                        g_failed++;
                        break;
                    }
                }
            }
        }
    }

    /* drain */
    for (int i = 0; i < SLOTS; i++) {
        if (slots[i].ptr) xfree(slots[i].ptr);
    }
    #undef RND
}

int main(void) {
    fprintf(stdout, "mini-allocator: running tests\n");

    RUN(test_small_alloc);
    RUN(test_zero_alloc);
    RUN(test_large_alloc);
    RUN(test_many_small);
    RUN(test_coalesce);
    RUN(test_fragmentation);
    RUN(test_realloc_grow);
    RUN(test_realloc_shrink);
    RUN(test_realloc_null);
    RUN(test_realloc_zero);
    RUN(test_calloc_zeroing);
    RUN(test_calloc_overflow);
    RUN(test_stress);

    fprintf(stdout, "\n--- summary ---\n");
    xallocator_stats(stdout);
    fprintf(stdout, "passed: %d   failed: %d\n", g_passed, g_failed);

    return g_failed == 0 ? 0 : 1;
}
