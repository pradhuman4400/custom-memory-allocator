# Custom Dynamic Memory Allocator (`myalloc`)

A thread-safe C11 dynamic memory allocator built directly on top of OS virtual memory syscalls (`mmap` / `sbrk` on Linux, `VirtualAlloc` on Windows for cross-platform testing), engineered as a drop-in `malloc`/`free` replacement via `LD_PRELOAD`.

---

## Features & Architecture

### 1. Segregated Free Lists (52 Size Classes + O(1) Bitmap Lookup)
- **Exact small classes (bins `0–14`)**: `32` to `256` bytes in `16`-byte increments to eliminate rounding waste for common small allocations.
- **Sub-logarithmic classes (bins `15–50`)**: 4 sub-bins per power-of-two from `256` B up to `128 KiB`, plus an overflow bin (`51`) for coalesced blocks `> 128 KiB` inside a chunk.
- **O(1) bin selection**: Each arena maintains a `uint64_t non_empty_bitmap` so finding the smallest non-empty size class uses a single count-trailing-zeros instruction (`__builtin_ctzll`).
- **Direct OS VM bypass**: Allocations `> 128 KiB` (`LARGE_THRESHOLD`) or alignments `> 16` bytes bypass arena chunks via direct `mmap` / `VirtualAlloc` and are immediately unmapped on `free()`.

### 2. Boundary-Tag Coalescing & Low Metadata Overhead
- **512 KiB OS chunks** with a 56-byte `ChunkHeader`, 16-byte **prologue sentinel**, and 8-byte **epilogue sentinel**, eliminating edge-case boundary branches during coalescing.
- **8-byte allocated block overhead**: Allocated blocks store only an 8-byte `BlockHeader` (`size`, `FLAG_ALLOCATED`, `FLAG_PREV_ALLOC`, `FLAG_DIRECT_MMAP`, `arena_id`, and a `0xA110CA7E` magic tag) while preserving **16-byte payload alignment**.
- **O(1) bidirectional coalescing**: Free blocks store an 8-byte `BlockFooter` and intrusive doubly-linked `FreeNode` pointers inside the free payload, enabling immediate backward and forward merging on `free()`.
- **OS memory reclamation**: When a chunk coalesces back to a single full free block (and `num_chunks > 1`), it is unmapped back to the OS (`munmap` / `VirtualFree`).
- **In-place `realloc()`**: Attempts to expand into an adjacent free block via boundary-tag coalescing before falling back to allocate-copy-free.

### 3. Thread-Local Caching Arenas (`ThreadCache`) & Multi-Arena Sharding
- **8 sharded central arenas** (`NUM_ARENAS = 8`), each protected by a zero-allocation C11 atomic spin-yield lock (`OsLock`).
- **Lock-free small-object fast path**: Each thread gets a private `ThreadCache` (31 bins covering blocks up to `4096` bytes) for lock-free `malloc`/`free` pops and pushes.
- **Amortized batch refill & flush**: Empty thread bins refill in batches with a single arena lock acquisition; oversized bins flush back to their owning arenas (cross-thread frees are routed accurately via `arena_id` in each `BlockHeader`).
- **`LD_PRELOAD` bootstrap & fork safety**:
  - Uses static atomic initialization and a `tls_state` reentrancy guard (`pthread_key_create` on POSIX / `FlsAlloc` on Windows) so early dynamic-linker allocations before `libc` initialization never recurse or deadlock.
  - Registers `pthread_atfork` prepare/parent/child lock handlers for multi-threaded `fork()` safety.
  - Allocation-free `stderr` diagnostics (`write()` / `WriteFile()`) enabled via `MYALLOC_STATS=1`.

```text
User Call: malloc(size)
   │
   ├── size > 128 KiB ───────────────────────────────▶ Direct OS VM (mmap / VirtualAlloc)
   │
   ├── size <= 4088 B & ThreadCache ready ───────────▶ Lock-free ThreadCache bin pop
   │                                                      └── (miss) Batch refill from home Arena[tid & 7]
   │
   └── Medium (4 KiB .. 128 KiB) ────────────────────▶ Sharded Arena[tid & 7] Segregated Free Lists
                                                          └── (empty) Map new 512 KiB OS Chunk
```

---

## Project Structure

```text
├── include/
│   └── myalloc.h             # Public API & MyAllocStats telemetry struct
├── src/
│   ├── os_platform.h         # Cross-platform VM, atomic lock, TLS/FLS, and fork abstractions
│   ├── os_platform.c         # Linux (mmap/sbrk, pthreads) & Windows (VirtualAlloc, FLS) backends
│   ├── allocator_internal.h  # BlockHeader/Footer, ChunkHeader, SegList, Arena, ThreadCache
│   ├── allocator.c           # Core allocator, segregated bins, coalescing, tcache, heap verifier
│   └── interpose.c           # LD_PRELOAD symbols (malloc, free, calloc, realloc, reallocarray, ...)
├── tests/
│   ├── test_unit.c           # Alignment, 3-way coalescing, in-place realloc, chunk reclamation, fuzzing
│   └── test_multithread.c    # 8-thread scaling, cross-thread producer/consumer frees, 40-thread churn
├── bench/
│   ├── bench_alloc.c         # Throughput, multi-thread scaling, fragmentation & realloc benchmarks
│   └── bench_quant.c         # Tail latency (p50..p99.99..max), lock-free SPSC, false-sharing & mimalloc hook
├── scripts/
│   ├── test_linux_preload.sh # Builds libmyalloc.so, runs LD_PRELOAD tests (ls, grep, find, sort)
│   └── build_windows.ps1     # Windows MSYS2 GCC build & test runner
└── Makefile
```

