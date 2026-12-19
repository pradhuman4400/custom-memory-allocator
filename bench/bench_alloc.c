#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <time.h>
  #include <sys/resource.h>
#endif

#include "myalloc.h"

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

typedef void *(*AllocFn)(size_t);
typedef void  (*FreeFn)(void *);
typedef void *(*ReallocFn)(void *, size_t);

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/* ---------------- Bench 1: Single-Thread Small-Object Burst ---------------- */

static double bench_small_burst(AllocFn fn_alloc, FreeFn fn_free, int ops) {
    enum { POOL = 1024 };
    void *ptrs[POOL];
    memset(ptrs, 0, sizeof(ptrs));
    uint32_t rng = 0x13572468U;

    double t0 = now_sec();
    for (int i = 0; i < ops; i++) {
        int idx = (int)(xorshift32(&rng) % POOL);
        if (ptrs[idx]) {
            fn_free(ptrs[idx]);
            ptrs[idx] = NULL;
        } else {
            size_t sz = 16U + (xorshift32(&rng) % 512U);
            ptrs[idx] = fn_alloc(sz);
            ((volatile uint8_t *)ptrs[idx])[0] = (uint8_t)i;
        }
    }
    for (int i = 0; i < POOL; i++) {
        if (ptrs[i]) fn_free(ptrs[i]);
    }
    return now_sec() - t0;
}

/* ---------------- Bench 2: Multi-Thread Scaling ---------------- */

typedef struct MtBenchArg {
    AllocFn  fn_alloc;
    FreeFn   fn_free;
    uint32_t tid;
    int      ops;
} MtBenchArg;

static void *mt_worker(void *arg) {
    MtBenchArg *a = (MtBenchArg *)arg;
    enum { POOL = 512 };
    void *ptrs[POOL];
    memset(ptrs, 0, sizeof(ptrs));
    uint32_t rng = 0xABCDEF01U ^ (a->tid * 977U);

    for (int i = 0; i < a->ops; i++) {
        int idx = (int)(xorshift32(&rng) % POOL);
        if (ptrs[idx]) {
            a->fn_free(ptrs[idx]);
            ptrs[idx] = NULL;
        } else {
            size_t sz = 16U + (xorshift32(&rng) % 1024U);
            ptrs[idx] = a->fn_alloc(sz);
            ((volatile uint8_t *)ptrs[idx])[0] = 1;
        }
    }
    for (int i = 0; i < POOL; i++) {
        if (ptrs[i]) a->fn_free(ptrs[i]);
    }
    return NULL;
}

static double bench_multithread(AllocFn fn_alloc, FreeFn fn_free, int nthreads, int ops_per_thread) {
    pthread_t th[16];
    MtBenchArg args[16];

    double t0 = now_sec();
    for (int i = 0; i < nthreads; i++) {
        args[i] = (MtBenchArg){ fn_alloc, fn_free, (uint32_t)i, ops_per_thread };
        pthread_create(&th[i], NULL, mt_worker, &args[i]);
    }
    for (int i = 0; i < nthreads; i++) {
        pthread_join(th[i], NULL);
    }
    return now_sec() - t0;
}

/* ---------------- Bench 3: Fragmentation & Coalescing ---------------- */

static double bench_fragmentation(AllocFn fn_alloc, FreeFn fn_free, int report_myalloc) {
    enum { N = 4000 };
    void *ptrs[N];
    size_t req_sizes[N];
    uint32_t rng = 0x42424242U;
    uint64_t live_requested = 0;

    double t0 = now_sec();
    for (int i = 0; i < N; i++) {
        size_t sz = (i % 5 == 0)
                    ? (4096U + (xorshift32(&rng) % 20000U))
                    : (24U + (xorshift32(&rng) % 1024U));
        ptrs[i] = fn_alloc(sz);
        req_sizes[i] = sz;
        live_requested += sz;
        ((volatile uint8_t *)ptrs[i])[0] = 0x7F;
    }

    /* Punch Swiss-cheese holes by freeing every odd index */
    for (int i = 1; i < N; i += 2) {
        fn_free(ptrs[i]);
        ptrs[i] = NULL;
        live_requested -= req_sizes[i];
        req_sizes[i] = 0;
    }

    /* Re-allocate medium objects into coalesced holes */
    for (int i = 1; i < N; i += 2) {
        size_t sz = 2048U + (xorshift32(&rng) % 6144U);
        ptrs[i] = fn_alloc(sz);
        req_sizes[i] = sz;
        live_requested += sz;
        ((volatile uint8_t *)ptrs[i])[0] = 0x33;
    }

    if (report_myalloc) {
        my_alloc_flush_tcache();
        MyAllocStats st;
        my_alloc_get_stats(&st);

        double internal_frag = 0.0;
        if (st.allocated_bytes_live > 0) {
            internal_frag = 100.0 * (double)(st.allocated_bytes_live - live_requested) /
                            (double)st.allocated_bytes_live;
        }
        double external_frag = 0.0;
        if (st.free_bytes_in_chunks > 0) {
            external_frag = 100.0 * (1.0 - (double)st.largest_free_block /
                                           (double)st.free_bytes_in_chunks);
        }
        printf("  [myalloc fragmentation] live_req=%llu B, alloc_blocks=%llu B, "
               "internal_frag=%.2f%%, free_in_chunks=%llu B, largest_free=%llu B, "
               "external_frag=%.2f%%, os_mapped=%llu B\n",
               (unsigned long long)live_requested,
               (unsigned long long)st.allocated_bytes_live,
               internal_frag,
               (unsigned long long)st.free_bytes_in_chunks,
               (unsigned long long)st.largest_free_block,
               external_frag,
               (unsigned long long)st.os_mapped_bytes);
    }

    for (int i = 0; i < N; i++) {
        if (ptrs[i]) fn_free(ptrs[i]);
    }
    return now_sec() - t0;
}

