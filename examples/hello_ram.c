/*
 * hello_ram.c - Minimal 55-line QNX OS 8.0 Resource Manager from scratch.
 * Compile: qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
 *              examples/hello_ram.c -o build/x86_64/hello-ram
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>   /* Must precede <sys/dispatch.h> to type RESMGR_OCB_T */
#include <sys/dispatch.h>
#include <sys/procmgr.h>

static char g_buf[4096];

static int hello_open(resmgr_context_t *ctp, io_open_t *msg, iofunc_attr_t *a, void *e) {
    if (msg->connect.ioflag & O_TRUNC) a->nbytes = 0;
    return iofunc_open_default(ctp, msg, a, e);
}

static int hello_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb) {
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    size_t len = (size_t)ocb->attr->nbytes;
    size_t off = (ocb->offset < (off64_t)len) ? (size_t)ocb->offset : len;
    size_t n = (msg->i.nbytes < len - off) ? msg->i.nbytes : (len - off);
    if (n > 0 && resmgr_msgwrite(ctp, g_buf + off, n, 0) < 0) return errno;
    ocb->offset += (off64_t)n;
    _IO_SET_READ_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}

static int hello_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb) {
    int st = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->offset >= (off64_t)sizeof(g_buf)) return ENOSPC;

    size_t off = (size_t)ocb->offset;
    size_t n = (msg->i.nbytes < sizeof(g_buf) - off) ? msg->i.nbytes : (sizeof(g_buf) - off);
    if (resmgr_msgread(ctp, g_buf + off, n, (size_t)ctp->offset + sizeof(msg->i)) != (ssize_t)n)
        return EFAULT;
    ocb->offset += (off64_t)n;
    if (ocb->offset > ocb->attr->nbytes) ocb->attr->nbytes = (off_t)ocb->offset;
    _IO_SET_WRITE_NBYTES(ctp, (long)n);
    return _RESMGR_NPARTS(0);
}

int main(void) {
    dispatch_t *dpp = dispatch_create_channel(-1, DISPATCH_FLAG_NOLOCK);
    resmgr_connect_funcs_t cf;
    resmgr_io_funcs_t iof;
    iofunc_attr_t attr;
    if (!dpp) return EXIT_FAILURE;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    cf.open = hello_open; iof.read = hello_read; iof.write = hello_write;
    iofunc_attr_init(&attr, S_IFREG | 0660, NULL, NULL);

    resmgr_attr_t ra = { .nparts_max = 1, .msg_max_size = 4096 };
    if (resmgr_attach(dpp, &ra, "/dev/hello_ram", _FTYPE_ANY, 0, &cf, &iof, &attr) < 0)
        return EXIT_FAILURE;
    if (procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCHDIR) < 0) return EXIT_FAILURE;

    for (dispatch_context_t *ctp = dispatch_context_alloc(dpp); ctp && (ctp = dispatch_block(ctp)); )
        dispatch_handler(ctp);
    return EXIT_SUCCESS;
}
