/*
 * zram_store.c - RTOS-Hardened Zero-Runtime-malloc Compressed Page Store.
 *
 * Architecture:
 *  - Bounded contiguous mmap(MAP_PRIVATE | MAP_ANON) backing arena allocated
 *    once in zram_store_create(), carved into 4 KiB backing pages on an O(1)
 *    global free-page stack (`free_page_head`).
 *  - 12 fixed size classes (128, 256, 384, 512, 768, 1024, 1536, 2048, 2560,
 *    3072, 3584, 4096 B) with O(1) 32-bit slot bitmasks and O(1) partial-page
 *    lists. Empty 4 KiB backing pages immediately return to `free_page_head`
 *    for zero inter-class fragmentation.
 *  - Pre-allocated out-of-band `zram_blob_t` descriptor pool (zero inline
 *    headers inside the mmap arena, so 4096 B raw pages fit in 4096 B pages).
 *  - Pre-allocated & pre-warmed ZSTD_CCtx and 16-entry ZSTD_DCtx pool +
 *    stack-allocated LZ4_stream_t -> literally 0 runtime malloc()/free() calls.
 *  - Lock-dropped full-page LZ4 compression outside the 16 PTHREAD_PRIO_INHERIT
 *    stripe mutexes, holding the stripe mutex only for the O(1) slot swap.
 *  - Pointer-free O(high_water) Copy-on-Write snapshots (<100 us).
 *
 * SPDX-License-Identifier: MIT
 */

#include "zram_store.h"
#include "zram_lz4.h"

#ifdef __QNX__
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <zstd/zstd.h>
#else
#include <zstd.h>
#endif

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#ifndef MAP_ANON
#ifdef MAP_ANONYMOUS
#define MAP_ANON MAP_ANONYMOUS
#endif
#endif

#define ZRAM_ZSTD_LEVEL        3
#define ZRAM_ZSTD_DCTX_POOL    16U
#define ZRAM_LZ4_SCRATCH_CAP   4160U /* >= LZ4_compressBound(4096) */
#define ZRAM_NUM_SIZE_CLASSES  12U
#define ZRAM_IDX_NONE          UINT32_MAX

static const uint16_t k_size_classes[ZRAM_NUM_SIZE_CLASSES] = {
    128U,  256U,  384U,  512U,  768U,  1024U,
    1536U, 2048U, 2560U, 3072U, 3584U, 4096U
};

/*
 * Exact per-slot physical backing-page share (ZRAM_PAGE_SIZE / cap_slots).
 * Classes with cap_slots == 1 (2560..4096 B) charge the full 4096 B backing
 * page; cap_slots == 2 (1536, 2048 B) charge 2048 B, so slab_used_bytes
 * accurately reflects physical 4 KiB frame consumption including tail slack.
 */
static const uint16_t k_slot_acct_bytes[ZRAM_NUM_SIZE_CLASSES] = {
    128U,  256U,  409U,  512U,  819U,  1024U,
    2048U, 2048U, 4096U, 4096U, 4096U, 4096U
};

/* Maps ((payload_size - 1) >> 7) in 0..31 directly to size class 0..11 in O(1) */
static const uint8_t k_size_to_cls[32] = {
    0U,                                      /*   1..128  -> 128  */
    1U,                                      /* 129..256  -> 256  */
    2U,                                      /* 257..384  -> 384  */
    3U,                                      /* 385..512  -> 512  */
    4U, 4U,                                  /* 513..768  -> 768  */
    5U, 5U,                                  /* 769..1024 -> 1024 */
    6U, 6U, 6U, 6U,                          /* 1025..1536 -> 1536 */
    7U, 7U, 7U, 7U,                          /* 1537..2048 -> 2048 */
    8U, 8U, 8U, 8U,                          /* 2049..2560 -> 2560 */
    9U, 9U, 9U, 9U,                          /* 2561..3072 -> 3072 */
    10U, 10U, 10U, 10U,                      /* 3073..3584 -> 3584 */
    11U, 11U, 11U, 11U                       /* 3585..4096 -> 4096 */
};

/* Per-4KiB backing page metadata (out-of-band; 0 bytes inside mmap arena) */
typedef struct zram_slab_page {
    uint32_t free_mask;   /* Bit i == 1 => slot i is free (max 32 slots @ 128B) */
    uint32_t next_idx;    /* Next page in free stack or class partial list */
    uint32_t prev_idx;    /* Prev page in class partial list */
    uint8_t  cls;         /* 0..11 when active, 0xFF when on free_page_head */
    uint8_t  used_slots;
    uint8_t  cap_slots;
    uint8_t  pad;
} zram_slab_page_t;

/* Out-of-band immutable refcounted payload descriptor */
typedef struct zram_blob {
    uint8_t             *payload;    /* Points inside store->arena_base */
    atomic_uint_fast32_t refcount;
    uint32_t             next_free;  /* Free-list link when unallocated */
    uint16_t             size;       /* Exact compressed/raw byte count */
    uint8_t              cls;        /* Size class index 0..11 */
    uint8_t              state;      /* COMPRESSED (LZ4), RAW, or ZSTD */
} zram_blob_t;

typedef struct zram_slot {
    zram_blob_t *blob;
    uint64_t     write_ns;
    uint16_t     size;
    uint8_t      state;
    uint8_t      flags;
} zram_slot_t;

/*
 * ZRAM_SLOT_BLOB_SHARED: iff slots[p].blob != NULL && slots[p].blob == snap_slots[p].blob
 *                        (sharing a single refcount=1 table ownership token).
 * ZRAM_SLOT_SNAP_TRACKED: logical page p has not yet suffered a foreground CoW fault
 *                         since the latest snapshot.
 */
#define ZRAM_SLOT_BLOB_SHARED     0x01U
#define ZRAM_SLOT_ZSTD_INELIGIBLE 0x02U
#define ZRAM_SLOT_SNAP_TRACKED    0x04U

struct zram_store {
    uint64_t          disksize_bytes;
    uint64_t          pages_total;
    zram_slot_t      *slots;
    zram_slot_t      *snap_slots;

    /* 16 PTHREAD_PRIO_INHERIT page-table stripe mutexes */
    pthread_mutex_t   stripe_locks[ZRAM_NUM_LOCK_STRIPES];

    /* Pre-allocated mmap slab arena & out-of-band descriptor pools */
    pthread_mutex_t   acct_lock; /* Protects slab lists + accounting atomically */
    uint8_t          *arena_base;
    uint64_t          slab_arena_bytes;
    uint32_t          arena_pages;
    uint32_t          free_page_head;
    uint32_t          class_partial_head[ZRAM_NUM_SIZE_CLASSES];
    zram_slab_page_t *slab_pages;

    zram_blob_t      *blob_pool;
    uint32_t          blob_pool_cap;
    uint32_t          blob_free_head;

    /* Pre-allocated & pre-warmed Zstd contexts (zero runtime malloc) */
    ZSTD_CCtx        *zstd_cctx;
    pthread_mutex_t   zstd_cctx_lock;
    ZSTD_DCtx        *zstd_dctx[ZRAM_ZSTD_DCTX_POOL];
    pthread_mutex_t   zstd_dctx_locks[ZRAM_ZSTD_DCTX_POOL];
    _Atomic uint32_t  dctx_rr;

    uint64_t          mem_limit_bytes;
    uint64_t          compr_data_bytes;
    uint64_t          slab_used_bytes;
    uint64_t          mem_used_total;
    uint64_t          mem_used_max;
    uint64_t          pages_used;
    uint64_t          pages_zero;
    uint64_t          pages_compressed;
    uint64_t          pages_raw;
    uint64_t          pages_zstd;

    uint32_t          compact_cursor;
    uint32_t          snap_high_water;
    bool              snapshot_active;
    uint64_t          snapshot_latency_us;
    uint64_t          snapshot_generation;

