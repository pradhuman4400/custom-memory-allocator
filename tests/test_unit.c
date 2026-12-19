#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>
#include <errno.h>

#include "myalloc.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void fill_pattern(void *ptr, size_t sz, uint8_t seed) {
    uint8_t *p = (uint8_t *)ptr;
    for (size_t i = 0; i < sz; i++) {
        p[i] = (uint8_t)(seed ^ (i * 131U));
    }
}

static int verify_pattern(const void *ptr, size_t sz, uint8_t seed) {
    const uint8_t *p = (const uint8_t *)ptr;
    for (size_t i = 0; i < sz; i++) {
        if (p[i] != (uint8_t)(seed ^ (i * 131U))) {
            return 0;
        }
    }
    return 1;
}

static void test_basic_sizes_and_alignment(void) {
    const size_t sizes[] = {
        0, 1, 7, 16, 24, 32, 48, 64, 127, 256, 300, 512, 1024,
        2048, 4088, 4096, 8192, 16384, 65536, 131064, 131088, 262144, 1048576
    };
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    void *ptrs[N];

    for (size_t i = 0; i < N; i++) {
        ptrs[i] = my_malloc(sizes[i]);
        CHECK(ptrs[i] != NULL);
        CHECK(((uintptr_t)ptrs[i] % 16U) == 0);
        size_t usable = my_malloc_usable_size(ptrs[i]);
        CHECK(usable >= (sizes[i] == 0 ? 1U : sizes[i]));
        if (sizes[i] > 0) {
            fill_pattern(ptrs[i], sizes[i], (uint8_t)(i + 17U));
        }
    }

    for (size_t i = 0; i < N; i++) {
        if (sizes[i] > 0) {
            CHECK(verify_pattern(ptrs[i], sizes[i], (uint8_t)(i + 17U)));
        }
        my_free(ptrs[i]);
    }

    my_alloc_flush_tcache();
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_basic_sizes_and_alignment\n");
}

static void test_boundary_tag_coalescing(void) {
    my_alloc_flush_tcache();
    MyAllocStats before, after;
    my_alloc_get_stats(&before);

    /* Sizes > 4096 bypass ThreadCache and sit directly in central arena chunks */
    void *a = my_malloc(16384);
    void *b = my_malloc(16384);
    void *c = my_malloc(16384);
    CHECK(a && b && c);
    CHECK(my_alloc_verify_heap() == 0);

    /* Free left and right first, leaving middle allocated (cannot coalesce yet) */
    my_free(a);
    my_free(c);
    CHECK(my_alloc_verify_heap() == 0);

    /* Free middle -> triggers simultaneous backward + forward 3-way coalescing */
    my_free(b);
    CHECK(my_alloc_verify_heap() == 0);

    my_alloc_get_stats(&after);
    CHECK(after.coalesce_count >= before.coalesce_count + 2);
    CHECK(after.allocated_bytes_live == before.allocated_bytes_live);
    CHECK(after.largest_free_block >= 16384U * 3U);

    /* Verify we can allocate one contiguous block spanning all three freed blocks */
    void *big = my_malloc(48000);
    CHECK(big != NULL);
    my_free(big);
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_boundary_tag_coalescing\n");
}

static void test_calloc_and_overflow(void) {
    /* Dirty a block, free it, then calloc the same size class */
    void *dirty = my_malloc(128);
    CHECK(dirty != NULL);
    memset(dirty, 0xAA, 128);
    my_free(dirty);

    uint8_t *zeroed = (uint8_t *)my_calloc(32, 4);
    CHECK(zeroed != NULL);
    for (size_t i = 0; i < 128; i++) {
        CHECK(zeroed[i] == 0);
    }
    my_free(zeroed);

    errno = 0;
    void *ovf = my_calloc(SIZE_MAX / 2U + 1U, 4U);
    CHECK(ovf == NULL);
    CHECK(errno == ENOMEM);

    my_alloc_flush_tcache();
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_calloc_and_overflow\n");
}

static void test_realloc_and_inplace(void) {
    void *p_null = my_realloc(NULL, 0);
    CHECK(p_null != NULL); /* realloc(NULL, 0) behaves like malloc(0) */
    my_free(p_null);
    void *p0 = my_malloc(64);
    CHECK(p0 != NULL);
    CHECK(my_realloc(p0, 0) == NULL);

    /* In-place growth test for central block when adjacent next block is free */
    void *p1 = my_malloc(8192);
    void *p2 = my_malloc(8192);
    void *p3 = my_malloc(8192);
    CHECK(p1 && p2 && p3);
    fill_pattern(p1, 8192, 0x5A);

    my_free(p2); /* Neighbor right after p1 is now free */
    void *p1_grown = my_realloc(p1, 14000);
    CHECK(p1_grown == p1); /* Coalesced in-place without moving! */
    CHECK(verify_pattern(p1_grown, 8192, 0x5A));

    /* Forced move when shrinking/growing beyond neighbor */
    void *p1_big = my_realloc(p1_grown, 200000);
    CHECK(p1_big != NULL);
    CHECK(verify_pattern(p1_big, 8192, 0x5A));

    /* Direct-mmap realloc */
    void *p1_bigger = my_realloc(p1_big, 300000);
    CHECK(p1_bigger != NULL);
    CHECK(verify_pattern(p1_bigger, 8192, 0x5A));

    my_free(p1_bigger);
    my_free(p3);
    my_alloc_flush_tcache();
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_realloc_and_inplace\n");
}