---

## Build & Usage

### Linux (`LD_PRELOAD` with `ls`, `grep`, and glibc Comparison)

Build the shared library (`build/libmyalloc.so`), unit tests, and benchmark suite:

```bash
# Default mmap() backend
make all

# Optional: use sbrk() for arena chunks instead of mmap()
make clean && make all USE_SBRK=1
```

Preload into real Linux CLI tools (`MYALLOC_STATS=1` prints allocator telemetry to `stderr` on exit):

```bash
MYALLOC_STATS=1 LD_PRELOAD=./build/libmyalloc.so ls -la
MYALLOC_STATS=1 LD_PRELOAD=./build/libmyalloc.so grep -rn "my_malloc" src/
```

Run the full Linux verification suite and Quant/HFT tail-latency benchmarks:

```bash
# Run the full Linux verification and /usr/bin/time RSS/speed comparison script
make preload-test

# Run Quant/HFT tail-latency & lock-free SPSC stress suite (add USE_MIMALLOC=1 to compare against mimalloc)
make bench-quant
make bench-quant USE_MIMALLOC=1
# Or preload jemalloc/tcmalloc against the system baseline:
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libjemalloc.so.2 ./build/bench_quant
```

### Windows (MSYS2 / MinGW-w64 GCC)

```powershell
powershell -ExecutionPolicy Bypass -File scripts/build_windows.ps1
```

---

## Interposed `LD_PRELOAD` Symbols

`libmyalloc.so` ([src/interpose.c](src/interpose.c)) exports:
- `malloc`, `free`, `cfree`, `calloc`, `realloc`, `reallocarray`
- `posix_memalign`, `aligned_alloc`, `memalign`, `valloc`, `pvalloc`
- `malloc_usable_size`, `malloc_trim`

---

## Verification & Benchmark Results

Verified locally with GCC 14.2.0 (`-std=c11 -O2 -Wall -Wextra -Werror -pthread`) on Windows (`x86_64-w64-mingw32`):

### Correctness & Stress Tests
- **Unit suite (`tests/test_unit.c`)**: **7 / 7 passed** — basic sizes & 16-byte alignment, 3-way boundary-tag coalescing, `calloc` zeroing & overflow (`ENOMEM`), in-place `realloc`, `posix_memalign`/`aligned_alloc`, chunk reclamation (`8 -> 1` chunks), and 25,000-iteration randomized fuzzing (`my_alloc_verify_heap() == 0`, `0` leaked bytes).
- **Multi-thread suite (`tests/test_multithread.c`)**: **3 / 3 passed** — 8-thread concurrent workload (**99.73%** `ThreadCache` hit rate), producer/consumer cross-thread frees, and 40-thread churn TLS cleanup (`441,548` allocs == `441,548` frees, `0` leaked bytes).

### Benchmark vs System `malloc` (`bench/bench_alloc.c`, Windows UCRT baseline)

| Benchmark | System `malloc` | `my_malloc` | Result |
| :--- | :--- | :--- | :--- |
| Multi-thread scaling (8 threads, 400k ops/thread) | 128.47 M ops/s | **166.80 M ops/s** | **1.30x faster** |
| Fragmentation torture (mixed sizes + 50% holes + refills) | 0.0072 s | **0.0030 s** | **2.40x faster** (`1.72%` internal frag) |
| `realloc` exponential growth (500 arrays, 16 B -> 32 KB) | 0.0009 s | **0.0006 s** | **1.64x faster** |

### Quant / HFT Stress & Tail-Latency Suite (`bench/bench_quant.c`, `alignas(64)` enabled)
Cache-line layout verified via `_Static_assert`: `sizeof(Arena) = 1024` (`alignof = 64`), `sizeof(ThreadCache) = 576` (`alignof = 64`).

| Workload | Allocator | `p50` | `p99` | `p99.9` | `p99.99` | `max` |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| Steady-state hot path (`32..512 B`) | `system malloc` | 46.0 ns | 150.9 ns | 412.8 ns | 4,185.8 ns | 14,732.7 ns |
| | `my_malloc` | 53.6 ns | **140.9 ns** | 547.6 ns | **4,085.5 ns** | 157,923.3 ns |
| Cold-to-warm mixed (`32 B..20 KB`) | `system malloc` | 48.3 ns | 1,017.2 ns | 7,046.6 ns | 21,795.4 ns | 137,076.1 ns |
| | `my_malloc` | 52.8 ns | **153.2 ns** | **701.6 ns** | **4,980.9 ns** | **88,352.8 ns** |

- **Lock-free SPSC producer-consumer (1M cross-thread frees)**: `my_malloc` **7.11 M items/s** (`0.1406 s`) vs `system malloc` `6.38 M items/s` (`0.1568 s`), `live_bytes=0`, `heap_valid=YES`.
- **8-thread tiny hammer (24 B, 1M ops/thread)**: `system malloc` `151.41 M ops/s` vs `my_malloc` `128.87 M ops/s` (`0.85x`).

> Run `make preload-test` on a Linux environment to generate head-to-head `LD_PRELOAD` and `/usr/bin/time -v` RSS benchmarks against `glibc malloc`.