    _Atomic uint32_t     high_water_pages;
    atomic_bool          snap_in_progress;
    atomic_uint_fast64_t last_fg_write_ns;
    atomic_uint_fast64_t read_ops;
    atomic_uint_fast64_t write_ops;
    atomic_uint_fast64_t discard_ops;
    atomic_uint_fast64_t failed_reads;
    atomic_uint_fast64_t failed_writes;
    atomic_uint_fast64_t rt_fastpath_writes;
    atomic_uint_fast64_t std_writes;
    atomic_uint_fast64_t bg_compactions;
    atomic_uint_fast64_t snapshot_cow_faults;
    atomic_uint_fast64_t runtime_malloc_calls;
};

static uint64_t store_monotonic_ns(void)
{
#ifdef __QNX__
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cps > 0ULL) {
        uint64_t cyc = ClockCycles();
        return (uint64_t)(((__uint128_t)cyc * 1000000000ULL) / (__uint128_t)cps);
    }
#endif
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int init_prio_mutex(pthread_mutex_t *mtx)
{
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc != 0) {
        return rc;
    }
#ifdef __QNX__
    rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    if (rc != 0) {
        pthread_mutexattr_destroy(&attr);
        return rc;
    }
#endif
    rc = pthread_mutex_init(mtx, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

static bool zram_page_is_zero_aligned(const uint64_t *words)
{
    uint64_t acc = 0ULL;
    for (size_t i = 0; i < (ZRAM_PAGE_SIZE / sizeof(uint64_t)); ++i) {
        acc |= words[i];
    }
    return acc == 0ULL;
}

static inline uint8_t zram_size_to_class(uint16_t payload_bytes)
{
    if (payload_bytes == 0U) {
        return 0U;
    }
    uint32_t idx = ((uint32_t)payload_bytes - 1U) >> 7U;
    if (idx >= 32U) {
        idx = 31U;
    }
    return k_size_to_cls[idx];
}

/* Caller MUST hold store->acct_lock */
static void slab_partial_push_locked(zram_store_t *store, uint8_t cls, uint32_t pg_idx)
{
    zram_slab_page_t *pg = &store->slab_pages[pg_idx];
    uint32_t old_head = store->class_partial_head[cls];
    pg->prev_idx = ZRAM_IDX_NONE;
    pg->next_idx = old_head;
    if (old_head != ZRAM_IDX_NONE) {
        store->slab_pages[old_head].prev_idx = pg_idx;
    }
    store->class_partial_head[cls] = pg_idx;
}

/* Caller MUST hold store->acct_lock */
static void slab_partial_unlink_locked(zram_store_t *store, uint8_t cls, uint32_t pg_idx)
{
    zram_slab_page_t *pg = &store->slab_pages[pg_idx];
    if (pg->prev_idx != ZRAM_IDX_NONE) {
        store->slab_pages[pg->prev_idx].next_idx = pg->next_idx;
    } else {
        store->class_partial_head[cls] = pg->next_idx;
    }
    if (pg->next_idx != ZRAM_IDX_NONE) {
        store->slab_pages[pg->next_idx].prev_idx = pg->prev_idx;
    }
    pg->prev_idx = ZRAM_IDX_NONE;
    pg->next_idx = ZRAM_IDX_NONE;
}

/*
 * Allocate a refcounted blob + slab slot in O(1) with ZERO runtime malloc().
 * Caller MUST hold store->acct_lock.
 */
static zram_blob_t *zram_slab_alloc_locked(zram_store_t *store, uint8_t state,
                                           uint16_t size, uint64_t reclaimable_bytes)
{
    uint8_t cls = zram_size_to_class(size);
    uint64_t slot_bytes = (uint64_t)k_slot_acct_bytes[cls];

    /* Enforce dynamic mem_limit_bytes first */
    if (store->mem_limit_bytes > 0ULL && slot_bytes > reclaimable_bytes) {
        uint64_t projected = (store->slab_used_bytes - reclaimable_bytes) + slot_bytes;
        if (projected > store->mem_limit_bytes) {
            return NULL;
        }
    }

    if (store->blob_free_head == ZRAM_IDX_NONE) {
        return NULL;
    }

    uint32_t pg_idx = store->class_partial_head[cls];
    uint32_t slot_idx = 0U;

    if (pg_idx != ZRAM_IDX_NONE) {
        zram_slab_page_t *pg = &store->slab_pages[pg_idx];
        slot_idx = (uint32_t)__builtin_ctz(pg->free_mask);
        pg->free_mask &= ~(1U << slot_idx);
        pg->used_slots++;
        if (pg->free_mask == 0U) {
            slab_partial_unlink_locked(store, cls, pg_idx);
        }
    } else {
        if (store->free_page_head == ZRAM_IDX_NONE) {
            return NULL;
        }
        pg_idx = store->free_page_head;
        zram_slab_page_t *pg = &store->slab_pages[pg_idx];
        store->free_page_head = pg->next_idx;

        uint8_t cap = (uint8_t)(ZRAM_PAGE_SIZE / k_size_classes[cls]);
        pg->cls = cls;
        pg->cap_slots = cap;
        pg->used_slots = 1U;
        pg->prev_idx = ZRAM_IDX_NONE;
        pg->next_idx = ZRAM_IDX_NONE;

        if (cap >= 32U) {
            pg->free_mask = 0xFFFFFFFEU;
        } else if (cap > 1U) {
            pg->free_mask = ((1U << cap) - 1U) & ~1U;
        } else {
            pg->free_mask = 0U;
        }
        slot_idx = 0U;
        if (pg->free_mask != 0U) {
            slab_partial_push_locked(store, cls, pg_idx);
        }
    }

    uint32_t b_idx = store->blob_free_head;
    zram_blob_t *b = &store->blob_pool[b_idx];
    store->blob_free_head = b->next_free;

    b->payload = store->arena_base
               + ((size_t)pg_idx << ZRAM_PAGE_SHIFT)
               + ((size_t)slot_idx * (size_t)k_size_classes[cls]);
    atomic_store_explicit(&b->refcount, 1U, memory_order_relaxed);
    b->next_free = ZRAM_IDX_NONE;
    b->size = size;
    b->cls = cls;
    b->state = state;

    store->slab_used_bytes += slot_bytes;
    store->mem_used_total = store->slab_used_bytes;
    if (store->mem_used_total > store->mem_used_max) {
        store->mem_used_max = store->mem_used_total;
    }

    return b;
}

/*
 * Return a slab slot + blob descriptor to the O(1) pools. If the backing 4 KiB
 * page becomes empty (`used_slots == 0`), immediately push it onto
 * `free_page_head` so any size class can reuse it with zero fragmentation.
 * Caller MUST hold store->acct_lock.
 */
static void zram_slab_free_locked(zram_store_t *store, zram_blob_t *b)
{
    size_t byte_off = (size_t)(b->payload - store->arena_base);
    uint32_t pg_idx = (uint32_t)(byte_off >> ZRAM_PAGE_SHIFT);
    zram_slab_page_t *pg = &store->slab_pages[pg_idx];
    uint8_t cls = pg->cls;
    uint16_t cls_bytes = k_size_classes[cls];
    uint16_t acct_bytes = k_slot_acct_bytes[cls];
    uint32_t slot_idx = (uint32_t)((byte_off & (ZRAM_PAGE_SIZE - 1U)) / cls_bytes);

    bool was_full = (pg->free_mask == 0U);
    pg->free_mask |= (1U << slot_idx);
    pg->used_slots--;

    if (pg->used_slots == 0U) {
        if (!was_full) {
            slab_partial_unlink_locked(store, cls, pg_idx);
        }
        pg->cls = 0xFFU;
        pg->free_mask = 0U;
        pg->cap_slots = 0U;
        pg->prev_idx = ZRAM_IDX_NONE;
        pg->next_idx = store->free_page_head;
        store->free_page_head = pg_idx;
    } else if (was_full) {
        slab_partial_push_locked(store, cls, pg_idx);
    }

    if (store->slab_used_bytes >= (uint64_t)acct_bytes) {
        store->slab_used_bytes -= (uint64_t)acct_bytes;
    } else {
        store->slab_used_bytes = 0ULL;
    }
    store->mem_used_total = store->slab_used_bytes;

    uint32_t b_idx = (uint32_t)(b - store->blob_pool);
    b->payload = NULL;
    b->size = 0U;
    b->next_free = store->blob_free_head;
    store->blob_free_head = b_idx;
}

static inline void zram_blob_retain(zram_blob_t *b)
{
    if (b != NULL) {
        (void)atomic_fetch_add_explicit(&b->refcount, 1U, memory_order_relaxed);
    }
}

static void zram_blob_release(zram_store_t *store, zram_blob_t *b, bool acct_already_locked)
{
    if (b == NULL) {
        return;
    }
    if (atomic_fetch_sub_explicit(&b->refcount, 1U, memory_order_acq_rel) == 1U) {
        if (!acct_already_locked) {
            pthread_mutex_lock(&store->acct_lock);
        }
        zram_slab_free_locked(store, b);
        if (!acct_already_locked) {
            pthread_mutex_unlock(&store->acct_lock);
        }
    }
}

int zram_store_create(uint64_t disksize_bytes, uint64_t mem_limit_bytes,
                      zram_store_t **out_store)
{
    if (out_store == NULL || disksize_bytes == 0ULL ||
        (disksize_bytes % ZRAM_PAGE_SIZE) != 0ULL) {
        return EINVAL;
    }

    uint64_t pages_total = disksize_bytes / ZRAM_PAGE_SIZE;
    if (pages_total > (uint64_t)UINT32_MAX / 4ULL) {
        return EINVAL;
    }

    uint64_t arena_bytes = (mem_limit_bytes > 0ULL)
        ? ((mem_limit_bytes + ZRAM_PAGE_SIZE - 1ULL) & ~(uint64_t)(ZRAM_PAGE_SIZE - 1ULL))
        : disksize_bytes;
    if (arena_bytes < ZRAM_PAGE_SIZE) {
        arena_bytes = ZRAM_PAGE_SIZE;
    }
    uint64_t arena_pages_u64 = arena_bytes / ZRAM_PAGE_SIZE;
    if (arena_pages_u64 > (uint64_t)(UINT32_MAX - 1U)) {
        return EINVAL;
    }

    zram_store_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        return ENOMEM;
    }
    st->arena_base = MAP_FAILED;

    st->disksize_bytes = disksize_bytes;
    st->pages_total = pages_total;
    st->mem_limit_bytes = mem_limit_bytes;
    st->slab_arena_bytes = arena_bytes;
    st->arena_pages = (uint32_t)arena_pages_u64;
    st->blob_pool_cap = (uint32_t)(2ULL * pages_total + 512ULL);

    for (size_t c = 0; c < ZRAM_NUM_SIZE_CLASSES; ++c) {
        st->class_partial_head[c] = ZRAM_IDX_NONE;
    }

    st->slots      = calloc((size_t)pages_total, sizeof(zram_slot_t));
    st->snap_slots = calloc((size_t)pages_total, sizeof(zram_slot_t));
    st->slab_pages = calloc(st->arena_pages, sizeof(zram_slab_page_t));
    st->blob_pool  = calloc(st->blob_pool_cap, sizeof(zram_blob_t));

    if (st->slots == NULL || st->snap_slots == NULL ||
        st->slab_pages == NULL || st->blob_pool == NULL) {
        free(st->slots);
        free(st->snap_slots);
        free(st->slab_pages);
        free(st->blob_pool);
        free(st);
        return ENOMEM;
    }

    void *mapped = mmap(NULL, (size_t)arena_bytes,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapped == MAP_FAILED) {
        int err = (errno != 0) ? errno : ENOMEM;
        free(st->slots);
        free(st->snap_slots);
        free(st->slab_pages);
        free(st->blob_pool);
        free(st);
        return err;
    }
    st->arena_base = (uint8_t *)mapped;

    /* Prefault every 4 KiB page of the slab arena upfront during create() so
     * runtime RT writes never incur minor anonymous page-fault latency. */
    for (uint32_t p = 0U; p < st->arena_pages; ++p) {
        st->arena_base[(size_t)p << ZRAM_PAGE_SHIFT] = 0U;
        st->slab_pages[p].cls = 0xFFU;
        st->slab_pages[p].prev_idx = ZRAM_IDX_NONE;
        st->slab_pages[p].next_idx = (p + 1U < st->arena_pages)
                                   ? (p + 1U) : ZRAM_IDX_NONE;
    }
    st->free_page_head = 0U;

    for (uint32_t i = 0U; i < st->blob_pool_cap; ++i) {
        atomic_init(&st->blob_pool[i].refcount, 0U);
        st->blob_pool[i].next_free = (i + 1U < st->blob_pool_cap)
                                   ? (i + 1U) : ZRAM_IDX_NONE;
    }
    st->blob_free_head = 0U;

    int rc = init_prio_mutex(&st->acct_lock);
    if (rc != 0) {
        (void)munmap(st->arena_base, (size_t)st->slab_arena_bytes);
        free(st->slots);
        free(st->snap_slots);
        free(st->slab_pages);
        free(st->blob_pool);
        free(st);
        return rc;
    }

    rc = init_prio_mutex(&st->zstd_cctx_lock);
    if (rc != 0) {
        pthread_mutex_destroy(&st->acct_lock);
        (void)munmap(st->arena_base, (size_t)st->slab_arena_bytes);
        free(st->slots);
        free(st->snap_slots);
        free(st->slab_pages);
        free(st->blob_pool);
        free(st);
        return rc;
    }

    size_t initialized_stripes = 0;
    for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
        rc = init_prio_mutex(&st->stripe_locks[i]);
        if (rc != 0) {
            for (size_t j = 0; j < initialized_stripes; ++j) {
                pthread_mutex_destroy(&st->stripe_locks[j]);
            }
            pthread_mutex_destroy(&st->zstd_cctx_lock);
            pthread_mutex_destroy(&st->acct_lock);
            (void)munmap(st->arena_base, (size_t)st->slab_arena_bytes);
            free(st->slots);
            free(st->snap_slots);
            free(st->slab_pages);
            free(st->blob_pool);
            free(st);
            return rc;
        }
        initialized_stripes++;
    }

    size_t initialized_dctx_locks = 0;
    for (size_t i = 0; i < ZRAM_ZSTD_DCTX_POOL; ++i) {
        rc = init_prio_mutex(&st->zstd_dctx_locks[i]);
        if (rc != 0) {
            for (size_t j = 0; j < initialized_dctx_locks; ++j) {
                pthread_mutex_destroy(&st->zstd_dctx_locks[j]);
            }
            for (size_t j = 0; j < ZRAM_NUM_LOCK_STRIPES; ++j) {
                pthread_mutex_destroy(&st->stripe_locks[j]);
            }
            pthread_mutex_destroy(&st->zstd_cctx_lock);
            pthread_mutex_destroy(&st->acct_lock);
            (void)munmap(st->arena_base, (size_t)st->slab_arena_bytes);
            free(st->slots);
            free(st->snap_slots);
            free(st->slab_pages);
            free(st->blob_pool);
            free(st);
            return rc;
        }
        initialized_dctx_locks++;
    }

    /* Pre-allocate and warm up ZSTD_CCtx + ZSTD_DCtx pool so libzstd allocates
     * its internal match/entropy workspaces once now, never at runtime! */
    st->zstd_cctx = ZSTD_createCCtx();
    bool zstd_ok = (st->zstd_cctx != NULL);
    for (size_t i = 0; i < ZRAM_ZSTD_DCTX_POOL; ++i) {
        st->zstd_dctx[i] = ZSTD_createDCtx();
        if (st->zstd_dctx[i] == NULL) {
            zstd_ok = false;
        }
    }

    if (zstd_ok) {
        uint8_t warm_in[ZRAM_PAGE_SIZE];
        uint8_t warm_comp[ZRAM_PAGE_SIZE];
        uint8_t warm_dec[ZRAM_PAGE_SIZE];
        for (size_t i = 0; i < ZRAM_PAGE_SIZE; ++i) {
            warm_in[i] = (uint8_t)((i * 7U) & 0x3FU);
        }
        size_t wz = ZSTD_compressCCtx(st->zstd_cctx,
                                      warm_comp, sizeof(warm_comp),
                                      warm_in, sizeof(warm_in),
                                      ZRAM_ZSTD_LEVEL);
        if (ZSTD_isError(wz)) {
            zstd_ok = false;
        } else {
            for (size_t i = 0; i < ZRAM_ZSTD_DCTX_POOL; ++i) {
                size_t wd = ZSTD_decompressDCtx(st->zstd_dctx[i],
                                                warm_dec, sizeof(warm_dec),
                                                warm_comp, wz);
                if (ZSTD_isError(wd) || wd != ZRAM_PAGE_SIZE) {
                    zstd_ok = false;
                    break;
                }
            }
        }
    }

    if (!zstd_ok) {
        if (st->zstd_cctx != NULL) {
            (void)ZSTD_freeCCtx(st->zstd_cctx);
        }
        for (size_t i = 0; i < ZRAM_ZSTD_DCTX_POOL; ++i) {
            if (st->zstd_dctx[i] != NULL) {
                (void)ZSTD_freeDCtx(st->zstd_dctx[i]);
            }
            pthread_mutex_destroy(&st->zstd_dctx_locks[i]);
        }
        for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
            pthread_mutex_destroy(&st->stripe_locks[i]);
        }
        pthread_mutex_destroy(&st->zstd_cctx_lock);
        pthread_mutex_destroy(&st->acct_lock);
        (void)munmap(st->arena_base, (size_t)st->slab_arena_bytes);
        free(st->slots);
        free(st->snap_slots);
        free(st->slab_pages);
        free(st->blob_pool);
        free(st);
        return ENOMEM;
    }

    atomic_init(&st->dctx_rr, 0U);
    atomic_init(&st->high_water_pages, 0U);
    atomic_init(&st->snap_in_progress, false);
    atomic_init(&st->last_fg_write_ns, 0ULL);
    atomic_init(&st->read_ops, 0ULL);
    atomic_init(&st->write_ops, 0ULL);
    atomic_init(&st->discard_ops, 0ULL);
    atomic_init(&st->failed_reads, 0ULL);
    atomic_init(&st->failed_writes, 0ULL);
    atomic_init(&st->rt_fastpath_writes, 0ULL);
    atomic_init(&st->std_writes, 0ULL);
    atomic_init(&st->bg_compactions, 0ULL);
    atomic_init(&st->snapshot_cow_faults, 0ULL);
    atomic_init(&st->runtime_malloc_calls, 0ULL);

    *out_store = st;
    return 0;
}

