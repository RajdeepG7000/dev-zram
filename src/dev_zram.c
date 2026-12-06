/*
 * dev_zram.c - Native Multi-Threaded QNX OS 8.0 Compressed RAM Block/Storage
 * Resource Manager v2 (/dev/zram0 + /dev/zram0.stats + /dev/zram0.snap).
 *
 * Strictly targets QNX SDP 8.0 (__QNX__):
 *  - dispatch_create_channel() + resmgr_attach() + iofunc_attr_init()
 *  - Full devb-loopback + fs-qnx6.so (/mnt/zram) compatibility:
 *      * S_IFREG | 0660 geometry + logical st_blocks = disksize / 512
 *      * IOFUNC_PC_SYNC_IO + io_sync returning EOK
 *      * DCMD_CAM_DEVINFO (DEV_NON_ROTATING, 4096-byte sector geometry)
 *      * SH_DENYNO concurrent open sharing + O_TRUNC protection
 *      * 512-byte boot probe + multi-IOV scatter-gather resmgr_msgread/write
 *  - Priority-aware fast-path LZ4 (ctp->info.priority >= --rt-prio-cutoff) +
 *    Priority-8 idle background libzstd compaction (--bg-zstd)
 *  - Sub-100 us zero-copy CoW incident snapshots (DCMD_ZRAM_SNAPSHOT -> .snap)
 *  - Optional QNX kernel trace user events via TraceEvent() (--trace)
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "dev_zram.c is a native QNX OS 8.0 resource manager (__QNX__ required)."
#endif

union _dispatch_context;
#define THREAD_POOL_PARAM_T union _dispatch_context

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/dcmd_cam.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resmgr.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/trace.h>
#include <share.h>

#include "zram_protocol.h"
#include "zram_store.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ZRAM_RESMGR_MSG_MAX      65536U
#define ZRAM_IO_CHUNK_BYTES      16384U
#define ZRAM_OCB_POOL_CAP        64U
#define ZRAM_BG_TICK_NS          25000000ULL  /* 25 ms compactor scan period */
#define ZRAM_BG_COLD_AGE_NS      80000000ULL  /* 80 ms idle threshold */
#define ZRAM_BG_PRIO             8

#define ZRAM_TRACE_EVT_LIFE      100
#define ZRAM_TRACE_EVT_READ      101
#define ZRAM_TRACE_EVT_WRITE     102
#define ZRAM_TRACE_EVT_DEVCTL    103
#define ZRAM_TRACE_EVT_STATS     104
#define ZRAM_TRACE_EVT_SNAPSHOT  105
#define ZRAM_TRACE_EVT_ZSTD      106

typedef enum zram_node_kind {
    ZRAM_NODE_BLOCK = 0,
    ZRAM_NODE_STATS = 1,
    ZRAM_NODE_SNAP  = 2
} zram_node_kind_t;

typedef struct zram_dev_node {
    iofunc_attr_t         attr;          /* Must be first member */
    iofunc_mount_t        mount;
    zram_node_kind_t      kind;
    zram_store_t         *store;
    struct zram_dev_node *snap_sibling;
    int                   rt_prio_cutoff;
    bool                  trace_enabled;
    atomic_uint_fast64_t  trace_seq;
    char                  dev_path[256];
} zram_dev_node_t;

typedef struct bg_compactor_ctx {
    zram_store_t    *store;
    zram_dev_node_t *node;
    pthread_mutex_t  mtx;
    pthread_cond_t   cv;
    bool             stop;
} bg_compactor_ctx_t;

static slog2_buffer_t g_slog_buf = NULL;
static atomic_bool    g_enospc_logged = ATOMIC_VAR_INIT(false);

/*
 * Static 64-slot OCB bitmap pool wired via iofunc_funcs_t so even open()/close()
 * perform zero runtime libc calloc()/free() calls.
 */
static pthread_mutex_t g_ocb_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_ocb_free_mask = UINT64_MAX;
static iofunc_ocb_t    g_ocb_pool[ZRAM_OCB_POOL_CAP];

static iofunc_ocb_t *zram_ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp;
    (void)attr;
    pthread_mutex_lock(&g_ocb_lock);
    if (g_ocb_free_mask == 0ULL) {
        pthread_mutex_unlock(&g_ocb_lock);
        errno = ENOMEM;
        return NULL;
    }
    unsigned idx = (unsigned)__builtin_ctzll(g_ocb_free_mask);
    g_ocb_free_mask &= ~(1ULL << idx);
    pthread_mutex_unlock(&g_ocb_lock);

    iofunc_ocb_t *ocb = &g_ocb_pool[idx];
    memset(ocb, 0, sizeof(*ocb));
    return ocb;
}

static void zram_ocb_free(iofunc_ocb_t *ocb)
{
    if (ocb == NULL) {
        return;
    }
    uintptr_t base = (uintptr_t)&g_ocb_pool[0];
    uintptr_t end  = (uintptr_t)&g_ocb_pool[ZRAM_OCB_POOL_CAP];
    uintptr_t ptr  = (uintptr_t)ocb;
    if (ptr >= base && ptr < end) {
        unsigned idx = (unsigned)((ptr - base) / sizeof(iofunc_ocb_t));
        pthread_mutex_lock(&g_ocb_lock);
        g_ocb_free_mask |= (1ULL << idx);
        pthread_mutex_unlock(&g_ocb_lock);
    }
}

static iofunc_funcs_t g_zram_ocb_funcs = {
    _IOFUNC_NFUNCS,
    zram_ocb_calloc,
    zram_ocb_free,
    NULL,
    NULL,
    NULL
};

static void zram_slog_init(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.buffer_set_name = "dev-zram";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 2; /* 8 KiB shared-memory ring */
    if (slog2_register(&cfg, &g_slog_buf, 0U) != 0) {
        g_slog_buf = NULL;
    }
}

static inline zram_dev_node_t *zram_node_from_ocb(iofunc_ocb_t *ocb)
{
    return (zram_dev_node_t *)ocb->attr;
}

static void zram_trace_str(const zram_dev_node_t *node, int code, const char *msg)
{
    if (node != NULL && node->trace_enabled && msg != NULL) {
        (void)TraceEvent((int)_NTO_TRACE_INSERTUSRSTREVENT, code, msg);
    }
}

static void zram_trace_io_sampled(zram_dev_node_t *node, int code,
                                  const char *op, uint64_t off, size_t len,
                                  int prio)
{
    if (node == NULL || !node->trace_enabled) {
        return;
    }
    uint64_t seq = atomic_fetch_add_explicit(&node->trace_seq, 1ULL,
                                             memory_order_relaxed);
    if (seq < 32ULL || (seq & 31ULL) == 0ULL) {
        char buf[112];
        (void)snprintf(buf, sizeof(buf),
                       "zram %s off=0x%" PRIx64 " len=%zu prio=%d",
                       op, off, len, prio);
        (void)TraceEvent((int)_NTO_TRACE_INSERTUSRSTREVENT, code, buf);
    }
}

