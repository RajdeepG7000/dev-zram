id: dev-zram-compressed-ram-resmgr
title: Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0
summary: Write a QNX OS 8.0 RAM Resource Manager from a blank C file, add liblz4 4 KiB page compression and procmgr_ability() sandboxing, and scale up to a zero-malloc slab driver with Copy-on-Write snapshots and a mounted fs-qnx6 filesystem.
categories: Storage & Hardware
tags: intermediate
platforms: QEMU (x86_64)
published: 2026-12-10
featured: false
status: published
authors: Rajdeep Gadgil
feedback_link: https://github.com/RajdeepG7000/dev-zram/issues

# Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0

## Overview
Duration: 2:00

On **QNX OS 8.0**, device drivers and filesystems run as isolated user-space processes—**Resource Managers**—that claim a pathname such as `/dev/zram0` and answer POSIX `open()`, `read()`, `write()`, and `devctl()` calls over synchronous microkernel message passing (`MsgSendv` -> `MsgReceivev` -> `MsgReplyv`).

QNX keeps all memory in physical RAM (there is no swap, and SDP 8.0 discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for predictable timing). Writing continuous logs and telemetry to flash (`eMMC`) wears out the chip, while plain RAM disks (`devb-ram`) fill up 1:1. Compressing opt-in storage inside a user-space Resource Manager packs ~2–3x more real logs and traces into a fixed RAM budget without touching flash or the kernel's page-fault path.

In this hands-on codelab, you will build upward in **three progressive stages**: first **write a ~65-line RAM Resource Manager from a blank C file** (`/dev/hello_ram`), next **add 4 KiB LZ4 page compression and capability lockdown** (`/dev/zram_mini`), and finally **examine and run the production upgrades** in full `dev-zram` (`_IO_XTYPE_OFFSET`, zero-`malloc` 12-class slab allocator, Copy-on-Write `/dev/zram0.snap`, and mounting `fs-qnx6.so` at `/mnt/zram`).

![dev-zram QNX 8.0 Architecture](img/architecture.svg)

### What you'll learn

- Writing, cross-compiling (`qcc`), and running a QNX 8.0 `/dev` Resource Manager from a blank `.c` file (`dispatch_create_channel`, `resmgr_attach`, `resmgr_msgread`/`resmgr_msgwrite`, `procmgr_daemon`).
- Adding 4 KiB page compression with QNX SDP 8.0's built-in `liblz4` (`lz4/lz4.h`, `-llz4`) and locking down privileges with `procmgr_ability()`.
- Solving four real RTOS storage traps: thread-safe `pread`/`pwrite` (`_IO_XTYPE_OFFSET`), zero-`malloc` 12-class `mmap` slab allocation with 16 `PTHREAD_PRIO_INHERIT` stripes, under-50-us Copy-on-Write (`CoW`) snapshots (`DCMD_ZRAM_SNAPSHOT`), and `devb-loopback` / `fs-qnx6.so` block contracts.
- Tracing IPC with `tracelogger`, benchmarking against stock `devb-ram` in identical reserved RAM, and proving user-space fault containment with `SIGKILL`.

## Prerequisites and Setup
Duration: 3:00

If you do not yet have QNX SDP 8.0 and a QNX 8.0 QEMU x86_64 target configured, complete these two official QNX codelabs first:

- [Get a Free Non-Commercial QNX License](https://qnx.github.io/codelabs/get-non-commercial-qnx-license/index.html) (`get-non-commercial-qnx-license`)
- [Quick Start Target Image (QSTI) on QEMU inside WSL](https://qnx.github.io/codelabs/qsti-qemu-on-wsl/index.html) (`qsti-qemu-on-wsl`, or `setup-qsti-qemu-on-ubuntu` on native Ubuntu)

Clone the repository inside a native Linux `ext4` directory (for example `~/projects/dev-zram`, not `/mnt/c/...`), source `qnxsdp-env.sh`, and run the preflight check:

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential liblz4-dev libzstd-dev lz4 git openssh-client \
  python3 python3-venv qemu-system-x86

mkdir -p ~/projects
git clone https://github.com/RajdeepG7000/dev-zram.git ~/projects/dev-zram
cd ~/projects/dev-zram

set +u
source ~/qnx800/qnxsdp-env.sh
set -u

./scripts/check_env.sh
```

> aside negative
> **Watch out for QNX_HOST:** Sourcing `qnxsdp-env.sh` sets `QNX_HOST` to your host toolchain directory (`~/qnx800/host/linux/x86_64`), which `qcc` requires. Never overwrite `QNX_HOST` with an SSH IP address—use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222`.

## Stage 1: Write Your First QNX Resource Manager from Scratch
Duration: 5:00

Before adding compression, let's build a minimal 4 KiB in-memory Resource Manager (`/dev/hello_ram`) from an empty file so you can see every moving part of a QNX driver in ~65 lines.

Create `/tmp/hello_ram.c` (a matching copy is also saved at `examples/hello_ram.c`):

```bash
cat << 'EOF' > /tmp/hello_ram.c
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
EOF
```

### What those 65 lines just did

1. **Header order** (`sys/iofunc.h` before `sys/dispatch.h`): Lets QNX type `ocb` as `iofunc_ocb_t *` instead of `void *` under `-Werror`.
2. **POSIX table defaults** (`iofunc_func_init` + `resmgr_attach`): Registers `/dev/hello_ram` in `procnto`'s pathname tree with working `stat()`, `lseek()`, and `close()` out of the box—you only override `open`, `read`, and `write`.
3. **Kernel-mediated IPC** (`resmgr_msgread` / `resmgr_msgwrite`): Copies payload bytes safely between the client's address space and `g_buf` across the microkernel boundary.

Cross-compile `/tmp/hello_ram.c` with `qcc`, check that `file` reports QNX's dynamic linker (`/usr/lib/ldqnx-64.so.2`), boot QEMU, and test your new `/dev/hello_ram` driver on QNX 8.0:

```bash
qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 /tmp/hello_ram.c -o /tmp/hello-ram
file /tmp/hello-ram

./scripts/start_qemu.sh
scp -P 2222 /tmp/hello-ram root@127.0.0.1:/tmp/

ssh -p 2222 root@127.0.0.1 '
  slay -f hello-ram >/dev/null 2>&1 || true
  /tmp/hello-ram
  echo "Hello from my first QNX 8.0 Resource Manager!" > /dev/hello_ram
  ls -la /dev/hello_ram
  cat /dev/hello_ram
  slay -f hello-ram >/dev/null 2>&1 || true
'
```

Expected output (measured on QNX 8.0 QEMU + KVM):

```text
/tmp/hello-ram: ELF 64-bit LSB pie executable, x86-64, version 1 (SYSV), dynamically linked, interpreter /usr/lib/ldqnx-64.so.2
-rw-rw----  1 root root 46 2026-12-10 16:40 /dev/hello_ram
Hello from my first QNX 8.0 Resource Manager!
```

## Stage 2: Add liblz4 Page Compression & Privilege Lockdown
Duration: 4:00

Now open `examples/mini_zram_resmgr.c` (`156` lines). It takes the exact `hello_ram.c` skeleton you just ran and adds **two upgrades** to create `/dev/zram_mini` (`64` x `4 KiB` pages = `256 KiB`) plus a live `/dev/zram_mini.stats` readout node:

### Upgrade 1: 4 KiB page compression with QNX's `liblz4` (`-llz4`)

Instead of writing into a flat `g_buf[4096]`, `mini_write()` slices writes into 4 KiB pages and calls `store_page()`, which shrinks each page with `LZ4_compress_default()` (falling back to raw 4,096-byte storage if incompressible so headers never expand a page):

```c
char tmp[LZ4_COMPRESSBOUND(PAGE_SZ)];
int cbytes = LZ4_compress_default(in, tmp, (int)PAGE_SZ, (int)sizeof(tmp));
bool raw = (cbytes <= 0 || (size_t)cbytes >= PAGE_SZ);
size_t len = raw ? PAGE_SZ : (size_t)cbytes;
```

### Upgrade 2: Post-attach privilege lockdown (`procmgr_ability`)

Once `/dev/zram_mini` is attached, a RAM storage driver never needs to spawn child processes, claim new paths, or map physical memory. Right after `procmgr_daemon()`, we permanently lock out those capabilities across both root and non-root domains:

```c
procmgr_ability(0,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
    PROCMGR_AID_EOL);
```

Compile `examples/mini_zram_resmgr.c` with `-llz4`, copy `mini-zram` and `liblz4.so.1` to QNX 8.0, pour real `slog2info` system logs into `/dev/zram_mini`, and inspect the compression ratio:

```bash
mkdir -p build/x86_64
qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
  examples/mini_zram_resmgr.c -o build/x86_64/mini-zram -llz4

scp -P 2222 "$QNX_TARGET/x86_64/usr/lib/liblz4.so.1" \
  build/x86_64/mini-zram root@127.0.0.1:/tmp/

ssh -p 2222 root@127.0.0.1 '
  export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp:/proc/boot:/system/lib:/lib:/usr/lib

  slay -f mini-zram >/dev/null 2>&1 || true
  /tmp/mini-zram
  ls -la /dev/zram_mini*
  slog2info > /dev/zram_mini
  cat /dev/zram_mini.stats
  head -n 3 /dev/zram_mini
  slay -f mini-zram >/dev/null 2>&1 || true
'
```

Expected output (measured on QNX 8.0 QEMU + KVM):

```text
-rw-rw----  1 root root 262144 2026-12-08 17:32 /dev/zram_mini
-r--r--r--  1 root root      0 2026-12-08 17:32 /dev/zram_mini.stats
device=/dev/zram_mini pages=8/64 logical=32768B compressed=8217B ratio=3.99x
Dec 08 17:32:42.927               pci_server.28676              pci_log*     0  INFO ,1,-10,0 [28676:1]:
Dec 08 17:32:42.927               pci_server.28676              pci_log      0  INFO ,1,-10,0 [28676:1]: + PCI Server v3.2 init start +
Dec 08 17:32:43.241               pci_server.28676              pci_log      0  INFO ,1,-10,0 [28676:1]: + PCI Server v3.2 init complete, OK [(PCI_ERR_OK)] +
```

`32,768` bytes of live QNX `slog2` logs compressed down to `8,217` bytes (**3.99x**) and decompressed back line-for-line.

## Stage 3: Four RTOS Traps Solved in Full dev-zram
Duration: 5:00

`mini_zram_resmgr.c` works cleanly for single-threaded shell redirects, **but four RTOS traps break it under production workloads**. Inspect `src/dev_zram.c` and `src/zram_store.c` to see how full `dev-zram` solves each one:

### Trap 1: Concurrent `pread()` / `pwrite()` (`_IO_XTYPE_OFFSET`)

Notice both `hello_ram.c` and `mini_zram_resmgr.c` rejected any `xtype != _IO_XTYPE_NONE`. Multi-threaded clients and filesystems issue `pread()` and `pwrite()`, which set `_IO_XTYPE_OFFSET` and place a `struct _xtype_offset` right after `msg->i` without mutating `ocb->offset`:

```c
/* src/dev_zram.c: stateless pread()/pwrite() vs stateful read()/write() */
if (xtype == _IO_XTYPE_NONE) {
    req_offset = ocb->offset;
    update_ocb = true;
} else if (xtype == _IO_XTYPE_OFFSET) {
    struct _xtype_offset xoff;
    if (resmgr_msgread(ctp, &xoff, sizeof(xoff),
                       (size_t)ctp->offset + sizeof(msg->i)) != (ssize_t)sizeof(xoff))
        return EFAULT;
    req_offset = xoff.offset;
    update_ocb = false; /* Never touch ocb->offset on pread/pwrite */
}
```

### Trap 2: Heap fragmentation and lock contention (`runtime_malloc_calls = 0`)

Calling `malloc(len)` on every 4 KiB write fragments the heap over hours of logging and stalls real-time callers on allocator locks:
- **Static OCB and worker pools** (`src/dev_zram.c`): Binds a 64-slot bitmap OCB allocator via `iofunc_funcs_t` and pre-reserves worker threads with `POOL_FLAG_RESERVE`.
- **12-class mmap slab and 16 PI stripes** (`src/zram_store.c`): Carves one startup `mmap(MAP_PRIVATE | MAP_ANON)` arena into 4 KiB backing pages serving **12 size classes** (`128..4096 B`) with O(1) free-page reclamation and zero-page deduplication (`ZRAM_PAGE_ZERO`, `0` slab bytes). Stack `LZ4_compress_fast_extState()` runs **outside 16 priority-inheriting stripe mutexes** (`PTHREAD_PRIO_INHERIT`; `16` stripes keep contention low while cutting whole-device snapshot `SyncMutexLock` kernel traps 4x compared to `64` stripes).

### Trap 3: Freezing crash evidence (`DCMD_ZRAM_SNAPSHOT` + CoW)

`include/zram_protocol.h` defines typed `devctl.h` commands (`__DIOF`, `__DIOT`, `__DIOTF`). `DCMD_ZRAM_SNAPSHOT` bumps slot reference counts in O(N) (`1–46 us` measured), exposing an immutable pre-incident view at `/dev/zram0.snap` while subsequent live writes fork Copy-on-Write slots (`--bg-zstd` compacts cold LZ4 pages via pre-warmed `ZSTD_CCtx` while skipping CoW-shared slots).

### Trap 4: Mounting `fs-qnx6.so` over `devb-loopback`

Formatting `mkqnx6fs` fails on a naive file server. `src/dev_zram.c` satisfies `io-blk.so` by advertising `IOFUNC_PC_SYNC_IO` + `io_sync` returning `EOK`, `S_IFREG` `512`-byte `st_blocks` geometry, `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`, 4096-byte sectors), 512-byte boot-sector probes, multi-IOV scatter-gather transfers, and `SH_DENYNO` concurrent opens.

> aside positive
> **Caller-priority scope:** Direct `/dev/zram0` writes inspect `ctp->info.priority` (`>= --rt-prio-cutoff`, default `15`) to count `rt_fastpath_writes`. Writes through a mounted filesystem (`/mnt/zram`) arrive from `devb-loopback` / `io-blk.so` cache threads and carry the block driver's priority.

## Hands-On: CoW Snapshots and Mounting fs-qnx6
Duration: 4:00

Run the host 50,000-op churn tests (`runtime_malloc_calls = 0`), cross-compile all QNX 8.0 binaries (`x86_64` and `aarch64le`), and stage them onto QEMU:

```bash
make test-host && make qnx
./scripts/stage_qnx_guest.sh
```

> aside positive
> **POSIX threads on qcc:** `Makefile` links `-llz4 -lzstd -lslog2` without `-pthread` because `pthread_*` and `PTHREAD_PRIO_INHERIT` live natively in QNX `libc`.

Now start `dev-zram`, run `examples/hello_cow_snap.c` (which writes `"BEFORE_COLLISION_FRAME_001"`, fires `DCMD_ZRAM_SNAPSHOT`, overwrites block 0 with `"AFTER_OVERWRITE_LIVE_SLOT"`, and reads both `/dev/zram0` and `/dev/zram0.snap`), and mount a **power-safe QNX6 filesystem** (`fs-qnx6.so`) at `/mnt/zram`:

```bash
ssh -p 2222 root@127.0.0.1 '
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib

  slay -f devb-loopback dev-zram >/dev/null 2>&1 || true
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --daemon
  /tmp/hello-cow-snap
  slog2info | grep -i dev-zram | tail -n 3

  devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 \
    loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
  sleep 1
  mkqnx6fs -q /dev/lo0
  mount -t qnx6 /dev/lo0 /mnt/zram
  df -k /mnt/zram
'
```

Expected output (measured on QNX 8.0 QEMU + KVM):

```text
[PASS] CoW snapshot gen=1 pages_ref=1 snapshot_latency_us=1 | live="AFTER_OVERWRITE_LIVE_SLOT" | snap="BEFORE_COLLISION_FRAME_001"
dev_zram.1228823 main* 100 dev-zram online: dev=/dev/zram0 size=33554432B slab_arena=16777216B mem_limit=16777216B threads=4(reserve) ocb_pool=64 runmask=0x1 bg_zstd=on rt_cutoff=15
dev_zram.1228823 main  101 dev-zram procmgr_ability sandbox locked (denied: SPAWN,FORK,PATHSPACE,MOUNTIFS,SETUID,SETGID,CHROOT,REBOOT,MEM_PHYS)
dev_zram.1228823 main  105 dev-zram: CoW snapshot gen=1 pages_ref=1 latency_us=1 on /dev/zram0.snap
/dev/lo0                 31856        16     31840       1%  /mnt/zram/
```

> aside negative
> **Read-only IFS root tip:** `/` on `mkqnximage` QEMU guests is read-only (`mkdir /mnt/zram` returns `ENOSYS`), so let `mount -t qnx6 /dev/lo0 /mnt/zram` register `/mnt/zram` directly in `procnto`'s pathname tree.

## Trace IPC and Prove devb-ram Baseline & SIGKILL Recovery
Duration: 3:00

### 1. Trace `MsgReceivev` / `MsgReplyv` with `tracelogger`

Restart `dev-zram` with `--trace` (`TraceEvent`), capture a 2-second `.kev` kernel trace on QNX 8.0, and decode it on the host with `traceprinter`:

```bash
ssh -p 2222 root@127.0.0.1 '
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib
  umount -f /mnt/zram 2>/dev/null || true
  slay -f devb-loopback dev-zram 2>/dev/null || true
  sleep 1
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --trace --daemon
  /system/bin/tracelogger -w -n 0 -F 2 -s 2 -f /dev/shmem/zram_trace.kev &
  /tmp/zram-bench --device /dev/zram0 --json /tmp/zram_bench_trace.json
  wait
'
scp -P 2222 root@127.0.0.1:/dev/shmem/zram_trace.kev /tmp/zram_trace.kev
traceprinter -f /tmp/zram_trace.kev -o /tmp/zram_trace.txt
```

Decoded trace slice (`examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt`):

```text
t:0x1280c71be5 CPU:01 PROCESS  :PROCCREATE_NAME  ppid:1228822 pid:1228823 name:tmp/dev-zram
t:0x1280f92275 CPU:00 COMM     :REC_MESSAGE      rcvid:0x00010001 pid:1228823
t:0x1280fabd69 CPU:00 USREVENT :EVENT:101        STR:"zram read off=0xe8000 len=4096 prio=10"
t:0x1280fad58b CPU:00 KER_CALL :MSG_REPLYV/15    ret_val:0
```

### 2. Run the `16 MiB` `devb-ram` baseline, 13-file corpus, and `SIGKILL` proofs

```bash
./scripts/verify_qnx_target_tests.sh     # 6/6 native unit & 50k-op churn suites on QNX 8.0
./scripts/verify_baseline_vs_devbram.sh  # 16 MiB stock devb-ram vs 16 MiB dev-zram
./scripts/bench_real_data.sh             # 13-file real QNX + CAN + LeRobot corpus
./scripts/verify_crash_isolation.sh      # 2x SIGKILL while a 500 Hz loop runs on Core 1
```

Both `devb-ram` and `dev-zram` reserve their `16 MiB` arena upfront (`Measured on QNX 8.0 QEMU + KVM`):

| Workload (`16 MiB` reserved each) | `devb-ram` stored | `dev-zram` stored | Write throughput | Read throughput |
| :--- | :--- | :--- | :--- | :--- |
| Live QNX `slog2info` logs | `16.0 MiB` | **46.64 MiB (2.92x)** | `104.87 -> 111.57 MB/s` (`+6.39%`) | `137.39 -> 119.85 MB/s` (`-12.77%`) |
| Mixed `slog2` + trace + `procnto` ELF | `16.0 MiB` | **27.12 MiB (1.70x)** | `113.57 -> 90.70 MB/s` (`-20.14%`) | `137.25 -> 122.86 MB/s` (`-10.48%`) |

- **13-file real-data corpus** (`11.32 MB`, `13/13` CRC32 PASS): `1.81x` with zeros / `1.72x` without on `liblz4` (`1.80x` 4 KB `lz4` CLI) and `2.33x` / `2.21x` with idle `libzstd` (`slog2`: `4.34x` -> `6.45x`; camera PNG/JPEG control: **1.00x** raw fallback).
- **2x SIGKILL fault containment** (`crash_isolation_report.json`): Force-killing `dev-zram` mid-write (`slay -f -s SIGKILL dev-zram`) across 3 PIDs (`1228822 -> 1658904 -> 2121752`) recovered in **22.26 ms** mean time (`kernel_panic = false`, post-restart I/O verified) while a wired `500 Hz` loop on Core 1 recorded **0 deadline misses**.

## Wrap-Up and Going Further
Duration: 2:00

Stop the background QEMU VM cleanly when finished:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```

### Going further

- **Core-isolated 500 Hz flight recorder** (`tools/qnx_arm_rt_ctrl.c`): Run `./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify` to see a `mlockall()`-wired Core-1 `500 Hz` control loop push simulated 6-DOF robot frames over a lock-free SPSC ring to `/dev/zram0` on Core 0 and freeze `1,500` pre-collision frames on `/dev/zram0.snap` in `15.0 us`. *(In live GUI mode, keys `[6]`/`[7]`/`[8]`/`[9]` trigger hazard, replay, reset, and pause.)*
- **Interactive slab & CoW visualizer:** Explore 4 KiB slab compression, Copy-on-Write page forking, and `devb-ram` capacity bars in the browser at [rajdeepg7000.github.io/dev-zram](https://rajdeepg7000.github.io/dev-zram/).
- **Workload fit & ARM64 boards:** Use `dev-zram` for logs, kernel traces, crash cores, and telemetry rings (already-compressed JPEG/H.264 media achieves `~1.00x`). `build/aarch64le/*` cross-compiles cleanly for boards like Raspberry Pi 5—run `test-store-qnx` first and re-measure timings on physical hardware.
