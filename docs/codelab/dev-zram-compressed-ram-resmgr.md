id: dev-zram-compressed-ram-resmgr
title: Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0
summary: Build, cross-compile, mount, and trace a multi-threaded compressed RAM block/storage resource manager on QNX OS 8.0 using liblz4, background libzstd compaction, Copy-on-Write snapshots, and fs-qnx6.
categories: Storage & Hardware
tags: intermediate
platforms: QEMU, Raspberry Pi 5
published: 2026-12-05
featured: false
status: published
authors: dev-zram contributors
feedback_link: https://github.com/YOUR_GITHUB_USERNAME/dev-zram/issues

# Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0

## Overview
Duration: 3:00

In this codelab, you will build, cross-compile, deploy, mount, and kernel-trace **`dev-zram`** — an ephemeral writable compressed POSIX block and storage Resource Manager (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) for **QNX OS 8.0**.

On QNX OS 8.0, device drivers and storage layers run as isolated user-space processes communicating through synchronous message passing (`MsgSendv` -> `MsgReceivev` -> `MsgReplyv`) rather than inside the microkernel. Because QNX SDP 8.0 discontinued on-demand paging to keep `procnto` free of page-fault latency spikes, compressing runtime files (`slog2` diagnostic logs, `.kev` trace buffers, core dumps, and telemetry ring buffers) inside a user-space Resource Manager provides higher RAM storage density while keeping compression completely off the kernel's page-fault path and avoiding flash wear.

### Architecture Overview

```text
+---------------------------+  +----------------------------+  +--------------------------+
| Mounted QNX6 (/mnt/zram)  |  | Direct POSIX / RT Clients  |  | zramctl & zram-bench     |
| devb-loopback + fs-qnx6   |  | pread / pwrite (/dev/zram0)|  | devctl() & .stats JSON   |
+-------------+-------------+  +--------------+-------------+  +------------+-------------+
              |                               |                             |
              +-------------------------------+-----------------------------+
                                              | Synchronous IPC (MsgSendv -> MsgReplyv)
                                              v
+-----------------------------------------------------------------------------------------+
|                        QNX OS 8.0 Microkernel (procnto-smp-instr)                       |
+---------------------------------------------+-------------------------------------------+
                                              |
                                              v
+-----------------------------------------------------------------------------------------+
|      User-Space Resource Manager: dev-zram (--threads 4 --bg-zstd --runmask 0x1)        |
|  +---------------------------------------+   +---------------------------------------+  |
|  | Tri-Node Resmgr Dispatch              |   | 12-Class Zero-Malloc Slab Page Store  |  |
|  | - /dev/zram0 (io_sync, CAM_DEVINFO)   |-->| - 16x PTHREAD_PRIO_INHERIT stripes    |  |
|  | - /dev/zram0.snap (immutable CoW RO)  |   | - Startup mmap arena (0 runtime alloc)|  |
|  | - /dev/zram0.stats (live JSON stats)  |   | - Lock-dropped liblz4 + idle libzstd  |  |
|  +---------------------------------------+   | - Lazy CoW snapshot (5-37 us)         |  |
|                                              +---------------------------------------+  |
+-----------------------------------------------------------------------------------------+
```

### What you'll learn

- How to register multiple POSIX device nodes (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) from a multi-threaded QNX 8.0 `thread_pool_t` Resource Manager.
- How to handle `_IO_XTYPE_OFFSET` (`struct _xtype_offset`) so concurrent `pread()` and `pwrite()` calls never race on `ocb->offset`.
- How to design a zero-runtime-`malloc` 4 KiB page-table store backed by a startup `mmap()` 12-class slab arena (`128..4096 B`), stack-allocated `liblz4` (`<lz4/lz4.h>`), pre-warmed `libzstd` (`<zstd/zstd.h>`) contexts, 16 `PTHREAD_PRIO_INHERIT` lock stripes, `_NTO_TCTL_RUNMASK` core pinning, and Copy-on-Write (`CoW`) snapshots.
- How to satisfy `devb-loopback` and `io-blk.so` contracts (`IOFUNC_PC_SYNC_IO`, `io_sync`, `S_IFREG` geometry, `DCMD_CAM_DEVINFO`, `SH_DENYNO`) to mount a power-safe **`fs-qnx6.so`** filesystem at `/mnt/zram`.
- How to inspect Resource Manager IPC and custom `TraceEvent()` markers with `tracelogger` and `traceprinter`.

## Prerequisites
Duration: 3:00

