/*
 * mini-allocator: implementation.
 *
 * Design summary (full discussion in README):
 *   - Boundary-tag blocks with an 8-byte header and 8-byte footer.
 *     The footer mirrors the header so we can find the previous block
 *     in O(1) for coalescing.
 *   - Doubly linked explicit free list, segregated by size class. Six
 *     buckets covering powers of two from 32 B up to 4 KiB+, with the
 *     last bucket holding everything larger.
 *   - First-fit search inside each bucket. We prefer the smallest
 *     bucket that can satisfy the request, which approximates best-fit
 *     without the full scan cost.
 *   - Splits keep a minimum tail of MA_MIN_BLOCK to avoid creating
 *     unusable slivers.
 *   - Heap is grown via sbrk() in chunks of MA_GROW_CHUNK. We never
 *     shrink the heap; in practice that is what glibc does too.
 *   - Alignment: every payload returned is 16-byte aligned. The header
 *     occupies the 8 bytes immediately preceding the payload.
 *
 * Not thread-safe by design. Wrap with a mutex if you need it.
 */

#include "allocator.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* sbrk is marked deprecated on macOS but still works fine for this
 * single-arena teaching allocator. Silence the warning locally so
 * -Wall -Wextra stays meaningful for actual issues. */
#if defined(__APPLE__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

/* ---------- tunables ---------- */

#define MA_ALIGNMENT     16U
#define MA_HEADER_SIZE   (sizeof(block_header_t))
#define MA_FOOTER_SIZE   (sizeof(size_t))
#define MA_OVERHEAD      (MA_HEADER_SIZE + MA_FOOTER_SIZE)
#define MA_MIN_PAYLOAD   32U
#define MA_MIN_BLOCK     (MA_MIN_PAYLOAD + MA_OVERHEAD)
#define MA_GROW_CHUNK    (64U * 1024U)
#define MA_NUM_BUCKETS   6
#define MA_GUARD_MAGIC   0xA110CA7EU

/* ---------- block layout ----------
 *
 *  +----------------+ <- block start
 *  | header (8 B)   |    size (low bits store flags), prev/next links
 *  +----------------+ <- payload start, returned to caller, 16B aligned
 *  | ...payload...  |
 *  +----------------+
 *  | footer (8 B)   |    mirror of header.size for prev-block lookup
 *  +----------------+
 *
 * The header carries:
 *   size  : total block size including header+footer, low bit = allocated
 *   prev  : prev pointer in free list (unused when allocated)
 *   next  : next pointer in free list (unused when allocated)
 *   guard : magic word to spot use-after-free / double-free
 *
 * When allocated we keep `size` and `guard`. The link fields are
 * overlaid on the payload, which is fine because allocated blocks
 * never appear on a free list.
 */

typedef struct block_header {
    size_t size;                /* total size; bit 0 = allocated */
    uint32_t guard;             /* MA_GUARD_MAGIC for sanity checks */
    uint32_t _pad;              /* explicit pad keeps the header 16B */
    struct block_header *prev;  /* free-list prev */
    struct block_header *next;  /* free-list next */
} block_header_t;

/* Header is intentionally sized so that payload alignment falls out
 * naturally on 64-bit systems: 16B header + 16B-aligned heap start
 * gives 16B-aligned payloads. */

#define BLK_ALLOC_BIT  ((size_t)1)
#define BLK_SIZE(b)    ((b)->size & ~BLK_ALLOC_BIT)
#define BLK_IS_ALLOC(b) (((b)->size & BLK_ALLOC_BIT) != 0)

/* ---------- global state ---------- */

static block_header_t *g_buckets[MA_NUM_BUCKETS];
static void   *g_heap_start;
static void   *g_heap_end;
static size_t  g_bytes_from_os;
static size_t  g_bytes_in_use;
static size_t  g_alloc_count;
static size_t  g_free_count;
static size_t  g_split_count;
static size_t  g_coalesce_count;