static void test_aligned_allocations(void) {
    const size_t aligns[] = { 16, 32, 64, 256, 4096, 65536 };
    for (size_t i = 0; i < sizeof(aligns) / sizeof(aligns[0]); i++) {
        void *p = NULL;
        int rc = my_posix_memalign(&p, aligns[i], 1024);
        CHECK(rc == 0);
        CHECK(p != NULL);
        CHECK(((uintptr_t)p % aligns[i]) == 0);
        fill_pattern(p, 1024, (uint8_t)(i + 3U));
        CHECK(verify_pattern(p, 1024, (uint8_t)(i + 3U)));
        my_free(p);

        void *q = my_aligned_alloc(aligns[i], aligns[i] * 2U);
        CHECK(q != NULL);
        CHECK(((uintptr_t)q % aligns[i]) == 0);
        my_free(q);
    }

    void *sentinel = (void *)(uintptr_t)0xDEADBEEFULL;
    CHECK(my_posix_memalign(&sentinel, 3, 64) == EINVAL);
    CHECK(sentinel == (void *)(uintptr_t)0xDEADBEEFULL);
    CHECK(my_posix_memalign(&sentinel, 24, 64) == EINVAL);
    CHECK(sentinel == (void *)(uintptr_t)0xDEADBEEFULL);

    my_alloc_flush_tcache();
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_aligned_allocations\n");
}

static void test_chunk_reclamation(void) {
    my_alloc_flush_tcache();
    MyAllocStats st_start, st_peak, st_end;
    my_alloc_get_stats(&st_start);

    enum { COUNT = 120 };
    void *blocks[COUNT];
    for (int i = 0; i < COUNT; i++) {
        blocks[i] = my_malloc(32768); /* ~3.9 MB across multiple 512KB chunks */
        CHECK(blocks[i] != NULL);
    }
    my_alloc_get_stats(&st_peak);
    CHECK(st_peak.active_chunks >= 7U);

    for (int i = 0; i < COUNT; i++) {
        my_free(blocks[i]);
    }
    my_alloc_flush_tcache();
    my_alloc_get_stats(&st_end);

    CHECK(st_end.active_chunks < st_peak.active_chunks);
    CHECK(st_end.allocated_bytes_live == st_start.allocated_bytes_live);
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_chunk_reclamation (chunks: %llu -> %llu)\n",
           (unsigned long long)st_peak.active_chunks,
           (unsigned long long)st_end.active_chunks);
}

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void test_randomized_fuzz(void) {
    enum { SLOTS = 1024, ITERS = 25000 };
    typedef struct Slot {
        void   *ptr;
        size_t  size;
        uint8_t seed;
    } Slot;

    Slot slots[SLOTS];
    memset(slots, 0, sizeof(slots));
    uint32_t rng = 0x12345678U;

    for (int it = 0; it < ITERS; it++) {
        uint32_t idx = xorshift32(&rng) % SLOTS;
        uint32_t op = xorshift32(&rng) % 10U;

        if (slots[idx].ptr == NULL) {
            size_t sz = (xorshift32(&rng) % 3U == 0)
                        ? (1U + (xorshift32(&rng) % 200000U))
                        : (1U + (xorshift32(&rng) % 4096U));
            slots[idx].ptr = my_malloc(sz);
            CHECK(slots[idx].ptr != NULL);
            CHECK(((uintptr_t)slots[idx].ptr % 16U) == 0);
            slots[idx].size = sz;
            slots[idx].seed = (uint8_t)(it & 0xFF);
            fill_pattern(slots[idx].ptr, sz, slots[idx].seed);
        } else if (op < 3U) {
            CHECK(verify_pattern(slots[idx].ptr, slots[idx].size, slots[idx].seed));
            size_t new_sz = 1U + (xorshift32(&rng) % 65536U);
            size_t min_sz = (new_sz < slots[idx].size) ? new_sz : slots[idx].size;
            void *np = my_realloc(slots[idx].ptr, new_sz);
            CHECK(np != NULL);
            CHECK(verify_pattern(np, min_sz, slots[idx].seed));
            slots[idx].ptr = np;
            slots[idx].size = new_sz;
            slots[idx].seed = (uint8_t)((it + 7) & 0xFF);
            fill_pattern(slots[idx].ptr, new_sz, slots[idx].seed);
        } else {
            CHECK(verify_pattern(slots[idx].ptr, slots[idx].size, slots[idx].seed));
            my_free(slots[idx].ptr);
            slots[idx].ptr = NULL;
            slots[idx].size = 0;
        }

        if ((it % 5000) == 4999) {
            CHECK(my_alloc_verify_heap() == 0);
        }
    }

    for (int i = 0; i < SLOTS; i++) {
        if (slots[i].ptr) {
            CHECK(verify_pattern(slots[i].ptr, slots[i].size, slots[i].seed));
            my_free(slots[i].ptr);
        }
    }
    my_alloc_flush_tcache();
    CHECK(my_alloc_verify_heap() == 0);
    printf("[PASS] test_randomized_fuzz\n");
}

int main(void) {
    printf("=== Running Custom Allocator Unit Tests ===\n");
    test_basic_sizes_and_alignment();
    test_boundary_tag_coalescing();
    test_calloc_and_overflow();
    test_realloc_and_inplace();
    test_aligned_allocations();
    test_chunk_reclamation();
    test_randomized_fuzz();
    my_alloc_print_stats();
    printf("ALL UNIT TESTS PASSED!\n");
    return 0;
}