Before starting, complete these two official QNX codelabs if you do not already have QNX SDP 8.0 and a QNX 8.0 QEMU target configured:

- [Get a Free Non-Commercial QNX License](https://qnx.github.io/codelabs/get-non-commercial-qnx-license/index.html) (`get-non-commercial-qnx-license`)
- [Quick Start Target Image (QSTI) on QEMU inside WSL](https://qnx.github.io/codelabs/qsti-qemu-on-wsl/index.html) (`qsti-qemu-on-wsl`, or `setup-qsti-qemu-on-ubuntu` on native Ubuntu)

### Verify your Linux or WSL2 host packages

Keep the project inside a native Linux `ext4` directory (for example `~/projects/dev-zram`, not `/mnt/c/...`) and install the host build dependencies:

```bash
sudo apt update && sudo apt install -y \
  build-essential liblz4-dev libzstd-dev lz4 git openssh-client python3 nodejs npm qemu-system-x86
```

Source your QNX SDP 8.0 environment and run the repository preflight script:

```bash
cd ~/projects/dev-zram
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

./scripts/check_env.sh
```

> aside negative
> **Important (`QNX_HOST` environment variable):** Sourcing `qnxsdp-env.sh` sets `QNX_HOST` to your host toolchain directory (`~/qnx800/host/linux/x86_64`), which `qcc` requires. Never overwrite `QNX_HOST` with an SSH IP address in shell scripts — use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222` instead.

## Resource Manager Skeleton
Duration: 5:00

In `src/dev_zram.c`, `dev-zram` creates a microkernel IPC channel with `ChannelCreate()`, binds it to QNX's dispatch framework with `dispatch_create_channel()`, registers POSIX connect and I/O callout tables, attaches three pathname nodes, and starts a concurrent `thread_pool_t`.

```c
int chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK);
dispatch_t *dpp = dispatch_create_channel(chid, 0U);

resmgr_connect_funcs_t connect_funcs;
resmgr_io_funcs_t io_funcs;
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                 _RESMGR_IO_NFUNCS, &io_funcs);

connect_funcs.open = zram_io_open;
io_funcs.read      = zram_io_read;
io_funcs.read64    = zram_io_read;
io_funcs.write     = zram_io_write;
io_funcs.write64   = zram_io_write;
io_funcs.stat      = zram_io_stat;
io_funcs.lseek     = zram_io_lseek;
io_funcs.devctl    = zram_io_devctl;
io_funcs.sync      = zram_io_sync;

/* Primary read/write compressed storage device */
iofunc_attr_init(&block_node.attr, S_IFREG | 0660, NULL, NULL);
block_node.mount.conf = IOFUNC_PC_SYNC_IO;
block_node.mount.blocksize = (int32_t)ZRAM_PAGE_SIZE;
block_node.attr.mount = &block_node.mount;
block_node.attr.nbytes = (off_t)disksize_bytes;

/* Read-only Copy-on-Write snapshot and live JSON telemetry nodes */
iofunc_attr_init(&snap_node.attr,  S_IFREG | 0444, NULL, NULL);
iofunc_attr_init(&stats_node.attr, S_IFREG | 0444, NULL, NULL);

resmgr_attach(dpp, &rattr, "/dev/zram0",       _FTYPE_ANY, 0U, &connect_funcs, &io_funcs, &block_node.attr);
resmgr_attach(dpp, &rattr, "/dev/zram0.snap",  _FTYPE_ANY, 0U, &connect_funcs, &io_funcs, &snap_node.attr);
resmgr_attach(dpp, &rattr, "/dev/zram0.stats", _FTYPE_ANY, 0U, &connect_funcs, &io_funcs, &stats_node.attr);
```

### Guarding QNX 8.0 headers cleanly

Use `#ifdef __QNX__` around QNX-only headers (`<sys/neutrino.h>`, `<sys/iofunc.h>`, `<sys/dispatch.h>`, `<sys/resmgr.h>`, `<devctl.h>`, `<sys/dcmd_cam.h>`, `<sys/trace.h>`) so core compression and page-table modules remain testable on a standard Linux host with `gcc`.

## Handling io_read and io_write with _IO_XTYPE_OFFSET
Duration: 5:00

When a client calls `read(fd, buf, n)` or `write(fd, buf, n)`, QNX sends `_IO_XTYPE_NONE` and expects the Resource Manager to use and advance `ocb->offset`. When a multi-threaded client calls `pread(fd, buf, n, off)` or `pwrite(fd, buf, n, off)`, QNX sets `_IO_XTYPE_OFFSET` in `msg->i.xtype` and places a `struct _xtype_offset` header right after `msg->i`.