/* ---------- small helpers ---------- */

static size_t align_up(size_t n, size_t a) {
    return (n + (a - 1)) & ~(a - 1);
}

static size_t *footer_of(block_header_t *b) {
    /* footer sits in the last sizeof(size_t) bytes of the block */
    return (size_t *)((char *)b + BLK_SIZE(b) - MA_FOOTER_SIZE);
}

static void write_footer(block_header_t *b) {
    *footer_of(b) = b->size;
}

static void *payload_of(block_header_t *b) {
    return (char *)b + MA_HEADER_SIZE;
}

static block_header_t *header_of(void *payload) {
    return (block_header_t *)((char *)payload - MA_HEADER_SIZE);
}

static block_header_t *next_block(block_header_t *b) {
    char *cand = (char *)b + BLK_SIZE(b);
    if ((void *)cand >= g_heap_end) {
        return NULL;
    }
    return (block_header_t *)cand;
}

static block_header_t *prev_block(block_header_t *b) {
    if ((void *)b <= g_heap_start) {
        return NULL;
    }
    size_t *pf = (size_t *)((char *)b - MA_FOOTER_SIZE);
    size_t psize = *pf & ~BLK_ALLOC_BIT;
    return (block_header_t *)((char *)b - psize);
}

/* size -> bucket index. Sizes here include the header+footer. */
static int bucket_for(size_t size) {
    if (size <= 64)       return 0;
    if (size <= 128)      return 1;
    if (size <= 256)      return 2;
    if (size <= 512)      return 3;
    if (size <= 1024)     return 4;
    return MA_NUM_BUCKETS - 1;
}

/* ---------- free list ops ---------- */

static void freelist_insert(block_header_t *b) {
    int idx = bucket_for(BLK_SIZE(b));
    b->prev = NULL;
    b->next = g_buckets[idx];
    if (g_buckets[idx]) {
        g_buckets[idx]->prev = b;
    }
    g_buckets[idx] = b;
}

static void freelist_remove(block_header_t *b) {
    int idx = bucket_for(BLK_SIZE(b));
    if (b->prev) {
        b->prev->next = b->next;
    } else {
        g_buckets[idx] = b->next;
    }
    if (b->next) {
        b->next->prev = b->prev;
    }
    b->prev = b->next = NULL;
}

/* ---------- heap growth ---------- */

static block_header_t *grow_heap(size_t need_bytes) {
    size_t chunk = need_bytes < MA_GROW_CHUNK ? MA_GROW_CHUNK : need_bytes;
    chunk = align_up(chunk, MA_ALIGNMENT);

    void *base = sbrk((intptr_t)chunk);
    if (base == (void *)-1) {
        return NULL;
    }

    if (g_heap_start == NULL) {
        /* align the very first byte so all payloads land on 16B */
        uintptr_t aligned = align_up((uintptr_t)base, MA_ALIGNMENT);
        size_t lost = (size_t)(aligned - (uintptr_t)base);
        if (lost > 0) {
            /* request the extra bytes so the chunk fully covers `chunk` */
            void *extra = sbrk((intptr_t)lost);
            if (extra == (void *)-1) {
                return NULL;
            }
        }
        g_heap_start = (void *)aligned;
        g_heap_end   = (char *)aligned + chunk;
    } else {
        g_heap_end = (char *)g_heap_end + chunk;
    }

    g_bytes_from_os += chunk;

    block_header_t *b = (block_header_t *)((char *)g_heap_end - chunk);
    b->size  = chunk;            /* free */
    b->guard = MA_GUARD_MAGIC;
    b->prev = b->next = NULL;
    write_footer(b);
    return b;
}

/* ---------- core: split / coalesce / find ---------- */

