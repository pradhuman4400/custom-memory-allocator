#ifndef ALLOCATOR_INTERNAL_H
#define ALLOCATOR_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdalign.h>
#include "os_platform.h"
#include "myalloc.h"

/* ---------------- Core Geometry & Bit Layout ---------------- */

#define ALLOC_ALIGNMENT        16ULL
#define BLOCK_HEADER_SIZE      8ULL
#define BLOCK_FOOTER_SIZE      8ULL
#define MIN_BLOCK_SIZE         32ULL       /* 8B header + 16B FreeNode + 8B footer */
#define CHUNK_SIZE             (512ULL * 1024ULL) /* 512 KiB OS chunk */
#define LARGE_THRESHOLD        (128ULL * 1024ULL) /* >128 KiB uses direct mmap */
#define NUM_ARENAS             8U

/* Bit layout of 64-bit BlockHeader.size_and_flags:
 *   bits  0     : FLAG_ALLOCATED   (1 = owned by user or tcache, 0 = in central free list)
 *   bits  1     : FLAG_PREV_ALLOC  (1 = physically preceding block is allocated)
 *   bits  2     : FLAG_DIRECT_MMAP (1 = direct OS mmap allocation)
 *   bits  3     : reserved (0)
 *   bits  4..23 : block size (multiple of 16, up to 16 MiB)
 *   bits 24..31 : arena_id (0..255)
 *   bits 32..63 : magic tag (0xA110CA7E)
 */
#define FLAG_ALLOCATED         (1ULL << 0)
#define FLAG_PREV_ALLOC        (1ULL << 1)
#define FLAG_DIRECT_MMAP       (1ULL << 2)
#define FLAGS_MASK             0x0FULL

#define SIZE_MASK              0x00FFFFF0ULL
#define ARENA_SHIFT            24U
#define ARENA_MASK             (0xFFULL << ARENA_SHIFT)
#define MAGIC_SHIFT            32U
#define MAGIC_VALUE            0xA110CA7EULL
#define MAGIC_TAG              (MAGIC_VALUE << MAGIC_SHIFT)
#define MAGIC_MASK             (0xFFFFFFFFULL << MAGIC_SHIFT)

_Static_assert((FLAGS_MASK & SIZE_MASK) == 0, "FLAGS_MASK and SIZE_MASK overlap");
_Static_assert((SIZE_MASK & ARENA_MASK) == 0, "SIZE_MASK and ARENA_MASK overlap");
_Static_assert((ARENA_MASK & MAGIC_MASK) == 0, "ARENA_MASK and MAGIC_MASK overlap");
_Static_assert(CHUNK_SIZE <= SIZE_MASK, "CHUNK_SIZE exceeds SIZE_MASK");

/* ---------------- Segregated Size Classes ---------------- */

/*
 * Bins 0..14 : 32..256 in 16-byte steps (15 bins)
 * Bins 15..50: 4 sub-bins per power-of-2 from 256..131072 (36 bins)
 * Bin  51    : >131072 inside a chunk (up to CHUNK_SIZE)
 */
#define NUM_BINS               52U
#define TCACHE_NUM_BINS        31U         /* Bins 0..30 => up to 4096-byte blocks */
#define TCACHE_MAX_BLOCK_SIZE  4096ULL
#define TCACHE_MAX_USER_SIZE   (TCACHE_MAX_BLOCK_SIZE - BLOCK_HEADER_SIZE)

/* ---------------- Data Structures ---------------- */

typedef struct BlockHeader {
    uint64_t size_and_flags;
} BlockHeader;

typedef struct BlockFooter {
    uint64_t size_and_flags;
} BlockFooter;

/* Stored in the payload of a FREE block inside central segregated lists */
typedef struct FreeNode {
    struct FreeNode *prev;
    struct FreeNode *next;
} FreeNode;

/* Stored in the payload of a FREE block inside a ThreadCache bin */
typedef struct TCacheNode {
    struct TCacheNode *next;
} TCacheNode;

/* Metadata placed immediately before BlockHeader for direct-mmap allocations */
typedef struct DirectMmapMeta {
    void  *mmap_base;
    size_t mmap_size;
    size_t usable_size;
    size_t _pad; /* 32 bytes total -> preserves 16-byte alignment */
} DirectMmapMeta;

/*
 * Placed at offset 0 of every 512 KiB chunk.
 * Must be 56 bytes so the 16-byte prologue (offsets 56..72) places
 * the first usable BlockHeader at offset 72 (72 % 16 == 8)
 * and its user payload at offset 80 (80 % 16 == 0).
 */
typedef struct ChunkHeader {
    struct ChunkHeader *prev;
    struct ChunkHeader *next;
    size_t   chunk_size;
    uint32_t arena_id;
    uint8_t  is_sbrk;
    uint8_t  _pad[3];
    uint64_t free_bytes;
    uint64_t live_blocks;
    uint64_t _reserved;
} ChunkHeader;