static size_t zram_format_stats_json(const zram_dev_node_t *node,
                                     char *buf, size_t cap)
{
    zram_stats_t st;
    if (zram_store_get_stats(node->store, &st) != 0) {
        memset(&st, 0, sizeof(st));
    }

    double ratio = 1.0;
    double saved_pct = 0.0;
    if (st.orig_data_bytes > 0ULL) {
        if (st.compr_data_bytes > 0ULL) {
            ratio = (double)st.orig_data_bytes / (double)st.compr_data_bytes;
        } else {
            ratio = (double)ZRAM_PAGE_SIZE;
        }
        if (st.mem_used_total < st.orig_data_bytes) {
            saved_pct = 100.0 * (double)(st.orig_data_bytes - st.mem_used_total)
                      / (double)st.orig_data_bytes;
        }
    }

    uint64_t pages_free = (st.pages_total >= st.pages_used)
                        ? (st.pages_total - st.pages_used) : 0ULL;

    int n = snprintf(
        buf, cap,
        "{\n"
        "  \"schema_version\": \"%s\",\n"
        "  \"device\": \"%s\",\n"
        "  \"disksize_bytes\": %" PRIu64 ",\n"
        "  \"mem_limit_bytes\": %" PRIu64 ",\n"
        "  \"orig_data_bytes\": %" PRIu64 ",\n"
        "  \"compr_data_bytes\": %" PRIu64 ",\n"
        "  \"mem_used_total\": %" PRIu64 ",\n"
        "  \"mem_used_max\": %" PRIu64 ",\n"
        "  \"compression_ratio\": %.2f,\n"
        "  \"ram_saved_pct\": %.2f,\n"
        "  \"pages_total\": %" PRIu64 ",\n"
        "  \"pages_used\": %" PRIu64 ",\n"
        "  \"pages_free\": %" PRIu64 ",\n"
        "  \"pages_zero\": %" PRIu64 ",\n"
        "  \"pages_compressed\": %" PRIu64 ",\n"
        "  \"pages_zstd\": %" PRIu64 ",\n"
        "  \"pages_raw\": %" PRIu64 ",\n"
        "  \"read_ops\": %" PRIu64 ",\n"
        "  \"write_ops\": %" PRIu64 ",\n"
        "  \"rt_fastpath_writes\": %" PRIu64 ",\n"
        "  \"std_writes\": %" PRIu64 ",\n"
        "  \"bg_compactions\": %" PRIu64 ",\n"
        "  \"discard_ops\": %" PRIu64 ",\n"
        "  \"snapshot_active\": %" PRIu64 ",\n"
        "  \"snapshot_latency_us\": %" PRIu64 ",\n"
        "  \"snapshot_cow_faults\": %" PRIu64 ",\n"
        "  \"slab_arena_bytes\": %" PRIu64 ",\n"
        "  \"slab_used_bytes\": %" PRIu64 ",\n"
        "  \"runtime_malloc_calls\": %" PRIu64 ",\n"
        "  \"failed_reads\": %" PRIu64 ",\n"
        "  \"failed_writes\": %" PRIu64 "\n"
        "}\n",
        ZRAM_PROTOCOL_VERSION,
        node->dev_path,
        st.disksize_bytes,
        st.mem_limit_bytes,
        st.orig_data_bytes,
        st.compr_data_bytes,
        st.mem_used_total,
        st.mem_used_max,
        ratio,
        saved_pct,
        st.pages_total,
        st.pages_used,
        pages_free,
        st.pages_zero,
        st.pages_compressed,
        st.pages_zstd,
        st.pages_raw,
        st.read_ops,
        st.write_ops,
        st.rt_fastpath_writes,
        st.std_writes,
        st.bg_compactions,
        st.discard_ops,
        st.snapshot_active,
        st.snapshot_latency_us,
        st.snapshot_cow_faults,
        st.slab_arena_bytes,
        st.slab_used_bytes,
        st.runtime_malloc_calls,
        st.failed_reads,
        st.failed_writes);

    if (n < 0) {
        return 0U;
    }
    return ((size_t)n < cap) ? (size_t)n : (cap - 1U);
}

/*
 * Force SH_DENYNO share semantics so concurrent zramctl / flight-recorder /
 * devb-loopback opens never fail with EBUSY, and strip O_TRUNC so opening our
 * S_IFREG backing node never truncates attr->nbytes to 0.
 */
static int zram_io_open(resmgr_context_t *ctp, io_open_t *msg,
                        iofunc_attr_t *attr, void *extra)
{
    msg->connect.sflag = (uint16_t)((msg->connect.sflag & ~SH_MASK) | SH_DENYNO);
    msg->connect.ioflag &= ~(uint32_t)O_TRUNC;
    return iofunc_open_default(ctp, msg, attr, extra);
}

static int zram_io_sync(resmgr_context_t *ctp, io_sync_t *msg, iofunc_ocb_t *ocb)
{
    (void)ctp;
    (void)msg;
    (void)ocb;
    return EOK;
}