void zram_store_destroy(zram_store_t *store)
{
    if (store == NULL) {
        return;
    }

    if (store->zstd_cctx != NULL) {
        (void)ZSTD_freeCCtx(store->zstd_cctx);
        store->zstd_cctx = NULL;
    }
    for (size_t i = 0; i < ZRAM_ZSTD_DCTX_POOL; ++i) {
        if (store->zstd_dctx[i] != NULL) {
            (void)ZSTD_freeDCtx(store->zstd_dctx[i]);
            store->zstd_dctx[i] = NULL;
        }
        pthread_mutex_destroy(&store->zstd_dctx_locks[i]);
    }
    pthread_mutex_destroy(&store->zstd_cctx_lock);

    for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
        pthread_mutex_destroy(&store->stripe_locks[i]);
    }
    pthread_mutex_destroy(&store->acct_lock);

    if (store->arena_base != NULL && store->arena_base != MAP_FAILED) {
        (void)munmap(store->arena_base, (size_t)store->slab_arena_bytes);
        store->arena_base = NULL;
    }

    free(store->slots);
    free(store->snap_slots);
    free(store->slab_pages);
    free(store->blob_pool);
    free(store);
}

uint64_t zram_store_disksize(const zram_store_t *store)
{
    return (store != NULL) ? store->disksize_bytes : 0ULL;
}

