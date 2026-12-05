/*
 * zram_store.c - 4 KiB page-table compressed RAM backing store (v2).
 *
 * Features:
 *  - 64-bit fast zero-page deduplication (0 bytes allocated for zero pages)
 *  - Canonical SDK liblz4 fast path with raw 4 KiB fallback (>= 4032 B)
 *  - Lock-dropped optimistic background Zstd (level 3) cold-page compaction
 *    when Zstd saves >= 64 B per 4 KiB page (ZRAM_PAGE_ZSTD = 4)
 *  - Sub-100 us zero-payload-copy Copy-on-Write (CoW) snapshots via refcounted
 *    immutable page blobs (zram_blob_t)
 *  - Hard mem_limit enforcement returning ENOSPC (failed_writes++)
 *  - Unaligned offset/length reads and Read-Modify-Write across page boundaries
 *  - Range discard reclamation
 *  - Striped pthread_mutex_t locks configured with PTHREAD_PRIO_INHERIT on QNX 8.0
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
#include <time.h>

#define ZRAM_ZSTD_LEVEL      3
#define ZRAM_LZ4_SCRATCH_CAP 4160U /* >= LZ4_compressBound(4096) for fast path */

/* Immutable refcounted payload shared across live slots and CoW snapshots */
typedef struct zram_blob {
    atomic_uint_fast32_t refcount;
    uint16_t             size;
    uint8_t              state; /* COMPRESSED (LZ4), RAW, or ZSTD */
    uint8_t              pad;
    uint8_t              payload[];
} zram_blob_t;

typedef struct zram_slot {
    zram_blob_t *blob;            /* NULL for FREE or ZERO */
    uint64_t     write_ns;        /* Monotonic timestamp of last foreground write */
    uint16_t     size;
    uint8_t      state;
    uint8_t      flags;           /* bit 0: cow_shared, bit 1: zstd_ineligible */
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
    uint64_t        disksize_bytes;
    uint64_t        pages_total;
    zram_slot_t    *slots;
    zram_slot_t    *snap_slots;   /* Pre-allocated for zero-malloc <100us CoW snapshot */

    pthread_mutex_t stripe_locks[ZRAM_NUM_LOCK_STRIPES];
    pthread_mutex_t acct_lock;

    uint64_t        mem_limit_bytes;
    uint64_t        compr_data_bytes;
    uint64_t        mem_used_total;
    uint64_t        mem_used_max;
    uint64_t        pages_used;
    uint64_t        pages_zero;
    uint64_t        pages_compressed;
    uint64_t        pages_raw;
    uint64_t        pages_zstd;

    uint32_t        compact_cursor;
    uint32_t        snap_high_water;
    bool            snapshot_active;
    uint64_t        snapshot_latency_us;
    uint64_t        snapshot_generation;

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

static inline uint64_t zram_alloc_footprint(uint16_t payload_bytes)
{
    if (payload_bytes == 0U) {
        return 0ULL;
    }
    return ((uint64_t)payload_bytes + 15ULL) & ~15ULL;
}

static zram_blob_t *zram_blob_alloc(uint8_t state, const void *data, uint16_t size)
{
    zram_blob_t *b = malloc(sizeof(zram_blob_t) + (size_t)size);
    if (b == NULL) {
        return NULL;
    }
    atomic_init(&b->refcount, 1U);
    b->size = size;
    b->state = state;
    b->pad = 0U;
    if (size > 0U && data != NULL) {
        memcpy(b->payload, data, size);
    }
    return b;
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
        uint64_t foot = zram_alloc_footprint(b->size);
        if (!acct_already_locked) {
            pthread_mutex_lock(&store->acct_lock);
        }
        if (store->mem_used_total >= foot) {
            store->mem_used_total -= foot;
        } else {
            store->mem_used_total = 0ULL;
        }
        if (!acct_already_locked) {
            pthread_mutex_unlock(&store->acct_lock);
        }
        free(b);
    }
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

int zram_store_create(uint64_t disksize_bytes, uint64_t mem_limit_bytes,
                      zram_store_t **out_store)
{
    if (out_store == NULL || disksize_bytes == 0ULL ||
        (disksize_bytes % ZRAM_PAGE_SIZE) != 0ULL) {
        return EINVAL;
    }

    uint64_t pages_total = disksize_bytes / ZRAM_PAGE_SIZE;
    if (pages_total > (uint64_t)UINT32_MAX) {
        return EINVAL;
    }

    zram_store_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        return ENOMEM;
    }

    st->slots = calloc((size_t)pages_total, sizeof(zram_slot_t));
    st->snap_slots = calloc((size_t)pages_total, sizeof(zram_slot_t));
    if (st->slots == NULL || st->snap_slots == NULL) {
        free(st->slots);
        free(st->snap_slots);
        free(st);
        return ENOMEM;
    }

    st->disksize_bytes = disksize_bytes;
    st->pages_total = pages_total;
    st->mem_limit_bytes = mem_limit_bytes;

    int rc = init_prio_mutex(&st->acct_lock);
    if (rc != 0) {
        free(st->slots);
        free(st->snap_slots);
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
            pthread_mutex_destroy(&st->acct_lock);
            free(st->slots);
            free(st->snap_slots);
            free(st);
            return rc;
        }
        initialized_stripes++;
    }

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

    *out_store = st;
    return 0;
}

