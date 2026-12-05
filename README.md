# `dev-zram` — Priority-Aware Compressed RAM Storage, Power-Safe `fs-qnx6` Mount & `<100 us` CoW Black-Box Resource Manager for QNX OS 8.0

[![Target OS](https://img.shields.io/badge/Target-QNX%20OS%208.0-0ea5e9)](#toolchain--target-environment)
[![Toolchain](https://img.shields.io/badge/QNX%20SDP%208.0-qcc%2012.2.0-2dd4bf)](#toolchain--target-environment)
[![Architectures](https://img.shields.io/badge/Arch-x86__64%20%7C%20aarch64le-818cf8)](#2-cross-compile-for-qnx-os-80-x86_64--aarch64le)
[![Filesystem](https://img.shields.io/badge/Mounted%20FS-fs--qnx6.so%20%2Fmnt%2Fzram-a78bfa)](#upgrade-1--real-mounted-qnx-power-safe-filesystem-mntzram)
[![License: MIT](https://img.shields.io/badge/License-MIT-34d399)](LICENSE)

**`dev-zram`** is a native multi-threaded **ephemeral writable compressed POSIX block/storage Resource Manager** (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) for **QNX OS 8.0** — mountable as a transactionally power-safe **`fs-qnx6.so`** filesystem (`/mnt/zram`), accelerated by **priority-aware LZ4 + idle `libzstd` compaction**, and equipped with **`<100 us` zero-copy Copy-on-Write incident snapshots** for **Automotive ECUs and Physical AI / Robotics**.

> **Hands-On Codelab Tutorial:** Follow [`docs/CODELAB.md`](docs/CODELAB.md) or open the self-contained offline tutorial [`docs/codelab.html`](docs/codelab.html) (*"Building a Real-Time Compressed RAM Resource Manager (`dev-zram`) on QNX OS 8.0"*).

---

## Why `dev-zram` Matters on QNX OS 8.0

Three verified engineering realities motivate `dev-zram`:

1. **35% Engineering Time Lost to OS Plumbing (*QNX Under the Hood 2026* Developer Study):** Embedded and automotive teams report losing **35% of engineering time** rebuilding missing foundational infrastructure ("software plumbing") rather than shipping core product features.
2. **Catastrophic eMMC Flash Wear-Out (NHTSA Recall `21V-035` — `134,951` Vehicles):** Continuous diagnostic logging (`slog2`, telemetry frames, anomaly dumps) burned through soldered `8 GB` automotive eMMC flash endurance limits in production vehicles, knocking out safety-critical rearview backup cameras and defrosters.
3. **Single-Chip AI Cockpits (`QNX Hypervisor 8.0` + AI/Android) & Physical AI under Zero-Paging Determinism:** Static `.qvmconf` guest RAM carve-outs tightly squeeze QNX's physical DRAM ceiling. Meanwhile, **QNX SDP 8.0 officially discontinued On-Demand Paging / Anonymous Swap** so `procnto` guarantees deterministic zero page-fault scheduling jitter. That makes an MMU-isolated user-space compressed storage Resource Manager (`dev-zram`) the **only microkernel-safe way** to achieve `3x–5x` ephemeral RAM storage density completely off `procnto`'s page-fault path!

### How `dev-zram` Compares to Existing QNX OS 8.0 Storage Drivers

> **Technical Scope:** `dev-zram` is strictly an **ephemeral writable compressed POSIX block/storage Resource Manager**, **never** process virtual-memory anonymous swap. All RTOS code, stacks, and heaps remain locked in deterministic physical DRAM while high-rate runtime files (`slog2`, `.kev` kernel traces, IPC staging buffers, and 500 Hz robot flight-recorder episodes) are compressed in user space.

| QNX 8.0 Storage Option | Writable at Runtime? | Compressed in RAM? | Hard Physical Quota? | Why It Falls Short for Logs, Traces & Physical AI Black-Boxes |
| :--- | :--- | :--- | :--- | :--- |
| **`devb-ram` / `io-blk ramdisk=`** | Yes (`fs-qnx6`) | **No (`1:1` raw)** | Fixed upfront size | Allocates **100% uncompressed `1:1` physical RAM upfront (`calloc`)**, even for highly compressible logs and traces |
| **`/dev/shmem`** | Yes (flat objects) | **No (`1:1` raw)** | None per directory | Uncompressed flat memory objects; no per-mount physical RAM caps, no `fs-qnx6`, no CoW snapshots |
| **`fs-qcfs` / `fs-squash` / `devb-cnd`** | **No (Read-Only)** | Yes | Static image | Strictly **read-only** boot/asset filesystems — cannot absorb runtime `slog2` logs, `.kev` captures, or telemetry |
| **Soldered eMMC / NVMe / QSPI** | Yes (`fs-qnx6`) | No | Partition size | Suffers flash cell wear-out (NHTSA `21V-035`) and millisecond write-amplification tail spikes |
| **`dev-zram` (Ours)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`LZ4` + `libzstd` + Zero Dedup)** | **Hard `--mem-limit` (`ENOSPC`)** | Dynamic 4 KiB page store, priority-aware RT fast path, `<100 us` CoW snapshots (`/dev/zram0.snap`), and **`0` flash wear** |

---

## System Architecture

```mermaid
flowchart TB
    subgraph Clients["QNX OS 8.0 User-Space Clients & Mounted Filesystem"]
        QNX6["Mounted Power-Safe Filesystem (/mnt/zram)<br/>devb-loopback + io-blk.so + fs-qnx6.so<br/>blksz=4096 · denyno · IOFUNC_PC_SYNC_IO"]
        ARM["500 Hz Physical AI Arm Controller (qnx-arm-rt-ctrl)<br/>Priority-25 SCHED_FIFO · TCP :5555 <-> WSLg MuJoCo 6-DOF<br/>&lt;1 ms Collision Halt · DCMD_ZRAM_SNAPSHOT · .snap Replay"]
        CTL["zramctl, zram-bench & Telemetry<br/>devctl(DCMD_ZRAM_*) · cat /dev/zram0.stats<br/>6 Embedded Profiles + CoW Immutability Verifier"]
    end

    subgraph Kernel["QNX OS 8.0 Microkernel (procnto-smp-instr) — Zero Page-Fault Jitter"]
        IPC["Synchronous Priority-Propagating IPC: MsgSendv() → MsgReceivev() → MsgReplyv()<br/>Delivering ctp->info.priority · Priority Inheritance · TraceEvent() → tracelogger (.kev)"]
    end

    subgraph Resmgr["User-Space Resource Manager: dev-zram (--threads 4 --bg-zstd --rt-prio-cutoff 15)"]
        DISP["Tri-Node Dispatch & Thread Pool (src/dev_zram.c)<br/>• /dev/zram0 (S_IFREG|0660, io_sync, DCMD_CAM_DEVINFO, _IO_XTYPE_OFFSET)<br/>• /dev/zram0.snap (immutable read-only CoW snapshot view)<br/>• /dev/zram0.stats (live virtual JSON telemetry)"]
        STORE["Dual-Tier + Refcounted CoW 4 KiB Page Store (src/zram_store.c)<br/>64-Stripe PTHREAD_PRIO_INHERIT Mutexes · Hard mem_limit Cap<br/>• RT Fast Path (prio >= 15): ZERO (0 B) → LZ4 (<4032 B) → RAW (4096 B)<br/>• Idle Compactor (prio 8): cold LZ4 → native libzstd (ZSTD_PAGE)<br/>• &lt;100 us Zero-Copy CoW Snapshot (refcount + write-fault split)"]
        DISP --> STORE
    end

    Studio["Host UI: dev-zram Studio (web/)<br/>5-State 4 KiB Heatmap (Zero/LZ4/Zstd/Raw/Free) · 6-DOF Incident Replay Scrubber"]

    QNX6 <--> IPC
    ARM <--> IPC
    CTL <--> IPC
    IPC <--> DISP
    CTL -. "zram_bench_report.json" .-> Studio
    ARM -. "physical_ai_episode_report.json" .-> Studio
```

```text
+---------------------------+  +----------------------------+  +--------------------------+
| Mounted QNX6 (/mnt/zram)  |  | 500Hz Physical AI Arm Ctrl |  | zramctl & zram-bench     |
| devb-loopback + fs-qnx6   |  | Prio-25 <-> MuJoCo 6-DOF   |  | devctl() & .stats JSON   |
+-------------+-------------+  +--------------+-------------+  +------------+-------------+
              |                               |                             |
              +-------------------------------+-----------------------------+
                                              | Synchronous Priority-Propagating IPC
                                              v (MsgSendv -> ctp->info.priority -> MsgReplyv)
+-----------------------------------------------------------------------------------------+
|         QNX OS 8.0 Microkernel (procnto-smp-instr) — Zero On-Demand Paging Jitter       |
+---------------------------------------------+-------------------------------------------+
                                              |
                                              v
+-----------------------------------------------------------------------------------------+
|  User-Space Resource Manager: dev-zram (--threads 4 --bg-zstd --rt-prio-cutoff 15)     |
|  +---------------------------------------+   +---------------------------------------+  |
|  | Tri-Node Resmgr Dispatch              |   | Dual-Tier + CoW 4 KiB Page Store      |  |
|  | - /dev/zram0 (io_sync, CAM_DEVINFO)   |-->| - 64x PTHREAD_PRIO_INHERIT stripes    |  |
|  | - /dev/zram0.snap (immutable CoW RO)  |   | - Prio >= 15: Zero -> LZ4 -> Raw      |  |
|  | - /dev/zram0.stats (live JSON stats)  |   | - Prio 8 idle: cold LZ4 -> libzstd    |  |
|  +---------------------------------------+   | - <100 us refcounted CoW snapshot     |  |
|                                              +---------------------------------------+  |
+-----------------------------------------------------------------------------------------+
```

---

## Core Engineering Highlights

### Upgrade 1 — Real Mounted QNX Power-Safe Filesystem (`/mnt/zram`)
`dev-zram` mounts QNX OS 8.0's transactionally power-safe **`fs-qnx6.so`** filesystem directly via **`devb-loopback`** (`devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0`), solving four non-obvious QNX `io-blk.so` contracts:
- **`IOFUNC_PC_SYNC_IO` & `io_sync`:** Satisfies `setupfd()`'s `fpathconf(_PC_SYNC_IO)` and `fsync()` validation cleanly (`EOK`).
- **`S_IFREG` vs. `S_IFBLK` Geometry & `DCMD_CAM_DEVINFO`:** Exposes `S_IFREG | 0660`, `mount.blocksize = 4096`, logical `st_blocks = disksize_bytes / 512`, and `<sys/dcmd_cam.h>` `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`) so `mkqnx6fs` never hits the `S_IFBLK` `st_size >> 9 == 0` trap.
- **512-Byte Boot Probe & Large Multi-IOV Scatter-Gather:** Handles sector-0 512-byte `_IO_XTYPE_OFFSET` probes and loops `resmgr_msgread()`/`resmgr_msgwrite()` across large (`512 KiB+`) `io-blk` scatter-gather vectors.
- **Concurrent `SH_DENYNO` Access:** `zramctl status /dev/zram0`, `zramctl snapshot /dev/zram0`, and `/dev/zram0.snap` operate concurrently without `EBUSY` while `/mnt/zram` is actively mounted.

### Upgrade 2 — Priority-Aware Dual-Tier (`LZ4` + `libzstd`) & `<100 us` CoW Snapshots
- **Priority-Aware Fast Path (`ctp->info.priority >= --rt-prio-cutoff`, default `15`):** Real-time QNX threads always execute the microsecond fast path (`64-bit Zero Dedup -> C11 LZ4 -> Raw 4096 B Fallback`), never stalling behind heavy entropy coding.
- **Background Idle `libzstd` Compaction (`--bg-zstd`):** A Priority-8 background thread recompresses cold LZ4 pages using QNX SDP 8.0's native `libzstd` (`ZSTD_compress` level 3, `ZRAM_PAGE_ZSTD`) whenever Zstd saves `>= 64 B`. It compresses with the stripe lock dropped and re-locks only to swap the slot pointer (and only if no RT write replaced the page in the meantime).
- **Sub-100 us Zero-Copy Incident Snapshots (`DCMD_ZRAM_SNAPSHOT` + `/dev/zram0.snap`):** Reference-counted page buffers clone the entire device's 4 KiB slot table in **`<100 us`** with zero payload copying, exposing an immutable `/dev/zram0.snap` forensic view while `/dev/zram0` splits mutated pages via Copy-on-Write (`snapshot_cow_faults`).

### Upgrade 3 — Live Physical AI 6-Axis Robot Arm Black-Box Showcase
- **Closed-Loop 500 Hz QNX Control + WSLg 3D MuJoCo Plant (`src/qnx_arm_rt_ctrl.c` + `demos/physical_ai_arm/`):** A Priority-25 `SCHED_FIFO` `500 Hz` (`2,000 us`) PD torque controller inside QNX 8.0 QEMU drives an original 6-DOF articulated robot arm in MuJoCo over `TCP_NODELAY` (`:5555`), continuously streaming flight-recorder frames into `dev-zram` with **`0` flash writes**.
- **Instant `<1 ms` Collision Halt + `<100 us` Freeze + Replay:** Injecting an obstacle collision triggers an immediate `<1 ms` active-damping halt, fires `DCMD_ZRAM_SNAPSHOT` in `<100 us`, and streams the frozen pre-collision 3-second (`1,500`-frame) trajectory straight out of `/dev/zram0.snap` with 100% CRC32 verification!

---

## Real QNX OS 8.0 QEMU Verification Results

All metrics below are captured directly on a live 2-vCPU **QNX OS 8.0 (`x86_64`, `procnto-smp-instr`)** QEMU target and stored verbatim in [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/).

### 1. Dual-Tier Benchmark, CoW Snapshot & Mounted `fs-qnx6` Summary (`QNX 8.0.0 x86_64`, `pid 905239`)

| Subsystem / Metric | Live QNX 8.0 QEMU Value | Verification Source & Details |
| :--- | :--- | :--- |
| **Dual-Tier Compression (`zram-bench`)** | **`4.50x` (`77.19%` RAM Saved)** | `5,144,576 B` original -> `1,142,033 B` compressed (`1,173,248 B` total RAM used across `32 MiB` disk / `16 MiB` limit) |
| **5-State 4 KiB Page Breakdown** | **`1,256` used / `8,192` total** | `232` zero (`0 B`), `48` LZ4 fast-path, **`896` `libzstd` compacted** (`944` bg compactions), `80` raw, `6,936` free |
| **Zero-Copy CoW Snapshot (`/dev/zram0.snap`)** | **`34 us` (`< 100 us`)** | `62 us` via standalone `zramctl snapshot` CLI; `16` CoW write-fault splits verified 100% byte-exact |
| **Mounted Power-Safe `fs-qnx6.so` (`/mnt/zram`)** | **`7.91x` (`87.22%` RAM Saved)** | `3,366,912 B` (`slog2` + ELF + ring buffers) -> `425,485 B` via `devb-loopback` (`/dev/lo0`), `cksum` + `SH_DENYNO` verified |
| **500 Hz Physical AI 6-Axis Arm Loop** | **`0` Deadline Misses · `4.73x`** | `3,000` frames (`6.0 s`, `p50=351.3 us` jitter), **`393.55 us` collision halt**, **`76.0 us` snapshot**, **`0 B` flash**, `1,500/1,500` `.snap` CRC32 replay |

### 2. Workload Profile Throughput & QNX `MsgSend` Latency (`zram_bench_report.json`, `1,048,576 B` each)

| Profile | Embedded Workload | Fast-Path Stored | Ratio | Write (`MB/s`) | Read (`MB/s`) | Write `p50 / p99` (`us`) | Read `p50 / p99` (`us`) | CRC32 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `zero_bss` | Zero-Initialized BSS & Shared Memory | `0 B` | **`4096.00x`** | `60.34` | `49.66` | `28.11 / 489.55` | `30.55 / 540.76` | `PASSED` |
| `can_telemetry` | Automotive CAN-FD Sensor Telemetry | `383,713 B` | **`2.73x`** | `43.26` | `54.17` | `39.47 / 563.38` | `28.62 / 487.84` | `PASSED` |
| `qnx_slog2` | QNX `slog2` Structured System Logs | `207,935 B` | **`5.04x`** | `42.48` | `56.92` | `70.42 / 545.91` | `28.34 / 582.27` | `PASSED` |
| `elf_binary` | Embedded ELF64 Code & RODATA | `502,652 B` | **`2.09x`** | `39.79` | `41.07` | `87.80 / 439.21` | `85.13 / 500.46` | `PASSED` |
| `random_entropy` | High-Entropy Encrypted / RNG Stream | `1,048,576 B` | **`1.00x`** | `65.33` | `55.29` | `28.27 / 430.49` | `32.10 / 412.75` | `PASSED` |
| `robot_episode` | Physical AI 500Hz Episode | `400,774 B` | **`2.62x`** | `41.72` | `45.98` | `85.55 / 429.16` | `47.64 / 449.70` | `PASSED` |

### 3. Live 500 Hz Physical AI 6-Axis Arm Flight Recorder ([`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json))

| Metric | Live QNX 8.0 QEMU Value | Verification Detail |
| :--- | :--- | :--- |
| **QNX RT Controller & Pacing** | **`500 Hz` (`3,000` frames / `6.0 s`)** | `qnx-arm-rt-ctrl` (`SCHED_FIFO` prio 25, `ClockPeriod(250 us)`, `TIMER_ABSTIME` `2.000 ms` period) |
| **Wakeup Jitter & Deadlines** | **`p50 = 351.3 us` · `p99 = 514.85 us`** | `max = 859.7 us` against `2,000 us` budget — **`0` missed RT deadlines** |
| **Collision Halt Actuation** | **`393.55 us` (`< 1 ms`)** | Detect (`110.18 N*m` @ `t = 4.0 s`) -> active damping -> `dev-zram` write -> snapshot -> TCP `send()` |
| **Zero-Copy CoW Snapshot** | **`76.0 us` (`< 100 us`)** | `DCMD_ZRAM_SNAPSHOT` (`952` post-collision CoW splits, `3,000` RT fast-path writes, `1,991` Zstd pages) |
| **Episode Compression & Replay** | **`4.73x` (`0 B` Flash Writes)** | `8,388,608 B` -> `1,774,820 B`; **`1,500 / 1,500`** pre-collision frames replayed from `/dev/zram0.snap` (`CRC32 PASS`) |

---

## Quickstart

### 1. Host Unit, Zstd Compaction & CoW Stress Tests (Linux / WSL2 `gcc`)

```bash
make test-host
```

### 2. Cross-Compile for QNX OS 8.0 (`x86_64` & `aarch64le`)

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

make qnx
```

Builds zero-warning (`-O2 -Wall -Wextra -Werror -std=gnu11`, linked with QNX SDP 8.0 native `-lzstd`) QNX 8.0 ELF binaries for both `build/x86_64/` and `build/aarch64le/`: `dev-zram`, `zramctl`, `zram-bench`, and `qnx-arm-rt-ctrl`.

### 3. Live QNX OS 8.0 QEMU Benchmark, `/mnt/zram` QNX6 Mount & Kernel Trace

```bash
./scripts/check_env.sh
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
```

### 4. Live Physical AI 6-Axis Robot Arm Demo (`500 Hz` QNX Controller + MuJoCo)

```bash
# Deterministic 6.0s headless verification (collision @ t=4.0s -> <1ms halt -> <100us CoW snapshot -> CRC32 replay)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify

# Interactive 60 FPS 3D MuJoCo GUI via WSLg (connected live to QNX 8.0 QEMU :5555)
./demos/physical_ai_arm/run_physical_ai_demo.sh

# Cleanly shut down QEMU when finished
./scripts/stop_qemu.sh
```

### 5. Launch `dev-zram Studio` Web Inspector & Trajectory Replay UI (`web/`)

```bash
cd web
npm install
npm test
npm run dev
```

---

## CLI Reference

```bash
# Start QNX 8.0 Resource Manager (/dev/zram0, /dev/zram0.snap, /dev/zram0.stats)
dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --rt-prio-cutoff 15 --trace [--daemon]

# Mount QNX power-safe fs-qnx6.so filesystem atop /dev/zram0
devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
mkqnx6fs -q /dev/lo0 && mount -t qnx6 /dev/lo0 /mnt/zram   # pathname-space mountpoint; no mkdir on read-only IFS

# Companion QNX <devctl.h> control CLI & <100 us CoW incident snapshot
zramctl status /dev/zram0 [--json]
zramctl snapshot /dev/zram0
zramctl mem-limit 24M [/dev/zram0]
zramctl discard /dev/zram0 --offset 0 --length 1048576
zramctl reset [/dev/zram0]

# 6-profile benchmark, Zstd compaction, CoW snapshot & 4-thread CRC32 integrity suite
zram-bench --device /dev/zram0 --json /tmp/zram_bench_report.json
```

---

## Toolchain & Target Environment

| Component | Verified Version / Configuration |
| :--- | :--- |
| **QNX Software Development Platform** | **QNX SDP 8.0** (`~/qnx800/qnxsdp-env.sh`, native `libzstd`, `devb-loopback`, `io-blk.so`, `fs-qnx6.so`, `mkqnx6fs`) |
| **QNX Cross-Compiler (`qcc`)** | **`qcc 12.2.0`** — `gcc_ntox86_64` & `gcc_ntoaarch64le` (`-O2 -Wall -Wextra -Werror -std=gnu11 -lzstd`) |
| **QNX Target Microkernel** | **QNX OS 8.0.0** (`procnto-smp-instr`, 2 vCPUs, 1 GiB RAM, built via `mkqnximage --type=qemu --arch=x86_64`) |
| **Hypervisor / Emulator** | **QEMU `8.2.2`** (`qemu-system-x86_64 -enable-kvm -cpu host`, TCP forwards `:2222 -> :22`, `:5555 -> :5555`, `:8787 -> :8787`) |
| **Host & Physics Simulation** | Windows 11 + **WSL2 `Ubuntu-24.04` (`WSLg`)**, `gcc 13.3.0`, `Python 3.12` (`MuJoCo` 6-DOF plant), `Node.js v20.20.2` |

---

## Evidence of QNX Use

Every component is built natively for **QNX OS 8.0** (`#ifdef __QNX__`) and verified on a live QNX 8.0 QEMU target:

| File / Artifact | QNX OS 8.0 APIs & SDP Utilities Used | Purpose & Verification Evidence |
| :--- | :--- | :--- |
| [`include/zram_protocol.h`](include/zram_protocol.h) | `<devctl.h>`, `__DIOF`, `__DIOT`, `__DIOTF`, `__DION`, `_DCMD_MISC` | Defines typed QNX `devctl()` commands (`GET_STATS`, `RESET`, `DISCARD`, `SET_MEMLIMIT`, `GET_PAGEMAP`, `DCMD_ZRAM_SNAPSHOT`) |
| [`src/dev_zram.c`](src/dev_zram.c) | `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `thread_pool_create()`, `IOFUNC_PC_SYNC_IO`, `<sys/dcmd_cam.h>` `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `ctp->info.priority`, `TraceEvent()` | Multi-threaded QNX 8.0 Resource Manager exposing `/dev/zram0` (`fs-qnx6` mountable), `/dev/zram0.snap` (CoW RO), and `/dev/zram0.stats` |
| [`src/zram_store.c`](src/zram_store.c) & [`src/zram_lz4.c`](src/zram_lz4.c) | `PTHREAD_PRIO_INHERIT`, QNX SDP 8.0 native `<zstd/zstd.h>` / `-lzstd` | 64-stripe priority-inheritance 4 KiB store with zero-page dedup, RT LZ4 fast path, idle `libzstd` compaction & `<100 us` refcounted CoW snapshots |
| [`src/qnx_arm_rt_ctrl.c`](src/qnx_arm_rt_ctrl.c) | `SCHED_FIFO` (Priority 25), `clock_nanosleep(CLOCK_MONOTONIC)`, `devctl(DCMD_ZRAM_SNAPSHOT)`, `/dev/zram0.snap` | QNX 8.0 `500 Hz` 6-DOF robot arm controller + zero-flash black-box flight recorder, `<1 ms` collision halt & snapshot replay server |
| [`src/zramctl.c`](src/zramctl.c) & [`src/zram_bench.c`](src/zram_bench.c) | `devctl()`, `uname()`, `CLOCK_MONOTONIC`, concurrent `pread()`/`pwrite()` | Target control CLI (`status`, `snapshot`, `discard`, `mem-limit`, `reset`) & 6-profile benchmark + CoW verifier |
| [`Makefile`](Makefile) | `qcc -Vgcc_ntox86_64`, `qcc -Vgcc_ntoaarch64le` (`-lzstd`) | Dual-architecture QNX SDP 8.0 cross-compilation + Linux `gcc` host test suite |
| [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) & [`demos/physical_ai_arm/`](demos/physical_ai_arm/) | `mkqnximage`, `devb-loopback`, `io-blk.so`, `fs-qnx6.so`, `mkqnx6fs`, `pidin`, `/system/bin/tracelogger`, `traceprinter` | Live QNX 8.0 QEMU verification of `/mnt/zram` QNX6 filesystem, Zstd/CoW benchmarks, `.kev` kernel traces & 500 Hz MuJoCo closed loop |
| [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/) | Authentic live QNX 8.0.0 (`x86_64`) captures | `zram_bench_report.json`, `qnx6_mount_verify.txt`, `physical_ai_episode_report.json`, `uname_pidin.txt`, `zram0_stats.txt`, `zramctl_status.txt`, `qnx8_kernel_trace_excerpt.txt` |

---

## License

Released under the [MIT License](LICENSE).
