/*
 * mini_zram_resmgr.c - Concise QNX OS 8.0 Codelab Starter (~130 lines).
 *
 * Exposes /dev/zram_mini (64 x 4 KiB compressed RAM pages) and
 * /dev/zram_mini.stats using QNX SDP 8.0's resmgr framework, procmgr_ability()
 * lockdown, and liblz4 (-llz4). See src/dev_zram.c & src/zram_store.c for the
 * full zero-malloc slab allocator, _IO_XTYPE_OFFSET, CoW snapshots, & fs-qnx6.
 *
 * Compile: qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
 *              examples/mini_zram_resmgr.c -o build/x86_64/mini-zram -llz4
 * SPDX-License-Identifier: MIT
 */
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

#define PAGE_SZ    4096U
#define NUM_PAGES  64U
#define DISK_BYTES (PAGE_SZ * NUM_PAGES)

typedef struct { char *blob; int comp_len; bool raw; } mini_slot_t;
typedef struct { iofunc_attr_t attr; bool is_stats; } mini_node_t;

static mini_slot_t g_slots[NUM_PAGES];

static void load_page(size_t idx, char out[PAGE_SZ]) {
    const mini_slot_t *s = &g_slots[idx];
    if (s->blob == NULL) {
        memset(out, 0, PAGE_SZ);
    } else if (s->raw) {
        memcpy(out, s->blob, PAGE_SZ);
    } else {
        (void)LZ4_decompress_safe(s->blob, out, s->comp_len, (int)PAGE_SZ);
    }
}

static int store_page(size_t idx, const char in[PAGE_SZ]) {
    char tmp[LZ4_COMPRESSBOUND(PAGE_SZ)];
    int cbytes = LZ4_compress_default(in, tmp, (int)PAGE_SZ, (int)sizeof(tmp));
    bool raw = (cbytes <= 0 || (size_t)cbytes >= PAGE_SZ);
    size_t len = raw ? PAGE_SZ : (size_t)cbytes;

    char *buf = (char *)malloc(len);
    if (buf == NULL) return ENOMEM;
    memcpy(buf, raw ? in : tmp, len);
    free(g_slots[idx].blob);
    g_slots[idx] = (mini_slot_t){ .blob = buf, .comp_len = (int)len, .raw = raw };
    return EOK;
}

static int mini_open(resmgr_context_t *ctp, io_open_t *msg, iofunc_attr_t *a, void *e) {
    msg->connect.sflag = (uint16_t)((msg->connect.sflag & ~SH_MASK) | SH_DENYNO);
    msg->connect.ioflag &= ~(uint32_t)O_TRUNC;
    return iofunc_open_default(ctp, msg, a, e);
}

static int mini_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb) {
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    if (((const mini_node_t *)ocb->attr)->is_stats) {
        size_t used = 0, comp = 0;
        for (size_t i = 0; i < NUM_PAGES; i++) {
            if (g_slots[i].blob) { used++; comp += (size_t)g_slots[i].comp_len; }
        }
        char rep[192];
        int len = snprintf(rep, sizeof(rep),
            "device=/dev/zram_mini pages=%zu/%u logical=%zuB compressed=%zuB ratio=%.2fx\n",
            used, NUM_PAGES, used * PAGE_SZ, comp, comp ? (double)(used * PAGE_SZ) / (double)comp : 1.0);
        size_t off = (ocb->offset < len) ? (size_t)ocb->offset : (size_t)len;
        size_t n = (msg->i.nbytes < (size_t)len - off) ? msg->i.nbytes : ((size_t)len - off);
        if (n > 0 && resmgr_msgwrite(ctp, rep + off, n, 0) < 0) return errno;
        ocb->offset += (off64_t)n;
        _IO_SET_READ_NBYTES(ctp, (long)n);
        return _RESMGR_NPARTS(0);
    }

    size_t off = (ocb->offset < (off64_t)DISK_BYTES) ? (size_t)ocb->offset : DISK_BYTES;
    size_t total = (msg->i.nbytes < DISK_BYTES - off) ? msg->i.nbytes : (DISK_BYTES - off);
    char page[PAGE_SZ];
    for (size_t sent = 0; sent < total; ) {
        size_t cur = off + sent, in_pg = cur % PAGE_SZ;
        size_t chunk = (PAGE_SZ - in_pg < total - sent) ? (PAGE_SZ - in_pg) : (total - sent);
        load_page(cur / PAGE_SZ, page);
        if (resmgr_msgwrite(ctp, page + in_pg, chunk, sent) < 0) return errno;
        sent += chunk;
    }
    ocb->offset += (off64_t)total;
    _IO_SET_READ_NBYTES(ctp, (long)total);
    return _RESMGR_NPARTS(0);
}

static int mini_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb) {
    int st = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->offset >= (off64_t)DISK_BYTES) return ENOSPC;

    size_t off = (size_t)ocb->offset;
    size_t total = (msg->i.nbytes < DISK_BYTES - off) ? msg->i.nbytes : (DISK_BYTES - off);
    char page[PAGE_SZ];
    for (size_t done = 0; done < total; ) {
        size_t cur = off + done, in_pg = cur % PAGE_SZ;
        size_t chunk = (PAGE_SZ - in_pg < total - done) ? (PAGE_SZ - in_pg) : (total - done);
        if (chunk < PAGE_SZ) load_page(cur / PAGE_SZ, page);
        if (resmgr_msgread(ctp, page + in_pg, chunk, (size_t)ctp->offset + sizeof(msg->i) + done) != (ssize_t)chunk)
            return EFAULT;
        if ((st = store_page(cur / PAGE_SZ, page)) != EOK) return st;
        done += chunk;
    }
    ocb->offset += (off64_t)total;
    _IO_SET_WRITE_NBYTES(ctp, (long)total);
    return _RESMGR_NPARTS(0);
}

int main(void) {
    dispatch_t *dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    if (!dpp) return EXIT_FAILURE;

    resmgr_connect_funcs_t cf;
    resmgr_io_funcs_t iof;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    cf.open = mini_open; iof.read = mini_read; iof.write = mini_write;

    mini_node_t data_n = { .is_stats = false }, stats_n = { .is_stats = true };
    iofunc_attr_init(&data_n.attr, S_IFREG | 0660, NULL, NULL);
    iofunc_attr_init(&stats_n.attr, S_IFREG | 0444, NULL, NULL);
    data_n.attr.nbytes = DISK_BYTES;

    resmgr_attr_t ra = { .nparts_max = 1, .msg_max_size = 16384 };
    if (resmgr_attach(dpp, &ra, "/dev/zram_mini", _FTYPE_ANY, 0, &cf, &iof, &data_n.attr) < 0 ||
        resmgr_attach(dpp, &ra, "/dev/zram_mini.stats", _FTYPE_ANY, 0, &cf, &iof, &stats_n.attr) < 0)
        return EXIT_FAILURE;

    if (procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCHDIR) < 0) return EXIT_FAILURE;
    (void)procmgr_ability(0,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
        PROCMGR_AID_EOL);

    for (dispatch_context_t *ctp = dispatch_context_alloc(dpp); ctp && (ctp = dispatch_block(ctp)); )
        dispatch_handler(ctp);
    return EXIT_SUCCESS;
}
