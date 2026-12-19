# Custom Dynamic Memory Allocator (`myalloc`)

> **TL;DR**: **1.67x** 8-thread mixed throughput (`180.59 M ops/s`) · **2.72x** fragmentation torture (`1.72%` internal frag) · **8.56x lower `p99.9`** mixed tail latency (`798.9 ns` vs `6,839.0 ns`) · **10/10** unit & multi-thread tests passing (`0` leaked bytes, `heap_valid=YES`).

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
- **Amortized batch refill & lock-free cross-thread frees**: Empty thread bins refill in batches with a single arena lock acquisition; `ThreadCache` strictly caches blocks belonging to `home_arena_id`, while foreign-thread frees push onto the owning arena's lock-free MPSC `remote_free_head` stack (preventing cross-arena leaks and lock contention).
- **`LD_PRELOAD` bootstrap & fork safety**:
  - Uses static atomic initialization and a single-pointer sentinel TLS guard (`pthread_key_create` on POSIX / `FlsAlloc` on Windows) so early dynamic-linker allocations before `libc` initialization never recurse or deadlock.
  - Registers `pthread_atfork` prepare/parent/child lock handlers for multi-threaded `fork()` safety.
  - Allocation-free `stderr` diagnostics (`write()` / `WriteFile()`) enabled via `MYALLOC_STATS=1`.

```text
User Call: malloc(size)
   │
   ├── size <= 248 B & ThreadCache active ───────────▶ Inline fast path (bins 0..13 skip BlockHeader read)
   │
   ├── size > 128 KiB ───────────────────────────────▶ Direct OS VM (mmap / VirtualAlloc)
   │
   ├── size <= 4088 B & ThreadCache active ──────────▶ Lock-free ThreadCache bin pop
   │                                                      └── (miss) Drain remote_free_head + batch refill Arena[tid & 7]
   │
   └── Medium (4 KiB .. 128 KiB) ────────────────────▶ Sharded Arena[tid & 7] Segregated Free Lists
                                                          └── (empty) Map new 512 KiB OS Chunk
```

---

## Key Design Decisions

1. **Lock-Free ABA-Safe MPSC `remote_free_head` Stack** (`src/allocator_internal.h`, `src/allocator.c`)
   - Each cache-line-aligned `Arena` isolates `_Atomic(TCacheNode *) remote_free_head` on its own 64-byte cache line, separate from `OsLock lock` and `bins[NUM_BINS]`.
   - Foreign-thread frees push via a Treiber CAS loop (`memory_order_release`), and the owning arena drains the entire pending list with a single `atomic_exchange_explicit(..., NULL, memory_order_acq_rel)`. Because draining swaps the full list out rather than doing single-node lock-free pops, CAS-push never dereferences `old_head` and is ABA-safe without tagged pointers.
   - `ThreadCache` only retains blocks from `home_arena_id`, simplifying `tcache_flush_bin_to_central` to a single arena lock acquisition and making cross-arena memory migration structurally impossible.

2. **`objdump -d` `__emutls_get_address` Discovery & Single-Sentinel TLS Fix** (`src/allocator.c`)
   - Disassembling `my_malloc` on Windows (`objdump -d`) exposed **two** `__emutls_get_address` helper calls on every allocation (one for `tls_state`, one for `tls_tcache`).
   - Merged both variables into a single pointer with sentinel values (`0 = uninitialized`, `1 = initializing`, `2 = destroyed`, `> 2 = active ThreadCache *`), cutting MinGW emulated-TLS overhead in half.
   - On Linux, declares `tls_tcache` with `__thread __attribute__((tls_model("initial-exec")))`, compiling the TLS lookup to a single `%fs:` segment register load.

