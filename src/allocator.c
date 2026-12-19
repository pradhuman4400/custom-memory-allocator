#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>

#include "allocator_internal.h"

/* ---------------- Compile-time Layout Assertions ---------------- */

_Static_assert(sizeof(BlockHeader) == 8, "BlockHeader must be 8 bytes");
_Static_assert(sizeof(BlockFooter) == 8, "BlockFooter must be 8 bytes");
_Static_assert(sizeof(FreeNode) == 16, "FreeNode must be 16 bytes");
_Static_assert(sizeof(DirectMmapMeta) == 32, "DirectMmapMeta must be 32 bytes");
_Static_assert(sizeof(ChunkHeader) == 56, "ChunkHeader must be 56 bytes");
_Static_assert((FIRST_BLOCK_OFFSET % 16) == 8, "First block header must be 8 mod 16");
_Static_assert(((CHUNK_SIZE - CHUNK_OVERHEAD) % 16) == 0, "Usable chunk size must be 16-byte aligned");
_Static_assert((sizeof(Arena) % 64) == 0, "Arena must be cache-line padded (64B)");
_Static_assert((sizeof(ThreadCache) % 64) == 0, "ThreadCache must be cache-line padded (64B)");

/* ---------------- Segregated Size-Class Table ---------------- */

static const size_t g_class_sizes[NUM_BINS] = {
    /* 0..14: exact 16-byte steps */
    32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224, 240, 256,
    /* 15..18: 256..512 */
    320, 384, 448, 512,
    /* 19..22: 512..1024 */
    640, 768, 896, 1024,
    /* 23..26: 1024..2048 */
    1280, 1536, 1792, 2048,
    /* 27..30: 2048..4096 (TCACHE_NUM_BINS = 31 ends here) */
    2560, 3072, 3584, 4096,
    /* 31..34: 4096..8192 */
    5120, 6144, 7168, 8192,
    /* 35..38: 8192..16384 */
    10240, 12288, 14336, 16384,
    /* 39..42: 16384..32768 */
    20480, 24576, 28672, 32768,
    /* 43..46: 32768..65536 */
    40960, 49152, 57344, 65536,
    /* 47..50: 65536..131072 */
    81920, 98304, 114688, 131072,
    /* 51: catch-all > 131072 inside a chunk */
    131088
};

static inline unsigned bsr64(uint64_t x) {
#ifdef _MSC_VER
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    return (unsigned)idx;
#else
    return (unsigned)(63 - __builtin_clzll(x));
#endif
}

static inline unsigned ctz64(uint64_t x) {
#ifdef _MSC_VER
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return (unsigned)idx;
#else
    return (unsigned)__builtin_ctzll(x);
#endif
}

/* Largest bin index b such that g_class_sizes[b] <= block_size */
static inline unsigned size_to_free_bin(size_t block_size) {
    if (block_size < 256ULL) {
        return (unsigned)((block_size - MIN_BLOCK_SIZE) >> 4);
    }
    if (block_size > LARGE_THRESHOLD) {
        return NUM_BINS - 1U;
    }
    unsigned msb = bsr64((uint64_t)block_size);
    unsigned sub = (unsigned)((block_size >> (msb - 2U)) & 3U);
    return 14U + (msb - 8U) * 4U + sub;
}

/* Smallest bin index b such that g_class_sizes[b] >= needed_size */
static inline unsigned size_to_alloc_bin(size_t needed_size) {
    if (needed_size <= 256ULL) {
        return (unsigned)((needed_size - MIN_BLOCK_SIZE) >> 4);
    }
    if (needed_size > LARGE_THRESHOLD) {
        return NUM_BINS - 1U;
    }
    unsigned b = size_to_free_bin(needed_size);
    return (g_class_sizes[b] < needed_size) ? (b + 1U) : b;
}

/* ---------------- Global State ---------------- */

static alignas(64) Arena g_arenas[NUM_ARENAS] = {
    { .lock = OS_LOCK_INIT, .id = 0 },
    { .lock = OS_LOCK_INIT, .id = 1 },
    { .lock = OS_LOCK_INIT, .id = 2 },
    { .lock = OS_LOCK_INIT, .id = 3 },
    { .lock = OS_LOCK_INIT, .id = 4 },
    { .lock = OS_LOCK_INIT, .id = 5 },
    { .lock = OS_LOCK_INIT, .id = 6 },
    { .lock = OS_LOCK_INIT, .id = 7 }
};

/* ThreadCache management */
static alignas(64) OsLock       g_tcache_pool_lock = OS_LOCK_INIT;
static ThreadCache *g_tcache_free_list = NULL;
static ThreadCache *g_tcache_active_head = NULL;

static alignas(64) _Atomic uint32_t g_next_tid = 0;
static _Atomic bool     g_runtime_init_done = false;
static OsLock           g_runtime_init_lock = OS_LOCK_INIT;

/* Cumulative counters from exited threads + direct mmaps */
static uint64_t g_exited_alloc_calls = 0;
static uint64_t g_exited_free_calls = 0;
static uint64_t g_exited_tcache_hits = 0;
static uint64_t g_exited_tcache_misses = 0;
static uint64_t g_exited_tcache_flushes = 0;

static alignas(64) _Atomic uint64_t g_direct_mmap_allocs = 0;
static _Atomic uint64_t g_direct_mmap_frees = 0;
static _Atomic uint64_t g_uncached_alloc_calls = 0;
static _Atomic uint64_t g_uncached_free_calls = 0;
static _Atomic uint64_t g_direct_mmap_live_bytes = 0;
static _Atomic uint64_t g_direct_mmap_mapped_bytes = 0;
static _Atomic uint64_t g_active_direct_mmaps = 0;

static alignas(64) _Atomic uint64_t g_os_mapped_bytes = 0;
static _Atomic uint64_t g_peak_os_mapped_bytes = 0;

/* Single per-thread sentinel pointer (cuts TLS lookups in half; initial-exec on Linux):
 *   (ThreadCache *)0 = uninitialized
 *   (ThreadCache *)1 = initializing (re-entrancy guard)
 *   (ThreadCache *)2 = destroyed (thread exiting)
 *   > 2              = active ThreadCache *
 */