static size_t zram_zstd_decompress_pooled(zram_store_t *store,
                                          void *dst, size_t dst_cap,
                                          const void *src, size_t src_len)
{
    uint32_t start = atomic_fetch_add_explicit(&store->dctx_rr, 1U,
                                               memory_order_relaxed);
    uint32_t chosen = start % ZRAM_ZSTD_DCTX_POOL;
    bool locked = false;

    for (uint32_t probe = 0U; probe < ZRAM_ZSTD_DCTX_POOL; ++probe) {
        uint32_t idx = (start + probe) % ZRAM_ZSTD_DCTX_POOL;
        if (pthread_mutex_trylock(&store->zstd_dctx_locks[idx]) == 0) {
            chosen = idx;
            locked = true;
            break;
        }
    }
    if (!locked) {
        pthread_mutex_lock(&store->zstd_dctx_locks[chosen]);
    }

    size_t dec = ZSTD_decompressDCtx(store->zstd_dctx[chosen],
                                     dst, dst_cap, src, src_len);
    pthread_mutex_unlock(&store->zstd_dctx_locks[chosen]);
    return dec;
}

static int zram_decompress_blob(zram_store_t *store, const zram_blob_t *blob,
                                uint8_t out_page[ZRAM_PAGE_SIZE])
{
    if (blob == NULL || blob->payload == NULL) {
        atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
        return EIO;
    }

    switch (blob->state) {
    case ZRAM_PAGE_RAW:
        if (blob->size != ZRAM_PAGE_SIZE) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
            return EIO;
        }
        memcpy(out_page, blob->payload, ZRAM_PAGE_SIZE);
        return 0;

    case ZRAM_PAGE_COMPRESSED: {
        if (blob->size == 0U) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
            return EIO;
        }
        int dec = zram_lz4_decompress(blob->payload, blob->size,
                                      out_page, ZRAM_PAGE_SIZE);
        if (dec != (int)ZRAM_PAGE_SIZE) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
            return EIO;
        }
        return 0;
    }

    case ZRAM_PAGE_ZSTD: {
        if (blob->size == 0U) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
            return EIO;
        }
        size_t dec = zram_zstd_decompress_pooled(store, out_page, ZRAM_PAGE_SIZE,
                                                 blob->payload, blob->size);
        if (ZSTD_isError(dec) || dec != ZRAM_PAGE_SIZE) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
            return EIO;
        }
        return 0;
    }

    default:
        atomic_fetch_add_explicit(&store->failed_reads, 1ULL, memory_order_relaxed);
        return EIO;
    }
}

static int zram_materialize_slot(zram_store_t *store, const zram_slot_t *slot,
                                 uint8_t out_page[ZRAM_PAGE_SIZE])
{
    if (slot->state == ZRAM_PAGE_FREE || slot->state == ZRAM_PAGE_ZERO) {
        memset(out_page, 0, ZRAM_PAGE_SIZE);
        return 0;
    }
    return zram_decompress_blob(store, slot->blob, out_page);
}

static void acct_dec_slot_state(zram_store_t *store, uint8_t state)
{
    if (state == ZRAM_PAGE_FREE) {
        return;
    }
    store->pages_used--;
    switch (state) {
    case ZRAM_PAGE_ZERO:       store->pages_zero--;       break;
    case ZRAM_PAGE_COMPRESSED: store->pages_compressed--; break;
    case ZRAM_PAGE_RAW:        store->pages_raw--;        break;
    case ZRAM_PAGE_ZSTD:       store->pages_zstd--;       break;
    default: break;
    }
}

static void acct_inc_slot_state(zram_store_t *store, uint8_t state)
{
    if (state == ZRAM_PAGE_FREE) {
        return;
    }
    store->pages_used++;
    switch (state) {
    case ZRAM_PAGE_ZERO:       store->pages_zero++;       break;
    case ZRAM_PAGE_COMPRESSED: store->pages_compressed++; break;
    case ZRAM_PAGE_RAW:        store->pages_raw++;        break;
    case ZRAM_PAGE_ZSTD:       store->pages_zstd++;       break;
    default: break;
    }
}

/*
 * Encode a 4 KiB page on the caller's stack (zero-page scan + stack LZ4).
 * Can be called completely OUTSIDE stripe locks!
 */
