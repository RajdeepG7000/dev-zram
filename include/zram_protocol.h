/*
 * zram_protocol.h - Public wire protocol, statistics, dual-tier Zstd/LZ4 page
 * states, CoW snapshots, pre-allocated slab telemetry, and QNX 8.0 devctl()
 * definitions for dev-zram.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef ZRAM_PROTOCOL_H
#define ZRAM_PROTOCOL_H

#include <stdint.h>

#ifdef __QNX__
#include <devctl.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define ZRAM_PROTOCOL_VERSION       "1.0.0"
#define ZRAM_PAGE_SIZE              4096U
#define ZRAM_PAGE_SHIFT             12U
#define ZRAM_RAW_FALLBACK_BYTES     4032U
#define ZRAM_ZSTD_MIN_SAVING_BYTES  64U
#define ZRAM_DEFAULT_RT_PRIO_CUTOFF 15
#define ZRAM_PAGEMAP_MAX_ENTRIES    256U
#define ZRAM_DEFAULT_DEVICE_PATH    "/dev/zram0"

/* Page slot residency states */
typedef enum zram_page_state {
    ZRAM_PAGE_FREE       = 0,
    ZRAM_PAGE_ZERO       = 1,
    ZRAM_PAGE_COMPRESSED = 2, /* Fast deterministic LZ4 tier */
    ZRAM_PAGE_RAW        = 3, /* Uncompressed 4 KiB fallback */
    ZRAM_PAGE_ZSTD       = 4  /* Idle background Zstd-compacted tier */
} zram_page_state_t;

/* Device-wide telemetry & accounting snapshot */
typedef struct zram_stats {
    uint64_t disksize_bytes;
    uint64_t mem_limit_bytes;
    uint64_t orig_data_bytes;
    uint64_t compr_data_bytes;
    uint64_t mem_used_total;
    uint64_t mem_used_max;
    uint64_t pages_total;
    uint64_t pages_used;
    uint64_t pages_zero;
    uint64_t pages_compressed; /* LZ4 pages */
    uint64_t pages_raw;
    uint64_t pages_zstd;       /* Zstd-compacted pages */
    uint64_t read_ops;
    uint64_t write_ops;
    uint64_t discard_ops;
    uint64_t failed_reads;
    uint64_t failed_writes;
    /* v2 Dual-Tier + CoW Snapshot counters */
    uint64_t rt_fastpath_writes;
    uint64_t std_writes;
    uint64_t bg_compactions;
    uint64_t snapshot_active;
    uint64_t snapshot_latency_us;
    uint64_t snapshot_cow_faults;
    /* RTOS pre-allocated size-class slab arena telemetry */
    uint64_t slab_arena_bytes;
    uint64_t slab_used_bytes;
    uint64_t runtime_malloc_calls;
} zram_stats_t;

/* Byte-range descriptor for DCMD_ZRAM_DISCARD */
typedef struct zram_range {
    uint64_t offset;
    uint64_t length;
} zram_range_t;

/* Output telemetry returned immediately by DCMD_ZRAM_SNAPSHOT */
typedef struct zram_snap_info {
    uint64_t disksize_bytes;
    uint64_t pages_total;
    uint64_t pages_referenced;
    uint64_t snapshot_latency_us;
    uint64_t snapshot_generation;
} zram_snap_info_t;

/* Per-page residency entry returned by DCMD_ZRAM_GET_PAGEMAP */
typedef struct zram_page_info {
    uint32_t page_index;
    uint8_t  state;            /* 0=free, 1=zero, 2=compressed(lz4), 3=raw, 4=zstd */
    uint8_t  reserved;
    uint16_t compressed_bytes; /* 0 for free/zero, 1..4031 lz4/zstd, 4096 raw */
} zram_page_info_t;

/* Batch pagemap request/response (fits cleanly inside QNX 14-bit devctl size) */
typedef struct zram_pagemap_req {
    uint32_t         start_page;
    uint32_t         count;
    zram_page_info_t entries[ZRAM_PAGEMAP_MAX_ENTRIES];
} zram_pagemap_req_t;

/* QNX OS 8.0 <devctl.h> command codes */
#ifdef __QNX__
#define ZRAM_DCMD_CLASS         _DCMD_MISC
#define DCMD_ZRAM_GET_STATS     __DIOF(ZRAM_DCMD_CLASS, 0x40, zram_stats_t)
#define DCMD_ZRAM_RESET         __DION(ZRAM_DCMD_CLASS, 0x41)
#define DCMD_ZRAM_DISCARD       __DIOT(ZRAM_DCMD_CLASS, 0x42, zram_range_t)
#define DCMD_ZRAM_SET_MEMLIMIT  __DIOT(ZRAM_DCMD_CLASS, 0x43, uint64_t)
#define DCMD_ZRAM_GET_PAGEMAP   __DIOTF(ZRAM_DCMD_CLASS, 0x44, zram_pagemap_req_t)
#define DCMD_ZRAM_SNAPSHOT      __DIOF(ZRAM_DCMD_CLASS, 0x45, zram_snap_info_t)
#define DCMD_ZRAM_SNAPSHOT_NOW  __DION(ZRAM_DCMD_CLASS, 0x45)
#define DCMD_ZRAM_COMPACT       __DIOF(ZRAM_DCMD_CLASS, 0x46, uint32_t)
#endif

static inline const char *zram_page_state_name(uint8_t state)
{
    switch (state) {
    case ZRAM_PAGE_FREE:       return "free";
    case ZRAM_PAGE_ZERO:       return "zero";
    case ZRAM_PAGE_COMPRESSED: return "compressed";
    case ZRAM_PAGE_RAW:        return "raw";
    case ZRAM_PAGE_ZSTD:       return "zstd";
    default:                   return "unknown";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* ZRAM_PROTOCOL_H */
