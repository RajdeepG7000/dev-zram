/*
 * zram_store.h - 4 KiB page-table compressed RAM backing store with zero-page
 * deduplication, priority-aware LZ4 fast path + idle Zstd compaction,
 * reference-counted <100 us Copy-on-Write snapshots, hard mem_limit
 * enforcement, discard reclamation, and striped PTHREAD_PRIO_INHERIT mutexes.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef ZRAM_STORE_H
#define ZRAM_STORE_H

#include "zram_protocol.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZRAM_NUM_LOCK_STRIPES 16U

typedef struct zram_store zram_store_t;

int zram_store_create(uint64_t disksize_bytes, uint64_t mem_limit_bytes,
                      zram_store_t **out_store);

void zram_store_destroy(zram_store_t *store);

int zram_store_read(zram_store_t *store, uint64_t offset,
                    void *buf, size_t len, size_t *bytes_read_out);

/* Read from immutable CoW point-in-time snapshot (/dev/zram0.snap) */
int zram_store_read_snapshot(zram_store_t *store, uint64_t offset,
                             void *buf, size_t len, size_t *bytes_read_out);

/* Priority-aware write: tracks RT fast-path vs standard caller writes */
int zram_store_write_prio(zram_store_t *store, uint64_t offset,
                          const void *buf, size_t len, bool is_rt_fastpath,
                          size_t *bytes_written_out);

int zram_store_write(zram_store_t *store, uint64_t offset,
                     const void *buf, size_t len, size_t *bytes_written_out);

int zram_store_discard(zram_store_t *store, uint64_t offset, uint64_t length);

int zram_store_reset(zram_store_t *store);

int zram_store_set_mem_limit(zram_store_t *store, uint64_t mem_limit_bytes);

/*
 * Atomically create/refresh a zero-payload-copy CoW snapshot of all slots in
 * <100 us by retaining existing refcounted compressed/raw blobs.
 */
int zram_store_snapshot(zram_store_t *store, zram_snap_info_t *out_info);

bool zram_store_has_snapshot(zram_store_t *store);

/*
 * Scan up to `max_pages` cold LZ4 pages (older than `min_age_ns` nanoseconds)
 * and recompress with Zstd (level 3) outside stripe locks when Zstd saves at
 * least ZRAM_ZSTD_MIN_SAVING_BYTES (64 B).
 */
int zram_store_compact_zstd(zram_store_t *store, uint32_t max_pages,
                            uint64_t min_age_ns, uint32_t *compacted_out);

int zram_store_get_stats(zram_store_t *store, zram_stats_t *out_stats);

int zram_store_get_pagemap(zram_store_t *store, zram_pagemap_req_t *req);

uint64_t zram_store_disksize(const zram_store_t *store);

#ifdef __cplusplus
}
#endif

#endif /* ZRAM_STORE_H */