static int zram_io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, ocb, &nonblock);
    if (status != EOK) {
        return status;
    }

    zram_dev_node_t *node = zram_node_from_ocb(ocb);
    unsigned xtype = msg->i.xtype & _IO_XTYPE_MASK;
    off64_t req_offset = 0;
    bool update_ocb = false;

    if (xtype == _IO_XTYPE_NONE) {
        req_offset = ocb->offset;
        update_ocb = true;
    } else if (xtype == _IO_XTYPE_OFFSET) {
        struct _xtype_offset xoff;
        if (ctp->size >= sizeof(msg->i) + sizeof(xoff) &&
            (msg->i.combine_len & _IO_COMBINE_FLAG) == 0U) {
            memcpy(&xoff, (const uint8_t *)msg + sizeof(msg->i), sizeof(xoff));
        } else {
            if (resmgr_msgread(ctp, &xoff, sizeof(xoff),
                               ctp->offset + sizeof(msg->i)) !=
                (ssize_t)sizeof(xoff)) {
                return EFAULT;
            }
        }
        if (xoff.offset < 0) {
            return EINVAL;
        }
        req_offset = xoff.offset;
        update_ocb = false;
    } else {
        return ENOSYS;
    }

    size_t nbytes = (size_t)_IO_READ_GET_NBYTES(msg);

    if (node->kind == ZRAM_NODE_STATS) {
        char snap[2560];
        size_t snap_len = zram_format_stats_json(node, snap, sizeof(snap));
        node->attr.nbytes = (off_t)snap_len;
        zram_trace_str(node, ZRAM_TRACE_EVT_STATS, "zram read .stats");

        if ((uint64_t)req_offset >= (uint64_t)snap_len || nbytes == 0U) {
            _IO_SET_READ_NBYTES(ctp, 0);
            return _RESMGR_NPARTS(0);
        }

        size_t avail = snap_len - (size_t)req_offset;
        size_t to_copy = (nbytes < avail) ? nbytes : avail;

        if (resmgr_msgwrite(ctp, snap + (size_t)req_offset, to_copy, 0U) < 0) {
            return errno;
        }
        if (update_ocb) {
            ocb->offset = req_offset + (off64_t)to_copy;
        }
        node->attr.flags |= IOFUNC_ATTR_ATIME;
        _IO_SET_READ_NBYTES(ctp, (long)to_copy);
        return _RESMGR_NPARTS(0);
    }

    const bool is_snap = (node->kind == ZRAM_NODE_SNAP);
    if (is_snap && !zram_store_has_snapshot(node->store)) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    uint64_t disksize = zram_store_disksize(node->store);
    if ((uint64_t)req_offset >= disksize || nbytes == 0U) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    uint64_t avail = disksize - (uint64_t)req_offset;
    size_t total_to_read = (nbytes > avail) ? (size_t)avail : nbytes;

    zram_trace_io_sampled(node, ZRAM_TRACE_EVT_READ,
                          is_snap ? "read_snap" : "read",
                          (uint64_t)req_offset, total_to_read,
                          (int)ctp->info.priority);

    /* Release attribute lock so worker threads decompress concurrently */
    iofunc_attr_unlock(&node->attr);

    if (total_to_read <= ctp->msg_max_size &&
        (msg->i.combine_len & _IO_COMBINE_FLAG) == 0U) {
        size_t got = 0U;
        int rc = is_snap
            ? zram_store_read_snapshot(node->store, (uint64_t)req_offset,
                                       ctp->msg, total_to_read, &got)
            : zram_store_read(node->store, (uint64_t)req_offset,
                              ctp->msg, total_to_read, &got);
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }
        if (update_ocb) {
            ocb->offset = req_offset + (off64_t)got;
        }
        node->attr.flags |= IOFUNC_ATTR_ATIME;
        _IO_SET_READ_NBYTES(ctp, (long)got);
        return _RESMGR_PTR(ctp, ctp->msg, got);
    }

    /* Multi-IOV / arbitrarily large (>64 KiB) scatter-gather read loop */
    uint8_t chunk_buf[ZRAM_IO_CHUNK_BYTES];
    size_t sent = 0U;
    int rc = 0;

    while (sent < total_to_read) {
        size_t want = total_to_read - sent;
        if (want > sizeof(chunk_buf)) {
            want = sizeof(chunk_buf);
        }
        size_t got = 0U;
        rc = is_snap
            ? zram_store_read_snapshot(node->store, (uint64_t)req_offset + sent,
                                       chunk_buf, want, &got)
            : zram_store_read(node->store, (uint64_t)req_offset + sent,
                              chunk_buf, want, &got);
        if (rc != 0 || got == 0U) {
            break;
        }
        if (resmgr_msgwrite(ctp, chunk_buf, got, sent) < 0) {
            rc = errno;
            break;
        }
        sent += got;
    }

    iofunc_attr_lock(&node->attr);
    if (rc != 0) {
        return rc;
    }
    if (update_ocb) {
        ocb->offset = req_offset + (off64_t)sent;
    }
    node->attr.flags |= IOFUNC_ATTR_ATIME;
    _IO_SET_READ_NBYTES(ctp, (long)sent);
    return _RESMGR_NPARTS(0);
}

static int zram_io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    zram_dev_node_t *node = zram_node_from_ocb(ocb);
    if (node->kind != ZRAM_NODE_BLOCK) {
        return EROFS;
    }

    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, ocb, &nonblock);
    if (status != EOK) {
        return status;
    }

    unsigned xtype = msg->i.xtype & _IO_XTYPE_MASK;
    off64_t req_offset = 0;
    bool update_ocb = false;
    size_t hdr_bytes = sizeof(msg->i);

    if (xtype == _IO_XTYPE_NONE) {
        req_offset = ocb->offset;
        update_ocb = true;
        hdr_bytes = sizeof(msg->i);
    } else if (xtype == _IO_XTYPE_OFFSET) {
        struct _xtype_offset xoff;
        if (ctp->size >= sizeof(msg->i) + sizeof(xoff) &&
            (msg->i.combine_len & _IO_COMBINE_FLAG) == 0U) {
            memcpy(&xoff, (const uint8_t *)msg + sizeof(msg->i), sizeof(xoff));
        } else {
            if (resmgr_msgread(ctp, &xoff, sizeof(xoff),
                               ctp->offset + sizeof(msg->i)) !=
                (ssize_t)sizeof(xoff)) {
                return EFAULT;
            }
        }
        if (xoff.offset < 0) {
            return EINVAL;
        }
        req_offset = xoff.offset;
        update_ocb = false;
        hdr_bytes = sizeof(msg->i) + sizeof(xoff);
    } else {
        return ENOSYS;
    }

    size_t nbytes = (size_t)_IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    int caller_prio = (int)ctp->info.priority;
    bool is_rt = (caller_prio >= node->rt_prio_cutoff);

    zram_trace_io_sampled(node, ZRAM_TRACE_EVT_WRITE,
                          is_rt ? "write_rt" : "write",
                          (uint64_t)req_offset, nbytes, caller_prio);

    /* Release attribute lock so worker threads compress concurrently */
    iofunc_attr_unlock(&node->attr);

    size_t total_written = 0U;
    int rc = 0;

    if ((msg->i.combine_len & _IO_COMBINE_FLAG) == 0U &&
        ctp->size >= hdr_bytes &&
        nbytes <= (ctp->size - hdr_bytes)) {
        const uint8_t *payload = (const uint8_t *)msg + hdr_bytes;
        rc = zram_store_write_prio(node->store, (uint64_t)req_offset,
                                   payload, nbytes, is_rt, &total_written);
    } else {
        /* Multi-IOV / arbitrarily large (>64 KiB) scatter-gather write loop */
        uint8_t chunk_buf[ZRAM_IO_CHUNK_BYTES];
        size_t rem = nbytes;
        while (rem > 0U) {
            size_t chunk = (rem > sizeof(chunk_buf)) ? sizeof(chunk_buf) : rem;
            ssize_t got = resmgr_msgread(ctp, chunk_buf, chunk,
                                         ctp->offset + hdr_bytes + total_written);
            if (got <= 0) {
                rc = (got < 0) ? errno : EFAULT;
                break;
            }
            size_t step_written = 0U;
            rc = zram_store_write_prio(node->store,
                                       (uint64_t)req_offset + total_written,
                                       chunk_buf, (size_t)got,
                                       (total_written == 0U) ? is_rt : false,
                                       &step_written);
            total_written += step_written;
            if (rc != 0) {
                break;
            }
            rem -= (size_t)got;
        }
    }

    if (rc == ENOSPC &&
        !atomic_exchange_explicit(&g_enospc_logged, true, memory_order_relaxed) &&
        g_slog_buf != NULL) {
        zram_stats_t est;
        if (zram_store_get_stats(node->store, &est) == 0) {
            (void)slog2f(g_slog_buf, 102U, SLOG2_WARNING,
                         "dev-zram: mem_limit/slab ENOSPC enforced on %s "
                         "(slab_used=%" PRIu64 "/%" PRIu64 " B, mem_limit=%" PRIu64 " B)",
                         node->dev_path, est.slab_used_bytes,
                         est.slab_arena_bytes, est.mem_limit_bytes);
        }
    }

    iofunc_attr_lock(&node->attr);
    if (rc != 0 && total_written == 0U) {
        return rc;
    }

    if (update_ocb) {
        ocb->offset = req_offset + (off64_t)total_written;
    }
    node->attr.flags |= (IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME);
    _IO_SET_WRITE_NBYTES(ctp, (long)total_written);
    return _RESMGR_NPARTS(0);
}

