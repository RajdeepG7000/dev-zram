/*
 * mini_zram_resmgr.c - Hands-on QNX OS 8.0 Codelab Starter (~155 lines).
 *
 * A self-contained, single-file compressed RAM Resource Manager teaching the
 * four core QNX 8.0 mechanisms behind dev-zram:
 *   1. dispatch_create_channel() + resmgr_attach() (/dev/zram_mini & .stats)
 *   2. procmgr_ability() post-attach privilege lockdown
 *   3. _IO_XTYPE_OFFSET (pread/pwrite) vs _IO_XTYPE_NONE (read/write)
 *   4. 4 KiB page compression with QNX SDP 8.0's built-in liblz4 (-llz4)
 *
 * Compile (QNX SDP 8.0):
 *   qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
 *       examples/mini_zram_resmgr.c -o build/x86_64/mini-zram -llz4
 *
 * Note: Intentionally uses single-threaded dispatch and malloc() per slot so
 * the full message-passing flow fits on two screens. See src/dev_zram.c and
 * src/zram_store.c for the zero-malloc 12-class slab allocator, 16-stripe
 * PTHREAD_PRIO_INHERIT locking, CoW snapshots, and fs-qnx6 block contracts.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "mini_zram_resmgr.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include <errno.h>
#include <fcntl.h>
#include <lz4/lz4.h>
#include <share.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>   /* Must precede <sys/dispatch.h> to type RESMGR_OCB_T */
#include <sys/dispatch.h>
#include <sys/procmgr.h>
#include <unistd.h>

#define MINI_PAGE_SIZE  4096U
#define MINI_NUM_PAGES  64U
#define MINI_DISK_BYTES (MINI_PAGE_SIZE * MINI_NUM_PAGES)

typedef struct {
    uint8_t *blob;
    uint16_t comp_len;
    bool     used;
    bool     is_raw;
} mini_slot_t;

typedef struct {
    iofunc_attr_t attr; /* Must be first member */
    bool          is_stats;
} mini_node_t;

static mini_slot_t g_slots[MINI_NUM_PAGES];

static void load_page(size_t idx, uint8_t out[MINI_PAGE_SIZE])
{
    const mini_slot_t *s = &g_slots[idx];
    if (!s->used || s->blob == NULL) {
        memset(out, 0, MINI_PAGE_SIZE);
    } else if (s->is_raw) {
        memcpy(out, s->blob, MINI_PAGE_SIZE);
    } else {
        (void)LZ4_decompress_safe((const char *)s->blob, (char *)out,
                                  (int)s->comp_len, (int)MINI_PAGE_SIZE);
    }
}

static int store_page(size_t idx, const uint8_t in[MINI_PAGE_SIZE])
{
    bool all_zero = true;
    for (size_t i = 0; i < MINI_PAGE_SIZE; i++) {
        if (in[i] != 0U) {
            all_zero = false;
            break;
        }
    }

    mini_slot_t *s = &g_slots[idx];
    free(s->blob);
    s->blob = NULL;
    s->comp_len = 0U;
    s->is_raw = false;

    if (all_zero) {
        s->used = true; /* Zero-page tag: 0 heap bytes stored */
        return EOK;
    }

    char tmp[LZ4_COMPRESSBOUND(MINI_PAGE_SIZE)];
    int cbytes = LZ4_compress_default((const char *)in, tmp,
                                      (int)MINI_PAGE_SIZE, (int)sizeof(tmp));
    bool store_raw = (cbytes <= 0 || (size_t)cbytes >= MINI_PAGE_SIZE);
    size_t alloc_len = store_raw ? MINI_PAGE_SIZE : (size_t)cbytes;

    s->blob = (uint8_t *)malloc(alloc_len);
    if (s->blob == NULL) {
        s->used = false;
        return ENOMEM;
    }
    memcpy(s->blob, store_raw ? (const void *)in : (const void *)tmp, alloc_len);
    s->comp_len = (uint16_t)alloc_len;
    s->is_raw = store_raw;
    s->used = true;
    return EOK;
}

static int extract_offset(resmgr_context_t *ctp, unsigned xtype,
                          iofunc_ocb_t *ocb, size_t hdr_bytes,
                          off64_t *out_off, bool *out_update_ocb)
{
    unsigned kind = xtype & _IO_XTYPE_MASK;
    if (kind == _IO_XTYPE_NONE) {
        *out_off = ocb->offset;
        *out_update_ocb = true;
        return EOK;
    }
    if (kind == _IO_XTYPE_OFFSET) {
        struct _xtype_offset xoff;
        if (resmgr_msgread(ctp, &xoff, sizeof(xoff),
                           (size_t)ctp->offset + hdr_bytes) != (ssize_t)sizeof(xoff)) {
            return EFAULT;
        }
        if (xoff.offset < 0) {
            return EINVAL;
        }
        *out_off = xoff.offset;
        *out_update_ocb = false;
        return EOK;
    }
    return ENOSYS;
}

static int mini_open(resmgr_context_t *ctp, io_open_t *msg,
                     iofunc_attr_t *attr, void *extra)
{
    msg->connect.sflag = (uint16_t)((msg->connect.sflag & ~SH_MASK) | SH_DENYNO);
    msg->connect.ioflag &= ~(uint32_t)O_TRUNC;
    return iofunc_open_default(ctp, msg, attr, extra);
}