#define TLS_TCACHE_UNINIT    ((ThreadCache *)0)
#define TLS_TCACHE_INIT      ((ThreadCache *)1)
#define TLS_TCACHE_DESTROYED ((ThreadCache *)2)

#if defined(__linux__) && !defined(_WIN32)
  #define TLS_ATTR __thread __attribute__((tls_model("initial-exec")))
#else
  #define TLS_ATTR _Thread_local
#endif

static TLS_ATTR ThreadCache *tls_tcache = NULL;

static inline bool tls_tcache_active(ThreadCache *tc) {
    return (uintptr_t)tc > 2ULL;
}

static void update_peak_mapped(int64_t delta) {
    uint64_t cur;
    if (delta >= 0) {
        cur = atomic_fetch_add_explicit(&g_os_mapped_bytes, (uint64_t)delta, memory_order_relaxed) + (uint64_t)delta;
        uint64_t peak = atomic_load_explicit(&g_peak_os_mapped_bytes, memory_order_relaxed);
        while (cur > peak && !atomic_compare_exchange_weak_explicit(
                &g_peak_os_mapped_bytes, &peak, cur, memory_order_relaxed, memory_order_relaxed)) {
        }
    } else {
        atomic_fetch_sub_explicit(&g_os_mapped_bytes, (uint64_t)(-delta), memory_order_relaxed);
    }
}

/* ---------------- Segregated Free-List Operations (Arena Locked) ---------------- */

static inline void seglist_insert(Arena *arena, BlockHeader *hdr) {
    size_t sz = hdr_size(hdr);
    unsigned bin = size_to_free_bin(sz);
    FreeNode *node = hdr_to_freenode(hdr);
    SegList *list = &arena->bins[bin];

    node->prev = NULL;
    node->next = list->head;
    if (list->head) {
        list->head->prev = node;
    }
    list->head = node;
    list->count++;
    arena->non_empty_bitmap |= (1ULL << bin);
}

static inline void seglist_remove(Arena *arena, BlockHeader *hdr) {
    size_t sz = hdr_size(hdr);
    unsigned bin = size_to_free_bin(sz);
    FreeNode *node = hdr_to_freenode(hdr);
    SegList *list = &arena->bins[bin];

    if (node->prev) {
        node->prev->next = node->next;
    } else {
        list->head = node->next;
    }
    if (node->next) {
        node->next->prev = node->prev;
    }
    list->count--;
    if (list->head == NULL) {
        arena->non_empty_bitmap &= ~(1ULL << bin);
    }
}

static inline void write_free_tags(BlockHeader *hdr, size_t sz, uint32_t arena_id, bool prev_alloc) {
    uint64_t flags = prev_alloc ? FLAG_PREV_ALLOC : 0ULL;
    uint64_t tag = make_tag(sz, arena_id, flags);
    hdr->size_and_flags = tag;
    hdr_to_footer(hdr)->size_and_flags = tag;
}

static inline void set_next_prev_alloc(BlockHeader *hdr, bool alloc) {
    BlockHeader *next = hdr_next(hdr);
    if (alloc) {
        next->size_and_flags |= FLAG_PREV_ALLOC;
    } else {
        next->size_and_flags &= ~FLAG_PREV_ALLOC;
    }
}

/* ---------------- Chunk Management (Arena Locked) ---------------- */

static bool arena_new_chunk(Arena *arena) {
    bool is_sbrk = false;
    void *mem = os_vm_alloc_chunk(CHUNK_SIZE, &is_sbrk);
    if (!mem) {
        return false;
    }

    ChunkHeader *chunk = (ChunkHeader *)mem;
    chunk->prev = NULL;
    chunk->next = arena->chunks_head;
    if (arena->chunks_head) {
        arena->chunks_head->prev = chunk;
    }
    arena->chunks_head = chunk;
    arena->num_chunks++;

    chunk->chunk_size = CHUNK_SIZE;
    chunk->arena_id = arena->id;
    chunk->is_sbrk = is_sbrk ? 1U : 0U;
    chunk->free_bytes = CHUNK_SIZE - CHUNK_OVERHEAD;
    chunk->live_blocks = 0;
    chunk->_reserved = 0;

    /* 16-byte prologue sentinel at offset 56..72 */
    BlockHeader *pro_hdr = (BlockHeader *)((char *)mem + PROLOGUE_OFFSET);
    BlockFooter *pro_ftr = (BlockFooter *)((char *)mem + PROLOGUE_OFFSET + 8);
    uint64_t pro_tag = make_tag(16ULL, arena->id, FLAG_ALLOCATED | FLAG_PREV_ALLOC);
    pro_hdr->size_and_flags = pro_tag;
    pro_ftr->size_and_flags = pro_tag;

    /* Initial free block spanning FIRST_BLOCK_OFFSET .. CHUNK_SIZE - 8 */
    size_t usable = CHUNK_SIZE - CHUNK_OVERHEAD;
    BlockHeader *first = (BlockHeader *)((char *)mem + FIRST_BLOCK_OFFSET);
    write_free_tags(first, usable, arena->id, true);

    /* 8-byte epilogue sentinel at offset CHUNK_SIZE - 8 */
    BlockHeader *epi = (BlockHeader *)((char *)mem + CHUNK_SIZE - 8ULL);
    epi->size_and_flags = make_tag(0ULL, arena->id, FLAG_ALLOCATED);

    seglist_insert(arena, first);

    arena->free_bytes += usable;
    arena->mapped_bytes += CHUNK_SIZE;
    update_peak_mapped((int64_t)CHUNK_SIZE);
    return true;
}

static void arena_release_chunk(Arena *arena, ChunkHeader *chunk) {
    if (chunk->prev) {
        chunk->prev->next = chunk->next;
    } else {
        arena->chunks_head = chunk->next;
    }
    if (chunk->next) {
        chunk->next->prev = chunk->prev;
    }
    arena->num_chunks--;

    size_t usable = chunk->chunk_size - CHUNK_OVERHEAD;
    arena->free_bytes -= usable;
    arena->mapped_bytes -= chunk->chunk_size;
    update_peak_mapped(-(int64_t)chunk->chunk_size);

    os_vm_free_chunk(chunk, chunk->chunk_size, chunk->is_sbrk != 0);
}

