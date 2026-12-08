id: dev-zram-compressed-ram-resmgr
title: Build a Compressed RAM Resource Manager (dev-zram) on QNX 8.0
summary: Build a working ~150-line compressed RAM Resource Manager on QNX OS 8.0 using liblz4 and procmgr_ability(), then upgrade it to a zero-malloc slab driver with Copy-on-Write snapshots and a mounted fs-qnx6 filesystem.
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

On **QNX OS 8.0**, device drivers and filesystems run as isolated user-space processes—**Resource Managers**—that claim a pathname such as `/dev/zram0` and answer POSIX `open()`, `read()`, `write()`, and `devctl()` calls over synchronous microkernel message passing (`MsgSendv` -> `MsgReceivev` -> `MsgReplyv`).

QNX keeps all memory in physical RAM (there is no swap, and SDP 8.0 discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for predictable timing). Writing continuous logs and telemetry to flash (`eMMC`) wears out the chip, while plain RAM disks (`devb-ram`) fill up 1:1. Compressing opt-in storage inside a user-space Resource Manager packs ~2–3x more real logs and traces into a fixed RAM budget without touching flash or the kernel's page-fault path.

In this codelab, you will **first build and run a self-contained ~150-line compressed RAM driver (`/dev/zram_mini`)**, and **then examine and run the production upgrades in full `dev-zram`** (`_IO_XTYPE_OFFSET`, zero-`malloc` 12-class slab allocator, Copy-on-Write `/dev/zram0.snap`, and mounting `fs-qnx6.so` at `/mnt/zram`).

![dev-zram QNX 8.0 Architecture](img/architecture.svg)

### What you'll learn

- Registering device nodes (`dispatch_create_channel`, `resmgr_attach`), daemonizing (`procmgr_daemon`), and locking down capabilities (`procmgr_ability`).
- Compressing 4 KiB RAM pages with QNX SDP 8.0's built-in `liblz4` (`lz4/lz4.h`, `-llz4`).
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
> **Watch out for `QNX_HOST`:** Sourcing `qnxsdp-env.sh` sets `QNX_HOST` to your host toolchain directory (`~/qnx800/host/linux/x86_64`), which `qcc` requires. Never overwrite `QNX_HOST` with an SSH IP address—use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222`.

## Part 1: Build /dev/zram_mini in ~150 Lines of C
Duration: 5:00

Open `examples/mini_zram_resmgr.c` (`156` lines). It implements a complete starter Resource Manager exposing `/dev/zram_mini` (`64` pages x `4 KiB` = `256 KiB`) and `/dev/zram_mini.stats`.

### 1. Header order and attaching device nodes

On QNX SDP 8.0, include `sys/iofunc.h` **before** `sys/dispatch.h` so `RESMGR_HANDLE_T` and `RESMGR_OCB_T` resolve to `iofunc_attr_t` and `iofunc_ocb_t` rather than `void` under `-Werror`:

```c
#include <sys/iofunc.h>   /* Must precede <sys/dispatch.h> to type RESMGR_OCB_T */
#include <sys/dispatch.h>
#include <sys/procmgr.h>
#include <lz4/lz4.h>
```

In `main()`, `dispatch_create_channel()` creates the IPC channel, `iofunc_func_init()` wires default POSIX handlers (`stat`, `lseek`, `close`), and `resmgr_attach()` registers both paths in `procnto`'s pathname prefix tree:

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
cf.open = mini_open; iof.read = mini_read; iof.write = mini_write;

resmgr_attach(dpp, &ra, "/dev/zram_mini", _FTYPE_ANY, 0, &cf, &iof, &data_n.attr);
resmgr_attach(dpp, &ra, "/dev/zram_mini.stats", _FTYPE_ANY, 0, &cf, &iof, &stats_n.attr);
```

### 2. Post-attach privilege lockdown (`procmgr_ability`)

Once `/dev/zram_mini` is attached, a RAM storage server never needs to spawn processes, claim new paths, or map physical memory. `mini_zram_resmgr.c` detaches via `procmgr_daemon()` and permanently locks out unneeded abilities across both root and non-root domains:

```c
procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCHDIR);
procmgr_ability(0,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
    PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
    PROCMGR_AID_EOL);
```

### 3. Compressing 4 KiB pages with `liblz4`

In `mini_write()`, incoming bytes are copied out of the client's message buffer via `resmgr_msgread(ctp, ..., ctp->offset + sizeof(msg->i) + done)` and passed to `store_page()`, which compresses 4 KiB blocks with `LZ4_compress_default()` (falling back to raw 4,096-byte storage if incompressible so headers never expand a page).

## Compile and Run /dev/zram_mini on QNX 8.0
Duration: 3:00

Compile `examples/mini_zram_resmgr.c` directly with `qcc`, boot the QNX 8.0 QEMU VM, and copy `mini-zram` plus `liblz4.so.1` to `/tmp`:

```bash
mkdir -p build/x86_64
qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
  examples/mini_zram_resmgr.c -o build/x86_64/mini-zram -llz4

./scripts/start_qemu.sh
scp -P 2222 "$QNX_TARGET/x86_64/usr/lib/liblz4.so.1" \
  build/x86_64/mini-zram root@127.0.0.1:/tmp/
```