#define PROLOGUE_OFFSET        56ULL
#define FIRST_BLOCK_OFFSET     72ULL
#define CHUNK_OVERHEAD         80ULL /* 56 ChunkHeader + 16 prologue + 8 epilogue */

typedef struct SegList {
    FreeNode *head;
    size_t    count;
} SegList;

typedef struct Arena {
    alignas(64) OsLock lock;
    alignas(64) _Atomic(TCacheNode *) remote_free_head; /* Lock-free ABA-safe MPSC stack */
    alignas(64) uint32_t id;
    uint64_t     non_empty_bitmap; /* Bit i set iff bins[i].head != NULL */
    SegList      bins[NUM_BINS];
    ChunkHeader *chunks_head;
    size_t       num_chunks;

    /* Arena accounting */
    uint64_t central_allocs;
    uint64_t central_frees;
    uint64_t remote_free_drains;
    uint64_t split_count;
    uint64_t coalesce_count;
    uint64_t allocated_bytes;
    uint64_t free_bytes;
    uint64_t mapped_bytes;
} Arena;

typedef struct ThreadBin {
    TCacheNode *head;
    uint16_t    count;
    uint16_t    max_count;
    uint16_t    batch_count;
    uint16_t    _pad;
} ThreadBin;

typedef struct ThreadCache {
    alignas(64) struct ThreadCache *prev;
    struct ThreadCache *next;
    uint32_t home_arena_id;
    uint32_t active;
    uint64_t cached_bytes;
    uint64_t alloc_calls;
    uint64_t free_calls;
    uint64_t tcache_hits;
    uint64_t tcache_misses;
    uint64_t tcache_flushes;
    ThreadBin bins[TCACHE_NUM_BINS];
} ThreadCache;

/* ---------------- Inline Block Helpers ---------------- */

static inline size_t align_up(size_t n, size_t align) {
    return (n + align - 1ULL) & ~(align - 1ULL);
}

static inline uint64_t make_tag(size_t size, uint32_t arena_id, uint64_t flags) {
    return MAGIC_TAG
         | (((uint64_t)arena_id << ARENA_SHIFT) & ARENA_MASK)
         | ((uint64_t)size & SIZE_MASK)
         | (flags & FLAGS_MASK);
}

static inline bool hdr_valid_magic(const BlockHeader *hdr) {
    return (hdr->size_and_flags & MAGIC_MASK) == MAGIC_TAG;
}

static inline size_t hdr_size(const BlockHeader *hdr) {
    return (size_t)(hdr->size_and_flags & SIZE_MASK);
}

static inline uint32_t hdr_arena(const BlockHeader *hdr) {
    return (uint32_t)((hdr->size_and_flags & ARENA_MASK) >> ARENA_SHIFT);
}

static inline bool hdr_is_allocated(const BlockHeader *hdr) {
    return (hdr->size_and_flags & FLAG_ALLOCATED) != 0;
}

static inline bool hdr_is_prev_allocated(const BlockHeader *hdr) {
    return (hdr->size_and_flags & FLAG_PREV_ALLOC) != 0;
}

static inline bool hdr_is_direct_mmap(const BlockHeader *hdr) {
    return (hdr->size_and_flags & FLAG_DIRECT_MMAP) != 0;
}

static inline BlockHeader *hdr_next(const BlockHeader *hdr) {
    return (BlockHeader *)((char *)hdr + hdr_size(hdr));
}

static inline BlockFooter *hdr_to_footer(const BlockHeader *hdr) {
    return (BlockFooter *)((char *)hdr + hdr_size(hdr) - BLOCK_FOOTER_SIZE);
}

static inline BlockHeader *hdr_prev_free(const BlockHeader *hdr) {
    const BlockFooter *prev_ftr = (const BlockFooter *)((const char *)hdr - BLOCK_FOOTER_SIZE);
    size_t prev_sz = (size_t)(prev_ftr->size_and_flags & SIZE_MASK);
    return (BlockHeader *)((char *)hdr - prev_sz);
}

static inline void *hdr_to_payload(BlockHeader *hdr) {
    return (void *)((char *)hdr + BLOCK_HEADER_SIZE);
}

static inline BlockHeader *payload_to_hdr(void *ptr) {
    return (BlockHeader *)((char *)ptr - BLOCK_HEADER_SIZE);
}

static inline FreeNode *hdr_to_freenode(BlockHeader *hdr) {
    return (FreeNode *)((char *)hdr + BLOCK_HEADER_SIZE);
}

static inline BlockHeader *freenode_to_hdr(FreeNode *node) {
    return (BlockHeader *)((char *)node - BLOCK_HEADER_SIZE);
}

#endif /* ALLOCATOR_INTERNAL_H */
