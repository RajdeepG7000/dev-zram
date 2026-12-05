/*
 * zram_store.h - 4 KiB page-table compressed RAM backing store with a bounded,
 * zero-runtime-malloc mmap size-class slab arena, zero-page deduplication,
 * lock-dropped LZ4 fast path + idle Zstd compaction, <100 us pointer-free CoW
 * snapshots, and 16 striped PTHREAD_PRIO_INHERIT mutexes.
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

/*
 * On QNX 8.0, every PTHREAD_PRIO_INHERIT mutex lock/unlock enters procnto via
 * SyncMutexLock/SyncMutexUnlock. 16 stripes = 4x the default 4-thread resmgr
 * pool (with full-page LZ4 + zero-check lock-dropped outside the mutex) while
 * cutting atomic CoW snapshot kernel traps 4x so snapshot_latency_us stays
 * well below <100 us even under heavy Core-0 contention.
 */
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

int zram_store_snapshot(zram_store_t *store, zram_snap_info_t *out_info);

bool zram_store_has_snapshot(zram_store_t *store);

int zram_store_compact_zstd(zram_store_t *store, uint32_t max_pages,
                            uint64_t min_age_ns, uint32_t *compacted_out);

int zram_store_get_stats(zram_store_t *store, zram_stats_t *out_stats);

int zram_store_get_pagemap(zram_store_t *store, zram_pagemap_req_t *req);

uint64_t zram_store_disksize(const zram_store_t *store);

#ifdef __cplusplus
}
#endif

#endif /* ZRAM_STORE_H */
