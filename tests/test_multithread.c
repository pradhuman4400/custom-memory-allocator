#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>

#include "myalloc.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct WorkerArg {
    uint32_t tid;
    int      iterations;
} WorkerArg;

static uint32_t xorshift32(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void *worker_tcache_stress(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    uint32_t rng = 0x9E3779B9U ^ (wa->tid * 2654435761U);
    enum { LIVE = 128 };
    void *ptrs[LIVE];
    size_t sizes[LIVE];
    uint8_t tags[LIVE];
    memset(ptrs, 0, sizeof(ptrs));

    for (int i = 0; i < wa->iterations; i++) {
        int idx = (int)(xorshift32(&rng) % LIVE);
        if (ptrs[idx] != NULL) {
            uint8_t *p = (uint8_t *)ptrs[idx];
            CHECK(p[0] == tags[idx]);
            CHECK(p[sizes[idx] - 1] == (uint8_t)(tags[idx] ^ 0xFF));
            my_free(ptrs[idx]);
            ptrs[idx] = NULL;
        } else {
            size_t sz = 16U + (xorshift32(&rng) % 3000U);
            if ((xorshift32(&rng) % 50U) == 0) {
                sz = 8192U + (xorshift32(&rng) % 16384U);
            }
            uint8_t *p = (uint8_t *)my_malloc(sz);
            CHECK(p != NULL);
            CHECK(((uintptr_t)p % 16U) == 0);
            uint8_t tag = (uint8_t)((wa->tid * 31U + (uint32_t)i) & 0xFF);
            p[0] = tag;
            p[sz - 1] = (uint8_t)(tag ^ 0xFF);
            ptrs[idx] = p;
            sizes[idx] = sz;
            tags[idx] = tag;
        }
    }

    for (int i = 0; i < LIVE; i++) {
        if (ptrs[i]) {
            uint8_t *p = (uint8_t *)ptrs[i];
            CHECK(p[0] == tags[i]);
            CHECK(p[sizes[i] - 1] == (uint8_t)(tags[i] ^ 0xFF));
            my_free(ptrs[i]);
        }
    }
    return NULL;
}

static void test_tcache_concurrent_scaling(void) {
    enum { NTHREADS = 8 };
    pthread_t th[NTHREADS];
    WorkerArg args[NTHREADS];

    for (int i = 0; i < NTHREADS; i++) {
        args[i].tid = (uint32_t)i;
        args[i].iterations = 100000;
        CHECK(pthread_create(&th[i], NULL, worker_tcache_stress, &args[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; i++) {
        CHECK(pthread_join(th[i], NULL) == 0);
    }

    my_alloc_flush_tcache();
    MyAllocStats st;
    my_alloc_get_stats(&st);
    CHECK(st.allocated_bytes_live == 0);
    CHECK(st.tcache_hits > 100000U);
    CHECK(my_alloc_verify_heap() == 0);

    double hit_rate = (double)st.tcache_hits / (double)(st.tcache_hits + st.tcache_misses) * 100.0;
    printf("[PASS] test_tcache_concurrent_scaling (tcache hit rate: %.2f%%)\n", hit_rate);
}

/* Cross-thread producer/consumer queue to stress foreign-arena frees & coalescing */
typedef struct CrossItem {
    void   *ptr;
    size_t  sz;
    uint8_t tag;
} CrossItem;

enum { QUEUE_CAP = 256, CROSS_ITEMS = 20000 };
static CrossItem g_queue[QUEUE_CAP];
static size_t g_q_head = 0, g_q_tail = 0, g_q_count = 0;
static int g_producers_done = 0;
static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_not_full = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_q_not_empty = PTHREAD_COND_INITIALIZER;

static void *producer_fn(void *arg) {
    uint32_t tid = *(uint32_t *)arg;
    uint32_t rng = 0xCAFEBABEU ^ tid;
    for (int i = 0; i < CROSS_ITEMS; i++) {
        size_t sz = 24U + (xorshift32(&rng) % 8192U);
        uint8_t *p = (uint8_t *)my_malloc(sz);
        CHECK(p != NULL);
        uint8_t tag = (uint8_t)((tid + (uint32_t)i) & 0xFF);
        p[0] = tag;
        p[sz - 1] = (uint8_t)(tag ^ 0x55);

        pthread_mutex_lock(&g_q_lock);
        while (g_q_count == QUEUE_CAP) {
            pthread_cond_wait(&g_q_not_full, &g_q_lock);
        }
        g_queue[g_q_tail] = (CrossItem){ p, sz, tag };
        g_q_tail = (g_q_tail + 1) % QUEUE_CAP;
        g_q_count++;
        pthread_cond_signal(&g_q_not_empty);
        pthread_mutex_unlock(&g_q_lock);
    }
    return NULL;
}

static void *consumer_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_q_lock);
        while (g_q_count == 0 && !g_producers_done) {
            pthread_cond_wait(&g_q_not_empty, &g_q_lock);
        }
        if (g_q_count == 0 && g_producers_done) {
            pthread_mutex_unlock(&g_q_lock);
            break;
        }
        CrossItem item = g_queue[g_q_head];
        g_q_head = (g_q_head + 1) % QUEUE_CAP;
        g_q_count--;
        pthread_cond_signal(&g_q_not_full);
        pthread_mutex_unlock(&g_q_lock);

        uint8_t *p = (uint8_t *)item.ptr;
        CHECK(p[0] == item.tag);
        CHECK(p[item.sz - 1] == (uint8_t)(item.tag ^ 0x55));
        my_free(p);
    }
    return NULL;
}

static void test_cross_thread_frees(void) {
    enum { NPROD = 2, NCONS = 2 };
    pthread_t prod[NPROD], cons[NCONS];
    uint32_t ids[NPROD] = { 1, 2 };
    g_q_head = g_q_tail = g_q_count = 0;
    g_producers_done = 0;

    for (int i = 0; i < NCONS; i++) {
        CHECK(pthread_create(&cons[i], NULL, consumer_fn, NULL) == 0);
    }
    for (int i = 0; i < NPROD; i++) {
        CHECK(pthread_create(&prod[i], NULL, producer_fn, &ids[i]) == 0);
    }
    for (int i = 0; i < NPROD; i++) {
        CHECK(pthread_join(prod[i], NULL) == 0);
    }

    pthread_mutex_lock(&g_q_lock);
    g_producers_done = 1;
    pthread_cond_broadcast(&g_q_not_empty);
    pthread_mutex_unlock(&g_q_lock);

    for (int i = 0; i < NCONS; i++) {
        CHECK(pthread_join(cons[i], NULL) == 0);
    }

    my_alloc_flush_tcache();
    MyAllocStats st;
    my_alloc_get_stats(&st);
    CHECK(st.allocated_bytes_live == 0);
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_cross_thread_frees\n");
}

static void *churn_worker(void *arg) {
    (void)arg;
    void *ptrs[32];
    for (int i = 0; i < 32; i++) {
        ptrs[i] = my_malloc(64U + (size_t)i * 16U);
        CHECK(ptrs[i] != NULL);
    }
    /* Free into ThreadCache and exit immediately -> TLS destructor must flush all blocks */
    for (int i = 0; i < 32; i++) {
        my_free(ptrs[i]);
    }
    return NULL;
}

static void test_thread_churn_tls_cleanup(void) {
    for (int round = 0; round < 4; round++) {
        pthread_t th[10];
        for (int i = 0; i < 10; i++) {
            CHECK(pthread_create(&th[i], NULL, churn_worker, NULL) == 0);
        }
        for (int i = 0; i < 10; i++) {
            CHECK(pthread_join(th[i], NULL) == 0);
        }
    }

    my_alloc_flush_tcache();
    MyAllocStats st;
    my_alloc_get_stats(&st);
    CHECK(st.allocated_bytes_live == 0);
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_thread_churn_tls_cleanup (40 short-lived threads)\n");
}

int main(void) {
    printf("=== Running Custom Allocator Multi-Thread Tests ===\n");
    test_tcache_concurrent_scaling();
    test_cross_thread_frees();
    test_thread_churn_tls_cleanup();
    my_alloc_print_stats();
    printf("ALL MULTI-THREAD TESTS PASSED!\n");
    return 0;
}
