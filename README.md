# `dev-zram` — Compressed RAM Storage Resource Manager, Power-Safe `fs-qnx6` Mount & CoW Flight Recorder for QNX OS 8.0

[![Target OS](https://img.shields.io/badge/Target-QNX%20OS%208.0-0ea5e9)](#toolchain--target-environment)
[![Toolchain](https://img.shields.io/badge/QNX%20SDP%208.0-qcc%2012.2.0-2dd4bf)](#toolchain--target-environment)
[![Architectures](https://img.shields.io/badge/Arch-x86__64%20%7C%20aarch64le-818cf8)](#2-cross-compile-for-qnx-os-80-x86_64--aarch64le)
[![Filesystem](https://img.shields.io/badge/Mounted%20FS-fs--qnx6.so%20%2Fmnt%2Fzram-a78bfa)](#1-real-mounted-qnx-power-safe-filesystem-mntzram)
[![License: MIT](https://img.shields.io/badge/License-MIT-34d399)](LICENSE)

**`dev-zram`** is a multi-threaded **ephemeral writable compressed POSIX block/storage Resource Manager** (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) for **QNX OS 8.0** — a user-space approach that keeps compression off the kernel's page-fault path, mounts QNX's transactionally power-safe **`fs-qnx6.so`** filesystem (`/mnt/zram`), pairs **QNX SDP 8.0 native `liblz4`** with idle **`libzstd`** cold-page compaction, and provides **`<100 us` zero-copy Copy-on-Write (`CoW`) snapshots** *(measured on QNX 8.0 QEMU + KVM)*.

> **Official `claat` Codelab Tutorial:** Open [`docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`](docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html) (source: [`docs/codelab/dev-zram-compressed-ram-resmgr.md`](docs/codelab/dev-zram-compressed-ram-resmgr.md); GitHub Pages path: `https://<your-username>.github.io/dev-zram/codelab-site/dev-zram-compressed-ram-resmgr/index.html`). Written in the official qnx/codelabs format, ready to contribute upstream.

---

## Motivation & Problem Statement

We found no existing compressed RAM block device for QNX. Three documented industry realities explain why embedded QNX 8.0 systems need one:

1. **35% Developer Effort Spent on "Software Plumbing":** According to QNX's [*2026 Under the Hood: SDV Developer Report*](https://qnx.software/en/press-release/2026/qnx-research-finds-automotive-developers-spend-more-than-a-third-of-their-time-on-software-plumbing), automotive developers spend an average of **35% of their effort** on foundational software integration work below the vehicle application layer rather than building differentiating features.
2. **Automotive eMMC Flash Wear-Out Under Continuous Logging ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` Vehicles):** Continuous diagnostic logging and caching exhausted soldered `8 GB` eMMC NAND flash P/E cycles on 2012–2018 Tesla Model S/X MCUv1 units *(note: Tesla MCUv1 ran **Linux** on NVIDIA Tegra 3, **not QNX** — cited strictly as field evidence of automotive eMMC flash wear knocking out rearview cameras and defrosters)*.
3. **Deterministic Memory Carve-Outs & Discontinued Demand Paging in QNX OS 8.0:** On hypervisor-partitioned cockpits (`.qvmconf` static guest RAM carve-outs) and robotics controllers, physical DRAM is tightly bounded. At the same time, [**QNX SDP 8.0 officially discontinued On-Demand Paging**](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) so `procnto` avoids unpredictable page-fault latency spikes.

### Technical Scope & QNX OS 8.0 Storage Comparison

- **Not Anonymous Swap:** `dev-zram` is strictly an **ephemeral writable compressed POSIX block/storage Resource Manager** — never process virtual-memory anonymous swap. Code, stacks, and heaps stay locked in deterministic physical RAM; `dev-zram` compresses runtime files (`slog2` logs, `.kev` kernel traces, CAN/sensor telemetry, ELF binaries, `dumper` crash core dumps, and trajectory ring buffers) in an MMU-isolated user-space process.
- **Workload Fit:** Structured logs, telemetry, traces, binaries, and core dumps compress substantially, whereas **already-compressed camera media (JPEG/PNG images, H.264/H.265 video) achieves `~1.00x`** (`dev-zram` caps incompressible 4 KiB pages at `4096 B` raw with zero framing bloat, so camera streams should bypass `dev-zram`).

| QNX 8.0 Storage Option | Writable at Runtime? | Compressed in RAM? | Hard Physical Quota? | Tradeoff for Telemetry, Logs, Traces & Core Dumps |
| :--- | :--- | :--- | :--- | :--- |
| **`devb-ram` / `io-blk ramdisk=`** | Yes (`fs-qnx6`) | **No (`1:1` raw)** | Fixed upfront size | Allocates **100% uncompressed `1:1` physical RAM upfront (`calloc`)**, even for highly compressible logs and traces |
| **`/dev/shmem`** | Yes (flat objects) | **No (`1:1` raw)** | None per directory | Uncompressed flat memory objects; lacks per-mount physical RAM caps, `fs-qnx6` semantics, or CoW snapshots |
| **`fs-qcfs` / `fs-squash` / `devb-cnd`** | **No (Read-Only)** | Yes | Static image | Strictly **read-only** boot/asset filesystems — cannot absorb runtime `slog2` logs, `.kev` captures, or flight-recorder rings |
| **Soldered eMMC / NVMe / QSPI** | Yes (`fs-qnx6`) | No | Partition size | Consumes finite flash P/E endurance under high-rate logging and incurs millisecond write-amplification spikes |
| **`dev-zram` (This Project)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`liblz4` + `libzstd` + Zero Dedup)** | **Hard `--mem-limit` (`ENOSPC`)** | User-space approach off the kernel's page-fault path with dynamic 4 KiB allocation, CoW snapshots (`/dev/zram0.snap`), and **`0` flash wear** |

---

## System Architecture

```mermaid
flowchart TB
    subgraph Clients["QNX OS 8.0 User-Space Clients & Mounted Filesystem"]
        QNX6["Mounted Power-Safe Filesystem (/mnt/zram)<br/>devb-loopback + io-blk.so + fs-qnx6.so<br/>blksz=4096 · denyno · IOFUNC_PC_SYNC_IO"]
        ARM["3-Thread Simulated Robot Controller (qnx-arm-rt-ctrl)<br/>Prio-25 500 Hz QNX RT Loop (0 I/O) -> SPSC Ring -> Prio-12 Recorder<br/>Direct /dev/zram0 Write · DCMD_ZRAM_SNAPSHOT · .snap Replay"]
        CTL["zramctl, zram-bench & Telemetry<br/>devctl(DCMD_ZRAM_*) · cat /dev/zram0.stats<br/>Real-Data (--files) + Unit/Stress Verifier"]
    end

    subgraph Kernel["QNX OS 8.0 Microkernel (procnto-smp-instr) — Off the Page-Fault Path"]
        IPC["Synchronous IPC: MsgSendv() → MsgReceivev() → MsgReplyv()<br/>Delivering ctp->info.priority · Priority Inheritance · TraceEvent() → tracelogger (.kev)"]
    end

    subgraph Resmgr["User-Space Resource Manager: dev-zram (--threads 4 --bg-zstd --rt-prio-cutoff 15)"]
        DISP["Tri-Node Dispatch & Thread Pool (src/dev_zram.c)<br/>• /dev/zram0 (S_IFREG|0660, io_sync, DCMD_CAM_DEVINFO, _IO_XTYPE_OFFSET)<br/>• /dev/zram0.snap (immutable read-only CoW snapshot view)<br/>• /dev/zram0.stats (live virtual JSON telemetry)"]
        STORE["Dual-Tier + Refcounted CoW 4 KiB Page Store (src/zram_store.c)<br/>16-Stripe PTHREAD_PRIO_INHERIT Mutexes · Hard mem_limit Cap<br/>• Direct /dev/zram0 Fast Path: ZERO (0 B) → SDK liblz4 (<4032 B) → RAW (4096 B)<br/>• Idle Compactor (prio 8): cold LZ4 → SDK libzstd (ZSTD lvl 3, unlocked)<br/>• Zero-Copy CoW Snapshot (lazy shared-slot token, 7–19 us)"]
        DISP --> STORE
    end

    Studio["Host UI: dev-zram Studio (web/)<br/>Real-Data Ratios (With/Without Zeros) · 5-State Heatmap · Simulated Arm Replay"]

    QNX6 <--> IPC
    ARM <--> IPC
    CTL <--> IPC
    IPC <--> DISP
    CTL -. "real_data_report.json" .-> Studio
    ARM -. "physical_ai_episode_report.json" .-> Studio
```

---

## Core Engineering Features

### 1. Real Mounted QNX Power-Safe Filesystem (`/mnt/zram`)
`dev-zram` mounts QNX OS 8.0's transactionally power-safe **`fs-qnx6.so`** filesystem directly via **`devb-loopback`** (`devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0`), satisfying four `io-blk.so` contracts:
- **`IOFUNC_PC_SYNC_IO` & `io_sync`:** Satisfies `setupfd()`'s `fpathconf(_PC_SYNC_IO)` and `fsync()` check cleanly (`EOK`).
- **`S_IFREG` Geometry & `DCMD_CAM_DEVINFO`:** Exposes `S_IFREG | 0660`, `mount.blocksize = 4096`, logical `st_blocks = disksize_bytes / 512`, and `<sys/dcmd_cam.h>` `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`) to avoid `devb-loopback`'s `S_IFBLK` `st_size >> 9` sector trap.
- **512-Byte Boot Probe & Multi-IOV Scatter-Gather:** Supports sector-0 512-byte `_IO_XTYPE_OFFSET` reads and arbitrarily large (`512 KiB+`) `resmgr_msgread()`/`resmgr_msgwrite()` scatter-gather loops.
- **Concurrent `SH_DENYNO` Access:** `zramctl status /dev/zram0`, `zramctl snapshot /dev/zram0`, and `/dev/zram0.snap` operate concurrently without `EBUSY` while `/mnt/zram` is mounted.

### 2. SDK `liblz4` Fast Path, Idle `libzstd` Compaction & `<100 us` CoW Snapshots
- **Canonical QNX SDP 8.0 Codecs (`-llz4` & `-lzstd`):** Uses QNX SDP 8.0's native `LZ4_compress_default()` / `LZ4_decompress_safe()` (`<lz4/lz4.h>`) on the write path (`< 4032 B`, with raw `4096 B` fallback for incompressible media) and native `ZSTD_compress()` (`<zstd/zstd.h>`, level 3) in a Priority-8 background compactor (`--bg-zstd`) that compresses with the stripe mutex dropped.
- **Direct-Client Priority Tracking (`ctp->info.priority >= --rt-prio-cutoff`):** For **direct `/dev/zram0` clients**, `dev-zram` inspects `ctp->info.priority` (`default >= 15`) so real-time writers always stay on the deterministic `Zero -> liblz4 -> Raw` fast path (`rt_fastpath_writes`), protected by 16 `PTHREAD_PRIO_INHERIT` lock stripes (`ZRAM_NUM_LOCK_STRIPES = 16U`). *(Note: writes through a mounted `/mnt/zram` filesystem pass through `devb-loopback` / `io-blk` cache worker threads and therefore carry the block driver's thread priority rather than the original caller's priority.)*
- **Zero-Copy Copy-on-Write Snapshots (`DCMD_ZRAM_SNAPSHOT` + `/dev/zram0.snap`):** Contiguous slot-metadata cloning (`ZRAM_SLOT_BLOB_SHARED` lazy ownership transfer without heap pointer chasing) freezes `/dev/zram0.snap` in **`7.0–19 us`** *(measured on QNX 8.0 QEMU + KVM via hardware `ClockCycles()`)* with zero payload byte copying, while live `/dev/zram0` splits mutated pages on write (`snapshot_cow_faults`).

### 3. 3-Thread QNX-Internal Robot Arm Flight Recorder (`simulated robot episodes`)
`src/qnx_arm_rt_ctrl.c` + `demos/physical_ai_arm/` demonstrate zero-I/O real-time control paired with direct `/dev/zram0` black-box recording using simulated 6-DOF MuJoCo episodes (with Gaussian sensor noise + off-screen H.264 MP4 rendering via `--render-mp4` at [`examples/real_qnx8_qemu/arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4)):
- **Thread 1 — Network Sim Bridge (`SCHED_OTHER` Priority 10, `100 Hz`):** Exchanges state/command packets over TCP `:5555` with the WSL2 MuJoCo simulator via a lock-free C11 seqlock mailbox.
- **Thread 2 — QNX-Internal `500 Hz` RT Control Loop (`SCHED_FIFO` Priority 25, `ClockPeriod(250 us)`, `TIMER_ABSTIME`):** Runs 100% inside QNX with **zero socket, file, or `printf` I/O**, measures **QNX-internal collision detection-to-halt-command latency** (`0.23 us`), and pushes CRC32-checked 4 KiB frames into an in-memory lock-free SPSC ring buffer (`spsc_ring_drops = 0`).
- **Thread 3 — Recorder (`SCHED_FIFO` Priority 12, boosted to Priority 23 across snapshot `devctl`):** Drains the SPSC ring buffer directly into `/dev/zram0` (`0 B` flash writes), fires `DCMD_ZRAM_SNAPSHOT` (`7.0 us`) upon collision, and serves `/dev/zram0.snap` trajectory replays.

---

## Real-Data Benchmark & QNX 8.0 Verification Results (`Measured on QNX 8.0 QEMU + KVM`)

All performance, compression, and latency metrics below were **measured on QNX 8.0 QEMU + KVM** (`QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, 2 vCPUs) and saved in [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/).

### 1. Primary Evaluation: 13-File Real-Data Corpus & 4 KB `lz4` CLI Sanity Check ([`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json))

*All latencies and throughput below were **measured on QNX 8.0 QEMU + KVM** (`ClockCycles()` hardware cycle counter). Dataset URLs, SHA-256 hashes, and licenses are recorded in [`dataset_attributions.json`](examples/real_qnx8_qemu/dataset_attributions.json).*

| Category (`11.38 MB` / `13` Files Total) | Data Source & License | Orig / Non-Zero Bytes | `liblz4` (`With 0s` / `No 0s`) | 4 KB `lz4` CLI Check | `libzstd` L3 (`With 0s` / `No 0s`) | CRC32 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`qnx_slog2`** (`real_qnx_slog2.txt`) | Real QNX 8.0 VM `slog2info` (`QNX SDP 8.0`) | `102,320` / `102,320` (`0` zero pg) | **`4.81x` / `4.81x`** | `4.72x` | **`7.39x` / `7.39x`** | `PASSED` |
| **`qnx_traces`** (`.kev` + `traceprinter` `.txt`) | Real QNX 8.0 VM `tracelogger` (`QNX SDP 8.0`) | `1,833,814` / `1,833,814` (`0` zero pg) | **`2.72x` / `2.72x`** | `2.69x` | **`4.48x` / `4.48x`** | `PASSED` |
| **`qnx_binaries_cores`** (`procnto`, `libc`, `bzip2`, `dumper` `.core`) | Real QNX 8.0 VM (`QNX SDP 8.0`) | `3,780,192` / `3,182,176` (`146` zero pg) | **`1.74x` / `1.47x`** | `1.73x` | **`2.24x` / `1.88x`** | `PASSED` |
| **`public_can_bus`** (`comma2k19` 87k CAN + `OpenDBC` `.dbc`) | `commaai/comma2k19` & `opendbc` (`MIT`) | `2,904,566` / `2,904,566` (`0` zero pg) | **`1.88x` / `1.88x`** | `1.87x` | **`2.54x` / `2.54x`** | `PASSED` |
| **`robotics_telemetry`** (`19,631` SO-100 6-DOF frames) | HF `lerobot/svla_so100_pickplace` (`Apache-2.0`) | `1,413,432` / `1,413,432` (`0` zero pg) | **`1.87x` / `1.87x`** | `1.86x` | **`2.62x` / `2.62x`** | `PASSED` |
| **`simulated_episode`** (Noisy 6-DOF MuJoCo raw telemetry) | Simulated MuJoCo Episode (`MIT`) | `768,000` / `768,000` (`0` zero pg) | **`1.51x` / `1.51x`** | `1.50x` | **`1.59x` / `1.59x`** | `PASSED` |
| **`control_media`** (Dashcam PNG + JPEG negative control) | `commaai/comma2k19` (`MIT`) | `581,424` / `581,424` (`0` zero pg) | **`1.00x` / `1.00x`** | `1.00x` | **`1.00x` / `1.00x`** | `PASSED` |
| **Overall 13-File Corpus** | **All Sources Combined** | **`11,383,748` / `10,785,732`** | **`1.82x` / `1.72x`** | **`1.81x`** | **`2.34x` / `2.22x`** | **`13/13 PASS`** |

#### Selected Individual File Highlights (`Measured on QNX 8.0 QEMU + KVM`)
- **Live QNX `slog2info` (`real_qnx_slog2.txt`):** `4.81x` `liblz4` (`4.72x` CLI) / **`7.39x` `libzstd`**, Write `48.35 MB/s` (`p50=64.31 us`, `p99=342.58 us`), Read `81.77 MB/s` (`p50=28.20 us`, `p99=176.30 us`).
- **Live QNX `tracelogger` (`.kev` binary vs decoded `.txt`):** Binary `real_qnx_trace.kev` achieves `1.65x` `liblz4` / **`3.36x` `libzstd`**; decoded `real_qnx_trace_decoded.txt` achieves `3.32x` `liblz4` / **`4.95x` `libzstd`** (`79.07 MB/s` read).
- **Live QNX `dumper` Crash Core (`qnx8_process_dump.core`, `1.99 MB`, `136` zero pages):** `2.07x` with zeros / `1.49x` without zeros (`liblz4`, CLI `2.06x`) and **`2.68x` with zeros / `1.93x` without zeros (`libzstd`)**.
- **Camera Media Negative Control (`comma2k19` PNG + JPEG):** `1.00x` (`140 / 143` pages automatically routed to raw `4096 B` fallback with zero framing expansion at `91.16 MB/s` write — confirming camera/video streams should not be placed on `dev-zram`).

### 2. Mounted Power-Safe `fs-qnx6` & Synthetic Unit/Stress Suite (`Measured on QNX 8.0 QEMU + KVM`)

- **Mounted `/mnt/zram` QNX6 Filesystem ([`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt)):** Writing `3,366,912 B` (`3.21 MiB` of `slog2`, ELF, and ring files) into `/mnt/zram` compressed to `339,150 B` (`343,824 B` total RAM used = **`9.93x` with zeros / `89.79%` RAM saved**), verified with `cksum` CRC32 and concurrent `SH_DENYNO` `zramctl status` (`0` `EBUSY`).
- **Synthetic Unit & Stress Suite ([`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json)):** Exercises 512B boot probes, `ENOSPC` memory caps, unaligned cross-page RMW, 4-thread `2,048`-op `pread`/`pwrite` stress, `discard`, `--bg-zstd` (`944` Zstd pages), and **`8 us` `DCMD_ZRAM_SNAPSHOT` CoW immutability** (`19 us` via standalone `zramctl snapshot` CLI; `16` CoW splits verified byte-exact).

### 3. 3-Thread Simulated 6-DOF Robot Arm Flight Recorder ([`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json), `Measured on QNX 8.0 QEMU + KVM`)

| Metric | Measured Value (`QNX 8.0 QEMU + KVM`) | Architectural Scope & Verification |
| :--- | :--- | :--- |
| **QNX-Internal RT Loop (`Thread 2`)** | **`500 Hz` (`3,002` frames / `6.0 s`)** | `SCHED_FIFO` Priority 25 (`ClockPeriod(250 us)`, `TIMER_ABSTIME`), **zero socket/file I/O**, `100 Hz` sim bridge (`Thread 1`) |
| **Wakeup Jitter & Deadlines** | **`0` Missed Deadlines · `0` SPSC Drops** | `p50 = 959.8 us`, `p99 = 1,187.26 us`, `max = 1,699.67 us` (`< 2,000 us` period on virtualized KVM) |
| **QNX-Internal Collision Halt** | **`0.23 us` (`qnx_internal_detect_to_halt_cmd`)** | Pure QNX-side time from threshold detection (`t = 4.002 s`) to active-damping torque command publication |
| **Zero-Copy CoW Snapshot (`Thread 3`)** | **`7.0 us` (`< 100 us`)** | Measured via `ClockCycles()`; `954` post-collision CoW page splits, `961` Zstd compacted pages |
| **Simulated Episode Storage & Replay** | **`4.40x` (`0 B` Flash Writes)** | `8,388,608 B -> 1,905,214 B` (4 KiB framed episode w/ sensor noise); **`1,500 / 1,500`** `.snap` frames CRC32-verified + [`arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4) (`0.46 MiB`) |

---

## Quickstart

### 1. Host Unit & Concurrency Tests (Linux / WSL2 `gcc`)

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

Produces zero-warning (`-O2 -Wall -Wextra -Werror -std=gnu11 -llz4 -lzstd`) QNX 8.0 ELF executables in `build/x86_64/` and `build/aarch64le/`: `dev-zram`, `zramctl`, `zram-bench`, and `qnx-arm-rt-ctrl`.

### 3. Live QNX OS 8.0 QEMU Verification & Real-Data Benchmarks

```bash
./scripts/check_env.sh
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
```

### 4. Simulated 6-DOF Robot Arm Flight Recorder (`500 Hz` QNX Loop + MuJoCo)

```bash
# Headless verification + crisp off-screen H.264 MP4 render (measured on QNX 8.0 QEMU + KVM)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify \
  --render-mp4 examples/real_qnx8_qemu/arm_demo_backup.mp4

# Interactive WSLg 3D MuJoCo viewer
./demos/physical_ai_arm/run_physical_ai_demo.sh

# Cleanly stop QEMU when done
./scripts/stop_qemu.sh
```

### 5. Launch `dev-zram Studio` Web Inspector (`web/`)

```bash
cd web
npm install
npm test
npm run dev
```

---

## Toolchain & Target Environment

| Component | Verified Version / Configuration |
| :--- | :--- |
| **QNX Software Development Platform** | **QNX SDP 8.0** (`~/qnx800/qnxsdp-env.sh`, native `liblz4`, `libzstd`, `devb-loopback`, `io-blk.so`, `fs-qnx6.so`, `mkqnx6fs`, `dumper`, `slog2info`) |
| **QNX Cross-Compiler (`qcc`)** | **`qcc 12.2.0`** — `gcc_ntox86_64` & `gcc_ntoaarch64le` (`-O2 -Wall -Wextra -Werror -std=gnu11 -llz4 -lzstd`) |
| **QNX Target Microkernel** | **QNX OS 8.0.0** (`procnto-smp-instr`, 2 vCPUs, 1 GiB RAM, built via `mkqnximage --type=qemu --arch=x86_64`) |
| **Hypervisor / Emulator** | **QEMU `8.2.2` + KVM** (`qemu-system-x86_64 -enable-kvm -cpu host`) |
| **Host & Tooling** | Windows 11 + **WSL2 `Ubuntu-24.04`**, `gcc 13.3.0`, `lz4 v1.9.4`, `Python 3.12` (`MuJoCo` + `ffmpeg`), `Node.js v20.20.2`, Google `claat` |

---

## Evidence of QNX Use

| File / Artifact | QNX OS 8.0 APIs & SDP Utilities Used | Purpose & Verification Evidence |
| :--- | :--- | :--- |
| [`include/zram_protocol.h`](include/zram_protocol.h) | `<devctl.h>`, `__DIOF`, `__DIOT`, `__DIOTF`, `__DION`, `_DCMD_MISC` | Typed QNX `devctl()` commands (`GET_STATS`, `RESET`, `DISCARD`, `SET_MEMLIMIT`, `GET_PAGEMAP`, `DCMD_ZRAM_SNAPSHOT`) |
| [`src/dev_zram.c`](src/dev_zram.c) | `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `thread_pool_create()`, `IOFUNC_PC_SYNC_IO`, `<sys/dcmd_cam.h>` `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `ctp->info.priority`, `TraceEvent()` | Multi-threaded QNX 8.0 Resource Manager exposing `/dev/zram0` (`fs-qnx6` mountable), `/dev/zram0.snap` (CoW RO), and `/dev/zram0.stats` |
| [`src/zram_store.c`](src/zram_store.c) & [`src/zram_lz4.c`](src/zram_lz4.c) | `PTHREAD_PRIO_INHERIT`, `ClockCycles()`, `<sys/syspage.h>`, QNX SDP 8.0 native `<lz4/lz4.h>` (`-llz4`) & `<zstd/zstd.h>` (`-lzstd`) | 16-stripe priority-inheritance 4 KiB store with zero-page dedup, SDK `liblz4` fast path, idle `libzstd` compaction & `7–19 us` lazy CoW snapshots |
| [`src/qnx_arm_rt_ctrl.c`](src/qnx_arm_rt_ctrl.c) | `SCHED_FIFO` (Priority 25), `ClockPeriod()`, `clock_nanosleep(TIMER_ABSTIME)`, lock-free SPSC ring, `devctl(DCMD_ZRAM_SNAPSHOT)` | 3-thread QNX 8.0 `500 Hz` internal RT controller (zero I/O on RT thread) + Priority-12 `/dev/zram0` flight recorder & `.snap` replay |
| [`src/zramctl.c`](src/zramctl.c) & [`src/zram_bench.c`](src/zram_bench.c) | `devctl()`, `uname()`, `CLOCK_MONOTONIC`, `--files` real-data & unit/stress modes | Target control CLI & real-data (`with`/`without` zero pages) + synthetic stress benchmark suite |
| [`scripts/bench_real_data.sh`](scripts/bench_real_data.sh) & [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) | `mkqnximage`, `devb-loopback`, `fs-qnx6.so`, `mkqnx6fs`, `slog2info`, `dumper`, `pidin`, `tracelogger`, `traceprinter` | Live QNX 8.0 QEMU real-data capture, 4 KB `lz4` CLI sanity check, `/mnt/zram` QNX6 mount & `.kev` kernel trace decoding |
| [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/) | Captured outputs from live QNX 8.0.0 (`x86_64` QEMU + KVM) | `real_data_report.json`, `dataset_attributions.json`, `zram_bench_report.json`, `qnx6_mount_verify.txt`, `physical_ai_episode_report.json`, `qnx8_kernel_trace_excerpt.txt` |
| [`docs/codelab/`](docs/codelab/) & [`docs/codelab-site/`](docs/codelab-site/) | Official Google `claat` + `qnx/codelabs` metadata standard | Step-by-step QNX 8.0 Resource Manager tutorial (`dev-zram-compressed-ram-resmgr`) |

---

## License

Released under the [MIT License](LICENSE).