SSH into QNX 8.0, launch `/tmp/mini-zram`, redirect live QNX `slog2info` logs into `/dev/zram_mini`, check the compression ratio, and read back the decompressed log lines:

```bash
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

In 156 lines of C, `32,768` bytes of live QNX `slog2` logs compressed down to `8,217` bytes (**`3.99x`**) and decompressed back line-for-line.

## Part 2: Four RTOS Traps Solved in Full dev-zram
Duration: 5:00

`mini_zram_resmgr.c` is great for learning the Resource Manager loop, **but four RTOS traps break it under real workloads**. Inspect `src/dev_zram.c` and `src/zram_store.c` to see how full `dev-zram` solves each one:

### Trap 1: Concurrent `pread()` / `pwrite()` (`_IO_XTYPE_OFFSET`)

Notice `mini_read` rejected any `xtype != _IO_XTYPE_NONE`. Multi-threaded clients and block drivers issue `pread()` and `pwrite()`, which set `_IO_XTYPE_OFFSET` and place a `struct _xtype_offset` right after `msg->i` without mutating `ocb->offset`:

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
- **Static OCB & worker pools (`src/dev_zram.c`):** Binds a 64-slot bitmap OCB allocator via `iofunc_funcs_t` and pre-reserves worker threads with `POOL_FLAG_RESERVE`.
- **12-class `mmap` slab & 16 PI stripes (`src/zram_store.c`):** Carves one startup `mmap(MAP_PRIVATE | MAP_ANON)` arena into 4 KiB backing pages serving **12 size classes** (`128..4096 B`) with O(1) free-page reclamation and zero-page deduplication (`ZRAM_PAGE_ZERO`, `0` slab bytes). Stack `LZ4_compress_fast_extState()` runs **outside** **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (`16` stripes keep contention low while cutting whole-device snapshot `SyncMutexLock` kernel traps 4x compared to `64` stripes).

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
> **POSIX threads on `qcc`:** `Makefile` links `-llz4 -lzstd -lslog2` without `-pthread` because `pthread_*` and `PTHREAD_PRIO_INHERIT` live natively in QNX `libc`.

Now start `dev-zram`, run `examples/hello_cow_snap.c` (which writes `"BEFORE_COLLISION_FRAME_001"`, fires `DCMD_ZRAM_SNAPSHOT`, overwrites block 0 with `"AFTER_OVERWRITE_LIVE_SLOT"`, and reads both `/dev/zram0` and `/dev/zram0.snap`), and mount a power-safe **`fs-qnx6.so`** filesystem at `/mnt/zram`:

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
| Live QNX `slog2info` logs | `16.0 MiB` | **`46.64 MiB` (`2.92x`)** | `104.87 -> 111.57 MB/s` (`+6.39%`) | `137.39 -> 119.85 MB/s` (`-12.77%`) |
| Mixed `slog2` + trace + `procnto` ELF | `16.0 MiB` | **`27.12 MiB` (`1.70x`)** | `113.57 -> 90.70 MB/s` (`-20.14%`) | `137.25 -> 122.86 MB/s` (`-10.48%`) |

- **13-file real-data corpus (`11.32 MB`, `13/13` CRC32 PASS):** `1.81x` with zeros / `1.72x` without on `liblz4` (`1.80x` 4 KB `lz4` CLI) and `2.33x` / `2.21x` with idle `libzstd` (`slog2`: `4.34x` -> `6.45x`; camera PNG/JPEG control: **`1.00x`** raw fallback).
- **`2x SIGKILL` fault containment (`crash_isolation_report.json`):** Force-killing `dev-zram` mid-write (`slay -f -s SIGKILL dev-zram`) across 3 PIDs (`1228822 -> 1658904 -> 2121752`) recovered in **22.26 ms** mean time (`kernel_panic = false`, post-restart I/O verified) while a wired `500 Hz` loop on Core 1 recorded **0 deadline misses**.

## Wrap-Up and Going Further
Duration: 2:00

Stop the background QEMU VM cleanly when finished:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```

### Going further

- **Core-isolated `500 Hz` flight recorder (`tools/qnx_arm_rt_ctrl.c`):** Run `./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify` to see a `mlockall()`-wired Core-1 `500 Hz` control loop push simulated 6-DOF robot frames over a lock-free SPSC ring to `/dev/zram0` on Core 0 and freeze `1,500` pre-collision frames on `/dev/zram0.snap` in `15.0 us`. *(In live GUI mode, keys `[6]`/`[7]`/`[8]`/`[9]` trigger hazard, replay, reset, and pause.)*
- **Interactive slab & CoW visualizer:** Explore 4 KiB slab compression, Copy-on-Write page forking, and `devb-ram` capacity bars in the browser at [rajdeepg7000.github.io/dev-zram](https://rajdeepg7000.github.io/dev-zram/).
- **Workload fit & `aarch64le` boards:** Use `dev-zram` for logs, kernel traces, crash cores, and telemetry rings (already-compressed JPEG/H.264 media achieves `~1.00x`). `build/aarch64le/*` cross-compiles cleanly for boards like Raspberry Pi 5—run `test-store-qnx` first and re-measure timings on physical hardware.