Ignoring `_IO_XTYPE_OFFSET` causes data corruption for concurrent callers and breaks `devb-loopback`. Here is how `src/dev_zram.c` decodes both modes safely and streams arbitrarily large scatter-gather buffers in chunks via `resmgr_msgread()` and `resmgr_msgwrite()`:

```c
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
    } else if (resmgr_msgread(ctp, &xoff, sizeof(xoff), sizeof(msg->i)) !=
               (ssize_t)sizeof(xoff)) {
        return EFAULT;
    }
    if (xoff.offset < 0) {
        return EINVAL;
    }
    req_offset = xoff.offset;
    update_ocb = false;
} else {
    return ENOSYS;
}

/* Advance ocb->offset ONLY for stateful read()/write(), never pread()/pwrite() */
if (update_ocb) {
    ocb->offset = req_offset + (off64_t)done;
}
```

In `zram_io_open`, `dev-zram` also enforces `SH_DENYNO` share flags and suppresses `O_TRUNC` on the fixed-size storage node so tools like `zramctl` can open `/dev/zram0` concurrently while a filesystem or benchmark holds it open.

## Building the 4 KiB Compressed Page Store
Duration: 6:00

`src/zram_store.c` divides the logical device into `4096`-byte (`ZRAM_PAGE_SIZE`) slots protected by **16 striped mutexes** (`ZRAM_NUM_LOCK_STRIPES = 16U`). Under `#ifdef __QNX__`, each stripe mutex enables real-time priority inheritance:

```c
pthread_mutexattr_t mattr;
pthread_mutexattr_init(&mattr);
#ifdef __QNX__
pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
#endif
for (size_t i = 0; i < ZRAM_NUM_LOCK_STRIPES; ++i) {
    pthread_mutex_init(&st->stripe_locks[i], &mattr);
}
pthread_mutexattr_destroy(&mattr);
```

### Zero-runtime-`malloc` 12-class slab arena and dual-tier compression

To eliminate `libc` heap lock contention and fragmentation at runtime, `zram_store_create()` pre-allocates a single contiguous `mmap(MAP_PRIVATE | MAP_ANON)` arena carved into 4 KiB backing pages serving **12 fixed size classes** (`128, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 3584, 4096 B`) with an out-of-band `zram_blob_t` pool (`runtime_malloc_calls == 0`). When the last live slot on any 4 KiB backing page is freed (`used_slots == 0`), the page returns in O(1) to `free_page_head` so any size class can reuse it.

Each full-page 4 KiB write runs compression **outside** the stripe mutex before locking for an O(1) slot swap:

1. **Zero-Page Deduplication (`ZRAM_PAGE_ZERO`):** A 64-bit word scan checks whether all 4,096 bytes are zero (`0` slab bytes consumed).
2. **Stack `liblz4` Fast Path (`ZRAM_PAGE_COMPRESSED`):** Calls `LZ4_compress_fast_extState()` using a stack-allocated `LZ4_stream_t` (`<lz4/lz4.h>`). Payloads `< 4032` bytes claim the smallest matching slab size class.
3. **Raw Fallback (`ZRAM_PAGE_RAW`):** Already-compressed media (PNG/JPEG, H.264) or high-entropy streams (`>= 4032` bytes) claim a `4096 B` slab slot with zero header expansion.
4. **Idle `libzstd` Compaction (`ZRAM_PAGE_ZSTD`):** Under `--bg-zstd`, a Priority-8 background thread uses pre-allocated `ZSTD_CCtx` / `ZSTD_DCtx` contexts (`<zstd/zstd.h>`, level 3) with the stripe lock dropped, swapping the slot only if Zstd saves `>= 64` bytes.

*(Note on `16` vs `64` stripes: On QNX 8.0, `PTHREAD_PRIO_INHERIT` mutexes trap into `procnto` via `SyncMutexLock`. Using `16` stripes stays `4x` our 4-thread pool while cutting device-wide CoW snapshot kernel traps `4x` compared to `64` stripes.)*

> aside positive
> **Scope of caller-priority awareness:** On direct writes to `/dev/zram0`, `zram_io_write` reads `ctp->info.priority` (`>= --rt-prio-cutoff`, default `15`) to count real-time fast-path writes (`rt_fastpath_writes`). Note that writes routed through a mounted filesystem (`/mnt/zram`) arrive from `devb-loopback` / `io-blk.so` worker threads and carry the block driver's priority rather than the original application's priority.