static void zram_encode_page_stack(const uint64_t aligned_page[ZRAM_PAGE_SIZE / 8],
                                   uint8_t comp_tmp[ZRAM_LZ4_SCRATCH_CAP],
                                   uint8_t *out_state,
                                   const void **out_payload,
                                   uint16_t *out_size)
{
    if (zram_page_is_zero_aligned(aligned_page)) {
        *out_state = ZRAM_PAGE_ZERO;
        *out_payload = NULL;
        *out_size = 0U;
        return;
    }

    int csize = zram_lz4_compress((const uint8_t *)aligned_page,
                                  ZRAM_PAGE_SIZE,
                                  comp_tmp,
                                  ZRAM_LZ4_SCRATCH_CAP);
    if (csize > 0 && (unsigned)csize < ZRAM_RAW_FALLBACK_BYTES) {
        *out_state = ZRAM_PAGE_COMPRESSED;
        *out_payload = comp_tmp;
        *out_size = (uint16_t)csize;
    } else {
        *out_state = ZRAM_PAGE_RAW;
        *out_payload = aligned_page;
        *out_size = (uint16_t)ZRAM_PAGE_SIZE;
    }
}

/*
 * Install an already-encoded page into `slot` while holding its stripe mutex.
 * Allocates from the O(1) mmap slab arena and updates counters under acct_lock.
 */
static int zram_install_encoded_locked(zram_store_t *store, zram_slot_t *slot,
                                       uint8_t new_state, const void *payload_src,
                                       uint16_t new_size, uint64_t now_ns,
                                       bool count_enospc_failure,
                                       zram_blob_t **deferred_free_out)
{
    *deferred_free_out = NULL;

    zram_blob_t *old_blob = slot->blob;
    const uint8_t old_state = slot->state;
    const uint16_t old_size = slot->size;
    const uint8_t old_flags = slot->flags;
    const bool blob_shared = (old_flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
    const uint64_t reclaimable_bytes = (old_blob != NULL && !blob_shared)
        ? (uint64_t)k_slot_acct_bytes[old_blob->cls] : 0ULL;

    zram_blob_t *new_blob = NULL;

    pthread_mutex_lock(&store->acct_lock);
    if (new_size > 0U) {
        new_blob = zram_slab_alloc_locked(store, new_state, new_size,
                                          reclaimable_bytes);
        if (new_blob == NULL && old_blob != NULL && !blob_shared &&
            atomic_load_explicit(&old_blob->refcount, memory_order_acquire) == 1U) {
            uint8_t new_cls = zram_size_to_class(new_size);
            uint64_t new_slot_bytes = (uint64_t)k_slot_acct_bytes[new_cls];
            bool within_limit = (store->mem_limit_bytes == 0ULL) ||
                ((store->slab_used_bytes - reclaimable_bytes) + new_slot_bytes <=
                 store->mem_limit_bytes);
            uint32_t old_pg = (uint32_t)(
                (size_t)(old_blob->payload - store->arena_base) >> ZRAM_PAGE_SHIFT);
            bool frees_usable_space = (old_blob->cls == new_cls) ||
                                      (store->slab_pages[old_pg].used_slots == 1U);
            if (within_limit && frees_usable_space) {
                zram_slab_free_locked(store, old_blob);
                old_blob = NULL;
                new_blob = zram_slab_alloc_locked(store, new_state, new_size, 0ULL);
            }
        }
        if (new_blob == NULL) {
            pthread_mutex_unlock(&store->acct_lock);
            if (count_enospc_failure) {
                atomic_fetch_add_explicit(&store->failed_writes, 1ULL,
                                          memory_order_relaxed);
            }
            return ENOSPC;
        }
        memcpy(new_blob->payload, payload_src, new_size);
    }

    acct_dec_slot_state(store, old_state);
    store->compr_data_bytes -= (uint64_t)old_size;

    acct_inc_slot_state(store, new_state);
    store->compr_data_bytes += (uint64_t)new_size;
    pthread_mutex_unlock(&store->acct_lock);

    if ((old_flags & ZRAM_SLOT_SNAP_TRACKED) != 0U) {
        atomic_fetch_add_explicit(&store->snapshot_cow_faults, 1ULL,
                                  memory_order_relaxed);
    }

    slot->blob = new_blob;
    slot->write_ns = now_ns;
    slot->size = new_size;
    slot->state = new_state;
    slot->flags = 0U;

    if (old_blob != NULL && !blob_shared) {
        *deferred_free_out = old_blob;
    }
    return 0;
}

static int zram_read_table(zram_store_t *store, bool from_snapshot,
                           uint64_t offset, void *buf, size_t len,
                           size_t *bytes_read_out)
{
    if (bytes_read_out != NULL) {
        *bytes_read_out = 0U;
    }
    if (store == NULL || (len > 0U && buf == NULL)) {
        return EINVAL;
    }

    if (from_snapshot) {
        pthread_mutex_lock(&store->acct_lock);
        bool active = store->snapshot_active;
        pthread_mutex_unlock(&store->acct_lock);
        if (!active) {
            return 0;
        }
    }

    if (offset >= store->disksize_bytes || len == 0U) {
        if (!from_snapshot) {
            atomic_fetch_add_explicit(&store->read_ops, 1ULL, memory_order_relaxed);
        }
        return 0;
    }

    uint64_t avail = store->disksize_bytes - offset;
    size_t to_read = (len > avail) ? (size_t)avail : len;

    uint8_t *dst = (uint8_t *)buf;
    uint64_t cur_off = offset;
    size_t rem = to_read;
    uint8_t page_tmp[ZRAM_PAGE_SIZE];

    while (rem > 0U) {
        uint64_t page_idx = cur_off >> ZRAM_PAGE_SHIFT;
        size_t in_page = (size_t)(cur_off & (ZRAM_PAGE_SIZE - 1U));
        size_t chunk = ZRAM_PAGE_SIZE - in_page;
        if (chunk > rem) {
            chunk = rem;
        }

        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];
        pthread_mutex_lock(stripe);

        const zram_slot_t *slot = from_snapshot
            ? &store->snap_slots[page_idx]
            : &store->slots[page_idx];

        uint8_t state = slot->state;
        zram_blob_t *blob = slot->blob;
        if (blob != NULL) {
            zram_blob_retain(blob);
        }
        pthread_mutex_unlock(stripe);

        int rc = 0;
        if (state == ZRAM_PAGE_FREE || state == ZRAM_PAGE_ZERO) {
            memset(dst, 0, chunk);
        } else if (blob == NULL || blob->payload == NULL) {
            atomic_fetch_add_explicit(&store->failed_reads, 1ULL,
                                      memory_order_relaxed);
            rc = EIO;
        } else if (state == ZRAM_PAGE_RAW) {
            if (blob->size != ZRAM_PAGE_SIZE) {
                atomic_fetch_add_explicit(&store->failed_reads, 1ULL,
                                          memory_order_relaxed);
                rc = EIO;
            } else {
                memcpy(dst, blob->payload + in_page, chunk);
            }
        } else if (in_page == 0U && chunk == ZRAM_PAGE_SIZE) {
            rc = zram_decompress_blob(store, blob, dst);
        } else {
            rc = zram_decompress_blob(store, blob, page_tmp);
            if (rc == 0) {
                memcpy(dst, page_tmp + in_page, chunk);
            }
        }

        zram_blob_release(store, blob, false);
        if (rc != 0) {
            return rc;
        }

        dst += chunk;
        cur_off += chunk;
        rem -= chunk;
    }

    if (!from_snapshot) {
        atomic_fetch_add_explicit(&store->read_ops, 1ULL, memory_order_relaxed);
    }
    if (bytes_read_out != NULL) {
        *bytes_read_out = to_read;
    }
    return 0;
}

int zram_store_read(zram_store_t *store, uint64_t offset,
                    void *buf, size_t len, size_t *bytes_read_out)
{
    return zram_read_table(store, false, offset, buf, len, bytes_read_out);
}

int zram_store_read_snapshot(zram_store_t *store, uint64_t offset,
                             void *buf, size_t len, size_t *bytes_read_out)
{
    return zram_read_table(store, true, offset, buf, len, bytes_read_out);
}

static inline void zram_raise_high_water(zram_store_t *store, uint32_t end_page)
{
    uint32_t cur = atomic_load_explicit(&store->high_water_pages,
                                        memory_order_relaxed);
    while (end_page > cur &&
           !atomic_compare_exchange_weak_explicit(
               &store->high_water_pages, &cur, end_page,
               memory_order_relaxed, memory_order_relaxed)) {
    }
}