/* If `b` is large enough, carve off a tail block of size remaining. */
static void maybe_split(block_header_t *b, size_t need) {
    size_t total = BLK_SIZE(b);
    if (total < need + MA_MIN_BLOCK) {
        return; /* tail would be too small to be useful */
    }
    size_t tail_size = total - need;

    b->size = need | (b->size & BLK_ALLOC_BIT);
    write_footer(b);

    block_header_t *tail = (block_header_t *)((char *)b + need);
    tail->size  = tail_size;  /* tail is free by construction */
    tail->guard = MA_GUARD_MAGIC;
    tail->prev = tail->next = NULL;
    write_footer(tail);

    freelist_insert(tail);
    g_split_count++;
}

static block_header_t *coalesce(block_header_t *b) {
    block_header_t *p = prev_block(b);
    block_header_t *n = next_block(b);

    if (p && !BLK_IS_ALLOC(p)) {
        freelist_remove(p);
        p->size = BLK_SIZE(p) + BLK_SIZE(b);
        write_footer(p);
        b = p;
        g_coalesce_count++;
    }
    if (n && !BLK_IS_ALLOC(n)) {
        freelist_remove(n);
        b->size = BLK_SIZE(b) + BLK_SIZE(n);
        write_footer(b);
        g_coalesce_count++;
    }
    return b;
}

/* First-fit within the smallest bucket that could possibly satisfy. */
static block_header_t *find_fit(size_t need) {
    int start = bucket_for(need);
    for (int i = start; i < MA_NUM_BUCKETS; i++) {
        for (block_header_t *b = g_buckets[i]; b; b = b->next) {
            if (BLK_SIZE(b) >= need) {
                return b;
            }
        }
    }
    return NULL;
}

/* ---------- public API ---------- */

void *xmalloc(size_t size) {
    if (size == 0) {
        return NULL;
    }

    size_t payload = align_up(size, MA_ALIGNMENT);
    if (payload < MA_MIN_PAYLOAD) {
        payload = MA_MIN_PAYLOAD;
    }
    size_t need = align_up(payload + MA_OVERHEAD, MA_ALIGNMENT);

    block_header_t *b = find_fit(need);
    if (!b) {
        b = grow_heap(need);
        if (!b) {
            return NULL;
        }
        /* freshly grown block is already free; coalesce with its
         * predecessor if that one happens to be free too */
        block_header_t *p = prev_block(b);
        if (p && !BLK_IS_ALLOC(p)) {
            freelist_remove(p);
            p->size = BLK_SIZE(p) + BLK_SIZE(b);
            write_footer(p);
            b = p;
            g_coalesce_count++;
        }
        freelist_insert(b);
        b = find_fit(need);
        if (!b) {
            return NULL; /* extremely unlikely */
        }
    }

    freelist_remove(b);
    maybe_split(b, need);
    b->size |= BLK_ALLOC_BIT;
    b->guard = MA_GUARD_MAGIC;
    write_footer(b);

    g_bytes_in_use += BLK_SIZE(b);
    g_alloc_count++;
    return payload_of(b);
}

void xfree(void *ptr) {
    if (!ptr) return;

    block_header_t *b = header_of(ptr);

    /* sanity: guard catches double-free and rogue pointers */
    if (b->guard != MA_GUARD_MAGIC) {
#ifdef MA_DEBUG
        fprintf(stderr, "xfree: bad guard at %p\n", ptr);
        abort();
#else
        return;
#endif
    }
    if (!BLK_IS_ALLOC(b)) {
#ifdef MA_DEBUG
        fprintf(stderr, "xfree: double free at %p\n", ptr);
        abort();
#else
        return;
#endif
    }

    g_bytes_in_use -= BLK_SIZE(b);
    g_free_count++;

    b->size &= ~BLK_ALLOC_BIT;
    write_footer(b);
    b = coalesce(b);
    freelist_insert(b);
}