### Lazy Copy-on-Write (`CoW`) snapshots

Each 4 KiB slot tracks a `ZRAM_SLOT_BLOB_SHARED` flag alongside reference-counted `zram_blob_t` payloads. Invoking `DCMD_ZRAM_SNAPSHOT` performs a contiguous array pass over active slots (`0 .. high_water_pages`) without dereferencing heap pointers, freezing `/dev/zram0.snap` in microseconds (`7–19 us` measured on QNX 8.0 QEMU + KVM via `ClockCycles()`). Subsequent writes to `/dev/zram0` allocate a fresh `zram_blob_t` and transfer the prior buffer lazily to `snap_slots` (`snapshot_cow_faults++`), keeping `/dev/zram0.snap` byte-for-byte immutable.

## Implementing devctl Commands and Live Stats
Duration: 4:00

`include/zram_protocol.h` defines typed `<devctl.h>` control codes using `__DIOF` (out from driver), `__DIOT` (in to driver), `__DIOTF` (bidirectional), and `__DION` (no payload):

```c
#ifdef __QNX__
#define ZRAM_DCMD_CLASS         _DCMD_MISC
#define DCMD_ZRAM_GET_STATS     __DIOF(ZRAM_DCMD_CLASS,  0x40, zram_stats_t)
#define DCMD_ZRAM_RESET         __DION(ZRAM_DCMD_CLASS,  0x41)
#define DCMD_ZRAM_DISCARD       __DIOT(ZRAM_DCMD_CLASS,  0x42, zram_range_t)
#define DCMD_ZRAM_SET_MEMLIMIT  __DIOT(ZRAM_DCMD_CLASS,  0x43, uint64_t)
#define DCMD_ZRAM_GET_PAGEMAP   __DIOTF(ZRAM_DCMD_CLASS, 0x44, zram_pagemap_req_t)
#define DCMD_ZRAM_SNAPSHOT      __DIOF(ZRAM_DCMD_CLASS,  0x45, zram_snap_info_t)
#define DCMD_ZRAM_SNAPSHOT_NOW  __DION(ZRAM_DCMD_CLASS,  0x45)
#endif
```

Operators can inspect live statistics either with the companion `zramctl` binary (`zramctl status /dev/zram0 [--json]`) or with zero custom tools via `cat /dev/zram0.stats`.

## Cross-Compiling with qcc
Duration: 3:00

First, run the host Linux `gcc` unit and multi-threaded stress suite to verify LZ4/Zstd round-trips, unaligned cross-page Read-Modify-Write (`RMW`), `ENOSPC` memory caps, `discard`, and Copy-on-Write snapshot immutability:

```bash
make test-host
```

Next, cross-compile `dev-zram`, `zramctl`, `zram-bench`, and `qnx-arm-rt-ctrl` with `qcc` (`12.2.0`) for both `x86_64` (QEMU) and `aarch64le` (Raspberry Pi 5):

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

make qnx
ls -lh build/x86_64/ build/aarch64le/
```

> aside positive
> **POSIX threads on QNX 8.0:** Notice `Makefile` passes `-llz4 -lzstd` to `qcc` without `-pthread`. In QNX OS 8.0, `pthread_*` functions are built directly into `libc`.

## Running and Benchmarking on QNX 8.0 QEMU
Duration: 5:00

Boot the QNX 8.0 `x86_64` QEMU VM and run the automated verification and real-data benchmark scripts:

```bash
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
./scripts/verify_rt_isolation.sh
```

You can also launch `dev-zram` pinned to housekeeping Core 0 (`--runmask 0x1` via `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, ...)`) interactively over SSH (`ssh -p 2222 root@127.0.0.1`):

```sh
export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib
/tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --rt-prio-cutoff 15 --runmask 0x1 --trace &

uname -a
ls -la /dev/zram0*
pidin -p dev-zram

/tmp/zramctl status /dev/zram0
/tmp/zramctl snapshot /dev/zram0
```

Expected output from `uname -a`, `ls -la /dev/zram0*`, `pidin -p dev-zram`, and `zramctl snapshot` (measured on QNX 8.0 QEMU + KVM):

```text
$ uname -a
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

$ ls -la /dev/zram0*
-rw-rw----  1 root root 33554432 2026-12-05 06:06 /dev/zram0
-r--r--r--  1 root root 33554432 2026-12-05 06:06 /dev/zram0.snap
-r--r--r--  1 root root      704 2026-12-05 06:06 /dev/zram0.stats