/* ---------------- Central Arena Alloc & Coalescing Free ---------------- */

static BlockHeader *arena_find_best_fit(Arena *arena, size_t needed_size) {
    unsigned alloc_bin = size_to_alloc_bin(needed_size);

    /* Peek at the bin one step lower if its blocks can hold >= needed_size */
    if (alloc_bin > 0 && (arena->non_empty_bitmap & (1ULL << (alloc_bin - 1U)))) {
        FreeNode *cur = arena->bins[alloc_bin - 1U].head;
        for (int steps = 0; cur && steps < 8; steps++, cur = cur->next) {
            BlockHeader *cand = freenode_to_hdr(cur);
            if (hdr_size(cand) >= needed_size) {
                return cand;
            }
        }
    }

    uint64_t mask = arena->non_empty_bitmap & (~0ULL << alloc_bin);
    if (mask == 0) {
        return NULL;
    }
    unsigned bin = ctz64(mask);
    return freenode_to_hdr(arena->bins[bin].head);
}

static BlockHeader *arena_take_block_locked(Arena *arena, BlockHeader *hdr, size_t needed_size) {
    seglist_remove(arena, hdr);

    size_t total_sz = hdr_size(hdr);
    bool prev_alloc = hdr_is_prev_allocated(hdr);
    size_t rem_sz = total_sz - needed_size;

    if (rem_sz >= MIN_BLOCK_SIZE) {
        uint64_t alloc_flags = FLAG_ALLOCATED | (prev_alloc ? FLAG_PREV_ALLOC : 0ULL);
        hdr->size_and_flags = make_tag(needed_size, arena->id, alloc_flags);

        BlockHeader *rem = (BlockHeader *)((char *)hdr + needed_size);
        write_free_tags(rem, rem_sz, arena->id, true);
        set_next_prev_alloc(rem, false);
        seglist_insert(arena, rem);

        arena->split_count++;
        arena->free_bytes -= needed_size;
        arena->allocated_bytes += needed_size;
    } else {
        hdr->size_and_flags |= FLAG_ALLOCATED;
        set_next_prev_alloc(hdr, true);

        arena->free_bytes -= total_sz;
        arena->allocated_bytes += total_sz;
    }

    arena->central_allocs++;
    return hdr;
}

static void arena_free_locked(Arena *arena, BlockHeader *hdr);

static inline void arena_remote_free_push(Arena *arena, TCacheNode *node) {
    TCacheNode *old_head = atomic_load_explicit(&arena->remote_free_head, memory_order_relaxed);
    do {
        node->next = old_head;
    } while (!atomic_compare_exchange_weak_explicit(
                &arena->remote_free_head, &old_head, node,
                memory_order_release, memory_order_relaxed));
}

static void arena_drain_remote_frees_locked(Arena *arena, bool force) {
    if (!force && atomic_load_explicit(&arena->remote_free_head, memory_order_relaxed) == NULL) {
        return;
    }
    TCacheNode *list = atomic_exchange_explicit(&arena->remote_free_head, NULL, memory_order_acq_rel);
    while (list != NULL) {
        TCacheNode *next = list->next;
        arena_free_locked(arena, payload_to_hdr((void *)list));
        arena->remote_free_drains++;
        list = next;
    }
}

static void *arena_alloc_locked(Arena *arena, size_t needed_size) {
    arena_drain_remote_frees_locked(arena, false);
    BlockHeader *hdr = arena_find_best_fit(arena, needed_size);
    if (!hdr) {
        /* Force-drain any concurrent foreign frees before requesting a new OS chunk */
        arena_drain_remote_frees_locked(arena, true);
        hdr = arena_find_best_fit(arena, needed_size);
    }
    if (!hdr) {
        if (!arena_new_chunk(arena)) {
            return NULL;
        }
        hdr = arena_find_best_fit(arena, needed_size);
        if (!hdr) {
            return NULL;
        }
    }
    return hdr_to_payload(arena_take_block_locked(arena, hdr, needed_size));
}

static void arena_free_locked(Arena *arena, BlockHeader *hdr) {
    size_t orig_sz = hdr_size(hdr);
    arena->allocated_bytes -= orig_sz;
    arena->free_bytes += orig_sz;
    arena->central_frees++;

    size_t final_sz = orig_sz;
    BlockHeader *final_hdr = hdr;
    bool prev_alloc = hdr_is_prev_allocated(hdr);

    /* Backward coalescing with physically preceding free block */
    if (!prev_alloc) {
        BlockHeader *prev_hdr = hdr_prev_free(hdr);
        seglist_remove(arena, prev_hdr);
        final_sz += hdr_size(prev_hdr);
        final_hdr = prev_hdr;
        prev_alloc = hdr_is_prev_allocated(prev_hdr);
        arena->coalesce_count++;
    }

    /* Forward coalescing with physically next free block */
    BlockHeader *next_hdr = hdr_next(hdr);
    if (!hdr_is_allocated(next_hdr)) {
        seglist_remove(arena, next_hdr);
        final_sz += hdr_size(next_hdr);
        arena->coalesce_count++;
    }

    size_t usable_chunk = CHUNK_SIZE - CHUNK_OVERHEAD;
    if (final_sz == usable_chunk && arena->num_chunks > 1) {
        ChunkHeader *chunk = (ChunkHeader *)((char *)final_hdr - FIRST_BLOCK_OFFSET);
        if (!chunk->is_sbrk) {
            arena_release_chunk(arena, chunk);
            return;
        }
    }

    write_free_tags(final_hdr, final_sz, arena->id, prev_alloc);
    set_next_prev_alloc(final_hdr, false);
    seglist_insert(arena, final_hdr);
}

/* ---------------- ThreadCache & Runtime Bootstrap ---------------- */

static void alloc_fork_prepare(void) {
    os_lock_acquire(&g_tcache_pool_lock);
    for (uint32_t i = 0; i < NUM_ARENAS; i++) {
        os_lock_acquire(&g_arenas[i].lock);
    }
}