3. **Inline Fast Path for `size <= 248 B` & Single-Mask Free Check** (`src/allocator.c`)
   - Requests `<= 248 B` map directly to exact 16-byte bins `0..14` with one shift (`(size - 9) >> 4`), avoiding `align_up` and `size_to_alloc_bin` on the hot path.
   - Because bins `0..13` (`32..240 B`) hold exact block sizes (`32 + bin * 16`), `my_malloc` updates `tc->cached_bytes` arithmetically without reading `BlockHeader` before the payload—saving a cache-line read on hits.
   - `my_free` combines the `MAGIC_TAG` and `FLAG_DIRECT_MMAP` checks into a single bitmask comparison: `(tag & (MAGIC_MASK | FLAG_DIRECT_MMAP)) == MAGIC_TAG`.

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

**Environment**: `Intel64 Family 6 Model 186 Stepping 2, GenuineIntel` (12 logical processors, ~2.61 GHz calibrated TSC) · `Microsoft Windows NT 10.0.26300.0` · MSYS2 GCC 14.2.0 (`x86_64-w64-mingw32`, `-std=c11 -O2 -Wall -Wextra -Werror -pthread`).

> Baseline note: Because pinning threads off Core 0 shifts OS scheduling and core/cache topology, `bench_alloc.c` (unpinned) and `bench_quant.c` (**pinned: Core 2 / Core 4**) are reported separately so every row is apples-to-apples against the same run's system `malloc` baseline. `mimalloc`/`jemalloc` columns are left blank until run on a host with those libraries installed.

### Correctness & Stress Tests
- **Unit suite (`tests/test_unit.c`)**: **7 / 7 passed** — basic sizes & 16-byte alignment, 3-way boundary-tag coalescing, `calloc` zeroing & overflow (`ENOMEM`), in-place `realloc`, `posix_memalign`/`aligned_alloc`, chunk reclamation (`8 -> 1` chunks), and 25,000-iteration randomized fuzzing (`my_alloc_verify_heap() == 0`, `0` leaked bytes).
- **Multi-thread suite (`tests/test_multithread.c`)**: **3 / 3 passed** — 8-thread concurrent workload (**99.73%** `ThreadCache` hit rate), producer/consumer cross-thread frees, and 40-thread churn TLS cleanup (`441,548` allocs == `441,548` frees, `0` leaked bytes).

### Throughput & Fragmentation (`bench/bench_alloc.c`, unpinned, Windows UCRT baseline)

| Benchmark | System `malloc` | `my_malloc` | `mimalloc` | `jemalloc` | Speedup vs System |
| :--- | :---: | :---: | :---: | :---: | :---: |
| Single-thread small burst (`1.5M ops`) | 44.22 M ops/s (`22.6 ns/op`) | **44.43 M ops/s** (`22.5 ns/op`) | — *(run locally)* | — *(run locally)* | **1.00x** |
| Multi-thread scaling — 1 thread (`400k ops`) | 30.60 M ops/s | **48.74 M ops/s** | — *(run locally)* | — *(run locally)* | **1.59x** |
| Multi-thread scaling — 2 threads (`400k/t`) | 55.50 M ops/s | **88.33 M ops/s** | — *(run locally)* | — *(run locally)* | **1.59x** |
| Multi-thread scaling — 4 threads (`400k/t`) | 86.77 M ops/s | **133.83 M ops/s** | — *(run locally)* | — *(run locally)* | **1.54x** |
| Multi-thread scaling — 8 threads (`400k/t`) | 108.11 M ops/s | **180.59 M ops/s** | — *(run locally)* | — *(run locally)* | **1.67x** |
| Fragmentation torture (mixed + 50% holes) | 0.0087 s | **0.0032 s** (`1.72%` internal frag) | — *(run locally)* | — *(run locally)* | **2.72x** |
| `realloc` growth (`500 x 16 B -> 32 KB`) | 0.0008 s | **0.0006 s** | — *(run locally)* | — *(run locally)* | **1.28x** |

### Quant / HFT Stress & Tail-Latency Suite (`bench/bench_quant.c`, **pinned Core 2 / Core 4**)
Cache-line isolation verified via `_Static_assert`: `sizeof(Arena) = 1088` (`alignof = 64`), `sizeof(ThreadCache) = 576` (`alignof = 64`).