$ pidin -p dev-zram
     pid tid name                         prio STATE          Blocked
  913431   1 tmp/dev-zram                  10r SIGWAITINFO
  913431   2 tmp/dev-zram                   8r CONDVAR        (0x3e5c48cf18)
  913431   3 tmp/dev-zram                  10r RECEIVE        1
  913431   6 tmp/dev-zram                  10r RECEIVE        1
  913431   7 tmp/dev-zram                  10r RECEIVE        1
  913431   8 tmp/dev-zram                  10r RECEIVE        1

$ zramctl snapshot /dev/zram0
zramctl: CoW snapshot #2 ready at /dev/zram0.snap (referenced_pages=1256, latency=14 us)

$ zramctl status /dev/zram0
Slab Arena (mmap):  1.27 MiB (1335936 B) used / 16 MiB (16777216 B) (runtime_malloc_calls=0)
Compression Ratio:  4.60x (RAM saved: 74.03%)
```

In `examples/real_qnx8_qemu/real_data_report.json` (`13` files, `11.51 MB`, `runtime_malloc_calls = 0`, measured on QNX 8.0 QEMU + KVM), `bench_real_data.sh` reports compression ratios both with and without zero pages alongside a 4 KB `lz4` CLI sanity check (`1.82x` / `1.73x` `liblz4` vs `1.81x` CLI; `2.35x` / `2.23x` `libzstd`):
- **Real QNX `slog2info` logs** (`QNX SDP 8.0 Runtime`): `4.57x` `liblz4` (`4.50x` 4 KB `lz4` CLI) -> **`6.86x`** `libzstd` (0 zero pages)
- **Real QNX `tracelogger` / `traceprinter` traces** (`QNX SDP 8.0 Runtime`): `2.71x` `liblz4` (`2.68x` CLI) -> **`4.45x`** `libzstd` (0 zero pages)
- **Real QNX ELF binaries & `dumper` core dump** (`QNX SDP 8.0`): `1.74x` with zeros / `1.47x` without zeros `liblz4` (`1.73x` CLI) -> **`2.24x` / `1.88x`** `libzstd`
- **Public CAN bus (`comma2k19` + `OpenDBC`, MIT) & robotics (`LeRobot`, Apache-2.0)**: `1.88x` & `1.87x` `liblz4` -> **`2.54x` & `2.62x`** `libzstd` (0 zero pages)
- **Compressed camera PNG/JPEG control (`comma2k19`, MIT)**: **`1.00x`** (`liblz4` & `libzstd`, capped raw with zero expansion)

## Mounting a Power-Safe QNX6 Filesystem
Duration: 4:00

To mount QNX's power-safe **`fs-qnx6.so`** filesystem atop `/dev/zram0` via **`devb-loopback`**, four `io-blk.so` contracts in `src/dev_zram.c` work together:

1. **`IOFUNC_PC_SYNC_IO` and `io_sync`:** `devb-loopback` validates `fpathconf(_PC_SYNC_IO)` and calls `fsync()` during `setupfd()`. Returning `EOK` from `io_sync` prevents read-only fallback or `EINVAL`.
2. **`S_IFREG` geometry and `DCMD_CAM_DEVINFO`:** Advertising `S_IFREG | 0660` with `st_blocks = disksize_bytes / 512` and handling `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`, 4096-byte sectors) avoids `devb-loopback`'s `S_IFBLK` `st_size >> 9` miscalculation.
3. **512-byte sector-0 boot probe:** Supporting sub-page `_IO_XTYPE_OFFSET` reads (`pread(fd, buf, 512, 0)`) and multi-IOV scatter-gather transfers satisfies `mkqnx6fs` and `io-blk` cache flushes.
4. **`SH_DENYNO` concurrent access:** Allows `zramctl status /dev/zram0` to query compression metrics while `/mnt/zram` remains mounted.

Run on the QNX 8.0 target:

```sh
devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 \
  loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