void *xrealloc(void *ptr, size_t size) {
    if (!ptr)        return xmalloc(size);
    if (size == 0) { xfree(ptr); return NULL; }

    block_header_t *b = header_of(ptr);
    if (b->guard != MA_GUARD_MAGIC || !BLK_IS_ALLOC(b)) {
        return NULL;
    }

    size_t cur_total = BLK_SIZE(b);
    size_t cur_payload = cur_total - MA_OVERHEAD;

    size_t want_payload = align_up(size, MA_ALIGNMENT);
    if (want_payload < MA_MIN_PAYLOAD) want_payload = MA_MIN_PAYLOAD;
    size_t want_total = align_up(want_payload + MA_OVERHEAD, MA_ALIGNMENT);

    /* shrink in place */
    if (want_total <= cur_total) {
        if (cur_total - want_total >= MA_MIN_BLOCK) {
            b->size = want_total | BLK_ALLOC_BIT;
            write_footer(b);
            block_header_t *tail =
                (block_header_t *)((char *)b + want_total);
            tail->size  = cur_total - want_total;
            tail->guard = MA_GUARD_MAGIC;
            tail->prev = tail->next = NULL;
            write_footer(tail);
            g_bytes_in_use -= BLK_SIZE(tail);
            tail = coalesce(tail);
            freelist_insert(tail);
            g_split_count++;
        }
        return ptr;
    }

    /* grow in place if next neighbor is free and big enough */
    block_header_t *n = next_block(b);
    if (n && !BLK_IS_ALLOC(n) &&
        cur_total + BLK_SIZE(n) >= want_total) {
        freelist_remove(n);
        size_t merged = cur_total + BLK_SIZE(n);
        b->size = merged | BLK_ALLOC_BIT;
        write_footer(b);
        g_bytes_in_use += BLK_SIZE(n);
        /* split off any leftover tail */
        if (merged - want_total >= MA_MIN_BLOCK) {
            b->size = want_total | BLK_ALLOC_BIT;
            write_footer(b);
            block_header_t *tail =
                (block_header_t *)((char *)b + want_total);
            tail->size  = merged - want_total;
            tail->guard = MA_GUARD_MAGIC;
            tail->prev = tail->next = NULL;
            write_footer(tail);
            g_bytes_in_use -= BLK_SIZE(tail);
            freelist_insert(tail);
            g_split_count++;
        }
        return ptr;
    }

    /* fall back to alloc-copy-free */
    void *fresh = xmalloc(size);
    if (!fresh) return NULL;
    size_t copy = cur_payload < size ? cur_payload : size;
    memcpy(fresh, ptr, copy);
    xfree(ptr);
    return fresh;
}

void *xcalloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0) return NULL;
    /* overflow check */
    if (nmemb > SIZE_MAX / size) return NULL;
    size_t total = nmemb * size;
    void *p = xmalloc(total);
    if (!p) return NULL;
    memset(p, 0, total);
    return p;
}

void xallocator_stats(FILE *out) {
    if (!out) return;

    size_t free_bytes = 0;
    size_t free_blocks = 0;
    size_t largest_free = 0;
    for (int i = 0; i < MA_NUM_BUCKETS; i++) {
        for (block_header_t *b = g_buckets[i]; b; b = b->next) {
            free_blocks++;
            free_bytes += BLK_SIZE(b);
            if (BLK_SIZE(b) > largest_free) largest_free = BLK_SIZE(b);
        }
    }

    fprintf(out,
        "mini-allocator stats\n"
        "  bytes from OS    : %zu\n"
        "  bytes in use     : %zu\n"
        "  bytes free       : %zu\n"
        "  free blocks      : %zu\n"
        "  largest free blk : %zu\n"
        "  allocations      : %zu\n"
        "  frees            : %zu\n"
        "  splits           : %zu\n"
        "  coalesces        : %zu\n",
        g_bytes_from_os, g_bytes_in_use, free_bytes,
        free_blocks, largest_free,
        g_alloc_count, g_free_count,
        g_split_count, g_coalesce_count);
}

#if defined(__APPLE__)
#  pragma clang diagnostic pop
#endif