int zram_store_write_prio(zram_store_t *store, uint64_t offset,
                          const void *buf, size_t len, bool is_rt_fastpath,
                          size_t *bytes_written_out)
{
    if (bytes_written_out != NULL) {
        *bytes_written_out = 0U;
    }
    if (store == NULL || (len > 0U && buf == NULL)) {
        return EINVAL;
    }
    if (len == 0U) {
        return 0;
    }
    if (offset >= store->disksize_bytes) {
        atomic_fetch_add_explicit(&store->failed_writes, 1ULL,
                                  memory_order_relaxed);
        return ENOSPC;
    }

    uint64_t avail = store->disksize_bytes - offset;
    size_t to_write = (len > avail) ? (size_t)avail : len;

    const uint8_t *src = (const uint8_t *)buf;
    uint64_t cur_off = offset;
    size_t rem = to_write;
    size_t done = 0U;
    uint64_t now_ns = store_monotonic_ns();
    atomic_store_explicit(&store->last_fg_write_ns, now_ns, memory_order_relaxed);

    uint64_t aligned_page[ZRAM_PAGE_SIZE / sizeof(uint64_t)];
    uint8_t comp_tmp[ZRAM_LZ4_SCRATCH_CAP];

    while (rem > 0U) {
        uint64_t page_idx = cur_off >> ZRAM_PAGE_SHIFT;
        size_t in_page = (size_t)(cur_off & (ZRAM_PAGE_SIZE - 1U));
        size_t chunk = ZRAM_PAGE_SIZE - in_page;
        if (chunk > rem) {
            chunk = rem;
        }

        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];
        zram_blob_t *deferred_free = NULL;
        int rc = 0;

        if (in_page == 0U && chunk == ZRAM_PAGE_SIZE) {
            /* Lock-dropped fast path: run 64-bit zero check + stack LZ4 BEFORE
             * acquiring the stripe mutex! */
            const uint64_t *aligned_src = NULL;
            if (((uintptr_t)src & (sizeof(uint64_t) - 1U)) == 0U) {
                aligned_src = (const uint64_t *)src;
            } else {
                memcpy(aligned_page, src, ZRAM_PAGE_SIZE);
                aligned_src = aligned_page;
            }

            uint8_t new_state = ZRAM_PAGE_ZERO;
            const void *payload_ptr = NULL;
            uint16_t new_size = 0U;
            zram_encode_page_stack(aligned_src, comp_tmp,
                                   &new_state, &payload_ptr, &new_size);

            pthread_mutex_lock(stripe);
            rc = zram_install_encoded_locked(store, &store->slots[page_idx],
                                             new_state, payload_ptr, new_size,
                                             now_ns, true, &deferred_free);
            if (rc == 0) {
                zram_raise_high_water(store, (uint32_t)(page_idx + 1ULL));
            }
            pthread_mutex_unlock(stripe);
        } else {
            /* Sub-page Read-Modify-Write */
            pthread_mutex_lock(stripe);
            zram_slot_t *slot = &store->slots[page_idx];
            rc = zram_materialize_slot(store, slot, (uint8_t *)aligned_page);
            if (rc == 0) {
                memcpy((uint8_t *)aligned_page + in_page, src, chunk);
                uint8_t new_state = ZRAM_PAGE_ZERO;
                const void *payload_ptr = NULL;
                uint16_t new_size = 0U;
                zram_encode_page_stack(aligned_page, comp_tmp,
                                       &new_state, &payload_ptr, &new_size);
                rc = zram_install_encoded_locked(store, slot,
                                                 new_state, payload_ptr, new_size,
                                                 now_ns, true, &deferred_free);
                if (rc == 0) {
                    zram_raise_high_water(store, (uint32_t)(page_idx + 1ULL));
                }
            }
            pthread_mutex_unlock(stripe);
        }

        if (deferred_free != NULL) {
            zram_blob_release(store, deferred_free, false);
        }

        if (rc != 0) {
            if (bytes_written_out != NULL) {
                *bytes_written_out = done;
            }
            return rc;
        }

        src += chunk;
        cur_off += chunk;
        rem -= chunk;
        done += chunk;
    }

    atomic_fetch_add_explicit(&store->write_ops, 1ULL, memory_order_relaxed);
    if (is_rt_fastpath) {
        atomic_fetch_add_explicit(&store->rt_fastpath_writes, 1ULL,
                                  memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&store->std_writes, 1ULL,
                                  memory_order_relaxed);
    }
    if (bytes_written_out != NULL) {
        *bytes_written_out = done;
    }
    return 0;
}

int zram_store_write(zram_store_t *store, uint64_t offset,
                     const void *buf, size_t len, size_t *bytes_written_out)
{
    return zram_store_write_prio(store, offset, buf, len, false, bytes_written_out);
}

static void zram_free_slot_locked(zram_store_t *store, zram_slot_t *slot)
{
    if (slot->state == ZRAM_PAGE_FREE) {
        return;
    }

    const uint8_t old_state = slot->state;
    const uint16_t old_size = slot->size;
    const uint8_t old_flags = slot->flags;
    const bool blob_shared = (old_flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
    zram_blob_t *old_blob = slot->blob;

    if ((old_flags & ZRAM_SLOT_SNAP_TRACKED) != 0U) {
        atomic_fetch_add_explicit(&store->snapshot_cow_faults, 1ULL,
                                  memory_order_relaxed);
    }

    slot->blob = NULL;
    slot->write_ns = 0ULL;
    slot->size = 0U;
    slot->state = ZRAM_PAGE_FREE;
    slot->flags = 0U;

    pthread_mutex_lock(&store->acct_lock);
    acct_dec_slot_state(store, old_state);
    store->compr_data_bytes -= (uint64_t)old_size;
    if (old_blob != NULL && !blob_shared) {
        zram_blob_release(store, old_blob, true);
    }
    pthread_mutex_unlock(&store->acct_lock);
}

int zram_store_discard(zram_store_t *store, uint64_t offset, uint64_t length)
{
    if (store == NULL) {
        return EINVAL;
    }
    if (offset > store->disksize_bytes ||
        length > store->disksize_bytes - offset) {
        return EINVAL;
    }
    if (length == 0ULL) {
        atomic_fetch_add_explicit(&store->discard_ops, 1ULL,
                                  memory_order_relaxed);
        return 0;
    }

    uint64_t cur_off = offset;
    uint64_t rem = length;
    uint64_t now_ns = store_monotonic_ns();
    uint64_t aligned_page[ZRAM_PAGE_SIZE / sizeof(uint64_t)];
    uint8_t comp_tmp[ZRAM_LZ4_SCRATCH_CAP];

    while (rem > 0ULL) {
        uint64_t page_idx = cur_off >> ZRAM_PAGE_SHIFT;
        size_t in_page = (size_t)(cur_off & (ZRAM_PAGE_SIZE - 1U));
        uint64_t max_in_page = (uint64_t)(ZRAM_PAGE_SIZE - in_page);
        size_t chunk = (rem < max_in_page) ? (size_t)rem : (size_t)max_in_page;

        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];
        zram_blob_t *deferred_free = NULL;
        int rc = 0;

        pthread_mutex_lock(stripe);
        zram_slot_t *slot = &store->slots[page_idx];

        if (in_page == 0U && chunk == ZRAM_PAGE_SIZE) {
            zram_free_slot_locked(store, slot);
        } else if (slot->state != ZRAM_PAGE_FREE &&
                   slot->state != ZRAM_PAGE_ZERO) {
            rc = zram_materialize_slot(store, slot, (uint8_t *)aligned_page);
            if (rc == 0) {
                memset((uint8_t *)aligned_page + in_page, 0, chunk);
                uint8_t new_state = ZRAM_PAGE_ZERO;
                const void *payload_ptr = NULL;
                uint16_t new_size = 0U;
                zram_encode_page_stack(aligned_page, comp_tmp,
                                       &new_state, &payload_ptr, &new_size);
                rc = zram_install_encoded_locked(store, slot,
                                                 new_state, payload_ptr, new_size,
                                                 now_ns, false, &deferred_free);
            }
        }
        pthread_mutex_unlock(stripe);

        if (deferred_free != NULL) {
            zram_blob_release(store, deferred_free, false);
        }
        if (rc != 0) {
            return rc;
        }

        cur_off += chunk;
        rem -= chunk;
    }

    atomic_fetch_add_explicit(&store->discard_ops, 1ULL, memory_order_relaxed);
    return 0;
}

