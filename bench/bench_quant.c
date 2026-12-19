#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <time.h>
  #include <sched.h>
#endif

#ifdef USE_MIMALLOC
  #include <mimalloc.h>
#endif

#include "myalloc.h"
#include "allocator_internal.h"

/* ---------------- Thread Affinity (Pinning to Physical Core) ---------------- */

static int pin_current_thread(int core_id) {
#ifdef _WIN32
    DWORD_PTR mask = (DWORD_PTR)1ULL << (core_id & 63);
    return (SetThreadAffinityMask(GetCurrentThread(), mask) != 0) ? 0 : -1;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core_id, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)core_id;
    return -1;
#endif
}

/* ---------------- High-Resolution Wall & Cycle Timers ---------------- */

static double now_sec(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

static inline uint64_t read_cycles(void) {
#if defined(__x86_64__) || defined(_M_X64)
    uint32_t lo, hi;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
#elif defined(__aarch64__)
    uint64_t cnt;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
    return cnt;
#else
    return (uint64_t)(now_sec() * 1e9);
#endif
}

static double calibrate_ns_per_cycle(void) {
    double t0 = now_sec();
    uint64_t c0 = read_cycles();
    while ((now_sec() - t0) < 0.03) {
        /* busy wait 30ms for stable TSC calibration */
    }
    double t1 = now_sec();
    uint64_t c1 = read_cycles();
    uint64_t dc = (c1 > c0) ? (c1 - c0) : 1ULL;
    return ((t1 - t0) * 1e9) / (double)dc;
}

typedef void *(*AllocFn)(size_t);
typedef void  (*FreeFn)(void *);

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* ---------------- 1. Tail Latency Jitter (p50..p99.99..max) ---------------- */

static void run_tail_latency_suite(const char *label, AllocFn fn_alloc, FreeFn fn_free,
                                   double ns_per_cyc, int mixed_mode, int is_myalloc) {
    enum { SAMPLES = 400000, LIVE = 512 };
    uint64_t *lat_cyc = (uint64_t *)malloc((size_t)SAMPLES * sizeof(uint64_t));
    void *ring[LIVE];
    memset(ring, 0, sizeof(ring));
    uint32_t rng = 0x55AA1234U;

    /* Pre-warm all small size classes & prime LIVE slots for steady-state mode */
    if (!mixed_mode) {
        for (int i = 0; i < 4096; i++) {
            int slot = i & (LIVE - 1);
            size_t sz = 32U + (size_t)((i * 16) & 511);
            if (ring[slot]) {
                fn_free(ring[slot]);
            }
            ring[slot] = fn_alloc(sz);
            ((volatile uint8_t *)ring[slot])[0] = 1;
        }
        /* Pre-fault every small bin cleanly */
        void *prime[32];
        for (size_t b = 0; b < 32; b++) {
            size_t sz = 32U + b * 16U;
            if (sz > 512U) sz = 512U;
            prime[b] = fn_alloc(sz);
        }
        for (size_t b = 0; b < 32; b++) {
            fn_free(prime[b]);
        }
    }

    MyAllocStats st_before = {0}, st_after = {0};
    if (is_myalloc) {
        my_alloc_get_stats(&st_before);
    }

    for (int i = 0; i < SAMPLES; i++) {
        int slot = i & (LIVE - 1);
        size_t sz;
        if (mixed_mode) {
            uint32_t r = xorshift32(&rng);
            sz = (r % 25U == 0) ? (4096U + (r % 16384U)) : (32U + (r % 512U));
        } else {
            sz = 32U + (xorshift32(&rng) % 480U);
        }

        uint64_t c0 = read_cycles();
        void *p = fn_alloc(sz);
        ((volatile uint8_t *)p)[0] = (uint8_t)i;
        if (ring[slot]) {
            fn_free(ring[slot]);
        }
        ring[slot] = p;
        uint64_t c1 = read_cycles();
        lat_cyc[i] = (c1 > c0) ? (c1 - c0) : 0ULL;
    }

    if (is_myalloc) {
        my_alloc_get_stats(&st_after);
    }

    for (int i = 0; i < LIVE; i++) {
        if (ring[i]) fn_free(ring[i]);
    }

    qsort(lat_cyc, SAMPLES, sizeof(uint64_t), cmp_u64);

    double p50   = (double)lat_cyc[(size_t)(SAMPLES * 0.50)] * ns_per_cyc;
    double p90   = (double)lat_cyc[(size_t)(SAMPLES * 0.90)] * ns_per_cyc;
    double p99   = (double)lat_cyc[(size_t)(SAMPLES * 0.99)] * ns_per_cyc;
    double p999  = (double)lat_cyc[(size_t)(SAMPLES * 0.999)] * ns_per_cyc;
    double p9999 = (double)lat_cyc[(size_t)(SAMPLES * 0.9999)] * ns_per_cyc;
    double maxns = (double)lat_cyc[SAMPLES - 1] * ns_per_cyc;

    printf("  %-14s | p50=%6.1f ns | p90=%6.1f ns | p99=%7.1f ns | p99.9=%8.1f ns | p99.99=%9.1f ns | max=%10.1f ns\n",
           label, p50, p90, p99, p999, p9999, maxns);

    if (is_myalloc) {
        printf("    [diag] d_chunks=%lld, d_mapped=%lld B, d_tcache_miss=%llu, d_central_alloc=%llu, d_central_free=%llu, d_mmap=%llu\n",
               (long long)st_after.active_chunks - (long long)st_before.active_chunks,
               (long long)st_after.os_mapped_bytes - (long long)st_before.os_mapped_bytes,
               (unsigned long long)(st_after.tcache_misses - st_before.tcache_misses),
               (unsigned long long)(st_after.central_allocs - st_before.central_allocs),
               (unsigned long long)(st_after.central_frees - st_before.central_frees),
               (unsigned long long)(st_after.direct_mmap_allocs - st_before.direct_mmap_allocs));
    }

    free(lat_cyc);
}

/* ---------------- 2. Lock-Free SPSC Cross-Thread Free ---------------- */

#define SPSC_CAP 4096U

typedef struct SpscItem {
    void   *ptr;
    size_t  sz;
    uint8_t tag;
} SpscItem;

typedef struct SpscRing {
    alignas(64) _Atomic size_t head;
    alignas(64) _Atomic size_t tail;
    alignas(64) SpscItem items[SPSC_CAP];
} SpscRing;

typedef struct SpscArg {
    SpscRing *ring;
    AllocFn   fn_alloc;
    FreeFn    fn_free;
    int       count;
    int       core_id;
} SpscArg;

static void *spsc_producer(void *arg) {
    SpscArg *a = (SpscArg *)arg;
    pin_current_thread(a->core_id);
    SpscRing *r = a->ring;
    uint32_t rng = 0xDEADBEEFU;

    for (int i = 0; i < a->count; i++) {
        size_t sz = 32U + (xorshift32(&rng) % 1536U);
        uint8_t *p = (uint8_t *)a->fn_alloc(sz);
        uint8_t tag = (uint8_t)(i & 0xFF);
        p[0] = tag;
        p[sz - 1] = (uint8_t)(tag ^ 0xA5);

        size_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
        while ((h - atomic_load_explicit(&r->tail, memory_order_acquire)) >= SPSC_CAP) {
            /* spin until consumer frees a slot */
        }
        r->items[h & (SPSC_CAP - 1U)] = (SpscItem){ p, sz, tag };
        atomic_store_explicit(&r->head, h + 1U, memory_order_release);
    }
    return NULL;
}

static void *spsc_consumer(void *arg) {
    SpscArg *a = (SpscArg *)arg;
    pin_current_thread(a->core_id);
    SpscRing *r = a->ring;

    for (int i = 0; i < a->count; i++) {
        size_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
        while (atomic_load_explicit(&r->head, memory_order_acquire) == t) {
            /* spin until producer pushes an item */
        }
        SpscItem it = r->items[t & (SPSC_CAP - 1U)];
        atomic_store_explicit(&r->tail, t + 1U, memory_order_release);

        uint8_t *p = (uint8_t *)it.ptr;
        if (p[0] != it.tag || p[it.sz - 1] != (uint8_t)(it.tag ^ 0xA5)) {
            fprintf(stderr, "SPSC corruption at item %d!\n", i);
            abort();
        }
        a->fn_free(p);
    }
    return NULL;
}

static void run_spsc_cross_thread_test(const char *label, AllocFn fn_alloc, FreeFn fn_free, int count) {
    SpscRing *ring = (SpscRing *)calloc(1, sizeof(SpscRing));
    SpscArg prod_arg = { ring, fn_alloc, fn_free, count, 2 };
    SpscArg cons_arg = { ring, fn_alloc, fn_free, count, 4 };
    pthread_t prod, cons;

    double t0 = now_sec();
    pthread_create(&cons, NULL, spsc_consumer, &cons_arg);
    pthread_create(&prod, NULL, spsc_producer, &prod_arg);
    pthread_join(prod, NULL);
    pthread_join(cons, NULL);
    double dt = now_sec() - t0;

    printf("  %-14s | %d transfers in %.4f s (%.2f M items/s)\n",
           label, count, dt, ((double)count / 1e6) / dt);
    free(ring);
}

/* ---------------- 3. Multi-Thread False-Sharing Tiny Hammer ---------------- */

typedef struct TinyArg {
    AllocFn fn_alloc;
    FreeFn  fn_free;
    int     iters;
    int     core_id;
} TinyArg;

static void *tiny_hammer_worker(void *arg) {
    TinyArg *a = (TinyArg *)arg;
    pin_current_thread(a->core_id);
    for (int i = 0; i < a->iters; i++) {
        void *p = a->fn_alloc(24);
        ((volatile uint8_t *)p)[0] = (uint8_t)i;
        a->fn_free(p);
    }
    return NULL;
}

static double run_tiny_hammer(AllocFn fn_alloc, FreeFn fn_free, int nthreads, int iters) {
    pthread_t th[16];
    TinyArg args[16];
    double t0 = now_sec();
    for (int i = 0; i < nthreads; i++) {
        args[i] = (TinyArg){ fn_alloc, fn_free, iters, i };
        pthread_create(&th[i], NULL, tiny_hammer_worker, &args[i]);
    }
    for (int i = 0; i < nthreads; i++) {
        pthread_join(th[i], NULL);
    }
    return now_sec() - t0;
}

int main(void) {
    int pin_rc = pin_current_thread(2);
    printf("=== Quant / HFT Allocator Stress & Tail-Latency Suite ===\n");
    printf("Core pinning (main -> core 2): %s\n", (pin_rc == 0) ? "ENABLED" : "UNAVAILABLE");
    printf("Cache-line alignment proof:\n");
    printf("  sizeof(Arena)=%zu, alignof(Arena)=%zu | sizeof(ThreadCache)=%zu, alignof(ThreadCache)=%zu\n",
           sizeof(Arena), alignof(Arena), sizeof(ThreadCache), alignof(ThreadCache));

    double ns_per_cyc = calibrate_ns_per_cycle();
    printf("  TSC calibration: %.4f ns/cycle (~%.2f GHz)\n\n", ns_per_cyc, 1.0 / ns_per_cyc);

    printf("[1] Tail Latency (Pre-Warmed Steady-State Hot Path: 400k pairs, 32..512 B, pinned core 2):\n");
    run_tail_latency_suite("system malloc", malloc, free, ns_per_cyc, 0, 0);
    run_tail_latency_suite("my_malloc", my_malloc, my_free, ns_per_cyc, 0, 1);
#ifdef USE_MIMALLOC
    run_tail_latency_suite("mimalloc", mi_malloc, mi_free, ns_per_cyc, 0, 0);
#endif

    printf("\n[2] Tail Latency (Cold-to-Warm Mixed Sizes: 400k pairs, 32 B..20 KB, pinned core 2):\n");
    run_tail_latency_suite("system malloc", malloc, free, ns_per_cyc, 1, 0);
    run_tail_latency_suite("my_malloc", my_malloc, my_free, ns_per_cyc, 1, 1);
#ifdef USE_MIMALLOC
    run_tail_latency_suite("mimalloc", mi_malloc, mi_free, ns_per_cyc, 1, 0);
#endif

    printf("\n[3] Lock-Free SPSC Asymmetric Producer-Consumer (Core 2 allocs -> Core 4 frees, 1M items):\n");
    run_spsc_cross_thread_test("system malloc", malloc, free, 1000000);
    run_spsc_cross_thread_test("my_malloc", my_malloc, my_free, 1000000);
#ifdef USE_MIMALLOC
    run_spsc_cross_thread_test("mimalloc", mi_malloc, mi_free, 1000000);
#endif

    my_alloc_flush_tcache();
    MyAllocStats st;
    my_alloc_get_stats(&st);
    printf("  [myalloc post-SPSC check] live_bytes=%llu, os_mapped=%llu, peak_os_mapped=%llu, heap_valid=%s\n",
           (unsigned long long)st.allocated_bytes_live,
           (unsigned long long)st.os_mapped_bytes,
           (unsigned long long)st.peak_os_mapped_bytes,
           my_alloc_verify_heap() == 0 ? "YES" : "NO");

    printf("\n[4] 8-Thread False-Sharing Tiny Hammer (8 pinned threads x 1M ops of 24 B):\n");
    double dt_sys = run_tiny_hammer(malloc, free, 8, 1000000);
    double dt_my  = run_tiny_hammer(my_malloc, my_free, 8, 1000000);
    printf("  system malloc : %.4f s (%.2f M ops/s)\n", dt_sys, 8.0 / dt_sys);
    printf("  my_malloc     : %.4f s (%.2f M ops/s) [%.2fx]\n", dt_my, 8.0 / dt_my, dt_sys / dt_my);
#ifdef USE_MIMALLOC
    double dt_mi  = run_tiny_hammer(mi_malloc, mi_free, 8, 1000000);
    printf("  mimalloc      : %.4f s (%.2f M ops/s)\n", dt_mi, 8.0 / dt_mi);
#endif

    return 0;
}