static void alloc_fork_parent(void) {
    for (int i = (int)NUM_ARENAS - 1; i >= 0; i--) {
        os_lock_release(&g_arenas[i].lock);
    }
    os_lock_release(&g_tcache_pool_lock);
}

static void alloc_fork_child(void) {
    for (int i = (int)NUM_ARENAS - 1; i >= 0; i--) {
        os_lock_init(&g_arenas[i].lock);
    }
    os_lock_init(&g_tcache_pool_lock);
}

static void tcache_flush_bin_to_central(ThreadCache *tc, unsigned bin, uint16_t flush_count) {
    ThreadBin *tb = &tc->bins[bin];
    if (tb->count == 0 || flush_count == 0) {
        return;
    }

    /* All cached blocks in tc strictly belong to tc->home_arena_id */
    Arena *arena = &g_arenas[tc->home_arena_id];
    uint16_t flushed = 0;

    os_lock_acquire(&arena->lock);
    while (tb->head && flushed < flush_count) {
        TCacheNode *node = tb->head;
        tb->head = node->next;
        tb->count--;
        flushed++;

        BlockHeader *hdr = payload_to_hdr((void *)node);
        tc->cached_bytes -= hdr_size(hdr);
        arena_free_locked(arena, hdr);
    }
    os_lock_release(&arena->lock);
    tc->tcache_flushes++;
}

static void tcache_flush_all_bins(ThreadCache *tc) {
    for (unsigned b = 0; b < TCACHE_NUM_BINS; b++) {
        if (tc->bins[b].count > 0) {
            tcache_flush_bin_to_central(tc, b, tc->bins[b].count);
        }
    }
}

static void tcache_thread_destructor(void *arg) {
    ThreadCache *tc = (ThreadCache *)arg;
    if (!tc) {
        return;
    }

    /* Prevent re-creating a tcache if another TLS destructor calls malloc/free */
    tls_tcache = TLS_TCACHE_DESTROYED;

    tcache_flush_all_bins(tc);

    os_lock_acquire(&g_tcache_pool_lock);
    g_exited_alloc_calls += tc->alloc_calls;
    g_exited_free_calls += tc->free_calls;
    g_exited_tcache_hits += tc->tcache_hits;
    g_exited_tcache_misses += tc->tcache_misses;
    g_exited_tcache_flushes += tc->tcache_flushes;

    /* Unlink from active list */
    if (tc->prev) {
        tc->prev->next = tc->next;
    } else {
        g_tcache_active_head = tc->next;
    }
    if (tc->next) {
        tc->next->prev = tc->prev;
    }

    memset(tc, 0, sizeof(*tc));
    tc->next = g_tcache_free_list;
    g_tcache_free_list = tc;
    os_lock_release(&g_tcache_pool_lock);
}

static void ensure_runtime_init(void) {
    if (atomic_load_explicit(&g_runtime_init_done, memory_order_acquire)) {
        return;
    }
    os_lock_acquire(&g_runtime_init_lock);
    if (!atomic_load_explicit(&g_runtime_init_done, memory_order_relaxed)) {
        os_tls_init_key(tcache_thread_destructor);
        os_register_atfork(alloc_fork_prepare, alloc_fork_parent, alloc_fork_child);
        atomic_store_explicit(&g_runtime_init_done, true, memory_order_release);
    }
    os_lock_release(&g_runtime_init_lock);
}

static void init_tcache_bins(ThreadCache *tc) {
    for (unsigned b = 0; b < TCACHE_NUM_BINS; b++) {
        tc->bins[b].head = NULL;
        tc->bins[b].count = 0;
        if (b < 15U) {
            tc->bins[b].batch_count = 32U;
            tc->bins[b].max_count = 64U;
        } else if (b < 23U) {
            tc->bins[b].batch_count = 16U;
            tc->bins[b].max_count = 32U;
        } else {
            tc->bins[b].batch_count = 8U;
            tc->bins[b].max_count = 16U;
        }
    }
}

static ThreadCache *tcache_get_or_create(void) {
    ThreadCache *cur = tls_tcache;
    if (tls_tcache_active(cur)) {
        return cur;
    }
    if (cur != TLS_TCACHE_UNINIT) {
        /* Either re-entrant init or thread exiting */
        return NULL;
    }

    tls_tcache = TLS_TCACHE_INIT; /* Re-entrancy guard during key_create / setspecific */
    ensure_runtime_init();

    os_lock_acquire(&g_tcache_pool_lock);
    if (!g_tcache_free_list) {
        size_t page_sz = os_page_size();
        size_t slab_sz = align_up(sizeof(ThreadCache) * 8ULL, page_sz);
        void *slab = os_vm_alloc_direct(slab_sz);
        if (slab) {
            update_peak_mapped((int64_t)slab_sz);
            size_t slot_sz = align_up(sizeof(ThreadCache), 64ULL);
            size_t nslots = slab_sz / slot_sz;
            for (size_t i = 0; i < nslots; i++) {
                ThreadCache *slot = (ThreadCache *)((char *)slab + i * slot_sz);
                memset(slot, 0, sizeof(*slot));
                slot->next = g_tcache_free_list;
                g_tcache_free_list = slot;
            }
        }
    }

    ThreadCache *tc = g_tcache_free_list;
    if (tc) {
        g_tcache_free_list = tc->next;
        memset(tc, 0, sizeof(*tc));
        tc->home_arena_id = atomic_fetch_add_explicit(&g_next_tid, 1U, memory_order_relaxed) & (NUM_ARENAS - 1U);
        tc->active = 1;
        init_tcache_bins(tc);

        tc->prev = NULL;
        tc->next = g_tcache_active_head;
        if (g_tcache_active_head) {
            g_tcache_active_head->prev = tc;
        }
        g_tcache_active_head = tc;
    }
    os_lock_release(&g_tcache_pool_lock);

    if (!tc) {
        tls_tcache = TLS_TCACHE_UNINIT;
        return NULL;
    }

    os_tls_set_value(tc);
    tls_tcache = tc;
    return tc;
}

