id: dev-zram-compressed-ram-resmgr
title: Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0
summary: Build, cross-compile, sandbox, mount, and trace a zero-runtime-malloc compressed RAM block/storage resource manager on QNX OS 8.0 using liblz4, background libzstd compaction, Copy-on-Write snapshots, and fs-qnx6.
categories: Storage & Hardware
tags: intermediate
platforms: QEMU (x86_64)
published: 2026-12-05
featured: false
status: published
authors: Rajdeep Gadgil
feedback_link: https://github.com/RajdeepG7000/dev-zram/issues

# Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0

## Overview
Duration: 3:00

In this codelab, you will build, cross-compile, deploy, mount, and kernel-trace **`dev-zram`** — a zero-runtime-`malloc`, capability-sandboxed **ephemeral writable compressed POSIX block and storage Resource Manager** (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) for **QNX OS 8.0**.

On QNX OS 8.0, device drivers and storage layers run as isolated user-space processes communicating through synchronous message passing (`MsgSendv` -> `MsgReceivev` -> `MsgReplyv`) rather than inside the microkernel. QNX keeps all memory in physical RAM (there's no swap), and SDP 8.0 also discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for more predictable timing. Compressing opt-in runtime files (`slog2` diagnostic logs, `.kev` trace buffers, `dumper` crash cores, and telemetry ring buffers) inside a user-space Resource Manager increases data stored per reserved MiB while keeping compression completely off the kernel's MMU fault path and avoiding flash wear.

![dev-zram QNX 8.0 Architecture](img/architecture.svg)

### What you'll learn

- How to build a static zero-heap multi-threaded QNX 8.0 Resource Manager (`ChannelCreate`, `dispatch_create_channel`, `resmgr_attach`, `POOL_FLAG_RESERVE`, static 64-slot `iofunc_funcs_t` OCB pool) and lock down post-attach privileges with `procmgr_ability()` + native `<sys/slog2.h>` logging.
- How to handle `_IO_XTYPE_OFFSET` (`struct _xtype_offset`) so concurrent `pread()` and `pwrite()` calls never race on `ocb->offset`.
- How to design a zero-runtime-`malloc` 4 KiB page store backed by a startup `mmap()` 12-class slab arena (`128..4096 B`), stack-allocated `liblz4` (`<lz4/lz4.h>`), pre-warmed `libzstd` (`<zstd/zstd.h>`), 16 `PTHREAD_PRIO_INHERIT` lock stripes, `_NTO_TCTL_RUNMASK` core pinning, and microsecond Copy-on-Write (`CoW`) snapshots.
- How to satisfy `devb-loopback` and `io-blk.so` contracts (`IOFUNC_PC_SYNC_IO`, `io_sync`, `S_IFREG` geometry, `DCMD_CAM_DEVINFO`, `SH_DENYNO`) to mount a power-safe **`fs-qnx6.so`** filesystem at `/mnt/zram`.
- How to write, cross-compile with `qcc`, and test your own Copy-on-Write snapshot C client (`examples/hello_cow_snap.c`) and decode `tracelogger` `.kev` kernel traces with `traceprinter`.
- How to benchmark honestly against QNX's stock `devb-ram` with the same reserved RAM, and how a QNX user-space driver survives `SIGKILL` and restarts without disturbing a real-time loop.

## Prerequisites
Duration: 3:00

Before starting, complete these two official QNX codelabs if you do not already have QNX SDP 8.0 and a QNX 8.0 QEMU target configured:

- [Get a Free Non-Commercial QNX License](https://qnx.github.io/codelabs/get-non-commercial-qnx-license/index.html) (`get-non-commercial-qnx-license`)
- [Quick Start Target Image (QSTI) on QEMU inside WSL](https://qnx.github.io/codelabs/qsti-qemu-on-wsl/index.html) (`qsti-qemu-on-wsl`, or `setup-qsti-qemu-on-ubuntu` on native Ubuntu)

### Verify your Linux or WSL2 host packages

Keep the project inside a native Linux `ext4` directory (for example `~/projects/dev-zram`, not `/mnt/c/...`) and install the host build dependencies:

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential liblz4-dev libzstd-dev lz4 ffmpeg git openssh-client \
  python3 python3-venv nodejs npm qemu-system-x86
```

Clone the repository into a native Linux directory, source your QNX SDP 8.0 environment, and run the preflight checker:

```bash
git clone https://github.com/RajdeepG7000/dev-zram.git ~/projects/dev-zram
cd ~/projects/dev-zram
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

./scripts/check_env.sh
```

> aside negative
> **Important (`QNX_HOST` environment variable):** Sourcing `qnxsdp-env.sh` sets `QNX_HOST` to your host toolchain directory (`~/qnx800/host/linux/x86_64`), which `qcc` requires. Never overwrite `QNX_HOST` with an SSH IP address in shell scripts — use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222` instead.

## Static Resource Manager Skeleton & Privilege Lockdown
Duration: 5:00

In `src/dev_zram.c`, `dev-zram` creates a microkernel channel via `ChannelCreate()`, binds a static 64-slot Open Context Block (`OCB`) bitmap allocator via `iofunc_funcs_t` so `open()`/`close()` never invoke `libc` `calloc`/`free`, attaches `/dev/zram0`, `/dev/zram0.snap`, and `/dev/zram0.stats`, reserves all worker threads upfront with `POOL_FLAG_RESERVE`, logs to `slogger2` (`<sys/slog2.h>`), and locks down root capabilities via `procmgr_ability()`:

```c
static const iofunc_funcs_t g_zram_ocb_funcs = {
    _IOFUNC_NFUNCS,
    zram_ocb_calloc, /* 64-slot static bitmap OCB pool: 0 heap calls */
    zram_ocb_free
};

/* Pre-reserve exact worker count so thread_pool never calls malloc at runtime */
pool_attr.lo_water = num_threads;
pool_attr.hi_water = num_threads;
pool_attr.maximum  = num_threads;
pool_attr.flags    = POOL_FLAG_RESERVE;

/* After resmgr_attach(), slog2_register(), and thread_pool_start():
 * drop & lock unneeded capabilities in both root and non-root domains */
procmgr_ability(0,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MOUNTIFS,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
    PROCMGR_AID_EOL);
```

## Handling io_read and io_write with _IO_XTYPE_OFFSET
Duration: 4:00

When a client calls `read(fd, buf, n)` or `write(fd, buf, n)`, QNX sends `_IO_XTYPE_NONE` and advances `ocb->offset`. When a multi-threaded client calls `pread(fd, buf, n, off)` or `pwrite(fd, buf, n, off)`, QNX sets `_IO_XTYPE_OFFSET` in `msg->i.xtype` and places a `struct _xtype_offset` header immediately after `msg->i` (using `ctp->offset + sizeof(msg->i)` when reading combined messages via `resmgr_msgread()`):

```c
unsigned xtype = msg->i.xtype & _IO_XTYPE_MASK;
off64_t req_offset = 0;
bool update_ocb = false;

if (xtype == _IO_XTYPE_NONE) {
    req_offset = ocb->offset;
    update_ocb = true;
} else if (xtype == _IO_XTYPE_OFFSET) {
    struct _xtype_offset xoff;
    if (resmgr_msgread(ctp, &xoff, sizeof(xoff),
                       (size_t)ctp->offset + sizeof(msg->i)) != (ssize_t)sizeof(xoff)) {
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

In `zram_io_open`, `dev-zram` also enforces `SH_DENYNO` share flags and suppresses `O_TRUNC` so `zramctl` can open `/dev/zram0` concurrently while a filesystem or benchmark holds it open.

## Building the Zero-Malloc 12-Class Slab Page Store
Duration: 6:00

`src/zram_store.c` divides the logical disk into `4096`-byte (`ZRAM_PAGE_SIZE`) slots protected by **16 striped mutexes** (`ZRAM_NUM_LOCK_STRIPES = 16U`) configured with `PTHREAD_PRIO_INHERIT` under `#ifdef __QNX__`.

### Startup `mmap()` slab arena and CoW-safe dual-tier compression

To eliminate `libc` heap lock contention and fragmentation at runtime, `zram_store_create()` pre-allocates a single contiguous `mmap(MAP_PRIVATE | MAP_ANON)` arena carved into 4 KiB backing pages serving **12 fixed size classes** (`128, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 3584, 4096 B`) with an out-of-band `zram_blob_t` pool (`runtime_malloc_calls == 0`). Each slot accounts its exact physical backing-page share (`ZRAM_PAGE_SIZE / cap_slots`), and freeing the last live slot on any 4 KiB page (`used_slots == 0`) returns the page in O(1) to `free_page_head` so any size class can reuse it.

Each full-page 4 KiB write runs compression **outside** the stripe mutex before locking for an O(1) slot swap:

1. **Zero-Page Deduplication (`ZRAM_PAGE_ZERO`):** A 64-bit word scan checks whether all 4,096 bytes are zero (`0` slab bytes consumed).
2. **Stack `liblz4` Fast Path (`ZRAM_PAGE_COMPRESSED`):** Calls `LZ4_compress_fast_extState()` using a stack-allocated `LZ4_stream_t` (`<lz4/lz4.h>`). Payloads `< 4032` bytes claim the smallest matching slab class.
3. **Raw Fallback (`ZRAM_PAGE_RAW`):** Already-compressed media (PNG/JPEG, H.264) or high-entropy streams (`>= 4032` bytes) claim a `4096 B` slab slot with zero header expansion.
4. **CoW-Safe Idle `libzstd` Compaction (`ZRAM_PAGE_ZSTD`):** Under `--bg-zstd`, a Priority-8 background thread uses pre-allocated `ZSTD_CCtx` / `ZSTD_DCtx` contexts (`<zstd/zstd.h>`, level 3) with the stripe lock dropped, skipping `ZRAM_SLOT_BLOB_SHARED` slots so background compaction never breaks Copy-on-Write sharing with `/dev/zram0.snap`.

*(Note on `16` vs `64` stripes: On QNX 8.0, `PTHREAD_PRIO_INHERIT` mutexes trap into `procnto` via `SyncMutexLock`. Using `16` stripes stays `4x` our 4-thread pool while cutting device-wide snapshot kernel traps `4x`, keeping CoW snapshots `< 50 us` worst-case measured: `1 us` idle, `5 us` in `zram-bench`, `15.0 us` in the arm episode, `46 us` under 162k-write saturation.)*

> aside positive
> **Scope of caller-priority awareness:** On direct writes to `/dev/zram0`, `zram_io_write` reads `ctp->info.priority` (`>= --rt-prio-cutoff`, default `15`) to count real-time fast-path writes (`rt_fastpath_writes`). Writes routed through a mounted filesystem (`/mnt/zram`) arrive from `devb-loopback` / `io-blk.so` worker threads and carry the block driver's priority rather than the original caller's priority.

## Implementing devctl Commands and Live Stats
Duration: 4:00

`include/zram_protocol.h` defines typed `<devctl.h>` control codes using `__DIOF`, `__DIOT`, `__DIOTF`, and `__DION`:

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
#define DCMD_ZRAM_COMPACT       __DIOF(ZRAM_DCMD_CLASS,  0x46, uint32_t)
#endif
```

Operators can inspect live slab and compression statistics via `zramctl status /dev/zram0 [--json]`, `cat /dev/zram0.stats` (`796 B` JSON), or QNX's system log via `slog2info | grep -i dev-zram`.

## Cross-Compiling with qcc
Duration: 3:00

Run the host Linux `gcc` unit and 50,000-operation variable-entropy churn suite (`runtime_malloc_calls = 0`, `glibc_heap_delta = 0 B`):

```bash
make test-host
```

Next, cross-compile all six QNX 8.0 programs (`dev-zram`, `zramctl`, `zram-bench`, `hello-cow-snap`, `test-store-qnx`, and `qnx-arm-rt-ctrl`) with `qcc` (`12.2.0`) for both `x86_64` (QEMU) and `aarch64le` (`12` binaries total; see `packaging/dev_zram_ifs.build` for embedded `mkifs` integration). The `aarch64le` builds are cross-compiled cleanly (e.g., for Raspberry Pi 5); this codelab runtime-verifies on QNX OS 8.0 `x86_64` QEMU + KVM only.

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

make qnx
ls -lh build/x86_64/ build/aarch64le/
```

> aside positive
> **POSIX threads & `slog2` on QNX 8.0:** `Makefile` links `-llz4 -lzstd -lslog2` on `qcc` without `-pthread` because `pthread_*` functions and `PTHREAD_PRIO_INHERIT` mutexes live natively inside QNX `libc`.

## Hands-On Exercise: Compile & Run a CoW Snapshot Client
Duration: 4:00

Inspect `examples/hello_cow_snap.c` — a concise QNX 8.0 C client that writes a 4 KiB pre-incident frame to `/dev/zram0`, triggers an atomic zero-copy snapshot via `devctl(fd, DCMD_ZRAM_SNAPSHOT, ...)`, overwrites block `0` on live `/dev/zram0`, and reads `/dev/zram0.snap` to prove Copy-on-Write immutability:

```c
memcpy(before_page, "BEFORE_COLLISION_FRAME_001", 26U);
memcpy(after_page,  "AFTER_OVERWRITE_LIVE_SLOT",  25U);

pwrite(fd, before_page, sizeof(before_page), 0);

zram_snap_info_t snap = {0};
devctl(fd, DCMD_ZRAM_SNAPSHOT, &snap, sizeof(snap), NULL);

pwrite(fd, after_page, sizeof(after_page), 0);

int sfd = sopen("/dev/zram0.snap", O_RDONLY, SH_DENYNO);
pread(fd,  live_read, sizeof(live_read), 0);
pread(sfd, snap_read, sizeof(snap_read), 0);
```

Compile `examples/hello_cow_snap.c` directly with `qcc`, stage the guest binaries onto QNX 8.0 QEMU using `./scripts/stage_qnx_guest.sh`, and run `hello-cow-snap`:

```bash
qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 -Iinclude \
  examples/hello_cow_snap.c -o build/x86_64/hello-cow-snap

./scripts/stage_qnx_guest.sh

ssh -p 2222 root@127.0.0.1 '
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib
  slay -f dev-zram 2>/dev/null || true
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --daemon
  /tmp/hello-cow-snap
'
```

Expected output (measured on QNX 8.0 QEMU + KVM, `examples/real_qnx8_qemu/hello_cow_snap_output.txt`):

```text
[PASS] CoW snapshot gen=6 pages_ref=1 snapshot_latency_us=1 | live="AFTER_OVERWRITE_LIVE_SLOT" | snap="BEFORE_COLLISION_FRAME_001"
```

## Running and Benchmarking on QNX 8.0 QEMU
Duration: 5:00

Run the automated verification, 13-file real-data benchmark, and A/B RT isolation suites:

```bash
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
./scripts/verify_rt_isolation.sh
```

After `./scripts/stage_qnx_guest.sh`, you can also inspect `dev-zram` interactively over SSH (`ssh -p 2222 root@127.0.0.1`):

```sh
export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib

uname -a
ls -la /dev/zram0*
pidin -p dev-zram
slog2info | grep -i dev-zram
zramctl status /dev/zram0
```

Expected output (measured on QNX 8.0 QEMU + KVM, `uname_pidin.txt` & `slog2_zram_excerpt.txt`):

```text
$ uname -a
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

$ ls -la /dev/zram0*
-rw-rw----  1 root root 33554432 2026-12-05 12:31 /dev/zram0
-r--r--r--  1 root root 33554432 2026-12-05 12:31 /dev/zram0.snap
-r--r--r--  1 root root      796 2026-12-05 12:31 /dev/zram0.stats

$ pidin -p dev-zram
     pid tid name                         prio STATE          Blocked
 1228823   1 tmp/dev-zram                  10r SIGWAITINFO
 1228823   2 tmp/dev-zram                   8r CONDVAR        (0x57f0c84ea8)
 1228823   3 tmp/dev-zram                  10r RECEIVE        1
 1228823   4 tmp/dev-zram                  10r RECEIVE        1
 1228823   5 tmp/dev-zram                  10r RECEIVE        1
 1228823   6 tmp/dev-zram                  10r RECEIVE        1
 1228823   7 tmp/dev-zram                  10r RECEIVE        1

$ slog2info | grep -i dev-zram
dev_zram.1228823 main* 100 dev-zram online: dev=/dev/zram0 size=33554432B slab_arena=16777216B mem_limit=16777216B threads=4(reserve) ocb_pool=64 runmask=0x1 bg_zstd=on rt_cutoff=15
dev_zram.1228823 main  101 dev-zram procmgr_ability sandbox locked (denied: SPAWN,FORK,PATHSPACE,MOUNTIFS,SETUID,SETGID,CHROOT,REBOOT,MEM_PHYS)
dev_zram.1228823 main  105 dev-zram: CoW snapshot gen=1 pages_ref=1256 latency_us=5 on /dev/zram0.snap
```

In `examples/real_qnx8_qemu/real_data_report.json` (`13` files, `11.32 MB`, `runtime_malloc_calls = 0`, measured on QNX 8.0 QEMU + KVM), `bench_real_data.sh` reports ratios both with and without zero pages alongside a 4 KB `lz4` CLI sanity check (`1.81x` / `1.72x` `liblz4` vs `1.80x` CLI; `2.33x` / `2.21x` `libzstd`):
- **Real QNX `slog2info` logs** (`QNX SDP 8.0 Runtime`): `4.34x` `liblz4` (`4.27x` 4 KB `lz4` CLI) -> **`6.45x`** `libzstd` (`177.11 MB/s` write, `p50=24.25 us`)
- **Real QNX `tracelogger` / `traceprinter` traces** (`QNX SDP 8.0 Runtime`): `2.71x` `liblz4` (`2.69x` CLI) -> **`4.47x`** `libzstd`
- **Real QNX ELF binaries & `dumper` core dump** (`QNX SDP 8.0`): `1.74x` with zeros / `1.47x` without zeros `liblz4` (`1.73x` CLI) -> **`2.24x` / `1.88x`** `libzstd`
- **Public CAN bus (`comma2k19` + `OpenDBC`, MIT) & robotics (`LeRobot`, Apache-2.0)**: `1.88x` & `1.87x` `liblz4` -> **`2.54x` & `2.62x`** `libzstd`
- **Compressed camera PNG/JPEG control (`comma2k19`, MIT)**: **`1.00x`** (`liblz4` & `libzstd`, capped raw with zero expansion)

## Mounting a Power-Safe QNX6 Filesystem
Duration: 4:00

To mount QNX's power-safe **`fs-qnx6.so`** filesystem atop `/dev/zram0` via **`devb-loopback`**, four `io-blk.so` contracts in `src/dev_zram.c` work together:

1. **`IOFUNC_PC_SYNC_IO` and `io_sync`:** `devb-loopback` validates `fpathconf(_PC_SYNC_IO)` and calls `fsync()` during `setupfd()`. Returning `EOK` from `io_sync` prevents read-only fallback or `EINVAL`.
2. **`S_IFREG` geometry and `DCMD_CAM_DEVINFO`:** Advertising `S_IFREG | 0660` with `st_blocks = disksize_bytes / 512` and handling `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`, 4096-byte sectors) avoids `devb-loopback`'s `S_IFBLK` `st_size >> 9` miscalculation.
3. **512-byte sector-0 boot probe:** Supporting sub-page `_IO_XTYPE_OFFSET` reads (`pread(fd, buf, 512, 0)`) and multi-IOV scatter-gather transfers satisfies `mkqnx6fs` and `io-blk` cache flushes.
4. **`SH_DENYNO` concurrent access:** Allows `zramctl status /dev/zram0` to query compression metrics (`7.82x` payload ratio / `83.71%` fewer slab bytes than logical data in `qnx6_mount_verify.txt`) while `/mnt/zram` remains mounted.

With `/tmp/qnx_stage` in `PATH` and `LD_LIBRARY_PATH` (from `./scripts/stage_qnx_guest.sh`), run on the QNX 8.0 target:

```sh
export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib

devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 \
  loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
sleep 1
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
# On QNX 8.0 target (unmount /mnt/zram first and restart dev-zram with --trace):
export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:$PATH
export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}
umount -f /mnt/zram 2>/dev/null || true
slay -f devb-loopback dev-zram 2>/dev/null || true
sleep 1
/tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --trace --daemon

/system/bin/tracelogger -w -n 0 -F 2 -s 2 -f /dev/shmem/zram_trace.kev &
/tmp/zram-bench --device /dev/zram0 --json /tmp/zram_bench_trace.json
wait

# On Linux / WSL2 host:
scp -P 2222 root@127.0.0.1:/dev/shmem/zram_trace.kev /tmp/zram_trace.kev
traceprinter -f /tmp/zram_trace.kev -o /tmp/zram_trace.txt
```

Sample decoded slice from `examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt` (`TRACEPRINTER 1.02`, unified `pid 1228823`):

```text
t:0x1280c71be5 CPU:01 PROCESS  :PROCCREATE_NAME  ppid:1228822 pid:1228823 name:tmp/dev-zram
t:0x1280f92275 CPU:00 COMM     :REC_MESSAGE      rcvid:0x00010001 pid:1228823
t:0x1280fabd69 CPU:00 USREVENT :EVENT:101        STR:"zram read off=0xe8000 len=4096 prio=10"
t:0x1280fad58b CPU:00 KER_CALL :MSG_REPLYV/15    ret_val:0
```

## Proving It: devb-ram Baseline and SIGKILL Crash-Restart
Duration: 4:00

Claims need baselines. This step compares `dev-zram` against QNX's stock uncompressed `devb-ram` driver **with the same reserved RAM**, runs the unit tests natively on QNX, and kills `dev-zram` mid-write.

> aside positive
> **Same reservation, more data:** Both `devb-ram` and `dev-zram` reserve and prefault their full arena upfront, and `dev-zram` makes zero runtime `malloc` calls afterward. The win is more logical data stored per reserved MiB, not a smaller boot-time RAM footprint.

Run the three automated proofs from your host:

```bash
./scripts/verify_qnx_target_tests.sh     # test-store-qnx natively on QNX 8.0
./scripts/verify_baseline_vs_devbram.sh  # 16 MiB devb-ram vs 16 MiB dev-zram
./scripts/verify_crash_isolation.sh      # 2x SIGKILL while a 500 Hz loop runs on Core 1
```

To try the baseline by hand on the target, start a `16 MiB` `devb-ram` (`capacity` is in 512-byte blocks) and a `16 MiB`-limited `dev-zram`, then fill each with the same real file until it is full using `zram-bench --raw-bench`, which makes no `zram`-specific `devctl()` calls:

```sh
export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:$PATH
export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}

slog2info > /tmp/payload_slog2.bin   # real QNX log data as the fill source
ls /dev/hd*                      # note existing disks; never write to the root disk /dev/hd0
devb-ram blk cache=512k,delwri=0 ram capacity=32768 &
sleep 1
ls /dev/hd*                      # the NEW node is devb-ram (/dev/hd1 on the codelab QEMU image)

zram-bench --raw-bench /dev/hd1 --file /tmp/payload_slog2.bin --fill-enospc --output /tmp/devbram_fill.json

slay -f devb-ram dev-zram 2>/dev/null || true
sleep 1
dev-zram --device /dev/zram0 --size 128M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --daemon
zram-bench --raw-bench /dev/zram0 --file /tmp/payload_slog2.bin --fill-enospc --output /tmp/zram_fill.json
```

Measured results (`examples/real_qnx8_qemu/baseline_vs_devbram_report.json`, measured on QNX 8.0 QEMU + KVM):

| Workload (`16 MiB` reserved each) | `devb-ram` stored | `dev-zram` stored | Write throughput | Read throughput |
| :--- | :--- | :--- | :--- | :--- |
| Live QNX `slog2info` logs | `16.0 MiB` | **`46.64 MiB` (`2.92x`)** | `104.87 -> 111.57 MB/s` (`+6.39%`) | `137.39 -> 119.85 MB/s` (`-12.77%`) |
| Mixed `slog2` + trace + `procnto-smp-instr` ELF | `16.0 MiB` | **`27.12 MiB` (`1.70x`)** | `113.57 -> 90.70 MB/s` (`-20.14%`) | `137.25 -> 122.86 MB/s` (`-10.48%`) |

Now kill the driver. Because `dev-zram` is an ordinary QNX process, `SIGKILL` affects only that process; clients see a clean error, and a restart brings `/dev/zram0` back:

```sh
slay -f -s SIGKILL dev-zram
sleep 0.2
ls /dev/zram0*                   # gone: the pathname registrations vanish with the process
dev-zram --device /dev/zram0 --size 64M --mem-limit 16M --bg-zstd --runmask 0x1 --daemon
ls /dev/zram0*                   # back online
```

In `examples/real_qnx8_qemu/crash_isolation_report.json`, `2` forced crashes (`dev-zram` PIDs `1228822 -> 1658904 -> 2121752`) recovered in `21.76 ms` and `22.75 ms` (mean `22.26 ms`) with `post_restart_io_verified = true` and `kernel_panic = false`, while the Core-1 `500 Hz` loop recorded **`0` deadline misses** (`p50 = 43.46 us`, `p99 = 212.79 us`, `max = 1,068.85 us`).

The native unit run (`examples/real_qnx8_qemu/qnx_target_unit_tests.txt`) ends with:

```text
       -> PASS: 50,000 ops | classes=12/12 | enospc_reclaims=286 | slab=262144/262144B (100% refill -> 0B reset) | runtime_malloc_calls=0 | glibc_heap_delta=0B
=== ALL v2 TESTS PASSED (100%, target=QNX) ===
```

## Optional Preview: Core-Isolated Robot Flight Recorder
Duration: 2:00

`tools/qnx_arm_rt_ctrl.c` and `demos/physical_ai_arm/` demonstrate how a hard real-time loop stays isolated on Core 1 while streaming simulated 6-DOF robot episodes into `dev-zram` on Core 0:

- **Thread 1 (Network Bridge, `SCHED_OTHER` Priority 10, Core 0):** Exchanges simulated 6-DOF MuJoCo state and torque packets over TCP (`100 Hz`).
- **Thread 2 (Wired QNX Control Loop, `SCHED_FIFO` Priority 25, `500 Hz`, `--rt-core 1`):** Wires memory with `mlockall(MCL_CURRENT | MCL_FUTURE)` + stack/buffer prefaulting, performs **zero socket, file, or `snprintf` I/O**, and pushes 256-byte binary headers into a lock-free SPSC ring (`2,995` frames @ `500 Hz`, `p50=45.80 us`, `p99=188.69 us`, `max=1,073.56 us < 2,000 us`, `0` missed deadlines, `0` SPSC drops, `0.17 us` QNX-internal halt when a simulated rail-mounted safety bumper contacts the arm at `t=3.99 s`; A/B isolation `p99` delta `+8.90 us` under `162,816` Core-0 writes + `20,096` reads, measured on QNX 8.0 QEMU + KVM).
- **Thread 3 (Recorder, `SCHED_FIFO` Priority 16, Core 0):** Formats the 4 KiB CRC32 frames, writes directly to `/dev/zram0` (`2,995/2,995` `rt_fastpath_writes`, `8,388,608 B -> 1,992,179 B` = `4.21x`, `0 B` flash), and triggers `DCMD_ZRAM_SNAPSHOT` (`15.0 us`, `947` CoW faults) on collision so `1,500` pre-collision frames replay byte-exact from `/dev/zram0.snap` (captured in `examples/real_qnx8_qemu/arm_demo_backup.mp4`: `1280x720 @ 30 FPS`, `9.50 s`, `285` frames, `0.98 MiB`).

```bash
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify
cd ~/projects/dev-zram/web && npm install && npm run dev
```

*(In live interactive GUI mode — running `./demos/physical_ai_arm/run_physical_ai_demo.sh` with a display attached — use `[6]` Slide Rail Hazard, `[7]` Replay `/dev/zram0.snap`, `[8]` Reset, and `[9]` Pause inside the 3D window, or `c`/`r`/`x`/`p` in the terminal.)*

## Wrap-Up and Next Steps
Duration: 2:00

Stop the background QEMU VM cleanly when you are done:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```

### Choosing the right workloads for `dev-zram`

- **Strong fit:** Structured `slog2` logs, `.kev` and decoded kernel traces, CAN/sensor telemetry frames, ELF binaries, crash core dumps (`dumper`), and state/trajectory ring buffers.
- **Poor fit (`~1.0x`):** Already-compressed camera JPEG frames, PNGs, H.264/H.265 video streams, or encrypted archives — `dev-zram` detects `>= 4032 B` LZ4 output and stores these in raw 4 KiB slab slots without size expansion, but they add no capacity beyond `devb-ram`.

### Trying `aarch64le` hardware

The `aarch64le` binaries are cross-compiled cleanly (e.g., for Raspberry Pi 5), but this codelab runtime-verifies on QNX OS 8.0 `x86_64` QEMU + KVM only. To experiment on an `aarch64le` QNX OS 8.0 board, copy `build/aarch64le/{dev-zram,zramctl,zram-bench,hello-cow-snap,test-store-qnx}` (or integrate `packaging/dev_zram_ifs.build` into `mkifs`), run `test-store-qnx` first, and re-measure timings on your hardware rather than reusing the QEMU numbers.
