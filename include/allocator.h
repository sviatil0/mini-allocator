/*
 * mini-allocator: a small freelist heap allocator.
 *
 * Public API. All functions are thread-unsafe: callers that share
 * the allocator across threads must serialize access.
 */
#ifndef MINI_ALLOCATOR_H
#define MINI_ALLOCATOR_H

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * xmalloc: allocate `size` bytes aligned to MA_ALIGNMENT (16).
 * Returns NULL on failure or when size == 0.
 */
void *xmalloc(size_t size);

/*
 * xfree: release a block previously returned by xmalloc/xrealloc/xcalloc.
 * Passing NULL is a no-op. Double-free is detected with a guard byte
 * and triggers abort() in debug builds.
 */
void xfree(void *ptr);

/*
 * xrealloc: resize the block at `ptr` to `size` bytes.
 *   - ptr == NULL  -> equivalent to xmalloc(size)
 *   - size == 0    -> xfree(ptr), returns NULL
 *   - shrinking    -> in place; tail split when worthwhile
 *   - growing      -> in place if neighbor space exists, otherwise
 *                     allocate-copy-free
 */
void *xrealloc(void *ptr, size_t size);

/*
 * xcalloc: allocate `nmemb * size` bytes, zero-initialized.
 * Detects multiplication overflow and returns NULL.
 */
void *xcalloc(size_t nmemb, size_t size);

/*
 * xallocator_stats: dump heap statistics to `out`.
 * Reports total bytes requested from the OS, in-use bytes, free bytes,
 * block counts, and current largest free block.
 */
void xallocator_stats(FILE *out);

#ifdef __cplusplus
}
#endif

#endif /* MINI_ALLOCATOR_H */