static void *tcache_refill_and_alloc(ThreadCache *tc, unsigned bin) {
    size_t class_sz = g_class_sizes[bin];
    Arena *arena = &g_arenas[tc->home_arena_id];
    ThreadBin *tb = &tc->bins[bin];

    os_lock_acquire(&arena->lock);

    /* First block is required (allocates new OS chunk if arena is empty) */
    void *first_ptr = arena_alloc_locked(arena, class_sz);
    if (!first_ptr) {
        os_lock_release(&arena->lock);
        return NULL;
    }

    /* Opportunistically batch-fetch up to batch_count - 1 more blocks without new chunks */
    uint16_t want = (tb->batch_count > 1U) ? (uint16_t)(tb->batch_count - 1U) : 0U;
    for (uint16_t i = 0; i < want; i++) {
        BlockHeader *cand = arena_find_best_fit(arena, class_sz);
        if (!cand) {
            break;
        }
        BlockHeader *taken = arena_take_block_locked(arena, cand, class_sz);
        void *payload = hdr_to_payload(taken);
        TCacheNode *node = (TCacheNode *)payload;
        node->next = tb->head;
        tb->head = node;
        tb->count++;
        tc->cached_bytes += hdr_size(taken);
    }

    os_lock_release(&arena->lock);
    return first_ptr;
}

/* ---------------- Direct OS mmap Allocations ---------------- */

static void *direct_mmap_alloc(size_t user_size, size_t alignment) {
    if (alignment < ALLOC_ALIGNMENT) {
        alignment = ALLOC_ALIGNMENT;
    }
    size_t page_sz = os_page_size();
    size_t header_space = sizeof(DirectMmapMeta) + BLOCK_HEADER_SIZE;

    /* Over-allocate by (alignment - page_sz) if alignment exceeds OS page size */
    size_t align_pad = (alignment > page_sz) ? (alignment - page_sz) : 0ULL;
    size_t total_needed = align_up(header_space, alignment) + user_size + align_pad;
    size_t mmap_sz = align_up(total_needed, page_sz);

    void *base = os_vm_alloc_direct(mmap_sz);
    if (!base) {
        errno = ENOMEM;
        return NULL;
    }

    uintptr_t min_user = (uintptr_t)base + header_space;
    uintptr_t aligned_user = (min_user + alignment - 1ULL) & ~(uintptr_t)(alignment - 1ULL);
    void *user_ptr = (void *)aligned_user;

    BlockHeader *hdr = payload_to_hdr(user_ptr);
    hdr->size_and_flags = make_tag(0ULL, 0U, FLAG_ALLOCATED | FLAG_DIRECT_MMAP);

    DirectMmapMeta *meta = (DirectMmapMeta *)((char *)hdr - sizeof(DirectMmapMeta));
    meta->mmap_base = base;
    meta->mmap_size = mmap_sz;
    meta->usable_size = (size_t)((uintptr_t)base + mmap_sz - aligned_user);
    meta->_pad = 0;

    atomic_fetch_add_explicit(&g_direct_mmap_allocs, 1ULL, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_active_direct_mmaps, 1ULL, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_direct_mmap_live_bytes, meta->usable_size, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_direct_mmap_mapped_bytes, mmap_sz, memory_order_relaxed);
    update_peak_mapped((int64_t)mmap_sz);

    return user_ptr;
}

static void direct_mmap_free(BlockHeader *hdr) {
    DirectMmapMeta *meta = (DirectMmapMeta *)((char *)hdr - sizeof(DirectMmapMeta));
    void  *base = meta->mmap_base;
    size_t mmap_sz = meta->mmap_size;
    size_t usable = meta->usable_size;

    atomic_fetch_add_explicit(&g_direct_mmap_frees, 1ULL, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_active_direct_mmaps, 1ULL, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_direct_mmap_live_bytes, usable, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_direct_mmap_mapped_bytes, mmap_sz, memory_order_relaxed);
    update_peak_mapped(-(int64_t)mmap_sz);

    os_vm_free_direct(base, mmap_sz);
}

/* ---------------- Public Allocator API ---------------- */

void *my_malloc(size_t size) {
    /* Ultra-fast inline path for tiny/small allocations (<= 248 B -> exact bins 0..14) */
    ThreadCache *tc = tls_tcache;
    if (__builtin_expect(size <= 248ULL && tls_tcache_active(tc), 1)) {
        unsigned bin = (size <= 24ULL) ? 0U : (unsigned)((size - 9ULL) >> 4);
        ThreadBin *tb = &tc->bins[bin];
        tc->alloc_calls++;
        TCacheNode *node = tb->head;
        if (__builtin_expect(node != NULL, 1)) {
            tb->head = node->next;
            tb->count--;
            /* Bins 0..13 have exact block size (32 + bin * 16); skip header read */
            tc->cached_bytes -= (bin < 14U) ? (32ULL + ((size_t)bin << 4))
                                            : hdr_size(payload_to_hdr((void *)node));
            tc->tcache_hits++;
            return (void *)node;
        }
        tc->tcache_misses++;
        void *ptr = tcache_refill_and_alloc(tc, bin);
        if (!ptr) {
            errno = ENOMEM;
        }
        return ptr;
    }

    if (size == 0) {
        size = 1;
    }

    if (size > SIZE_MAX - BLOCK_HEADER_SIZE - ALLOC_ALIGNMENT) {
        errno = ENOMEM;
        return NULL;
    }

    size_t needed = align_up(size + BLOCK_HEADER_SIZE, ALLOC_ALIGNMENT);
    if (needed < MIN_BLOCK_SIZE) {
        needed = MIN_BLOCK_SIZE;
    }

    if (needed > LARGE_THRESHOLD) {
        return direct_mmap_alloc(size, ALLOC_ALIGNMENT);
    }

    if (!tls_tcache_active(tc)) {
        tc = tcache_get_or_create();
    }
    if (needed <= TCACHE_MAX_BLOCK_SIZE && tc != NULL) {
        tc->alloc_calls++;
        unsigned bin = size_to_alloc_bin(needed);
        ThreadBin *tb = &tc->bins[bin];
        if (tb->head != NULL) {
            TCacheNode *node = tb->head;
            tb->head = node->next;
            tb->count--;
            tc->cached_bytes -= (bin < 14U) ? (32ULL + ((size_t)bin << 4))
                                            : hdr_size(payload_to_hdr((void *)node));
            tc->tcache_hits++;
            return (void *)node;
        }
        tc->tcache_misses++;
        void *ptr = tcache_refill_and_alloc(tc, bin);
        if (!ptr) {
            errno = ENOMEM;
        }
        return ptr;
    }

    uint32_t aid = tc ? tc->home_arena_id : 0U;
    if (tc) {
        tc->alloc_calls++;
    } else {
        atomic_fetch_add_explicit(&g_uncached_alloc_calls, 1ULL, memory_order_relaxed);
    }
    Arena *arena = &g_arenas[aid];
    os_lock_acquire(&arena->lock);
    void *ptr = arena_alloc_locked(arena, needed);
    os_lock_release(&arena->lock);
    if (!ptr) {
        errno = ENOMEM;
    }
    return ptr;
}