static int zram_io_stat(resmgr_context_t *ctp, io_stat_t *msg, iofunc_ocb_t *ocb)
{
    zram_dev_node_t *node = zram_node_from_ocb(ocb);
    uint64_t logical_bytes = 0ULL;

    if (node->kind == ZRAM_NODE_STATS) {
        char snap[2560];
        size_t snap_len = zram_format_stats_json(node, snap, sizeof(snap));
        logical_bytes = (uint64_t)snap_len;
    } else if (node->kind == ZRAM_NODE_SNAP) {
        logical_bytes = zram_store_has_snapshot(node->store)
                      ? zram_store_disksize(node->store) : 0ULL;
    } else {
        logical_bytes = zram_store_disksize(node->store);
    }
    node->attr.nbytes = (off_t)logical_bytes;

    unsigned fmt = msg->i.format;
    unsigned len = 0U;
    (void)iofunc_time_update(&node->attr);
    int rc = iofunc_stat_format(ctp, &node->attr, &fmt, &msg->o, &len);
    if (rc != EOK) {
        return rc;
    }

    if (node->kind != ZRAM_NODE_STATS && fmt == _STAT_FORM_T64_2008) {
        msg->o.st_size      = (off_t)logical_bytes;
        msg->o.st_blksize   = (blksize_t)ZRAM_PAGE_SIZE;
        msg->o.st_blocksize = (blksize_t)ZRAM_PAGE_SIZE;
        msg->o.st_nblocks   = (_Int32t)(logical_bytes / ZRAM_PAGE_SIZE);
        /* Always report logical 512B blocks (never compressed physical blocks) */
        msg->o.st_blocks    = (blkcnt_t)(logical_bytes / 512ULL);
    }

    return _RESMGR_PTR(ctp, &msg->o, len);
}

static int zram_io_lseek(resmgr_context_t *ctp, io_lseek_t *msg, iofunc_ocb_t *ocb)
{
    zram_dev_node_t *node = zram_node_from_ocb(ocb);
    if (node->kind == ZRAM_NODE_STATS) {
        char snap[2560];
        size_t snap_len = zram_format_stats_json(node, snap, sizeof(snap));
        node->attr.nbytes = (off_t)snap_len;
    } else if (node->kind == ZRAM_NODE_SNAP) {
        node->attr.nbytes = zram_store_has_snapshot(node->store)
                          ? (off_t)zram_store_disksize(node->store) : 0;
    } else {
        node->attr.nbytes = (off_t)zram_store_disksize(node->store);
    }
    return iofunc_lseek_default(ctp, msg, ocb);
}

static int zram_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }

    zram_dev_node_t *node = zram_node_from_ocb(ocb);
    int dcmd = msg->i.dcmd;

    switch (dcmd) {
    case DCMD_CAM_DEVINFO: {
        if (node->kind == ZRAM_NODE_STATS) {
            return ENOTTY;
        }
        uint64_t dsz = zram_store_disksize(node->store);
        uint64_t sctrs = dsz / ZRAM_PAGE_SIZE;

        cam_devinfo_t info;
        memset(&info, 0, sizeof(info));
        info.sctr_size   = ZRAM_PAGE_SIZE;
        info.num_sctrs64 = sctrs;
        info.num_sctrs   = (sctrs > (uint64_t)UINT32_MAX)
                         ? UINT32_MAX : (uint32_t)sctrs;
        if (sctrs >= 64ULL && (sctrs % 64ULL) == 0ULL) {
            info.heads     = 1U;
            info.tracks    = 64U;
            info.cylinders = (uint32_t)(sctrs / 64ULL);
        } else {
            info.heads     = 1U;
            info.tracks    = 1U;
            info.cylinders = info.num_sctrs;
        }
        info.flags = DEV_NON_ROTATING |
                     ((node->kind == ZRAM_NODE_SNAP) ? DEV_RDONLY : 0U);
        info.type  = D_DIR_ACC;
        info.xfer_len_max         = 256U;
        info.xfer_len_optimal     = 16U;
        info.xfer_len_granularity = 1U;

        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(info);
        memcpy(_DEVCTL_DATA(msg->o), &info, sizeof(info));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(info));
    }

    case DCMD_ZRAM_GET_STATS: {
        zram_trace_str(node, ZRAM_TRACE_EVT_DEVCTL, "zram devctl GET_STATS");
        zram_stats_t st;
        int rc = zram_store_get_stats(node->store, &st);
        if (rc != 0) {
            return rc;
        }
        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(st);
        memcpy(_DEVCTL_DATA(msg->o), &st, sizeof(st));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(st));
    }

    case DCMD_ZRAM_RESET: {
        if (node->kind != ZRAM_NODE_BLOCK || (ocb->ioflag & _IO_FLAG_WR) == 0) {
            return EBADF;
        }
        zram_trace_str(node, ZRAM_TRACE_EVT_DEVCTL, "zram devctl RESET");
        iofunc_attr_unlock(&node->attr);
        int rc = zram_store_reset(node->store);
        if (rc == 0) {
            atomic_store_explicit(&g_enospc_logged, false, memory_order_relaxed);
            if (node->snap_sibling != NULL) {
                iofunc_attr_lock(&node->snap_sibling->attr);
                node->snap_sibling->attr.nbytes = 0;
                iofunc_attr_unlock(&node->snap_sibling->attr);
            }
        }
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }
        node->attr.flags |= (IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME);
        memset(&msg->o, 0, sizeof(msg->o));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    case DCMD_ZRAM_DISCARD: {
        if (node->kind != ZRAM_NODE_BLOCK || (ocb->ioflag & _IO_FLAG_WR) == 0) {
            return EBADF;
        }
        zram_range_t rng;
        if (resmgr_msgread(ctp, &rng, sizeof(rng),
                           ctp->offset + sizeof(msg->i)) !=
            (ssize_t)sizeof(rng)) {
            return EFAULT;
        }
        if (node->trace_enabled) {
            char tbuf[96];
            (void)snprintf(tbuf, sizeof(tbuf),
                           "zram devctl DISCARD off=0x%" PRIx64 " len=%" PRIu64,
                           rng.offset, rng.length);
            zram_trace_str(node, ZRAM_TRACE_EVT_DEVCTL, tbuf);
        }
        iofunc_attr_unlock(&node->attr);
        int rc = zram_store_discard(node->store, rng.offset, rng.length);
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }
        node->attr.flags |= (IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME);
        memset(&msg->o, 0, sizeof(msg->o));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    case DCMD_ZRAM_SET_MEMLIMIT: {
        if (node->kind != ZRAM_NODE_BLOCK || (ocb->ioflag & _IO_FLAG_WR) == 0) {
            return EBADF;
        }
        uint64_t limit_bytes = 0ULL;
        if (resmgr_msgread(ctp, &limit_bytes, sizeof(limit_bytes),
                           ctp->offset + sizeof(msg->i)) !=
            (ssize_t)sizeof(limit_bytes)) {
            return EFAULT;
        }
        if (node->trace_enabled) {
            char tbuf[96];
            (void)snprintf(tbuf, sizeof(tbuf),
                           "zram devctl SET_MEMLIMIT bytes=%" PRIu64,
                           limit_bytes);
            zram_trace_str(node, ZRAM_TRACE_EVT_DEVCTL, tbuf);
        }
        int rc = zram_store_set_mem_limit(node->store, limit_bytes);
        if (rc != 0) {
            return rc;
        }
        memset(&msg->o, 0, sizeof(msg->o));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    case DCMD_ZRAM_GET_PAGEMAP: {
        zram_trace_str(node, ZRAM_TRACE_EVT_DEVCTL, "zram devctl GET_PAGEMAP");
        uint32_t hdr[2] = { 0U, ZRAM_PAGEMAP_MAX_ENTRIES };
        if (resmgr_msgread(ctp, hdr, sizeof(hdr),
                           ctp->offset + sizeof(msg->i)) !=
            (ssize_t)sizeof(hdr)) {
            return EFAULT;
        }
        zram_pagemap_req_t req;
        memset(&req, 0, sizeof(req));
        req.start_page = hdr[0];
        req.count = hdr[1];

        iofunc_attr_unlock(&node->attr);
        int rc = zram_store_get_pagemap(node->store, &req);
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }

        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(req);
        memcpy(_DEVCTL_DATA(msg->o), &req, sizeof(req));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(req));
    }

    case DCMD_ZRAM_SNAPSHOT:
    case DCMD_ZRAM_SNAPSHOT_NOW: {
        zram_snap_info_t sinfo;
        memset(&sinfo, 0, sizeof(sinfo));

        iofunc_attr_unlock(&node->attr);
        int rc = zram_store_snapshot(node->store, &sinfo);
        if (rc == 0) {
            if (node->snap_sibling != NULL) {
                iofunc_attr_lock(&node->snap_sibling->attr);
                node->snap_sibling->attr.nbytes = (off_t)sinfo.disksize_bytes;
                node->snap_sibling->attr.flags |=
                    (IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME);
                iofunc_attr_unlock(&node->snap_sibling->attr);
            }
            if (g_slog_buf != NULL) {
                (void)slog2f(g_slog_buf, 105U, SLOG2_INFO,
                             "dev-zram: CoW snapshot gen=%" PRIu64
                             " pages_ref=%" PRIu64 " latency_us=%" PRIu64
                             " on %s.snap",
                             sinfo.snapshot_generation,
                             sinfo.pages_referenced,
                             sinfo.snapshot_latency_us,
                             node->dev_path);
            }
        }
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }

        if (node->trace_enabled) {
            char tbuf[112];
            (void)snprintf(tbuf, sizeof(tbuf),
                           "zram snapshot gen=%" PRIu64 " pages=%" PRIu64
                           " lat_us=%" PRIu64,
                           sinfo.snapshot_generation,
                           sinfo.pages_referenced,
                           sinfo.snapshot_latency_us);
            zram_trace_str(node, ZRAM_TRACE_EVT_SNAPSHOT, tbuf);
        }

        memset(&msg->o, 0, sizeof(msg->o));
        if (dcmd == DCMD_ZRAM_SNAPSHOT) {
            msg->o.nbytes = sizeof(sinfo);
            memcpy(_DEVCTL_DATA(msg->o), &sinfo, sizeof(sinfo));
            return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(sinfo));
        }
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    case DCMD_ZRAM_COMPACT: {
        uint32_t compacted = 0U;
        iofunc_attr_unlock(&node->attr);
        int rc = zram_store_compact_zstd(node->store, 0U, 0ULL, &compacted);
        iofunc_attr_lock(&node->attr);
        if (rc != 0) {
            return rc;
        }
        if (node->trace_enabled) {
            char tbuf[96];
            (void)snprintf(tbuf, sizeof(tbuf),
                           "zram compact zstd_pages=%" PRIu32, compacted);
            zram_trace_str(node, ZRAM_TRACE_EVT_ZSTD, tbuf);
        }
        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.nbytes = sizeof(compacted);
        memcpy(_DEVCTL_DATA(msg->o), &compacted, sizeof(compacted));
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(compacted));
    }

    default:
        return ENOTTY;
    }
}