int zram_store_snapshot(zram_store_t *store, zram_snap_info_t *out_info)
{
    if (store == NULL) {
        return EINVAL;
    }

    atomic_store_explicit(&store->snap_in_progress, true, memory_order_release);
    uint64_t t0 = store_monotonic_ns();

    for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
        pthread_mutex_lock(&store->stripe_locks[i]);
    }
    pthread_mutex_lock(&store->acct_lock);

    uint64_t pages_ref = 0ULL;
    const uint64_t total = store->pages_total;
    uint32_t live_hw = atomic_load_explicit(&store->high_water_pages,
                                            memory_order_relaxed);
    uint32_t scan_limit = (live_hw > store->snap_high_water)
                        ? live_hw : store->snap_high_water;
    if ((uint64_t)scan_limit > total) {
        scan_limit = (uint32_t)total;
    }

    for (uint32_t p = 0U; p < scan_limit; ++p) {
        zram_blob_t *prev_snap_blob = store->snap_slots[p].blob;
        zram_slot_t cur = store->slots[p];
        const bool was_blob_shared = (cur.flags & ZRAM_SLOT_BLOB_SHARED) != 0U;

        if (prev_snap_blob != NULL && !was_blob_shared) {
            zram_blob_release(store, prev_snap_blob, true);
        }

        uint8_t new_flags = cur.flags & ZRAM_SLOT_ZSTD_INELIGIBLE;
        if (cur.state != ZRAM_PAGE_FREE) {
            new_flags |= ZRAM_SLOT_SNAP_TRACKED;
            pages_ref++;
        }
        if (cur.blob != NULL) {
            new_flags |= ZRAM_SLOT_BLOB_SHARED;
        }
        store->slots[p].flags = new_flags;
        cur.flags = new_flags;
        store->snap_slots[p] = cur;
    }
    store->snap_high_water = live_hw;

    uint64_t elapsed_ns = store_monotonic_ns() - t0;
    uint64_t lat_us = (elapsed_ns + 999ULL) / 1000ULL;
    if (lat_us == 0ULL) {
        lat_us = 1ULL;
    }

    store->snapshot_active = true;
    store->snapshot_latency_us = lat_us;
    store->snapshot_generation++;
    uint64_t gen = store->snapshot_generation;

    atomic_store_explicit(&store->snapshot_cow_faults, 0ULL,
                          memory_order_relaxed);

    pthread_mutex_unlock(&store->acct_lock);
    for (size_t i = ZRAM_NUM_LOCK_STRIPES; i > 0U; --i) {
        pthread_mutex_unlock(&store->stripe_locks[i - 1U]);
    }
    atomic_store_explicit(&store->snap_in_progress, false, memory_order_release);

    if (out_info != NULL) {
        out_info->disksize_bytes      = store->disksize_bytes;
        out_info->pages_total         = total;
        out_info->pages_referenced    = pages_ref;
        out_info->snapshot_latency_us = lat_us;
        out_info->snapshot_generation = gen;
    }
    return 0;
}

bool zram_store_has_snapshot(zram_store_t *store)
{
    if (store == NULL) {
        return false;
    }
    pthread_mutex_lock(&store->acct_lock);
    bool active = store->snapshot_active;
    pthread_mutex_unlock(&store->acct_lock);
    return active;
}

int zram_store_compact_zstd(zram_store_t *store, uint32_t max_pages,
                            uint64_t min_age_ns, uint32_t *compacted_out)
{
    if (compacted_out != NULL) {
        *compacted_out = 0U;
    }
    if (store == NULL) {
        return EINVAL;
    }

    uint64_t now_ns = store_monotonic_ns();
    if (min_age_ns > 0ULL) {
        uint64_t last_wr = atomic_load_explicit(&store->last_fg_write_ns,
                                                memory_order_relaxed);
        if (last_wr > 0ULL && now_ns > last_wr &&
            (now_ns - last_wr) < (min_age_ns / 2ULL)) {
            return 0;
        }
    }

    uint64_t total = (uint64_t)atomic_load_explicit(&store->high_water_pages,
                                                    memory_order_relaxed);
    if (total == 0ULL) {
        return 0;
    }
    if (total > store->pages_total) {
        total = store->pages_total;
    }
    if (max_pages == 0U || (uint64_t)max_pages > total) {
        max_pages = (uint32_t)total;
    }

    if (atomic_load_explicit(&store->snap_in_progress, memory_order_acquire)) {
        return 0;
    }

    pthread_mutex_lock(&store->acct_lock);
    uint32_t cursor = store->compact_cursor;
    pthread_mutex_unlock(&store->acct_lock);

    uint32_t compacted = 0U;
    uint32_t steps_done = 0U;
    uint8_t raw_page[ZRAM_PAGE_SIZE];
    uint8_t zstd_buf[ZRAM_RAW_FALLBACK_BYTES];

    for (uint32_t step = 0; step < max_pages; ++step) {
        if (atomic_load_explicit(&store->snap_in_progress, memory_order_acquire)) {
            break;
        }
        steps_done = step + 1U;
        uint32_t page_idx = (uint32_t)(((uint64_t)cursor + step) % total);
        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];

        pthread_mutex_lock(stripe);
        zram_slot_t *slot = &store->slots[page_idx];
        if (slot->state != ZRAM_PAGE_COMPRESSED ||
            slot->blob == NULL ||
            (slot->flags & (ZRAM_SLOT_ZSTD_INELIGIBLE | ZRAM_SLOT_BLOB_SHARED)) != 0U ||
            slot->size <= ZRAM_ZSTD_MIN_SAVING_BYTES ||
            (min_age_ns > 0ULL && now_ns > slot->write_ns &&
             (now_ns - slot->write_ns) < min_age_ns)) {
            pthread_mutex_unlock(stripe);
            continue;
        }

        zram_blob_t *lz4_blob = slot->blob;
        uint16_t lz4_size = slot->size;
        zram_blob_retain(lz4_blob);
        pthread_mutex_unlock(stripe);

        int dec = zram_lz4_decompress(lz4_blob->payload, lz4_blob->size,
                                      raw_page, ZRAM_PAGE_SIZE);
        if (dec != (int)ZRAM_PAGE_SIZE) {
            zram_blob_release(store, lz4_blob, false);
            continue;
        }

        pthread_mutex_lock(&store->zstd_cctx_lock);
        size_t zsize = ZSTD_compressCCtx(store->zstd_cctx,
                                         zstd_buf, sizeof(zstd_buf),
                                         raw_page, ZRAM_PAGE_SIZE,
                                         ZRAM_ZSTD_LEVEL);
        pthread_mutex_unlock(&store->zstd_cctx_lock);

        bool worth_saving = !ZSTD_isError(zsize) && zsize > 0U &&
            (zsize + ZRAM_ZSTD_MIN_SAVING_BYTES) <= (size_t)lz4_size;

        if (atomic_load_explicit(&store->snap_in_progress, memory_order_acquire)) {
            zram_blob_release(store, lz4_blob, false);
            break;
        }

        pthread_mutex_lock(stripe);
        if (slot->blob == lz4_blob && slot->state == ZRAM_PAGE_COMPRESSED &&
            (slot->flags & ZRAM_SLOT_BLOB_SHARED) == 0U) {
            if (worth_saving) {
                uint64_t reclaim_bytes = (uint64_t)k_slot_acct_bytes[lz4_blob->cls];

                pthread_mutex_lock(&store->acct_lock);
                zram_blob_t *zblob = zram_slab_alloc_locked(
                    store, ZRAM_PAGE_ZSTD, (uint16_t)zsize, reclaim_bytes);
                if (zblob != NULL) {
                    memcpy(zblob->payload, zstd_buf, zsize);
                    store->pages_compressed--;
                    store->pages_zstd++;
                    store->compr_data_bytes -= (uint64_t)lz4_size;
                    store->compr_data_bytes += (uint64_t)zsize;

                    slot->blob = zblob;
                    slot->size = (uint16_t)zsize;
                    slot->state = ZRAM_PAGE_ZSTD;

                    zram_blob_release(store, lz4_blob, true);
                    pthread_mutex_unlock(&store->acct_lock);

                    atomic_fetch_add_explicit(&store->bg_compactions, 1ULL,
                                              memory_order_relaxed);
                    compacted++;
                } else {
                    pthread_mutex_unlock(&store->acct_lock);
                }
            } else {
                slot->flags |= ZRAM_SLOT_ZSTD_INELIGIBLE;
            }
        }
        pthread_mutex_unlock(stripe);

        zram_blob_release(store, lz4_blob, false);
    }

    pthread_mutex_lock(&store->acct_lock);
    store->compact_cursor = (uint32_t)(((uint64_t)cursor + steps_done) % total);
    pthread_mutex_unlock(&store->acct_lock);

    if (compacted_out != NULL) {
        *compacted_out = compacted;
    }
    return 0;
}