void my_free(void *ptr) {
    if (__builtin_expect(ptr == NULL, 0)) {
        return;
    }

    BlockHeader *hdr = payload_to_hdr(ptr);
    uint64_t tag = hdr->size_and_flags;
    if (__builtin_expect((tag & (MAGIC_MASK | FLAG_DIRECT_MMAP)) != MAGIC_TAG, 0)) {
        if ((tag & MAGIC_MASK) != MAGIC_TAG) {
            return;
        }
        direct_mmap_free(hdr);
        return;
    }

    size_t sz = (size_t)(tag & SIZE_MASK);
    uint32_t aid = (uint32_t)((tag & ARENA_MASK) >> ARENA_SHIFT);
    ThreadCache *raw_tc = tls_tcache;
    ThreadCache *tc = __builtin_expect(tls_tcache_active(raw_tc), 1) ? raw_tc : NULL;

    /* Fast path: local-arena small free stays lock-free inside calling thread's ThreadCache */
    if (__builtin_expect(tc != NULL && aid == tc->home_arena_id && sz <= TCACHE_MAX_BLOCK_SIZE, 1)) {
        tc->free_calls++;
        unsigned bin = __builtin_expect(sz < 256ULL, 1)
                       ? (unsigned)((sz - MIN_BLOCK_SIZE) >> 4)
                       : size_to_free_bin(sz);
        ThreadBin *tb = &tc->bins[bin];

        TCacheNode *node = (TCacheNode *)ptr;
        node->next = tb->head;
        tb->head = node;
        tb->count++;
        tc->cached_bytes += sz;

        if (__builtin_expect(tb->count > tb->max_count, 0)) {
            tcache_flush_bin_to_central(tc, bin, tb->batch_count);
        }
        return;
    }

    if (tc) {
        tc->free_calls++;
    } else {
        atomic_fetch_add_explicit(&g_uncached_free_calls, 1ULL, memory_order_relaxed);
    }

    if (tc != NULL && aid == tc->home_arena_id) {
        Arena *arena = &g_arenas[aid];
        os_lock_acquire(&arena->lock);
        arena_free_locked(arena, hdr);
        os_lock_release(&arena->lock);
        return;
    }

    /* Foreign-thread free: push onto owning arena's lock-free MPSC stack */
    arena_remote_free_push(&g_arenas[aid], (TCacheNode *)ptr);
}

void *my_calloc(size_t nmemb, size_t size) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = my_malloc(total);
    if (!ptr) {
        return NULL;
    }
    /* Direct-mmap pages from OS are already zero-initialized */
    BlockHeader *hdr = payload_to_hdr(ptr);
    if (!hdr_is_direct_mmap(hdr)) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void *my_realloc(void *ptr, size_t size) {
    if (!ptr) {
        return my_malloc(size);
    }
    if (size == 0) {
        my_free(ptr);
        return NULL;
    }

    BlockHeader *hdr = payload_to_hdr(ptr);
    if (!hdr_valid_magic(hdr)) {
        errno = EINVAL;
        return NULL;
    }

    size_t old_usable = my_malloc_usable_size(ptr);

    if (hdr_is_direct_mmap(hdr)) {
        if (size <= old_usable && size >= (old_usable >> 1)) {
            return ptr;
        }
        void *new_ptr = my_malloc(size);
        if (!new_ptr) {
            return NULL;
        }
        size_t copy_sz = (size < old_usable) ? size : old_usable;
        memcpy(new_ptr, ptr, copy_sz);
        my_free(ptr);
        return new_ptr;
    }

    if (size <= old_usable) {
        /* Avoid copy overhead when shrinking moderately */
        return ptr;
    }

    size_t needed = align_up(size + BLOCK_HEADER_SIZE, ALLOC_ALIGNMENT);
    if (needed < MIN_BLOCK_SIZE) {
        needed = MIN_BLOCK_SIZE;
    }

    /* Attempt in-place expansion by coalescing with physically next free block */
    if (needed <= LARGE_THRESHOLD) {
        uint32_t aid = hdr_arena(hdr);
        Arena *arena = &g_arenas[aid];
        os_lock_acquire(&arena->lock);

        size_t cur_sz = hdr_size(hdr);
        BlockHeader *next_hdr = hdr_next(hdr);
        if (!hdr_is_allocated(next_hdr) && (cur_sz + hdr_size(next_hdr)) >= needed) {
            size_t next_sz = hdr_size(next_hdr);
            seglist_remove(arena, next_hdr);
            arena->coalesce_count++;

            size_t combined_sz = cur_sz + next_sz;
            size_t rem_sz = combined_sz - needed;
            bool prev_alloc = hdr_is_prev_allocated(hdr);

            if (rem_sz >= MIN_BLOCK_SIZE) {
                uint64_t flags = FLAG_ALLOCATED | (prev_alloc ? FLAG_PREV_ALLOC : 0ULL);
                hdr->size_and_flags = make_tag(needed, aid, flags);

                BlockHeader *rem = (BlockHeader *)((char *)hdr + needed);
                write_free_tags(rem, rem_sz, aid, true);
                set_next_prev_alloc(rem, false);
                seglist_insert(arena, rem);

                size_t delta = needed - cur_sz;
                arena->free_bytes -= delta;
                arena->allocated_bytes += delta;
                arena->split_count++;
            } else {
                uint64_t flags = FLAG_ALLOCATED | (prev_alloc ? FLAG_PREV_ALLOC : 0ULL);
                hdr->size_and_flags = make_tag(combined_sz, aid, flags);
                set_next_prev_alloc(hdr, true);

                arena->free_bytes -= next_sz;
                arena->allocated_bytes += next_sz;
            }

            os_lock_release(&arena->lock);
            return ptr;
        }
        os_lock_release(&arena->lock);
    }

    void *new_ptr = my_malloc(size);
    if (!new_ptr) {
        return NULL;
    }
    memcpy(new_ptr, ptr, old_usable);
    my_free(ptr);
    return new_ptr;
}