mkqnx6fs -q /dev/lo0
mount -t qnx6 /dev/lo0 /mnt/zram
df -k /mnt/zram
```

> aside negative
> **Read-only IFS root note:** On `mkqnximage` QEMU targets, `/` is a read-only IFS image, so `mkdir /mnt/zram` returns `ENOSYS`. Because QNX mountpoints are registered in `procnto`'s pathname prefix tree, `mount -t qnx6 /dev/lo0 /mnt/zram` creates `/mnt/zram` directly without `mkdir`.

## Tracing IPC with tracelogger and traceprinter
Duration: 3:00

When `dev-zram` starts with `--trace`, `zram_io_read`, `zram_io_write`, and `zram_io_devctl` emit user trace events into `procnto-smp-instr`'s ring buffer via `TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, ...)`.

Capture a 2-second `.kev` kernel trace on the QNX 8.0 guest while running I/O, then decode it on the host with `traceprinter`:

```bash
# On QNX 8.0 target:
/system/bin/tracelogger -w -n 0 -F 2 -s 2 -f /dev/shmem/zram_trace.kev &
/tmp/zram-bench --device /dev/zram0 --json /tmp/zram_bench_trace.json
wait

# On Linux / WSL2 host:
scp -P 2222 root@127.0.0.1:/dev/shmem/zram_trace.kev /tmp/zram_trace.kev
traceprinter -f /tmp/zram_trace.kev -o /tmp/zram_trace.txt
```

Sample decoded slice from `examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt` (`TRACEPRINTER 1.02`, `pid 925720`):

```text
t:0x106799df2f CPU:01 PROCESS  :PROCCREATE_NAME  ppid:925718 pid:925720 name:tmp/dev-zram
t:0x1067d80863 CPU:00 USREVENT :EVENT:101        STR:"zram read off=0x62ed len=1013 prio=10"
t:0x1067d81128 CPU:00 KER_CALL :MSG_REPLYV/15    rcvid:0x00000001 sparts:1 status:0x00000000000003f5
t:0x1067d83916 CPU:00 PROCESS  :PROCTHREAD_NAME  pid:925720 tid:6 name:zram-worker
```

## Optional Preview: Simulated Robot Flight Recorder
Duration: 2:00

`src/qnx_arm_rt_ctrl.c` and `demos/physical_ai_arm/` demonstrate how a real-time control process uses direct `/dev/zram0` writes and `DCMD_ZRAM_SNAPSHOT` as a flight recorder without performing blocking I/O on its real-time loop:

- **Thread 1 (Network Bridge, `SCHED_OTHER` Priority 10, Core 0):** Exchanges simulated 6-DOF MuJoCo state and torque packets over TCP (`100 Hz`).
- **Thread 2 (Wired QNX Control Loop, `SCHED_FIFO` Priority 25, `500 Hz`, `--rt-core 1`):** Wires memory with `mlockall(MCL_CURRENT | MCL_FUTURE)` + stack/buffer prefaulting, pins to Core 1 via `ThreadCtl(_NTO_TCTL_RUNMASK, ...)`, performs **zero socket or file I/O**, and pushes 4 KiB frames into a lock-free SPSC ring buffer (`0` missed deadlines in both idle Condition A `p50=48.18 us` and heavy Core-0 contention Condition B `p50=101.12 us` in `rt_isolation_ab_report.json`, measured on QNX 8.0 QEMU + KVM).
- **Thread 3 (Recorder, Priority 12, Core 0):** Drains the SPSC ring buffer into `/dev/zram0` (`--runmask 0x1`) and triggers `DCMD_ZRAM_SNAPSHOT` (`37.0 us`) on collision so `1,500` pre-collision frames replay byte-exact from `/dev/zram0.snap`.

```bash
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify
```

To inspect real-data benchmark ratios, page-state heatmaps, and simulated episode replays in the browser:

```bash
cd ~/projects/dev-zram/web
npm install && npm run dev
```

## Wrap-Up and Next Steps
Duration: 2:00

Stop the background QEMU VM cleanly when you are done:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```

### Choosing the right workloads for `dev-zram`

- **Strong fit:** Structured `slog2` logs, `.kev` and decoded kernel traces, CAN/sensor telemetry frames, ELF binaries, crash core dumps (`dumper`), and state/trajectory ring buffers.
- **Poor fit (`~1.0x`):** Already-compressed camera JPEG frames, PNGs, H.264/H.265 video streams, or encrypted archives — `dev-zram` detects `>= 4032 B` LZ4 output and stores these as raw 4 KiB pages without size expansion, but they do not save RAM.

### Deploying to Raspberry Pi 5 (`aarch64le`)

Copy `build/aarch64le/{dev-zram,zramctl,zram-bench}` (along with `$QNX_TARGET/aarch64le/usr/lib/liblz4.so.1` and `libzstd.so.1` if not already in your target image) to your Raspberry Pi 5 running QNX OS 8.0 and start `dev-zram` with the exact same CLI flags!