static void *bg_compactor_thread_fn(void *arg)
{
    bg_compactor_ctx_t *ctx = (bg_compactor_ctx_t *)arg;

    /* Run background Zstd compaction at low QNX priority 8 so Priority-25 RT
     * threads always preempt immediately. */
    (void)pthread_setschedprio(pthread_self(), ZRAM_BG_PRIO);

    pthread_mutex_lock(&ctx->mtx);
    while (!ctx->stop) {
        struct timespec ts;
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t nsec = (uint64_t)ts.tv_nsec + ZRAM_BG_TICK_NS;
        ts.tv_sec += (time_t)(nsec / 1000000000ULL);
        ts.tv_nsec = (long)(nsec % 1000000000ULL);

        (void)pthread_cond_timedwait(&ctx->cv, &ctx->mtx, &ts);
        if (ctx->stop) {
            break;
        }
        pthread_mutex_unlock(&ctx->mtx);

        uint32_t compacted = 0U;
        (void)zram_store_compact_zstd(ctx->store, 256U,
                                      ZRAM_BG_COLD_AGE_NS, &compacted);
        if (compacted > 0U && ctx->node != NULL && ctx->node->trace_enabled) {
            char tbuf[96];
            (void)snprintf(tbuf, sizeof(tbuf),
                           "zram bg_zstd compacted=%" PRIu32, compacted);
            zram_trace_str(ctx->node, ZRAM_TRACE_EVT_ZSTD, tbuf);
        }

        pthread_mutex_lock(&ctx->mtx);
    }
    pthread_mutex_unlock(&ctx->mtx);
    return NULL;
}

static int parse_size_bytes(const char *str, uint64_t *out)
{
    if (str == NULL || out == NULL) {
        return -1;
    }
    const char *p = str;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0' || *p == '-') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(p, &end, 0);
    if (errno != 0 || end == p) {
        return -1;
    }

    uint64_t mult = 1ULL;
    if (*end != '\0') {
        char sfx = (char)toupper((unsigned char)end[0]);
        if (sfx == 'K') {
            mult = 1024ULL;
        } else if (sfx == 'M') {
            mult = 1024ULL * 1024ULL;
        } else if (sfx == 'G') {
            mult = 1024ULL * 1024ULL * 1024ULL;
        } else {
            return -1;
        }
        if (end[1] != '\0') {
            if (toupper((unsigned char)end[1]) == 'B' && end[2] == '\0') {
                /* KB / MB / GB */
            } else if (toupper((unsigned char)end[1]) == 'I' &&
                       toupper((unsigned char)end[2]) == 'B' &&
                       end[3] == '\0') {
                /* KiB / MiB / GiB */
            } else {
                return -1;
            }
        }
    }

    if (val > UINT64_MAX / mult) {
        return -1;
    }
    *out = (uint64_t)val * mult;
    return 0;
}