void *my_reallocarray(void *ptr, size_t nmemb, size_t size) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    return my_realloc(ptr, nmemb * size);
}

int my_posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr) {
        return EINVAL;
    }
    if (alignment < sizeof(void *) || (alignment & (alignment - 1ULL)) != 0) {
        return EINVAL;
    }
    if (alignment <= ALLOC_ALIGNMENT) {
        void *p = my_malloc(size);
        if (!p) {
            return ENOMEM;
        }
        *memptr = p;
        return 0;
    }
    void *p = direct_mmap_alloc(size == 0 ? 1ULL : size, alignment);
    if (!p) {
        return ENOMEM;
    }
    *memptr = p;
    return 0;
}

void *my_aligned_alloc(size_t alignment, size_t size) {
    if (alignment == 0 || (alignment & (alignment - 1ULL)) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (alignment <= ALLOC_ALIGNMENT) {
        return my_malloc(size);
    }
    return direct_mmap_alloc(size == 0 ? 1ULL : size, alignment);
}

size_t my_malloc_usable_size(void *ptr) {
    if (!ptr) {
        return 0;
    }
    BlockHeader *hdr = payload_to_hdr(ptr);
    if (!hdr_valid_magic(hdr)) {
        return 0;
    }
    if (hdr_is_direct_mmap(hdr)) {
        DirectMmapMeta *meta = (DirectMmapMeta *)((char *)hdr - sizeof(DirectMmapMeta));
        return meta->usable_size;
    }
    return hdr_size(hdr) - BLOCK_HEADER_SIZE;
}

/* ---------------- Maintenance, Telemetry & Verification ---------------- */

void my_alloc_flush_tcache(void) {
    ThreadCache *tc = tls_tcache;
    if (tls_tcache_active(tc)) {
        tcache_flush_all_bins(tc);
    }
    for (uint32_t i = 0; i < NUM_ARENAS; i++) {
        Arena *arena = &g_arenas[i];
        os_lock_acquire(&arena->lock);
        arena_drain_remote_frees_locked(arena, true);
        os_lock_release(&arena->lock);
    }
}

void my_alloc_get_stats(MyAllocStats *out_stats) {
    if (!out_stats) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));

    uint64_t tcache_cached_bytes = 0;

    os_lock_acquire(&g_tcache_pool_lock);
    out_stats->total_alloc_calls = g_exited_alloc_calls;
    out_stats->total_free_calls = g_exited_free_calls;
    out_stats->tcache_hits = g_exited_tcache_hits;
    out_stats->tcache_misses = g_exited_tcache_misses;
    out_stats->tcache_flushes = g_exited_tcache_flushes;

    for (ThreadCache *tc = g_tcache_active_head; tc != NULL; tc = tc->next) {
        out_stats->total_alloc_calls += tc->alloc_calls;
        out_stats->total_free_calls += tc->free_calls;
        out_stats->tcache_hits += tc->tcache_hits;
        out_stats->tcache_misses += tc->tcache_misses;
        out_stats->tcache_flushes += tc->tcache_flushes;
        tcache_cached_bytes += tc->cached_bytes;
    }
    os_lock_release(&g_tcache_pool_lock);

    uint64_t arena_alloc_bytes = 0;
    for (uint32_t i = 0; i < NUM_ARENAS; i++) {
        Arena *arena = &g_arenas[i];
        os_lock_acquire(&arena->lock);
        arena_drain_remote_frees_locked(arena, true);
        out_stats->central_allocs += arena->central_allocs;
        out_stats->central_frees += arena->central_frees;
        out_stats->split_count += arena->split_count;
        out_stats->coalesce_count += arena->coalesce_count;
        out_stats->free_bytes_in_chunks += arena->free_bytes;
        out_stats->active_chunks += arena->num_chunks;
        arena_alloc_bytes += arena->allocated_bytes;

        if (arena->non_empty_bitmap != 0) {
            unsigned top_bin = bsr64(arena->non_empty_bitmap);
            for (FreeNode *n = arena->bins[top_bin].head; n != NULL; n = n->next) {
                size_t bsz = hdr_size(freenode_to_hdr(n));
                if (bsz > out_stats->largest_free_block) {
                    out_stats->largest_free_block = bsz;
                }
            }
        }
        os_lock_release(&arena->lock);
    }

    uint64_t dm_allocs = atomic_load_explicit(&g_direct_mmap_allocs, memory_order_relaxed);
    uint64_t dm_frees = atomic_load_explicit(&g_direct_mmap_frees, memory_order_relaxed);
    uint64_t dm_live = atomic_load_explicit(&g_direct_mmap_live_bytes, memory_order_relaxed);
    uint64_t dm_active = atomic_load_explicit(&g_active_direct_mmaps, memory_order_relaxed);

    out_stats->direct_mmap_allocs = dm_allocs;
    out_stats->direct_mmap_frees = dm_frees;
    out_stats->active_direct_mmaps = dm_active;
    out_stats->total_alloc_calls += dm_allocs + atomic_load_explicit(&g_uncached_alloc_calls, memory_order_relaxed);
    out_stats->total_free_calls += dm_frees + atomic_load_explicit(&g_uncached_free_calls, memory_order_relaxed);

    if (arena_alloc_bytes >= tcache_cached_bytes) {
        out_stats->allocated_bytes_live = (arena_alloc_bytes - tcache_cached_bytes) + dm_live;
    } else {
        out_stats->allocated_bytes_live = dm_live;
    }

    out_stats->os_mapped_bytes = atomic_load_explicit(&g_os_mapped_bytes, memory_order_relaxed);
    out_stats->peak_os_mapped_bytes = atomic_load_explicit(&g_peak_os_mapped_bytes, memory_order_relaxed);
}

