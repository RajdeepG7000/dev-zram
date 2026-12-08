id: dev-zram-compressed-ram-resmgr
title: Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0
summary: Write a working compressed RAM Resource Manager on QNX OS 8.0 from scratch using liblz4 and procmgr_ability(), then scale it into a zero-malloc slab driver with Copy-on-Write snapshots and a mounted fs-qnx6 filesystem.
categories: Storage & Hardware
tags: intermediate
platforms: QEMU (x86_64)
published: 2026-12-08
featured: false
status: published
authors: Rajdeep Gadgil
feedback_link: https://github.com/RajdeepG7000/dev-zram/issues

# Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0

## Overview
Duration: 2:00

On **QNX OS 8.0**, device drivers and filesystems are ordinary user-space processes—called **Resource Managers**—that claim a path such as `/dev/zram0` and answer client `open()`, `read()`, `write()`, and `devctl()` calls over synchronous message passing (`MsgSendv` -> `MsgReceivev` -> `MsgReplyv`).

Because QNX keeps all memory in physical RAM (there is no swap, and SDP 8.0 discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for predictable real-time timing), embedded systems face a practical storage tradeoff: writing continuous logs and telemetry to flash (`eMMC`) wears out the chip, while plain RAM disks (`devb-ram`) fill up 1:1. Compressing opt-in files inside a user-space Resource Manager packs 2–3x more real logs and traces into a fixed RAM budget without touching flash or the kernel's page-fault path.

In this hands-on codelab, you will **first build and run a self-contained ~160-line compressed RAM Resource Manager (`/dev/zram_mini`)** on QNX 8.0 so you can see every piece work clearly, and **then scale up to the full `dev-zram` driver** (`/dev/zram0`, Copy-on-Write `/dev/zram0.snap`, and a mounted `fs-qnx6` filesystem at `/mnt/zram`).

![dev-zram QNX 8.0 Architecture](img/architecture.svg)

### What you'll learn

- How to register device paths in QNX 8.0 (`dispatch_create_channel`, `resmgr_attach`), detach cleanly (`procmgr_daemon`), and drop root privileges after startup with `procmgr_ability()`.
- How to support both stateful `read()`/`write()` (`_IO_XTYPE_NONE`) and concurrent `pread()`/`pwrite()` (`_IO_XTYPE_OFFSET`) without racing on `ocb->offset`.
- How to compress 4 KiB pages in RAM with QNX SDP 8.0's built-in `liblz4` (`lz4/lz4.h`, `-llz4`) and deduplicate zero pages.
- Why a production RTOS driver needs more than `malloc()` per page—and how `dev-zram` eliminates runtime heap allocations (`runtime_malloc_calls = 0`) with a 12-class `mmap` slab arena and 16 `PTHREAD_PRIO_INHERIT` lock stripes.
- How to freeze Copy-on-Write (`CoW`) snapshots in under 50 microseconds (`DCMD_ZRAM_SNAPSHOT`), mount QNX's power-safe `fs-qnx6.so` filesystem via `devb-loopback`, and trace IPC with `tracelogger`.
- How to benchmark honestly against QNX's stock `devb-ram` in the same reserved RAM, and prove user-space crash isolation with `SIGKILL`.

## Prerequisites and Setup
Duration: 3:00

If you do not yet have QNX SDP 8.0 and a QNX 8.0 QEMU x86_64 target running, complete these two official QNX codelabs first:

- [Get a Free Non-Commercial QNX License](https://qnx.github.io/codelabs/get-non-commercial-qnx-license/index.html) (`get-non-commercial-qnx-license`)
- [Quick Start Target Image (QSTI) on QEMU inside WSL](https://qnx.github.io/codelabs/qsti-qemu-on-wsl/index.html) (`qsti-qemu-on-wsl`, or `setup-qsti-qemu-on-ubuntu` on native Ubuntu)

### Clone the lab repository and check your environment

Work inside a native Linux `ext4` directory (for example `~/projects/dev-zram`, not `/mnt/c/...` on WSL2):

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential liblz4-dev libzstd-dev lz4 git openssh-client \
  python3 python3-venv qemu-system-x86

mkdir -p ~/projects
git clone https://github.com/RajdeepG7000/dev-zram.git ~/projects/dev-zram
cd ~/projects/dev-zram
```

Source your QNX SDP 8.0 toolchain and run the preflight check:

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

./scripts/check_env.sh
```

> aside negative
> **Watch out for `QNX_HOST`:** Sourcing `qnxsdp-env.sh` sets `QNX_HOST` to your host compiler directory (`~/qnx800/host/linux/x86_64`), which `qcc` depends on. Never reuse `QNX_HOST` as an SSH IP variable in scripts—use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222` instead.

## Part 1: Build a Minimal Compressed RAM Driver
Duration: 6:00

Before touching a 3,000-line production driver, open `examples/mini_zram_resmgr.c`. In ~160 readable lines of C, it implements a complete compressed RAM Resource Manager exposing `/dev/zram_mini` (`64` pages x `4 KiB` = `256 KiB`) and `/dev/zram_mini.stats`.

Let's walk through the four QNX 8.0 mechanisms inside `examples/mini_zram_resmgr.c`.

### 1. Header order and attaching `/dev/zram_mini`

On QNX SDP 8.0, always include `sys/iofunc.h` **before** `sys/dispatch.h` so `RESMGR_HANDLE_T` and `RESMGR_OCB_T` resolve to `iofunc_attr_t` and `iofunc_ocb_t` rather than `void` under `-Werror`:

```c
#include <sys/iofunc.h>   /* Must precede <sys/dispatch.h> to type RESMGR_OCB_T */
#include <sys/dispatch.h>
#include <sys/procmgr.h>
#include <lz4/lz4.h>
```

In `main()`, `dispatch_create_channel()` allocates the microkernel IPC channel, `iofunc_func_init()` populates POSIX defaults (so `stat()`, `lseek()`, and `close()` work out of the box), and `resmgr_attach()` registers both device nodes in `procnto`'s pathname tree:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
cfuncs.open   = mini_open;
iofuncs.read  = mini_read;
iofuncs.write = mini_write;

resmgr_attach(dpp, &rattr, "/dev/zram_mini", _FTYPE_ANY, 0,
              &cfuncs, &iofuncs, &data_node.attr);
resmgr_attach(dpp, &rattr, "/dev/zram_mini.stats", _FTYPE_ANY, 0,
              &cfuncs, &iofuncs, &stats_node.attr);
```

### 2. Daemonizing and locking down privileges (`procmgr_ability`)

Once `/dev/zram_mini` is attached, our storage driver never needs to spawn child processes, claim new paths, or map physical hardware memory. We detach cleanly with `procmgr_daemon()` and permanently lock out those abilities in both root and non-root domains:

```c
procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCHDIR);

procmgr_ability(0,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
    PROCMGR_AID_EOL);
```

### 3. Supporting both `read`/`write` and `pread`/`pwrite` (`_IO_XTYPE_OFFSET`)

Standard `read()` and `write()` send `_IO_XTYPE_NONE` and advance `ocb->offset`. Concurrent clients calling `pread()` or `pwrite()` send `_IO_XTYPE_OFFSET` with a `struct _xtype_offset` header placed right after `msg->i` and expect `ocb->offset` to remain untouched:

```c
unsigned kind = xtype & _IO_XTYPE_MASK;
if (kind == _IO_XTYPE_NONE) {
    *out_off = ocb->offset;
    *out_update_ocb = true;
} else if (kind == _IO_XTYPE_OFFSET) {
    struct _xtype_offset xoff;
    resmgr_msgread(ctp, &xoff, sizeof(xoff), (size_t)ctp->offset + hdr_bytes);
    *out_off = xoff.offset;
    *out_update_ocb = false; /* Never mutate ocb->offset on pread/pwrite */
}
```

### 4. Compressing 4 KiB pages with `liblz4` and zero-page tags

In `store_page()`, all-zero pages store a 0-byte tag (`comp_len = 0`), compressible pages shrink with `LZ4_compress_default()`, and uncompressible pages fall back to raw 4,096-byte storage so headers never expand data beyond 4 KiB.

## Run and Test /dev/zram_mini on QNX 8.0
Duration: 4:00

Cross-compile `examples/mini_zram_resmgr.c` directly with `qcc` (linking QNX SDP 8.0's `-llz4`), start the QNX 8.0 QEMU VM, and copy `mini-zram` plus `liblz4.so.1` to `/tmp`:

```bash
mkdir -p build/x86_64
qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
  examples/mini_zram_resmgr.c -o build/x86_64/mini-zram -llz4

./scripts/start_qemu.sh

scp -P 2222 "$QNX_TARGET/x86_64/usr/lib/liblz4.so.1" \
  build/x86_64/mini-zram root@127.0.0.1:/tmp/
```

Now SSH into QNX 8.0, start `/tmp/mini-zram`, pour live QNX `slog2info` system logs into `/dev/zram_mini`, write four all-zero pages at page offset 20, and read back the decompressed logs:

```bash
ssh -p 2222 root@127.0.0.1 '
  export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp:/proc/boot:/system/lib:/lib:/usr/lib

  slay -f mini-zram >/dev/null 2>&1 || true
  /tmp/mini-zram
  ls -la /dev/zram_mini*

  slog2info > /dev/zram_mini
  cat /dev/zram_mini.stats

  dd if=/dev/zero of=/dev/zram_mini bs=4096 count=4 seek=20 conv=notrunc
  cat /dev/zram_mini.stats

  head -n 3 /dev/zram_mini
  slay -f mini-zram >/dev/null 2>&1 || true
'
```

Expected output (measured on QNX 8.0 QEMU + KVM):

```text
-rw-rw----  1 root root 262144 2026-12-08 17:21 /dev/zram_mini
-r--r--r--  1 root root      0 2026-12-08 17:21 /dev/zram_mini.stats
device=/dev/zram_mini pages_used=8/64 zero_pages=0 logical_bytes=32768 compressed_bytes=8242 ratio=3.98x
4+0 records in
4+0 records out
16384 bytes (16 K) copied, 0.001 s, 16 M/s
device=/dev/zram_mini pages_used=12/64 zero_pages=4 logical_bytes=49152 compressed_bytes=8242 ratio=5.96x
Dec 08 17:20:58.913               pci_server.28676              pci_log*     0  INFO ,1,-10,0 [28676:1]:
Dec 08 17:20:58.913               pci_server.28676              pci_log      0  INFO ,1,-10,0 [28676:1]: + PCI Server v3.2 init start +
Dec 08 17:20:59.243               pci_server.28676              pci_log      0  INFO ,1,-10,0 [28676:1]: + PCI Server v3.2 init complete, OK [(PCI_ERR_OK)] +
```

Notice two things right away:
1. `32,768` bytes of live QNX `slog2` logs compressed down to `8,242` bytes (**`3.98x`**) and decompressed back line-for-line via `head`.
2. Writing 4 zero pages (`16,384` bytes) increased `pages_used` from `8` to `12`, while `compressed_bytes` stayed at **`8,242`** (`0` extra bytes)—which also illustrates why real storage benchmarks should always report ratios **both with and without zero pages**.

## Part 2: Four RTOS Traps That Full dev-zram Solves
Duration: 4:00

`mini_zram_resmgr.c` works cleanly for simple shell redirects, **but it breaks under real RTOS workloads**. Scaling from a 160-line prototype to the full `dev-zram` driver (`src/dev_zram.c` and `src/zram_store.c`) solves four concrete engineering traps:

1. **Trap 1 — `malloc()` per page fragments RAM and stalls threads:**
   Calling `malloc(740)` and `free()` on every 4 KiB write fragments the heap over hours of logging and contends on allocator locks. Full `dev-zram` pre-allocates one contiguous `mmap(MAP_PRIVATE | MAP_ANON)` arena at startup serving **12 fixed size classes** (`128..4096 B`), reserves its worker pool (`POOL_FLAG_RESERVE`), uses a static 64-slot `iofunc_funcs_t` OCB bitmap so `open()`/`close()` never touch the heap, and compresses with a stack-allocated `LZ4_stream_t` (`runtime_malloc_calls = 0`).
2. **Trap 2 — A single lock causes priority inversion:**
   A single-threaded loop makes high-priority callers wait behind slow compressions. Full `dev-zram` runs LZ4 and Zstd **outside** locks, then swaps page pointers under **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (`16` stripes keep lock contention low while requiring 4x fewer `SyncMutexLock` microkernel traps during whole-device snapshots than `64` stripes).
3. **Trap 3 — Continuous logging overwrites pre-crash evidence:**
   Full `dev-zram` adds typed `devctl.h` commands (`DCMD_ZRAM_SNAPSHOT`) that bump slot reference counts in O(N) (`under 50 us` worst-case measured), exposing an immutable pre-incident view at `/dev/zram0.snap` while live writes fork Copy-on-Write slots. An optional Priority-8 `libzstd` (`zstd/zstd.h`) background thread compacts cold LZ4 pages while skipping CoW-shared slots.
4. **Trap 4 — Mounting `fs-qnx6.so` requires block-driver contracts:**
   Formatting a filesystem with `mkqnx6fs` over `devb-loopback` fails on a naive file server. `src/dev_zram.c` implements `IOFUNC_PC_SYNC_IO` + `io_sync`, `S_IFREG` `512`-byte block geometry (`st_blocks`), `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`, 4096-byte sectors), 512-byte boot-sector sub-page probes, and multi-IOV scatter-gather transfers.

> aside positive
> **Caller-priority scope:** On direct writes to `/dev/zram0`, `zram_io_write` inspects `ctp->info.priority` (`>= --rt-prio-cutoff`, default `15`) to track real-time fast-path writes (`rt_fastpath_writes`). Writes sent through a mounted filesystem (`/mnt/zram`) arrive from `devb-loopback` / `io-blk.so` cache threads and carry the block driver's thread priority rather than the original app's priority.

## Build Full dev-zram and Test Copy-on-Write Snapshots
Duration: 5:00

Run the host Linux `gcc` unit + 50,000-op churn tests (`runtime_malloc_calls = 0`), then cross-compile all QNX 8.0 binaries for both `x86_64` and `aarch64le`:

```bash
make test-host
make qnx
ls -lh build/x86_64/ build/aarch64le/
```

> aside positive
> **Threads and `slog2` on `qcc`:** Notice `Makefile` links `-llz4 -lzstd -lslog2` without `-pthread` on `qcc`—POSIX threads and `PTHREAD_PRIO_INHERIT` mutexes live natively inside QNX `libc`. (`aarch64le` binaries cross-compile cleanly for boards like Raspberry Pi 5; this codelab runtime-verifies on `x86_64` QEMU + KVM.)

### Run the Copy-on-Write snapshot client (`examples/hello_cow_snap.c`)

Open `examples/hello_cow_snap.c`. It writes a 4 KiB pre-incident frame to `/dev/zram0`, freezes a zero-copy snapshot with `devctl(fd, DCMD_ZRAM_SNAPSHOT, ...)`, overwrites block `0` on `/dev/zram0`, and reads `/dev/zram0.snap` to verify Copy-on-Write isolation:

```c
pwrite(fd, before_page, sizeof(before_page), 0);

zram_snap_info_t snap = {0};
devctl(fd, DCMD_ZRAM_SNAPSHOT, &snap, sizeof(snap), NULL);

pwrite(fd, after_page, sizeof(after_page), 0);

int sfd = sopen("/dev/zram0.snap", O_RDONLY, SH_DENYNO);
pread(fd,  live_read, sizeof(live_read), 0);
pread(sfd, snap_read, sizeof(snap_read), 0);
```

Stage the full driver and tools onto QEMU and run `hello-cow-snap`:

```bash
./scripts/stage_qnx_guest.sh

ssh -p 2222 root@127.0.0.1 '
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib

  slay -f dev-zram >/dev/null 2>&1 || true
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1 --daemon
  /tmp/hello-cow-snap
  pidin -p dev-zram
  slog2info | grep -i dev-zram | tail -n 3
'
```

Expected output (measured on QNX 8.0 QEMU + KVM):

```text
[PASS] CoW snapshot gen=1 pages_ref=1 snapshot_latency_us=1 | live="AFTER_OVERWRITE_LIVE_SLOT" | snap="BEFORE_COLLISION_FRAME_001"
     pid tid name                         prio STATE          Blocked
 1228823   1 tmp/dev-zram                  10r SIGWAITINFO
 1228823   2 tmp/dev-zram                   8r CONDVAR        (0x57f0c84ea8)
 1228823   3 tmp/dev-zram                  10r RECEIVE        1
 1228823   4 tmp/dev-zram                  10r RECEIVE        1
 1228823   5 tmp/dev-zram                  10r RECEIVE        1
 1228823   6 tmp/dev-zram                  10r RECEIVE        1
dev_zram.1228823 main* 100 dev-zram online: dev=/dev/zram0 size=33554432B slab_arena=16777216B mem_limit=16777216B threads=4(reserve) ocb_pool=64 runmask=0x1 bg_zstd=on rt_cutoff=15
dev_zram.1228823 main  101 dev-zram procmgr_ability sandbox locked (denied: SPAWN,FORK,PATHSPACE,MOUNTIFS,SETUID,SETGID,CHROOT,REBOOT,MEM_PHYS)
dev_zram.1228823 main  105 dev-zram: CoW snapshot gen=1 pages_ref=1 latency_us=1 on /dev/zram0.snap
```

## Mount a Power-Safe QNX6 Filesystem (/mnt/zram)
Duration: 4:00

Because `dev-zram` satisfies `devb-loopback` and `io-blk.so`'s sync and geometry contracts, normal POSIX applications can write files to a power-safe **`fs-qnx6.so`** mount without knowing `dev-zram` exists underneath.

Run on the QNX 8.0 target over SSH:

```sh
ssh -p 2222 root@127.0.0.1 '
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib

  devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 \
    loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
  sleep 1
  mkqnx6fs -q /dev/lo0
  mount -t qnx6 /dev/lo0 /mnt/zram
  df -k /mnt/zram
  slog2info > /mnt/zram/boot.log
  zramctl status /dev/zram0
'
```

> aside negative
> **Read-only IFS root tip:** On `mkqnximage` QEMU guests, `/` is a read-only boot image, so `mkdir /mnt/zram` fails with `ENOSYS`. Because QNX mountpoints live in `procnto`'s in-memory pathname prefix tree, `mount -t qnx6 /dev/lo0 /mnt/zram` creates `/mnt/zram` directly without `mkdir`.

## Trace Microkernel IPC with tracelogger
Duration: 3:00

Started with `--trace`, `dev-zram` emits custom user events into `procnto-smp-instr`'s kernel trace buffer via `TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, ...)`.

Capture a 2-second `.kev` trace on QNX 8.0 while running I/O, copy it back to your host, and decode it with `traceprinter`:

```bash
# On QNX 8.0 target (unmount /mnt/zram first and restart dev-zram with --trace):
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

# On Linux / WSL2 host:
scp -P 2222 root@127.0.0.1:/dev/shmem/zram_trace.kev /tmp/zram_trace.kev
traceprinter -f /tmp/zram_trace.kev -o /tmp/zram_trace.txt
grep -E "dev-zram|zram " /tmp/zram_trace.txt | head -n 6
```

Decoded trace excerpt (`examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt`):

```text
t:0x1280c71be5 CPU:01 PROCESS  :PROCCREATE_NAME  ppid:1228822 pid:1228823 name:tmp/dev-zram
t:0x1280f92275 CPU:00 COMM     :REC_MESSAGE      rcvid:0x00010001 pid:1228823
t:0x1280fabd69 CPU:00 USREVENT :EVENT:101        STR:"zram read off=0xe8000 len=4096 prio=10"
t:0x1280fad58b CPU:00 KER_CALL :MSG_REPLYV/15    ret_val:0
```

## Benchmark Against devb-ram and Test SIGKILL Recovery
Duration: 4:00

Every storage claim needs an honest baseline. Run the on-target QNX unit suite, the apples-to-apples `16 MiB` comparison against QNX's stock uncompressed `devb-ram` driver, the 13-file real-data corpus benchmark, and the `SIGKILL` fault-containment test:

```bash
./scripts/verify_qnx_target_tests.sh     # 6/6 native unit & 50k-op churn suites on QNX 8.0
./scripts/verify_baseline_vs_devbram.sh  # 16 MiB devb-ram vs 16 MiB dev-zram
./scripts/bench_real_data.sh             # 13-file real QNX + CAN + robotics corpus
./scripts/verify_crash_isolation.sh      # 2x SIGKILL while a 500 Hz loop runs on Core 1
```

> aside positive
> **Same reservation, more stored data:** Both `devb-ram` and `dev-zram` reserve and prefault their `16 MiB` arena upfront. The win is storing more data before `ENOSPC`, not shrinking the boot-time reservation.

### Measured `16 MiB` baseline (`Measured on QNX 8.0 QEMU + KVM`)

| Workload (`16 MiB` reserved each) | `devb-ram` stored | `dev-zram` stored | Write throughput | Read throughput |
| :--- | :--- | :--- | :--- | :--- |
| Live QNX `slog2info` logs | `16.0 MiB` | **`46.64 MiB` (`2.92x`)** | `104.87 -> 111.57 MB/s` (`+6.39%`) | `137.39 -> 119.85 MB/s` (`-12.77%`) |
| Mixed `slog2` + trace + `procnto-smp-instr` ELF | `16.0 MiB` | **`27.12 MiB` (`1.70x`)** | `113.57 -> 90.70 MB/s` (`-20.14%`) | `137.25 -> 122.86 MB/s` (`-10.48%`) |

Across the 13-file real-data corpus (`11.32 MB`, `13/13` CRC32 PASS), `dev-zram` measured **`1.81x` with zeros / `1.72x` without** on `liblz4` (matching `1.80x` from 4 KB `lz4` CLI) and **`2.33x` / `2.21x`** with idle `libzstd` compaction (`slog2`: `4.34x` -> `6.45x`; kernel traces: `2.71x` -> `4.47x`; camera PNG/JPEG control: **`1.00x`** raw fallback).

### Force-killing the driver (`SIGKILL`)

Because `dev-zram` is a user-space process rather than an in-kernel module, killing it mid-write never panics the OS:

```sh
slay -f -s SIGKILL dev-zram
sleep 0.2
ls /dev/zram0*    # vanishes cleanly when the process exits
dev-zram --device /dev/zram0 --size 64M --mem-limit 16M --bg-zstd --runmask 0x1 --daemon
ls /dev/zram0*    # back online in ~22 ms
```

In `examples/real_qnx8_qemu/crash_isolation_report.json`, two forced `SIGKILL` crashes (`PID 1228822 -> 1658904 -> 2121752`) recovered in **22.26 ms** mean time (`kernel_panic = false`, post-restart I/O verified), while a wired `500 Hz` control loop on Core 1 recorded **0 deadline misses** (`p50 = 43.46 us`, `p99 = 212.79 us`).

## Optional: Core-Isolated 500 Hz Flight Recorder
Duration: 2:00

To see how a hard real-time control loop uses `dev-zram` as a zero-flash crash recorder without ever blocking on storage I/O, inspect `tools/qnx_arm_rt_ctrl.c`:

- **Core 1 — Real-time control thread (`SCHED_FIFO` Priority 25, `500 Hz`):** Locks memory with `mlockall()`, performs zero file or socket calls, and pushes 256-byte state frames into a lock-free single-producer/single-consumer (`SPSC`) ring buffer (`0` missed deadlines across `2,995` simulated 6-DOF robot frames; `+8.90 us` `p99` jitter delta under `182k+` Core-0 operations).
- **Core 0 — Flight-recorder thread (`SCHED_FIFO` Priority 16):** Drains the ring buffer into `/dev/zram0` (`4.21x` compression, `0 B` flash writes).
- **Collision freeze & replay:** When the simulated arm hits a bumper at `t = 3.99 s`, Core 1 halts in `0.17 us` (QNX-internal) and Core 0 triggers `DCMD_ZRAM_SNAPSHOT` in `15.0 us`, preserving the last `1,500` pre-collision frames on `/dev/zram0.snap` (`1,500/1,500` CRC32 verified).

```bash
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify
```

*(In live interactive GUI mode — running `./demos/physical_ai_arm/run_physical_ai_demo.sh` with a display attached — use `[6]` Slide Rail Hazard, `[7]` Replay `/dev/zram0.snap`, `[8]` Reset, and `[9]` Pause inside the 3D window, or `c`/`r`/`x`/`p` in the terminal.)*

You can also explore the slab allocator, Copy-on-Write page forking, and `16 MiB` `devb-ram` comparison visually in the single-page interactive explainer at [rajdeepg7000.github.io/dev-zram](https://rajdeepg7000.github.io/dev-zram/).

## Wrap-Up and Next Steps
Duration: 2:00

Shut down the background QEMU VM cleanly when finished:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```

### Choosing the right workloads

- **Strong fit (`1.7x – 6.4x`):** `slog2` diagnostic logs, `tracelogger` `.kev` and decoded traces, CAN/robotics telemetry buffers, ELF binaries, and `dumper` crash cores.
- **Poor fit (`1.00x`):** Already-compressed JPEG/PNG images, H.264/H.265 video, or encrypted files—`dev-zram` detects uncompressible 4 KiB pages and stores them raw without header bloat, so they match `devb-ram` 1:1.

### Running on `aarch64le` hardware

`make qnx` cross-compiles `build/aarch64le/{dev-zram,zramctl,zram-bench,hello-cow-snap,test-store-qnx}` cleanly (and `packaging/dev_zram_ifs.build` provides an `mkifs` boot-image recipe). If you deploy to a physical `aarch64le` QNX 8.0 target such as a Raspberry Pi 5, run `test-store-qnx` first and re-measure latency on hardware rather than reusing virtualized QEMU + KVM timings.