static int apply_inherited_runmask(uint64_t mask, uint64_t *effective_out)
{
    unsigned num_cpu = _syspage_ptr->num_cpu;
    if (num_cpu == 0U) {
        num_cpu = 1U;
    }
    int rsize = RMSK_SIZE(num_cpu);
    size_t buf_bytes = sizeof(int) + 2U * (size_t)rsize * sizeof(unsigned);
    void *buf = calloc(1U, buf_bytes);
    if (buf == NULL) {
        return ENOMEM;
    }

    int *sizep = (int *)buf;
    unsigned *rmask = (unsigned *)((char *)buf + sizeof(int));
    unsigned *imask = rmask + rsize;
    *sizep = rsize;

    uint64_t eff = 0ULL;
    unsigned limit = (num_cpu < 64U) ? num_cpu : 64U;
    for (unsigned cpu = 0U; cpu < limit; ++cpu) {
        if ((mask & (1ULL << cpu)) != 0ULL) {
            RMSK_SET(cpu, rmask);
            RMSK_SET(cpu, imask);
            eff |= (1ULL << cpu);
        }
    }
    if (eff == 0ULL) {
        free(buf);
        return EINVAL;
    }

    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, buf) == -1) {
        int err = errno;
        free(buf);
        return (err != 0) ? err : EPERM;
    }

    free(buf);
    if (effective_out != NULL) {
        *effective_out = eff;
    }
    return 0;
}

/*
 * Lock down unneeded QNX 8.0 microkernel abilities (root + nonroot) once paths
 * are attached and the static POOL_FLAG_RESERVE worker pool is running.
 */