void my_alloc_print_stats(void) {
    MyAllocStats st;
    my_alloc_get_stats(&st);

    const char *hdr_line = "\n=== Custom Memory Allocator Stats ===\n";
    os_write_stderr(hdr_line, strlen(hdr_line));
    os_print_u64("  total_alloc_calls     : ", st.total_alloc_calls, "\n");
    os_print_u64("  total_free_calls      : ", st.total_free_calls, "\n");
    os_print_u64("  tcache_hits           : ", st.tcache_hits, "\n");
    os_print_u64("  tcache_misses         : ", st.tcache_misses, "\n");
    os_print_u64("  tcache_flushes        : ", st.tcache_flushes, "\n");
    os_print_u64("  central_allocs        : ", st.central_allocs, "\n");
    os_print_u64("  central_frees         : ", st.central_frees, "\n");
    os_print_u64("  direct_mmap_allocs    : ", st.direct_mmap_allocs, "\n");
    os_print_u64("  split_count           : ", st.split_count, "\n");
    os_print_u64("  coalesce_count        : ", st.coalesce_count, "\n");
    os_print_u64("  allocated_bytes_live  : ", st.allocated_bytes_live, "\n");
    os_print_u64("  free_bytes_in_chunks  : ", st.free_bytes_in_chunks, "\n");
    os_print_u64("  largest_free_block    : ", st.largest_free_block, "\n");
    os_print_u64("  os_mapped_bytes       : ", st.os_mapped_bytes, "\n");
    os_print_u64("  peak_os_mapped_bytes  : ", st.peak_os_mapped_bytes, "\n");
    os_print_u64("  active_chunks         : ", st.active_chunks, "\n");
}

int my_alloc_verify_heap(void) {
    for (uint32_t i = 0; i < NUM_ARENAS; i++) {
        Arena *arena = &g_arenas[i];
        os_lock_acquire(&arena->lock);
        arena_drain_remote_frees_locked(arena, true);

        size_t chunk_count = 0;
        uint64_t walked_free_blocks = 0;
        uint64_t walked_free_bytes = 0;
        uint64_t walked_alloc_bytes = 0;

        for (ChunkHeader *c = arena->chunks_head; c != NULL; c = c->next) {
            chunk_count++;
            if (c->arena_id != arena->id) {
                os_lock_release(&arena->lock);
                return 1;
            }

            BlockHeader *pro = (BlockHeader *)((char *)c + PROLOGUE_OFFSET);
            if (!hdr_valid_magic(pro) || hdr_size(pro) != 16ULL || !hdr_is_allocated(pro)) {
                os_lock_release(&arena->lock);
                return 2;
            }

            BlockHeader *cur = (BlockHeader *)((char *)c + FIRST_BLOCK_OFFSET);
            bool expected_prev_alloc = true;
            char *epi_addr = (char *)c + c->chunk_size - 8ULL;

            while ((char *)cur < epi_addr) {
                if (!hdr_valid_magic(cur) || hdr_arena(cur) != arena->id) {
                    os_lock_release(&arena->lock);
                    return 3;
                }
                size_t sz = hdr_size(cur);
                if (sz < MIN_BLOCK_SIZE || (sz & (ALLOC_ALIGNMENT - 1ULL)) != 0) {
                    os_lock_release(&arena->lock);
                    return 4;
                }
                if (hdr_is_prev_allocated(cur) != expected_prev_alloc) {
                    os_lock_release(&arena->lock);
                    return 5;
                }

                bool is_alloc = hdr_is_allocated(cur);
                if (!is_alloc) {
                    if (!expected_prev_alloc) {
                        /* Adjacent free blocks failed to coalesce! */
                        os_lock_release(&arena->lock);
                        return 6;
                    }
                    BlockFooter *ftr = hdr_to_footer(cur);
                    if (ftr->size_and_flags != cur->size_and_flags) {
                        os_lock_release(&arena->lock);
                        return 7;
                    }
                    walked_free_blocks++;
                    walked_free_bytes += sz;
                } else {
                    walked_alloc_bytes += sz;
                }

                expected_prev_alloc = is_alloc;
                cur = hdr_next(cur);
            }

            if ((char *)cur != epi_addr) {
                os_lock_release(&arena->lock);
                return 8;
            }
            if (!hdr_valid_magic(cur) || hdr_size(cur) != 0 || !hdr_is_allocated(cur) ||
                hdr_is_prev_allocated(cur) != expected_prev_alloc) {
                os_lock_release(&arena->lock);
                return 9;
            }
        }

        if (chunk_count != arena->num_chunks ||
            walked_free_bytes != arena->free_bytes ||
            walked_alloc_bytes != arena->allocated_bytes) {
            os_lock_release(&arena->lock);
            return 10;
        }

        uint64_t bin_free_blocks = 0;
        for (unsigned b = 0; b < NUM_BINS; b++) {
            bool bit_set = ((arena->non_empty_bitmap & (1ULL << b)) != 0);
            bool has_head = (arena->bins[b].head != NULL);
            if (bit_set != has_head) {
                os_lock_release(&arena->lock);
                return 11;
            }

            size_t cnt = 0;
            FreeNode *prev = NULL;
            for (FreeNode *n = arena->bins[b].head; n != NULL; prev = n, n = n->next) {
                if (n->prev != prev) {
                    os_lock_release(&arena->lock);
                    return 12;
                }
                BlockHeader *bh = freenode_to_hdr(n);
                if (!hdr_valid_magic(bh) || hdr_is_allocated(bh) || hdr_arena(bh) != arena->id) {
                    os_lock_release(&arena->lock);
                    return 13;
                }
                if (size_to_free_bin(hdr_size(bh)) != b) {
                    os_lock_release(&arena->lock);
                    return 14;
                }
                cnt++;
                bin_free_blocks++;
            }
            if (cnt != arena->bins[b].count) {
                os_lock_release(&arena->lock);
                return 15;
            }
        }

        if (bin_free_blocks != walked_free_blocks) {
            os_lock_release(&arena->lock);
            return 16;
        }

        os_lock_release(&arena->lock);
    }
    return 0;
}
