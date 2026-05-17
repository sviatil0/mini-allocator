# mini-allocator

A small, freelist-based heap allocator for C — a clean implementation of `malloc`/`free`/`realloc`/`calloc` from first principles.

![build](https://img.shields.io/badge/build-passing-brightgreen)
![license](https://img.shields.io/badge/license-MIT-blue)
![language](https://img.shields.io/badge/language-C11-orange)

---

## Why this exists

Understanding what `malloc` actually does is one of the best ways to learn how the operating system, the C runtime, and your program meet. This project is a self-contained exercise: a working allocator with explicit free lists, boundary tags, coalescing, splitting, and a benchmark that compares it to glibc. The goal is correctness and readability, not beating `ptmalloc` — though it does hold its own on simple workloads.

## Quick start

```sh
git clone https://github.com/sviatil0/mini-allocator
cd mini-allocator
make all
make test
make bench
```

Using it in your own code:

```c
#include "allocator.h"

int main(void) {
    int *xs = xmalloc(100 * sizeof(*xs));
    for (int i = 0; i < 100; i++) xs[i] = i * i;
    xs = xrealloc(xs, 200 * sizeof(*xs));
    xfree(xs);

    xallocator_stats(stdout);
    return 0;
}
```

Link against `build/libmini_allocator.a` (static) or `build/libmini_allocator.so` (shared).

## API

| Function | Description |
|----------|-------------|
| `void *xmalloc(size_t size)` | Allocate `size` bytes, 16-byte aligned. Returns `NULL` on failure or when `size == 0`. |
| `void xfree(void *ptr)` | Release a previously allocated block. `NULL` is a no-op. |
| `void *xrealloc(void *ptr, size_t size)` | Resize a block. Grows in place when possible; otherwise allocates, copies, frees. |
| `void *xcalloc(size_t nmemb, size_t size)` | Like `xmalloc` but zero-initialized. Detects multiplication overflow. |
| `void xallocator_stats(FILE *out)` | Dump heap counters (bytes from OS, in-use, free, block counts, splits, coalesces). |

All entry points are declared in `include/allocator.h`.

## Design

### Block layout

Each block carries an 8-byte (plus padding) header at its start and a mirrored size word at its end. The footer lets us walk backwards in O(1) for coalescing — without it we'd need a free-list scan to find the previous block.

```
            +-------------------+ <- block start
header(16B) | size | flags      |
            | guard magic       |
            | free-list prev    |   <- overlaid on payload when allocated
            | free-list next    |
            +-------------------+ <- payload pointer returned to caller
            | ...payload...     |
            |                   |
            +-------------------+
footer(8B)  | size mirror       |
            +-------------------+
```

The low bit of `size` encodes `allocated`. The header is 16 bytes so payloads stay 16-byte aligned on 64-bit systems.

### Free list

Six size-class buckets, each a doubly linked list:

| Bucket | Block size (incl. overhead) |
|-------:|-----------------------------|
| 0      | ≤ 64 B                      |
| 1      | ≤ 128 B                     |
| 2      | ≤ 256 B                     |
| 3      | ≤ 512 B                     |
| 4      | ≤ 1024 B                    |
| 5      | > 1024 B                    |

On `xmalloc(n)` we compute the smallest bucket that could hold the request and walk it first-fit. If nothing fits we move to the next bucket up. This is a cheap approximation of best-fit that avoids scanning the entire heap.

### Coalescing

On every `xfree` we:

1. Look at the previous block via the footer trick. If it's free, merge.
2. Look at the next block via `block + size`. If it's free, merge.
3. Insert the (possibly merged) block into the free list.

### Splitting

If the chosen block is larger than the request by at least `MA_MIN_BLOCK` (≈ 56 bytes), we carve off the tail and return it to the free list. This keeps internal fragmentation bounded.

### Growth

The heap grows via `sbrk()` in 64 KiB chunks. We never shrink — glibc doesn't either, and the implementation is cleaner without it. Each new chunk is one free block that immediately participates in coalescing with the previous tail.

## Benchmarks

Numbers below are placeholders — run `make bench` on your machine and update.

| Workload                | mini      | glibc     |
|-------------------------|----------:|----------:|
| small alloc churn (32B) |   ~?? M/s |   ~?? M/s |
| large blocks (64 KiB)   |   ~?? M/s |   ~?? M/s |
| mixed sizes LIFO        |   ~?? M/s |   ~?? M/s |

Take results with a grain of salt: glibc is heavily tuned for multithreaded workloads, while mini-allocator is single-threaded by design. On hot, single-threaded paths the gap is small; on contended workloads glibc wins comfortably.

## Architecture

```
+----------------------+      +----------------------+
|     user code        |      |   test / bench       |
|  xmalloc / xfree     |      |   harness            |
+----------+-----------+      +----------+-----------+
           |                             |
           v                             v
+--------------------------------------------------+
|              libmini_allocator                   |
|  +------------+   +------------+   +-----------+ |
|  | freelist   |   | block      |   | stats     | |
|  | buckets    |<->| header /   |<->| counters  | |
|  +------------+   | footer ops |   +-----------+ |
|                   +------------+                 |
+----------------------+---------------------------+
                       |
                       v sbrk()
              +-----------------+
              |   OS / kernel   |
              +-----------------+
```

## Building from source

Requires a C11 compiler (`gcc` or `clang`) and `make`. No third-party dependencies.

```sh
make all          # builds static + shared libs, test, bench
make CC=clang all # build with clang explicitly
```

Build artifacts land in `build/`.

## Testing

```sh
make test
```

The test suite covers:

- single small allocation
- 1 MiB allocation
- 256 mixed small allocations with payload integrity checks
- explicit coalesce scenario
- fragmentation pattern (free every other block)
- `xrealloc` grow / shrink / from `NULL` / to zero
- `xcalloc` zeroing and overflow detection
- 10,000-op random stress test with payload tags to catch corruption

A summary plus the allocator stats are printed at the end.

## Limitations and TODO

- **Single-threaded.** No internal locking. Wrap with a mutex if you share across threads, or build per-thread arenas (deliberately out of scope).
- **Never returns memory to the OS.** Like most allocators, freed blocks remain mapped. `munmap` of large blocks would be a worthwhile addition.
- **No checksum or canary on the payload.** The guard word in the header catches the common bugs (double-free, free of non-allocator pointer) but not buffer overflows.
- **No `posix_memalign` / `aligned_alloc`.** Everything is 16-byte aligned; arbitrary alignment is a TODO.

## License

MIT. See [LICENSE](LICENSE).