void zram_store_destroy(zram_store_t *store)
{
    if (store == NULL) {
        return;
    }

    if (store->slots != NULL && store->snap_slots != NULL) {
        for (uint64_t i = 0; i < store->pages_total; ++i) {
            bool blob_shared = (store->slots[i].flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
            if (store->slots[i].blob != NULL) {
                zram_blob_release(store, store->slots[i].blob, true);
                store->slots[i].blob = NULL;
            }
            if (store->snap_slots[i].blob != NULL && !blob_shared) {
                zram_blob_release(store, store->snap_slots[i].blob, true);
            }
            store->snap_slots[i].blob = NULL;
        }
    }
    free(store->slots);
    store->slots = NULL;
    free(store->snap_slots);
    store->snap_slots = NULL;

    for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
        pthread_mutex_destroy(&store->stripe_locks[i]);
    }
    pthread_mutex_destroy(&store->acct_lock);
    free(store);
}

uint64_t zram_store_disksize(const zram_store_t *store)
{
    return (store != NULL) ? store->disksize_bytes : 0ULL;
}

static int zram_decompress_blob(zram_store_t *store, const zram_blob_t *blob,
                                uint8_t out_page[ZRAM_PAGE_SIZE])
{
    if (blob == NULL) {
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
        size_t dec = ZSTD_decompress(out_page, ZRAM_PAGE_SIZE,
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

static int zram_commit_full_page(zram_store_t *store, zram_slot_t *slot,
                                 const uint64_t aligned_page[ZRAM_PAGE_SIZE / 8],
                                 uint64_t now_ns, bool count_enospc_failure)
{
    uint8_t new_state = ZRAM_PAGE_ZERO;
    uint16_t new_size = 0U;
    zram_blob_t *new_blob = NULL;

    if (!zram_page_is_zero_aligned(aligned_page)) {
        uint8_t comp_tmp[ZRAM_LZ4_SCRATCH_CAP];
        int csize = zram_lz4_compress((const uint8_t *)aligned_page,
                                      ZRAM_PAGE_SIZE,
                                      comp_tmp,
                                      sizeof(comp_tmp));
        if (csize > 0 && (unsigned)csize < ZRAM_RAW_FALLBACK_BYTES) {
            new_state = ZRAM_PAGE_COMPRESSED;
            new_size = (uint16_t)csize;
            new_blob = zram_blob_alloc(ZRAM_PAGE_COMPRESSED, comp_tmp, new_size);
        } else {
            new_state = ZRAM_PAGE_RAW;
            new_size = (uint16_t)ZRAM_PAGE_SIZE;
            new_blob = zram_blob_alloc(ZRAM_PAGE_RAW, aligned_page, new_size);
        }
        if (new_blob == NULL) {
            return ENOMEM;
        }
    }

    zram_blob_t *old_blob = slot->blob;
    const uint8_t old_state = slot->state;
    const uint16_t old_size = slot->size;
    const uint8_t old_flags = slot->flags;
    const bool blob_shared = (old_flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
    const uint64_t reclaimable_foot = (old_blob != NULL && !blob_shared)
        ? zram_alloc_footprint(old_size) : 0ULL;
    const uint64_t new_foot = zram_alloc_footprint(new_size);

    pthread_mutex_lock(&store->acct_lock);
    if (store->mem_limit_bytes > 0ULL && new_foot > reclaimable_foot) {
        uint64_t projected = (store->mem_used_total - reclaimable_foot) + new_foot;
        if (projected > store->mem_limit_bytes) {
            pthread_mutex_unlock(&store->acct_lock);
            free(new_blob);
            if (count_enospc_failure) {
                atomic_fetch_add_explicit(&store->failed_writes, 1ULL,
                                          memory_order_relaxed);
            }
            return ENOSPC;
        }
    }

    acct_dec_slot_state(store, old_state);
    store->compr_data_bytes -= (uint64_t)old_size;

    acct_inc_slot_state(store, new_state);
    store->compr_data_bytes += (uint64_t)new_size;
    store->mem_used_total += new_foot;
    if (store->mem_used_total > store->mem_used_max) {
        store->mem_used_max = store->mem_used_total;
    }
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

    /* If blob_shared was set, snap_slots[p] inherits old_blob's sole table token */
    if (old_blob != NULL && !blob_shared) {
        zram_blob_release(store, old_blob, false);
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
        } else if (blob == NULL) {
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
    return zram_read_table(store, true, offset, len == 0U ? buf : buf, len, bytes_read_out);
}

static inline void zram_raise_high_water(zram_store_t *store, uint32_t end_page)
{
    uint32_t cur = (uint32_t)atomic_load_explicit(&store->high_water_pages,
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

        zram_slot_t *slot = &store->slots[page_idx];
        int rc = 0;

        if (in_page == 0U && chunk == ZRAM_PAGE_SIZE) {
            if (((uintptr_t)src & (sizeof(uint64_t) - 1U)) == 0U) {
                rc = zram_commit_full_page(store, slot,
                                           (const uint64_t *)src, now_ns, true);
            } else {
                memcpy(aligned_page, src, ZRAM_PAGE_SIZE);
                rc = zram_commit_full_page(store, slot, aligned_page, now_ns, true);
            }
        } else {
            rc = zram_materialize_slot(store, slot, (uint8_t *)aligned_page);
            if (rc == 0) {
                memcpy((uint8_t *)aligned_page + in_page, src, chunk);
                rc = zram_commit_full_page(store, slot, aligned_page, now_ns, true);
            }
        }

        pthread_mutex_unlock(stripe);

        if (rc != 0) {
            if (done > 0U) {
                uint32_t end_p = (uint32_t)(((offset + done - 1ULL) >> ZRAM_PAGE_SHIFT) + 1ULL);
                zram_raise_high_water(store, end_p);
            }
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

    if (done > 0U) {
        uint32_t end_p = (uint32_t)(((offset + done - 1ULL) >> ZRAM_PAGE_SHIFT) + 1ULL);
        zram_raise_high_water(store, end_p);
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
    pthread_mutex_unlock(&store->acct_lock);

    if (old_blob != NULL && !blob_shared) {
        zram_blob_release(store, old_blob, false);
    }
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

    while (rem > 0ULL) {
        uint64_t page_idx = cur_off >> ZRAM_PAGE_SHIFT;
        size_t in_page = (size_t)(cur_off & (ZRAM_PAGE_SIZE - 1U));
        uint64_t max_in_page = (uint64_t)(ZRAM_PAGE_SIZE - in_page);
        size_t chunk = (rem < max_in_page) ? (size_t)rem : (size_t)max_in_page;

        pthread_mutex_t *stripe =
            &store->stripe_locks[page_idx % ZRAM_NUM_LOCK_STRIPES];
        pthread_mutex_lock(stripe);

        zram_slot_t *slot = &store->slots[page_idx];
        int rc = 0;

        if (in_page == 0U && chunk == ZRAM_PAGE_SIZE) {
            zram_free_slot_locked(store, slot);
        } else if (slot->state != ZRAM_PAGE_FREE &&
                   slot->state != ZRAM_PAGE_ZERO) {
            rc = zram_materialize_slot(store, slot, (uint8_t *)aligned_page);
            if (rc == 0) {
                memset((uint8_t *)aligned_page + in_page, 0, chunk);
                rc = zram_commit_full_page(store, slot, aligned_page,
                                           now_ns, false);
            }
        }

        pthread_mutex_unlock(stripe);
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
    uint32_t live_hw = (uint32_t)atomic_load_explicit(&store->high_water_pages,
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
            /* Foreground writer is actively streaming; stay idle */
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

    pthread_mutex_lock(&store->acct_lock);
    uint32_t cursor = store->compact_cursor;
    pthread_mutex_unlock(&store->acct_lock);

    uint32_t compacted = 0U;
    uint8_t raw_page[ZRAM_PAGE_SIZE];
    uint8_t zstd_buf[ZRAM_RAW_FALLBACK_BYTES];

    if (atomic_load_explicit(&store->snap_in_progress, memory_order_acquire)) {
        return 0;
    }

    uint32_t steps_done = 0U;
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
            (slot->flags & ZRAM_SLOT_ZSTD_INELIGIBLE) != 0U ||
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

        size_t zsize = ZSTD_compress(zstd_buf, sizeof(zstd_buf),
                                     raw_page, ZRAM_PAGE_SIZE, ZRAM_ZSTD_LEVEL);
        zram_blob_t *zblob = NULL;
        if (!ZSTD_isError(zsize) && zsize > 0U &&
            (zsize + ZRAM_ZSTD_MIN_SAVING_BYTES) <= (size_t)lz4_size) {
            zblob = zram_blob_alloc(ZRAM_PAGE_ZSTD, zstd_buf, (uint16_t)zsize);
        }

        if (atomic_load_explicit(&store->snap_in_progress, memory_order_acquire)) {
            free(zblob);
            zram_blob_release(store, lz4_blob, false);
            break;
        }

        pthread_mutex_lock(stripe);
        if (slot->blob == lz4_blob && slot->state == ZRAM_PAGE_COMPRESSED) {
            if (zblob != NULL) {
                uint16_t new_size = zblob->size;
                uint64_t new_foot = zram_alloc_footprint(new_size);
                bool blob_shared = (slot->flags & ZRAM_SLOT_BLOB_SHARED) != 0U;
                uint64_t reclaim_foot = blob_shared ? 0ULL : zram_alloc_footprint(lz4_size);

                pthread_mutex_lock(&store->acct_lock);
                bool fits = true;
                if (store->mem_limit_bytes > 0ULL && new_foot > reclaim_foot) {
                    if ((store->mem_used_total - reclaim_foot) + new_foot >
                        store->mem_limit_bytes) {
                        fits = false;
                    }
                }
                if (fits) {
                    store->pages_compressed--;
                    store->pages_zstd++;
                    store->compr_data_bytes -= (uint64_t)lz4_size;
                    store->compr_data_bytes += (uint64_t)new_size;
                    store->mem_used_total += new_foot;
                    if (store->mem_used_total > store->mem_used_max) {
                        store->mem_used_max = store->mem_used_total;
                    }
                    pthread_mutex_unlock(&store->acct_lock);

                    slot->blob = zblob;
                    slot->size = new_size;
                    slot->state = ZRAM_PAGE_ZSTD;
                    slot->flags &= ~ZRAM_SLOT_BLOB_SHARED;
                    zblob = NULL;

                    if (!blob_shared) {
                        zram_blob_release(store, lz4_blob, false);
                    }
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

        free(zblob);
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

    uint32_t live_hw = (uint32_t)atomic_load_explicit(&store->high_water_pages,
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
    out_stats->mem_used_total      = store->mem_used_total;
    out_stats->mem_used_max        = store->mem_used_total > store->mem_used_max
                                   ? store->mem_used_total : store->mem_used_max;
    out_stats->snapshot_active     = store->snapshot_active ? 1ULL : 0ULL;
    out_stats->snapshot_latency_us = store->snapshot_latency_us;
    pthread_mutex_unlock(&store->acct_lock);

    out_stats->read_ops            = atomic_load_explicit(&store->read_ops,
                                                          memory_order_relaxed);
    out_stats->write_ops           = atomic_load_explicit(&store->write_ops,
                                                          memory_order_relaxed);
    out_stats->discard_ops         = atomic_load_explicit(&store->discard_ops,
                                                          memory_order_relaxed);
    out_stats->failed_reads        = atomic_load_explicit(&store->failed_reads,
                                                          memory_order_relaxed);
    out_stats->failed_writes       = atomic_load_explicit(&store->failed_writes,
                                                          memory_order_relaxed);
    out_stats->rt_fastpath_writes  = atomic_load_explicit(&store->rt_fastpath_writes,
                                                          memory_order_relaxed);
    out_stats->std_writes          = atomic_load_explicit(&store->std_writes,
                                                          memory_order_relaxed);
    out_stats->bg_compactions      = atomic_load_explicit(&store->bg_compactions,
                                                          memory_order_relaxed);
    out_stats->snapshot_cow_faults = atomic_load_explicit(&store->snapshot_cow_faults,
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
