#ifndef MYALLOC_H
#define MYALLOC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Runtime telemetry for profiling fragmentation, throughput, and OS VM usage.
 */
typedef struct MyAllocStats {
    uint64_t total_alloc_calls;
    uint64_t total_free_calls;
    uint64_t tcache_hits;
    uint64_t tcache_misses;
    uint64_t tcache_flushes;
    uint64_t central_allocs;
    uint64_t central_frees;
    uint64_t direct_mmap_allocs;
    uint64_t direct_mmap_frees;
    uint64_t split_count;
    uint64_t coalesce_count;

    uint64_t requested_bytes_live;   /* Sum of user requested bytes (approx/tracked) */
    uint64_t allocated_bytes_live;   /* Sum of usable block bytes currently in user/tcache hands */
    uint64_t free_bytes_in_chunks;   /* Free bytes sitting in segregated central free lists */
    uint64_t largest_free_block;     /* Largest single contiguous free block in central arenas */
    uint64_t os_mapped_bytes;        /* Current bytes mapped from OS (chunks + direct mmap) */
    uint64_t peak_os_mapped_bytes;   /* High-water mark of OS mapped bytes */
    uint64_t active_chunks;          /* Number of active arena chunks */
    uint64_t active_direct_mmaps;    /* Number of active direct-mmap blocks */
} MyAllocStats;

/* Core allocator API */
void *my_malloc(size_t size);
void  my_free(void *ptr);
void *my_calloc(size_t nmemb, size_t size);
void *my_realloc(void *ptr, size_t size);
void *my_reallocarray(void *ptr, size_t nmemb, size_t size);
void *my_aligned_alloc(size_t alignment, size_t size);
int   my_posix_memalign(void **memptr, size_t alignment, size_t size);
size_t my_malloc_usable_size(void *ptr);

/* Maintenance, profiling & debugging API */
void my_alloc_flush_tcache(void);
void my_alloc_get_stats(MyAllocStats *out_stats);
void my_alloc_print_stats(void);
int  my_alloc_verify_heap(void); /* Returns 0 if valid, non-zero error code on corruption */

#ifdef __cplusplus
}
#endif

#endif /* MYALLOC_H */