static int mini_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }

    off64_t off = 0;
    bool update_ocb = false;
    status = extract_offset(ctp, msg->i.xtype, ocb, sizeof(msg->i), &off, &update_ocb);
    if (status != EOK) {
        return status;
    }

    const mini_node_t *node = (const mini_node_t *)ocb->attr;
    if (node->is_stats) {
        size_t used = 0, zero_pages = 0, comp_bytes = 0;
        for (size_t i = 0; i < MINI_NUM_PAGES; i++) {
            if (g_slots[i].used) {
                used++;
                if (g_slots[i].comp_len == 0U) {
                    zero_pages++;
                }
                comp_bytes += g_slots[i].comp_len;
            }
        }
        size_t logical = used * MINI_PAGE_SIZE;
        double ratio = (comp_bytes > 0U) ? ((double)logical / (double)comp_bytes) : 1.0;
        char report[256];
        int len = snprintf(report, sizeof(report),
                           "device=/dev/zram_mini pages_used=%zu/%u zero_pages=%zu "
                           "logical_bytes=%zu compressed_bytes=%zu ratio=%.2fx\n",
                           used, MINI_NUM_PAGES, zero_pages, logical, comp_bytes, ratio);
        if (len < 0 || (uint64_t)off >= (uint64_t)len) {
            _IO_SET_READ_NBYTES(ctp, 0);
            return _RESMGR_NPARTS(0);
        }
        size_t avail = (size_t)len - (size_t)off;
        size_t n = (msg->i.nbytes < avail) ? msg->i.nbytes : avail;
        if (resmgr_msgwrite(ctp, report + (size_t)off, n, 0U) < 0) {
            return errno;
        }
        if (update_ocb) {
            ocb->offset = off + (off64_t)n;
        }
        _IO_SET_READ_NBYTES(ctp, (long)n);
        return _RESMGR_NPARTS(0);
    }

    if ((uint64_t)off >= MINI_DISK_BYTES || msg->i.nbytes == 0U) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    size_t avail = MINI_DISK_BYTES - (size_t)off;
    size_t total = (msg->i.nbytes < avail) ? msg->i.nbytes : avail;
    size_t sent = 0U;
    uint8_t page[MINI_PAGE_SIZE];

    while (sent < total) {
        size_t cur = (size_t)off + sent;
        size_t idx = cur / MINI_PAGE_SIZE;
        size_t in_page = cur % MINI_PAGE_SIZE;
        size_t chunk = MINI_PAGE_SIZE - in_page;
        if (chunk > total - sent) {
            chunk = total - sent;
        }
        load_page(idx, page);
        if (resmgr_msgwrite(ctp, page + in_page, chunk, sent) < 0) {
            return errno;
        }
        sent += chunk;
    }

    if (update_ocb) {
        ocb->offset = off + (off64_t)sent;
    }
    _IO_SET_READ_NBYTES(ctp, (long)sent);
    return _RESMGR_NPARTS(0);
}

static int mini_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }

    off64_t off = 0;
    bool update_ocb = false;
    status = extract_offset(ctp, msg->i.xtype, ocb, sizeof(msg->i), &off, &update_ocb);
    if (status != EOK) {
        return status;
    }

    size_t payload_off = (size_t)ctp->offset + sizeof(msg->i) +
                         (((msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET)
                              ? sizeof(struct _xtype_offset)
                              : 0U);

    if ((uint64_t)off >= MINI_DISK_BYTES) {
        return ENOSPC;
    }

    size_t avail = MINI_DISK_BYTES - (size_t)off;
    size_t total = (msg->i.nbytes < avail) ? msg->i.nbytes : avail;
    size_t done = 0U;
    uint8_t page[MINI_PAGE_SIZE];

    while (done < total) {
        size_t cur = (size_t)off + done;
        size_t idx = cur / MINI_PAGE_SIZE;
        size_t in_page = cur % MINI_PAGE_SIZE;
        size_t chunk = MINI_PAGE_SIZE - in_page;
        if (chunk > total - done) {
            chunk = total - done;
        }
        if (chunk < MINI_PAGE_SIZE) {
            load_page(idx, page);
        }
        if (resmgr_msgread(ctp, page + in_page, chunk, payload_off + done) != (ssize_t)chunk) {
            return EFAULT;
        }
        status = store_page(idx, page);
        if (status != EOK) {
            return status;
        }
        done += chunk;
    }

    if (update_ocb) {
        ocb->offset = off + (off64_t)done;
    }
    _IO_SET_WRITE_NBYTES(ctp, (long)done);
    return _RESMGR_NPARTS(0);
}

int main(void)
{
    dispatch_t *dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    if (dpp == NULL) {
        perror("dispatch_create_channel");
        return EXIT_FAILURE;
    }

    resmgr_connect_funcs_t cfuncs;
    resmgr_io_funcs_t iofuncs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    cfuncs.open = mini_open;
    iofuncs.read = mini_read;
    iofuncs.write = mini_write;

    mini_node_t data_node = { .is_stats = false };
    mini_node_t stats_node = { .is_stats = true };
    iofunc_attr_init(&data_node.attr, S_IFREG | 0660, NULL, NULL);
    iofunc_attr_init(&stats_node.attr, S_IFREG | 0444, NULL, NULL);
    data_node.attr.nbytes = MINI_DISK_BYTES;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 16384;

    if (resmgr_attach(dpp, &rattr, "/dev/zram_mini", _FTYPE_ANY, 0,
                      &cfuncs, &iofuncs, &data_node.attr) < 0 ||
        resmgr_attach(dpp, &rattr, "/dev/zram_mini.stats", _FTYPE_ANY, 0,
                      &cfuncs, &iofuncs, &stats_node.attr) < 0) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }

    /* Detach cleanly into the background as a QNX system daemon */
    if (procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCHDIR) < 0) {
        perror("procmgr_daemon");
        return EXIT_FAILURE;
    }

    /* Drop & permanently lock capabilities no storage driver needs after attach */
    (void)procmgr_ability(
        0,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
        PROCMGR_AID_EOL);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (ctp != NULL) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            break;
        }
        dispatch_handler(ctp);
    }
    return EXIT_SUCCESS;
}