/* ---------------- Bench 4: Realloc Vector Growth ---------------- */

static double bench_realloc_growth(AllocFn fn_alloc, ReallocFn fn_realloc, FreeFn fn_free) {
    enum { ARRAYS = 500 };
    double t0 = now_sec();
    for (int a = 0; a < ARRAYS; a++) {
        size_t sz = 16;
        void *p = fn_alloc(sz);
        while (sz < 32768U) {
            sz *= 2U;
            p = fn_realloc(p, sz);
            ((volatile uint8_t *)p)[sz - 1] = 1;
        }
        fn_free(p);
    }
    return now_sec() - t0;
}

int main(void) {
    printf("=== Custom Allocator vs System malloc Benchmark ===\n\n");

    /* 1. Single-thread burst */
    const int burst_ops = 1500000;
    double t_sys_burst = bench_small_burst(malloc, free, burst_ops);
    double t_my_burst  = bench_small_burst(my_malloc, my_free, burst_ops);
    printf("[1] Single-thread small burst (%d ops):\n", burst_ops);
    printf("    system malloc : %.4f s (%.2f M ops/s, %.1f ns/op)\n",
           t_sys_burst, (burst_ops / 1e6) / t_sys_burst, (t_sys_burst * 1e9) / burst_ops);
    printf("    my_malloc     : %.4f s (%.2f M ops/s, %.1f ns/op) [speedup: %.2fx]\n\n",
           t_my_burst, (burst_ops / 1e6) / t_my_burst, (t_my_burst * 1e9) / burst_ops,
           t_sys_burst / t_my_burst);

    /* 2. Multi-thread scaling */
    printf("[2] Multi-thread scaling (400k ops/thread):\n");
    const int thread_counts[] = { 1, 2, 4, 8 };
    const int ops_per_t = 400000;
    for (size_t i = 0; i < sizeof(thread_counts) / sizeof(thread_counts[0]); i++) {
        int nt = thread_counts[i];
        double ts = bench_multithread(malloc, free, nt, ops_per_t);
        double tm = bench_multithread(my_malloc, my_free, nt, ops_per_t);
        double total = (double)nt * ops_per_t;
        printf("    %d thread(s): system=%.4f s (%.2f M/s) | my_malloc=%.4f s (%.2f M/s) [%.2fx]\n",
               nt, ts, (total / 1e6) / ts, tm, (total / 1e6) / tm, ts / tm);
    }
    printf("\n");

    /* 3. Fragmentation torture */
    printf("[3] Fragmentation & coalescing torture:\n");
    double t_sys_frag = bench_fragmentation(malloc, free, 0);
    double t_my_frag  = bench_fragmentation(my_malloc, my_free, 1);
    printf("    system malloc : %.4f s | my_malloc : %.4f s\n\n", t_sys_frag, t_my_frag);

    /* 4. Realloc growth */
    double t_sys_re = bench_realloc_growth(malloc, realloc, free);
    double t_my_re  = bench_realloc_growth(my_malloc, my_realloc, my_free);
    printf("[4] Realloc exponential growth (500 arrays x 16B->32KB):\n");
    printf("    system realloc : %.4f s | my_realloc : %.4f s [%.2fx]\n",
           t_sys_re, t_my_re, t_sys_re / t_my_re);

    my_alloc_flush_tcache();
    my_alloc_print_stats();
    return 0;
}