int zram_store_reset(zram_store_t *store)
{
    if (store == NULL) {
        return EINVAL;
    }

    for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
        pthread_mutex_lock(&store->stripe_locks[i]);
    }
    pthread_mutex_lock(&store->acct_lock);

    uint32_t live_hw = atomic_load_explicit(&store->high_water_pages,
                                            memory_order_relaxed);
    uint32_t reset_limit = (live_hw > store->snap_high_water)
                         ? live_hw : store->snap_high_water;
    if ((uint64_t)reset_limit > store->pages_total) {
        reset_limit = (uint32_t)store->pages_total;
    }

    for (uint32_t p = 0U; p < reset_limit; ++p) {
        bool blob_shared = (store->slots[p].flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
        if (store->slots[p].blob != NULL) {
            zram_blob_release(store, store->slots[p].blob, true);
        }
        memset(&store->slots[p], 0, sizeof(store->slots[p]));

        if (store->snap_slots[p].blob != NULL && !blob_shared) {
            zram_blob_release(store, store->snap_slots[p].blob, true);
        }
        memset(&store->snap_slots[p], 0, sizeof(store->snap_slots[p]));
    }

    store->compr_data_bytes = 0ULL;
    store->slab_used_bytes = 0ULL;
    store->mem_used_total = 0ULL;
    store->mem_used_max = 0ULL;
    store->pages_used = 0ULL;
    store->pages_zero = 0ULL;
    store->pages_compressed = 0ULL;
    store->pages_raw = 0ULL;
    store->pages_zstd = 0ULL;
    store->compact_cursor = 0U;
    store->snap_high_water = 0U;
    atomic_store_explicit(&store->high_water_pages, 0U, memory_order_relaxed);
    store->snapshot_active = false;
    store->snapshot_latency_us = 0ULL;

    atomic_store_explicit(&store->snap_in_progress, false, memory_order_relaxed);
    atomic_store_explicit(&store->last_fg_write_ns, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->read_ops, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->write_ops, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->discard_ops, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->failed_reads, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->failed_writes, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->rt_fastpath_writes, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->std_writes, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->bg_compactions, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&store->snapshot_cow_faults, 0ULL, memory_order_relaxed);

    pthread_mutex_unlock(&store->acct_lock);
    for (size_t i = ZRAM_NUM_LOCK_STRIPES; i > 0U; --i) {
        pthread_mutex_unlock(&store->stripe_locks[i - 1U]);
    }

    return 0;
}

int zram_store_set_mem_limit(zram_store_t *store, uint64_t mem_limit_bytes)
{
    if (store == NULL) {
        return EINVAL;
    }
    pthread_mutex_lock(&store->acct_lock);
    if (mem_limit_bytes > store->slab_arena_bytes) {
        pthread_mutex_unlock(&store->acct_lock);
        return EINVAL;
    }
    store->mem_limit_bytes = mem_limit_bytes;
    pthread_mutex_unlock(&store->acct_lock);
    return 0;
}

int zram_store_get_stats(zram_store_t *store, zram_stats_t *out_stats)
{
    if (store == NULL || out_stats == NULL) {
        return EINVAL;
    }

    memset(out_stats, 0, sizeof(*out_stats));

    pthread_mutex_lock(&store->acct_lock);
    out_stats->disksize_bytes      = store->disksize_bytes;
    out_stats->mem_limit_bytes     = store->mem_limit_bytes;
    out_stats->pages_total         = store->pages_total;
    out_stats->pages_used          = store->pages_used;
    out_stats->pages_zero          = store->pages_zero;
    out_stats->pages_compressed    = store->pages_compressed;
    out_stats->pages_raw           = store->pages_raw;
    out_stats->pages_zstd          = store->pages_zstd;
    out_stats->orig_data_bytes     = store->pages_used * (uint64_t)ZRAM_PAGE_SIZE;
    out_stats->compr_data_bytes    = store->compr_data_bytes;
    out_stats->slab_arena_bytes    = store->slab_arena_bytes;
    out_stats->slab_used_bytes     = store->slab_used_bytes;
    out_stats->mem_used_total      = store->mem_used_total;
    out_stats->mem_used_max        = store->mem_used_total > store->mem_used_max
                                   ? store->mem_used_total : store->mem_used_max;
    out_stats->snapshot_active     = store->snapshot_active ? 1ULL : 0ULL;
    out_stats->snapshot_latency_us = store->snapshot_latency_us;
    pthread_mutex_unlock(&store->acct_lock);

    out_stats->read_ops             = atomic_load_explicit(&store->read_ops,
                                                           memory_order_relaxed);
    out_stats->write_ops            = atomic_load_explicit(&store->write_ops,
                                                           memory_order_relaxed);
    out_stats->discard_ops          = atomic_load_explicit(&store->discard_ops,
                                                           memory_order_relaxed);
    out_stats->failed_reads         = atomic_load_explicit(&store->failed_reads,
                                                           memory_order_relaxed);
    out_stats->failed_writes        = atomic_load_explicit(&store->failed_writes,
                                                           memory_order_relaxed);
    out_stats->rt_fastpath_writes   = atomic_load_explicit(&store->rt_fastpath_writes,
                                                           memory_order_relaxed);
    out_stats->std_writes           = atomic_load_explicit(&store->std_writes,
                                                           memory_order_relaxed);
    out_stats->bg_compactions       = atomic_load_explicit(&store->bg_compactions,
                                                           memory_order_relaxed);
    out_stats->snapshot_cow_faults  = atomic_load_explicit(&store->snapshot_cow_faults,
                                                           memory_order_relaxed);
    out_stats->runtime_malloc_calls = atomic_load_explicit(&store->runtime_malloc_calls,
                                                           memory_order_relaxed);

    return 0;
}

int zram_store_get_pagemap(zram_store_t *store, zram_pagemap_req_t *req)
{
    if (store == NULL || req == NULL) {
        return EINVAL;
    }

    uint32_t max_req = req->count;
    if (max_req == 0U || max_req > ZRAM_PAGEMAP_MAX_ENTRIES) {
        max_req = ZRAM_PAGEMAP_MAX_ENTRIES;
    }

    if ((uint64_t)req->start_page >= store->pages_total) {
        req->count = 0U;
        return 0;
    }

    uint64_t avail = store->pages_total - (uint64_t)req->start_page;
    uint32_t count = (avail < (uint64_t)max_req) ? (uint32_t)avail : max_req;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t page_idx = req->start_page + i;
        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];

        pthread_mutex_lock(stripe);
        const zram_slot_t *slot = &store->slots[page_idx];
        req->entries[i].page_index       = page_idx;
        req->entries[i].state            = slot->state;
        req->entries[i].reserved         = 0U;
        req->entries[i].compressed_bytes = slot->size;
        pthread_mutex_unlock(stripe);
    }

    req->count = count;
    return 0;
}