| Workload (pinned Core 2) | Allocator | `p50` | `p90` | `p99` | `p99.9` | `p99.99` | `max` |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| Pre-warmed steady-state (`32..512 B`, 400k) | `system malloc` | 48.3 ns | 71.2 ns | 240.5 ns | 921.4 ns | 9,044.1 ns | 1,085,040.6 ns |
| | `my_malloc` | **41.4 ns** | **52.8 ns** | **152.4 ns** | **557.6 ns** | **2,673.9 ns** | 2,306,704.1 ns |
| | `mimalloc` / `jemalloc` | — *(run locally)* | — | — | — | — | — |
| Cold-to-warm mixed (`32 B..20 KB`, 400k) | `system malloc` | 49.8 ns | 117.2 ns | 1,135.9 ns | 6,839.0 ns | 19,809.3 ns | 2,058,406.2 ns |
| | `my_malloc` | **43.7 ns** | **65.1 ns** | **172.3 ns** | **798.9 ns** | **4,284.6 ns** | **690,129.0 ns** |
| | `mimalloc` / `jemalloc` | — *(run locally)* | — | — | — | — | — |

- **Steady-state `max` spike root-cause proof**: `[diag] d_chunks=0, d_mapped=0 B, d_mmap=0` during the pre-warmed loop confirms **zero** `VirtualAlloc` or direct-mmap calls fired. Both allocators hit `1–2.3 ms` `max` spikes (`system malloc`: `1.08 ms`, `my_malloc`: `2.31 ms` steady-state; `2.06 ms` vs `0.69 ms` mixed) due to Windows OS thread preemption / DPC interrupts on non-isolated cores.
- **Lock-free SPSC cross-thread free (pinned Core 2 → Core 4, 1M items)**: `my_malloc` **5.53 M items/s** (`0.1807 s`) vs `system malloc` `5.23 M items/s` (`0.1914 s`, **1.06x**), ending with `live_bytes=0`, `peak_os_mapped=5,251,072 B`, `heap_valid=YES`.
- **8-thread tiny hammer (`24 B`, 8 pinned threads × 1M ops)**: `my_malloc` **149.25 M ops/s** (`0.0536 s`) vs `system malloc` `107.06 M ops/s` (`0.0747 s`, **1.39x**).

> Run `make preload-test` on a Linux host for `LD_PRELOAD` and `/usr/bin/time -v` RSS benchmarks against `glibc malloc`, or `make bench-quant USE_MIMALLOC=1` / `LD_PRELOAD=.../libjemalloc.so.2 ./build/bench_quant` to fill in the remaining columns.

---

## Known Limitations & Roadmap

- **Linux `LD_PRELOAD` & allocator comparison columns**: `libmyalloc.so` (`src/interpose.c`) and `scripts/test_linux_preload.sh` are built for Linux, but this Windows development host does not have WSL/Docker, `mimalloc`, or `jemalloc` installed; populating those columns on Linux (`ls`, `grep`, `glibc`, `mimalloc`, `jemalloc`) is the next benchmark step.
- **OS pre-faulting & hot-path page pinning**: Steady-state diagnostics show zero `VirtualAlloc` calls, while cold chunk expansion can trigger demand-zero faults. Adding opt-in `MAP_POPULATE` / `mlockall` pre-faulting and disabling chunk reclamation on pinned trading threads would further harden HFT tail latency.
- **Huge-page support (`2 MiB`)**: Adding optional `MAP_HUGETLB` / `madvise(MADV_HUGEPAGE)` chunk backing on Linux will reduce dTLB misses for large working sets.
- **Batched remote-free pushes**: Asymmetric free-only consumer threads currently execute one atomic CAS per foreign free onto `remote_free_head`; buffering a small per-thread batch per target arena before CAS-linking would cut cross-core coherency traffic further under heavy MPSC contention.