static int apply_procmgr_sandbox(void)
{
    const unsigned deny_lock = PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT |
                               PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
    int rc = procmgr_ability(
        0,
        deny_lock | PROCMGR_AID_SPAWN,
        deny_lock | PROCMGR_AID_FORK,
        deny_lock | PROCMGR_AID_PATHSPACE,
        deny_lock | PROCMGR_AID_MOUNTIFS,
        deny_lock | PROCMGR_AID_SETUID,
        deny_lock | PROCMGR_AID_SETGID,
        deny_lock | PROCMGR_AID_CHROOT,
        deny_lock | PROCMGR_AID_REBOOT,
        deny_lock | PROCMGR_AID_MEM_PHYS,
        PROCMGR_AID_EOL);
    return (rc == EOK) ? 0 : ((rc > 0) ? rc : errno);
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options] [device]\n"
            "Options:\n"
            "  -d, --device <path>         Device path (default: /dev/zram0)\n"
            "  -s, --size <bytes>          Logical disk size, e.g. 32M (default: 32M)\n"
            "  -m, --mem-limit <bytes>     Physical compressed RAM limit, 0=none (default: 16M)\n"
            "  -t, --threads <count>       Worker thread pool count (default: 4)\n"
            "  -r, --runmask <hex>         QNX CPU core affinity mask for all threads (e.g. 0x1)\n"
            "      --bg-zstd               Enable Priority-8 idle Zstd cold-page compactor\n"
            "  -p, --rt-prio-cutoff <prio> RT fast-path priority cutoff (default: 15)\n"
            "      --trace                 Emit QNX TraceEvent() user trace markers\n"
            "      --daemon                Run in background via procmgr_daemon()\n"
            "  -h, --help                  Show this help message\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *dev_path = ZRAM_DEFAULT_DEVICE_PATH;
    uint64_t disksize_bytes = 32ULL * 1024ULL * 1024ULL;
    uint64_t mem_limit_bytes = 16ULL * 1024ULL * 1024ULL;
    unsigned num_threads = 4U;
    int rt_prio_cutoff = ZRAM_DEFAULT_RT_PRIO_CUTOFF;
    uint64_t runmask = 0ULL;
    bool have_runmask = false;
    bool bg_zstd = false;
    bool trace_enabled = false;
    bool daemonize = false;

    static const struct option long_opts[] = {
        { "device",         required_argument, NULL, 'd' },
        { "size",           required_argument, NULL, 's' },
        { "mem-limit",      required_argument, NULL, 'm' },
        { "threads",        required_argument, NULL, 't' },
        { "rt-prio-cutoff", required_argument, NULL, 'p' },
        { "runmask",        required_argument, NULL, 'r' },
        { "bg-zstd",        no_argument,       NULL,  3  },
        { "trace",          no_argument,       NULL,  1  },
        { "daemon",         no_argument,       NULL,  2  },
        { "help",           no_argument,       NULL, 'h' },
        { NULL,             0,                 NULL,  0  }
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "d:s:m:t:p:r:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'd':
            dev_path = optarg;
            break;
        case 's':
            if (parse_size_bytes(optarg, &disksize_bytes) != 0) {
                fprintf(stderr, "dev-zram: invalid --size '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'm':
            if (parse_size_bytes(optarg, &mem_limit_bytes) != 0) {
                fprintf(stderr, "dev-zram: invalid --mem-limit '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 't': {
            const char *p = optarg;
            while (isspace((unsigned char)*p)) {
                p++;
            }
            char *end = NULL;
            errno = 0;
            unsigned long v = (*p != '-' && *p != '\0') ? strtoul(p, &end, 10) : 0UL;
            if (errno != 0 || end == p || *end != '\0' || v < 1UL || v > 64UL) {
                fprintf(stderr, "dev-zram: --threads must be 1..64\n");
                return EXIT_FAILURE;
            }
            num_threads = (unsigned)v;
            break;
        }
        case 'p': {
            char *end = NULL;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno != 0 || end == optarg || *end != '\0' || v < 1L || v > 255L) {
                fprintf(stderr, "dev-zram: --rt-prio-cutoff must be 1..255\n");
                return EXIT_FAILURE;
            }
            rt_prio_cutoff = (int)v;
            break;
        }
        case 'r': {
            const char *p = optarg;
            while (isspace((unsigned char)*p)) {
                p++;
            }
            char *end = NULL;
            errno = 0;
            unsigned long long v = (*p != '-' && *p != '\0')
                                 ? strtoull(p, &end, 0) : 0ULL;
            if (errno != 0 || end == p || *end != '\0' || v == 0ULL) {
                fprintf(stderr, "dev-zram: invalid --runmask '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            runmask = (uint64_t)v;
            have_runmask = true;
            break;
        }
        case 3:
            bg_zstd = true;
            break;
        case 1:
            trace_enabled = true;
            break;
        case 2:
            daemonize = true;
            break;
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind < argc) {
        dev_path = argv[optind++];
    }
    if (optind < argc) {
        fprintf(stderr, "dev-zram: unexpected argument '%s'\n", argv[optind]);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (disksize_bytes < ZRAM_PAGE_SIZE ||
        (disksize_bytes % ZRAM_PAGE_SIZE) != 0ULL) {
        fprintf(stderr,
                "dev-zram: --size (%" PRIu64 ") must be a non-zero multiple of %u\n",
                disksize_bytes, ZRAM_PAGE_SIZE);
        return EXIT_FAILURE;
    }

    if (strlen(dev_path) + 8U >= sizeof(((zram_dev_node_t *)0)->dev_path)) {
        fprintf(stderr, "dev-zram: --device path too long\n");
        return EXIT_FAILURE;
    }

    int existing_fd = sopen(dev_path, O_RDONLY, SH_DENYNO);
    if (existing_fd >= 0) {
        (void)close(existing_fd);
        fprintf(stderr,
                "dev-zram: %s is already active (stop existing daemon first)\n",
                dev_path);
        return EXIT_FAILURE;
    }

    uint64_t effective_runmask = 0ULL;
    if (have_runmask) {
        int rrc = apply_inherited_runmask(runmask, &effective_runmask);
        if (rrc != 0) {
            fprintf(stderr,
                    "dev-zram: failed to apply --runmask 0x%" PRIx64
                    " (num_cpu=%u): %s\n",
                    runmask, (unsigned)_syspage_ptr->num_cpu, strerror(rrc));
            return EXIT_FAILURE;
        }
    }

    char stats_path[272];
    char snap_path[272];
    (void)snprintf(stats_path, sizeof(stats_path), "%s.stats", dev_path);
    (void)snprintf(snap_path, sizeof(snap_path), "%s.snap", dev_path);

    zram_slog_init();

    {
        pthread_mutexattr_t ocb_mattr;
        if (pthread_mutexattr_init(&ocb_mattr) == 0) {
            (void)pthread_mutexattr_setprotocol(&ocb_mattr, PTHREAD_PRIO_INHERIT);
            (void)pthread_mutex_init(&g_ocb_lock, &ocb_mattr);
            (void)pthread_mutexattr_destroy(&ocb_mattr);
        }
    }

    zram_store_t *store = NULL;
    int rc = zram_store_create(disksize_bytes, mem_limit_bytes, &store);
    if (rc != 0) {
        fprintf(stderr, "dev-zram: zram_store_create failed: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }

    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGINT);
    sigaddset(&sigset, SIGTERM);
    (void)pthread_sigmask(SIG_BLOCK, &sigset, NULL);

    int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK);
    if (chid == -1) {
        perror("dev-zram: ChannelCreate");
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    dispatch_t *dpp = dispatch_create_channel(chid, 0U);
    if (dpp == NULL) {
        perror("dev-zram: dispatch_create_channel");
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);

    connect_funcs.open = zram_io_open;

    io_funcs.read    = zram_io_read;
    io_funcs.read64  = zram_io_read;
    io_funcs.write   = zram_io_write;
    io_funcs.write64 = zram_io_write;
    io_funcs.stat    = zram_io_stat;
    io_funcs.lseek   = zram_io_lseek;
    io_funcs.devctl  = zram_io_devctl;
    io_funcs.sync    = zram_io_sync;

    zram_dev_node_t snap_node;
    memset(&snap_node, 0, sizeof(snap_node));
    iofunc_attr_init(&snap_node.attr, S_IFREG | 0444, NULL, NULL);
    snap_node.mount.conf = IOFUNC_PC_SYNC_IO;
    snap_node.mount.blocksize = (int32_t)ZRAM_PAGE_SIZE;
    snap_node.mount.funcs = &g_zram_ocb_funcs;
    snap_node.attr.mount = &snap_node.mount;
    snap_node.attr.nbytes = 0;
    snap_node.kind = ZRAM_NODE_SNAP;
    snap_node.store = store;
    snap_node.rt_prio_cutoff = rt_prio_cutoff;
    snap_node.trace_enabled = trace_enabled;
    atomic_init(&snap_node.trace_seq, 0ULL);
    (void)snprintf(snap_node.dev_path, sizeof(snap_node.dev_path), "%s", dev_path);

    zram_dev_node_t block_node;
    memset(&block_node, 0, sizeof(block_node));
    /* S_IFREG | 0660 avoids devb-loopback's S_IFBLK st_size >> 9 trap */
    iofunc_attr_init(&block_node.attr, S_IFREG | 0660, NULL, NULL);
    block_node.mount.conf = IOFUNC_PC_SYNC_IO;
    block_node.mount.blocksize = (int32_t)ZRAM_PAGE_SIZE;
    block_node.mount.funcs = &g_zram_ocb_funcs;
    block_node.attr.mount = &block_node.mount;
    block_node.attr.nbytes = (off_t)disksize_bytes;
    block_node.kind = ZRAM_NODE_BLOCK;
    block_node.store = store;
    block_node.snap_sibling = &snap_node;
    block_node.rt_prio_cutoff = rt_prio_cutoff;
    block_node.trace_enabled = trace_enabled;
    atomic_init(&block_node.trace_seq, 0ULL);
    (void)snprintf(block_node.dev_path, sizeof(block_node.dev_path), "%s", dev_path);

    zram_dev_node_t stats_node;
    memset(&stats_node, 0, sizeof(stats_node));
    iofunc_attr_init(&stats_node.attr, S_IFREG | 0444, NULL, NULL);
    stats_node.mount.conf = IOFUNC_PC_SYNC_IO;
    stats_node.mount.blocksize = (int32_t)ZRAM_PAGE_SIZE;
    stats_node.mount.funcs = &g_zram_ocb_funcs;
    stats_node.attr.mount = &stats_node.mount;
    stats_node.kind = ZRAM_NODE_STATS;
    stats_node.store = store;
    stats_node.rt_prio_cutoff = rt_prio_cutoff;
    stats_node.trace_enabled = trace_enabled;
    atomic_init(&stats_node.trace_seq, 0ULL);
    (void)snprintf(stats_node.dev_path, sizeof(stats_node.dev_path), "%s", dev_path);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 8U;
    rattr.msg_max_size = ZRAM_RESMGR_MSG_MAX;

    int block_id = resmgr_attach(dpp, &rattr, dev_path, _FTYPE_ANY, 0U,
                                 &connect_funcs, &io_funcs, &block_node.attr);
    if (block_id == -1) {
        perror("dev-zram: resmgr_attach(device)");
        (void)dispatch_destroy(dpp);
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    int stats_id = resmgr_attach(dpp, &rattr, stats_path, _FTYPE_ANY, 0U,
                                 &connect_funcs, &io_funcs, &stats_node.attr);
    if (stats_id == -1) {
        perror("dev-zram: resmgr_attach(stats)");
        (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
        (void)dispatch_destroy(dpp);
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    int snap_id = resmgr_attach(dpp, &rattr, snap_path, _FTYPE_ANY, 0U,
                                &connect_funcs, &io_funcs, &snap_node.attr);
    if (snap_id == -1) {
        perror("dev-zram: resmgr_attach(snap)");
        (void)resmgr_detach(dpp, stats_id, _RESMGR_DETACH_ALL);
        (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
        (void)dispatch_destroy(dpp);
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    if (daemonize) {
        if (procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_KEEPUMASK) == -1) {
            perror("dev-zram: procmgr_daemon");
            (void)resmgr_detach(dpp, snap_id, _RESMGR_DETACH_ALL);
            (void)resmgr_detach(dpp, stats_id, _RESMGR_DETACH_ALL);
            (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
            (void)dispatch_destroy(dpp);
            (void)ChannelDestroy(chid);
            zram_store_destroy(store);
            return EXIT_FAILURE;
        }
    }

    pthread_attr_t pattr;
    (void)pthread_attr_init(&pattr);
    (void)pthread_attr_setstacksize(&pattr, 256U * 1024U);

    thread_pool_attr_t pool_attr;
    memset(&pool_attr, 0, sizeof(pool_attr));
    pool_attr.handle        = dpp;
    pool_attr.context_alloc = dispatch_context_alloc;
    pool_attr.block_func    = dispatch_block;
    pool_attr.unblock_func  = dispatch_unblock;
    pool_attr.handler_func  = dispatch_handler;
    pool_attr.context_free  = dispatch_context_free;
    pool_attr.attr          = &pattr;
    pool_attr.lo_water      = (unsigned short)num_threads;
    pool_attr.increment     = 1U;
    pool_attr.hi_water      = (unsigned short)num_threads;
    pool_attr.maximum       = (unsigned short)num_threads;
    pool_attr.tid_name      = "zram-worker";

    thread_pool_t *tpp = thread_pool_create(&pool_attr, POOL_FLAG_RESERVE);
    if (tpp == NULL) {
        perror("dev-zram: thread_pool_create");
        (void)pthread_attr_destroy(&pattr);
        (void)resmgr_detach(dpp, snap_id, _RESMGR_DETACH_ALL);
        (void)resmgr_detach(dpp, stats_id, _RESMGR_DETACH_ALL);
        (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
        (void)dispatch_destroy(dpp);
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    zram_trace_str(&block_node, ZRAM_TRACE_EVT_LIFE, "dev-zram v2 online");

    bg_compactor_ctx_t bg_ctx;
    pthread_t bg_tid;
    bool bg_running = false;
    memset(&bg_ctx, 0, sizeof(bg_ctx));

    if (bg_zstd) {
        pthread_condattr_t cattr;
        (void)pthread_condattr_init(&cattr);
        (void)pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
        (void)pthread_mutex_init(&bg_ctx.mtx, NULL);
        (void)pthread_cond_init(&bg_ctx.cv, &cattr);
        (void)pthread_condattr_destroy(&cattr);
        bg_ctx.store = store;
        bg_ctx.node = &block_node;
        bg_ctx.stop = false;

        if (pthread_create(&bg_tid, &pattr, bg_compactor_thread_fn, &bg_ctx) == 0) {
            (void)pthread_setname_np(bg_tid, "zram-bg-zstd");
            bg_running = true;
        }
    }

    if (thread_pool_start(tpp) == -1) {
        perror("dev-zram: thread_pool_start");
        if (bg_running) {
            pthread_mutex_lock(&bg_ctx.mtx);
            bg_ctx.stop = true;
            pthread_cond_signal(&bg_ctx.cv);
            pthread_mutex_unlock(&bg_ctx.mtx);
            (void)pthread_join(bg_tid, NULL);
            (void)pthread_cond_destroy(&bg_ctx.cv);
            (void)pthread_mutex_destroy(&bg_ctx.mtx);
        }
        (void)thread_pool_destroy(tpp);
        (void)pthread_attr_destroy(&pattr);
        (void)resmgr_detach(dpp, snap_id, _RESMGR_DETACH_ALL);
        (void)resmgr_detach(dpp, stats_id, _RESMGR_DETACH_ALL);
        (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
        (void)dispatch_destroy(dpp);
        (void)ChannelDestroy(chid);
        zram_store_destroy(store);
        return EXIT_FAILURE;
    }

    int sb_rc = apply_procmgr_sandbox();
    bool sandbox_locked = (sb_rc == 0);

    char rmask_str[32];
    if (have_runmask) {
        (void)snprintf(rmask_str, sizeof(rmask_str),
                       "0x%" PRIx64, effective_runmask);
    } else {
        (void)snprintf(rmask_str, sizeof(rmask_str), "all");
    }

    if (g_slog_buf != NULL) {
        zram_stats_t init_st;
        memset(&init_st, 0, sizeof(init_st));
        (void)zram_store_get_stats(store, &init_st);
        (void)slog2f(g_slog_buf, 100U, SLOG2_INFO,
                     "dev-zram online: dev=%s size=%" PRIu64 "B slab_arena=%" PRIu64
                     "B mem_limit=%" PRIu64 "B threads=%u(reserve) ocb_pool=%u "
                     "runmask=%s bg_zstd=%s rt_cutoff=%d",
                     dev_path, disksize_bytes, init_st.slab_arena_bytes,
                     mem_limit_bytes, num_threads, ZRAM_OCB_POOL_CAP,
                     rmask_str, bg_zstd ? "on" : "off", rt_prio_cutoff);
        if (sandbox_locked) {
            (void)slog2f(g_slog_buf, 101U, SLOG2_INFO,
                         "dev-zram procmgr_ability sandbox locked "
                         "(denied: SPAWN,FORK,PATHSPACE,MOUNTIFS,SETUID,SETGID,CHROOT,REBOOT,MEM_PHYS)");
        } else {
            (void)slog2f(g_slog_buf, 101U, SLOG2_WARNING,
                         "dev-zram procmgr_ability returned %d (%s)",
                         sb_rc, strerror(sb_rc));
        }
    }

    if (!daemonize) {
        fprintf(stdout,
                "dev-zram: attached %s (+ %s, %s) size=%" PRIu64 "B mem_limit=%" PRIu64
                "B threads=%u runmask=%s bg_zstd=%s rt_cutoff=%d trace=%s sandbox=%s\n",
                dev_path, stats_path, snap_path,
                disksize_bytes, mem_limit_bytes, num_threads, rmask_str,
                bg_zstd ? "on" : "off", rt_prio_cutoff,
                trace_enabled ? "on" : "off",
                sandbox_locked ? "locked" : "warn");
        (void)fflush(stdout);
    }

    int sig = 0;
    (void)sigwait(&sigset, &sig);

    zram_trace_str(&block_node, ZRAM_TRACE_EVT_LIFE, "dev-zram shutting down");
    if (g_slog_buf != NULL) {
        (void)slog2f(g_slog_buf, 109U, SLOG2_INFO,
                     "dev-zram shutting down cleanly on %s (signal=%d)",
                     dev_path, sig);
    }

    if (bg_running) {
        pthread_mutex_lock(&bg_ctx.mtx);
        bg_ctx.stop = true;
        pthread_cond_signal(&bg_ctx.cv);
        pthread_mutex_unlock(&bg_ctx.mtx);
        (void)pthread_join(bg_tid, NULL);
        (void)pthread_cond_destroy(&bg_ctx.cv);
        (void)pthread_mutex_destroy(&bg_ctx.mtx);
    }

    (void)resmgr_detach(dpp, snap_id, _RESMGR_DETACH_ALL);
    (void)resmgr_detach(dpp, stats_id, _RESMGR_DETACH_ALL);
    (void)resmgr_detach(dpp, block_id, _RESMGR_DETACH_ALL);
    (void)thread_pool_destroy(tpp);
    (void)pthread_attr_destroy(&pattr);
    (void)dispatch_destroy(dpp);
    (void)ChannelDestroy(chid);
    zram_store_destroy(store);

    return EXIT_SUCCESS;
}
