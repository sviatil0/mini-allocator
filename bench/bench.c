/*
 * Microbenchmark: mini-allocator vs glibc malloc.
 *
 * Three workloads:
 *   1. Small alloc churn      - lots of small alloc/free pairs
 *   2. Large blocks           - few but big allocations
 *   3. Mixed sizes (LIFO)     - alloc then free in reverse order
 *
 * We print millions of ops per second for each. Wall-clock timing
 * uses clock_gettime(CLOCK_MONOTONIC) which is monotonic and high
 * resolution on Linux/macOS.
 */

#include "allocator.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---------- workloads ---------- */

static void wl_small_mini(int iters) {
    for (int i = 0; i < iters; i++) {
        void *p = xmalloc(32);
        if (p) xfree(p);
    }
}
static void wl_small_glibc(int iters) {
    for (int i = 0; i < iters; i++) {
        void *p = malloc(32);
        if (p) free(p);
    }
}

static void wl_large_mini(int iters) {
    for (int i = 0; i < iters; i++) {
        void *p = xmalloc(64 * 1024);
        if (p) xfree(p);
    }
}
static void wl_large_glibc(int iters) {
    for (int i = 0; i < iters; i++) {
        void *p = malloc(64 * 1024);
        if (p) free(p);
    }
}

static void wl_mixed_mini(int iters) {
    enum { BATCH = 256 };
    void *batch[BATCH];
    unsigned state = 0xBEEF1234u;
    for (int i = 0; i < iters; i++) {
        for (int j = 0; j < BATCH; j++) {
            state = state * 1103515245u + 12345u;
            size_t sz = 16 + ((state >> 8) & 0x3FF);
            batch[j] = xmalloc(sz);
        }
        for (int j = BATCH - 1; j >= 0; j--) {
            xfree(batch[j]);
        }
    }
}
static void wl_mixed_glibc(int iters) {
    enum { BATCH = 256 };
    void *batch[BATCH];
    unsigned state = 0xBEEF1234u;
    for (int i = 0; i < iters; i++) {
        for (int j = 0; j < BATCH; j++) {
            state = state * 1103515245u + 12345u;
            size_t sz = 16 + ((state >> 8) & 0x3FF);
            batch[j] = malloc(sz);
        }
        for (int j = BATCH - 1; j >= 0; j--) {
            free(batch[j]);
        }
    }
}

/* ---------- driver ---------- */

typedef void (*workload_fn)(int);

static void run(const char *name, workload_fn fn, int iters, int batch_mul) {
    double t0 = now_seconds();
    fn(iters);
    double t1 = now_seconds();
    double secs = t1 - t0;
    double ops  = (double)iters * (double)batch_mul;
    fprintf(stdout, "  %-28s %8.3f s    %8.2f Mops/s\n",
            name, secs, (ops / secs) / 1e6);
}

int main(int argc, char **argv) {
    int scale = 1;
    if (argc > 1) scale = atoi(argv[1]);
    if (scale < 1) scale = 1;

    fprintf(stdout, "mini-allocator bench (scale=%d)\n\n", scale);

    fprintf(stdout, "small alloc churn (32B)\n");
    run("  mini",  wl_small_mini,  500000 * scale, 2);
    run("  glibc", wl_small_glibc, 500000 * scale, 2);

    fprintf(stdout, "\nlarge blocks (64KiB)\n");
    run("  mini",  wl_large_mini,  10000 * scale, 2);
    run("  glibc", wl_large_glibc, 10000 * scale, 2);

    fprintf(stdout, "\nmixed sizes LIFO (256-batch)\n");
    run("  mini",  wl_mixed_mini,  500 * scale, 256 * 2);
    run("  glibc", wl_mixed_glibc, 500 * scale, 256 * 2);

    fprintf(stdout, "\nfinal mini-allocator state\n");
    xallocator_stats(stdout);
    return 0;
}
