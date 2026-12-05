# `dev-zram` — Zero-Malloc Compressed RAM Resource Manager, Power-Safe `fs-qnx6` Mount & CoW Flight Recorder for QNX OS 8.0

QNX OS 8.0 deliberately rejects transparent MMU page-fault and anonymous swap compression because trapping arbitrary pointer dereferences injects unbounded worst-case execution time (`WCET`) jitter into hard real-time threads. **`dev-zram`** solves embedded DRAM scarcity without touching `procnto`'s MMU fault path by compressing **explicit, opt-in ephemeral block and file storage** (`/dev/zram0`, `/mnt/zram` via `fs-qnx6.so`, and `/dev/zram0.snap`) inside an MMU-isolated, zero-runtime-`malloc` user-space Resource Manager (`runtime_malloc_calls = 0`).

[![Target OS](https://img.shields.io/badge/Target-QNX%20OS%208.0-0ea5e9)](#toolchain--target-environment)
[![Toolchain](https://img.shields.io/badge/QNX%20SDP%208.0-qcc%2012.2.0-2dd4bf)](#toolchain--target-environment)
[![Architectures](https://img.shields.io/badge/Arch-x86__64%20%7C%20aarch64le-818cf8)](#2-cross-compile-for-qnx-os-80-x86_64--aarch64le)
[![Allocator](https://img.shields.io/badge/Runtime%20malloc()-0%20Calls%20(12--Class%20Slab)-f59e0b)](#6-rtos-design-realities--how-dev-zram-solves-them)
[![License: MIT](https://img.shields.io/badge/License-MIT-34d399)](LICENSE)

> **Official `claat` Codelab Tutorial:** Open [`docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`](docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html) (source: [`docs/codelab/dev-zram-compressed-ram-resmgr.md`](docs/codelab/dev-zram-compressed-ram-resmgr.md); GitHub Pages path: `https://<your-username>.github.io/dev-zram/codelab-site/dev-zram-compressed-ram-resmgr/index.html`). Written in the official qnx/codelabs format, ready to contribute upstream.

---

## Motivation & Problem Statement

We found no existing compressed RAM block device for QNX. Three documented industry realities explain why embedded QNX 8.0 systems need one:

1. **35% Developer Effort Spent on "Software Plumbing":** According to QNX's [*2026 Under the Hood: SDV Developer Report*](https://qnx.software/en/press-release/2026/qnx-research-finds-automotive-developers-spend-more-than-a-third-of-their-time-on-software-plumbing), automotive developers spend an average of **35% of their effort** on foundational software integration work below the vehicle application layer rather than building differentiating features.
2. **Automotive eMMC Flash Wear-Out Under Continuous Logging ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` Vehicles):** Continuous diagnostic logging and caching exhausted soldered `8 GB` eMMC NAND flash P/E cycles on 2012–2018 Tesla Model S/X MCUv1 units *(note: Tesla MCUv1 ran **Linux** on NVIDIA Tegra 3, **not QNX** — cited strictly as field evidence of automotive eMMC flash wear knocking out rearview cameras and defrosters)*.
3. **Deterministic Memory Carve-Outs & Discontinued Demand Paging in QNX OS 8.0:** On hypervisor-partitioned cockpits (`.qvmconf` static guest RAM carve-outs) and robotics controllers, physical DRAM is tightly bounded, while [**QNX SDP 8.0 officially discontinued On-Demand Paging**](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) so `procnto` avoids unpredictable page-fault latency spikes.

### How `dev-zram` Compares to Existing QNX OS 8.0 Storage Drivers

`dev-zram` is a user-space approach that keeps compression off the kernel's page-fault path as an **ephemeral writable compressed POSIX block/storage Resource Manager** — never anonymous process VM swap. Already-compressed camera media (JPEG/PNG, H.264/H.265) achieves `1.00x` (`4096 B` raw fallback with zero bloat), so `dev-zram` specifically targets structured `slog2` logs, `.kev` kernel traces, CAN/robotics telemetry, ELF binaries, and `dumper` crash core dumps.

| QNX 8.0 Storage Option | Writable at Runtime? | Compressed in RAM? | Hard Physical Quota? | Tradeoff for Telemetry, Logs, Traces & Core Dumps |
| :--- | :--- | :--- | :--- | :--- |
| **`devb-ram` / `io-blk ramdisk=`** | Yes (`fs-qnx6`) | **No (`1:1` raw)** | Fixed upfront size | Allocates **100% uncompressed `1:1` physical RAM upfront (`calloc`)**, even for highly compressible logs and traces |
| **`/dev/shmem`** | Yes (flat objects) | **No (`1:1` raw)** | None per directory | Uncompressed flat memory objects; lacks per-mount physical RAM caps, `fs-qnx6` semantics, or CoW snapshots |
| **`fs-qcfs` / `fs-squash` / `devb-cnd`** | **No (Read-Only)** | Yes | Static image | Strictly **read-only** boot/asset filesystems — cannot absorb runtime `slog2` logs, `.kev` captures, or flight-recorder rings |
| **Soldered eMMC / NVMe / QSPI** | Yes (`fs-qnx6`) | No | Partition size | Consumes finite flash P/E endurance under high-rate logging and incurs millisecond write-amplification spikes |
| **`dev-zram` (This Project)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`liblz4` + `libzstd` + Zero Dedup)** | **Hard `--mem-limit` (`ENOSPC`)** | Startup-allocated 12-class `mmap` slab (`runtime_malloc_calls = 0`), `<100 us` CoW snapshots (`/dev/zram0.snap`), and **`0` flash wear** |

---

## 6 RTOS Design Realities & How `dev-zram` Solves Them

| # | RTOS Design Reality | Naive Compression Trap | `dev-zram` QNX OS 8.0 Engineering Solution |
| :- | :--- | :--- | :--- |
| **1** | **Microkernel IPC vs. MMU Page Faults** | Transparent swap/paging stalls arbitrary CPU instructions on hidden MMU faults | Explicit `4 KiB–512 KiB` `MsgSendv` block I/O to user-space `dev-zram`, plus a zero-IPC lock-free SPSC ring buffer decoupling `500 Hz` RT producers from storage threads |
| **2** | **Hard-RT vs. Compressible Isolation** | Mixing control stacks/heaps with compressed pages risks unpredictable tail latency | Hard-RT threads wire code, stack, and ring buffers via `mlockall(MCL_CURRENT \| MCL_FUTURE)` + prefaulting; only opt-in logs, `.kev` traces, `dumper` cores, and telemetry touch `/dev/zram0` |
| **3** | **Priority Inversion & Lock Contention** | Compressing under a global mutex or unpinned background thread blocks RT callers | Lock-dropped stack `LZ4_compress_fast_extState` & pre-warmed `ZSTD_CCtx` outside locks + **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (tuned from `64 -> 16` on QNX 8.0 QEMU to cut `SyncMutexLock` kernel traps 4x during atomic CoW snapshots while staying 4x our 4-thread pool) + `_NTO_TCTL_RUNMASK` core pinning (`--runmask 0x1` vs `--rt-core 1`) |
| **4** | **Cache-Resident Codec & Entropy Cutoff** | Trying to compress JPEG/H.264/encrypted streams wastes CPU cycles and bloats headers | 64-bit zero-page short-circuit (`0 B` allocated) + L1-resident stack `LZ4_stream_t` fast path + `4,032 B` raw abort (`ZRAM_PAGE_RAW` = `4096 B` cap) + `ZRAM_SLOT_ZSTD_INELIGIBLE` memoization |
| **5** | **Bounded Pool & Zero Fragmentation** | Per-page runtime `malloc()`/`free()` causes allocator lock contention & heap swiss-cheesing | Single startup `mmap(MAP_PRIVATE \| MAP_ANON)` **12-class slab arena** (`128..4096 B`) + out-of-band `zram_blob_t` pool + O(1) empty-page reclamation (`used_slots == 0` -> `free_page_head`): **`runtime_malloc_calls = 0`**, **50,000-op churn `glibc_heap_delta = 0 B`**, deterministic `ENOSPC` |
| **6** | **ISO 26262 Freedom From Interference** | Kernel-space drivers (`Ring 0`) share address space with safety-critical scheduling | Runs as an unprivileged QM user-space Resource Manager isolated by hardware MMU boundaries outside ASIL partitions, verified under heavy Core-0 saturation (`0` missed deadlines on Core 1) |

---

## System Architecture

```mermaid
flowchart TB
    subgraph Core1["Core 1: Wired Hard-RT Domain (--rt-core 1, mlockall)"]
        RT["Thread 2: 500 Hz SCHED_FIFO Prio-25 Loop<br/>ClockPeriod(250 us) · TIMER_ABSTIME · Zero I/O<br/>0.24 us QNX-Internal Detect->Halt · Lock-Free SPSC Push"]
    end

    subgraph Core0["Core 0: Housekeeping, Filesystem & Storage Domain (--runmask 0x1)"]
        QNX6["Mounted Power-Safe Filesystem (/mnt/zram)<br/>devb-loopback + io-blk.so + fs-qnx6.so<br/>blksz=4096 · denyno · IOFUNC_PC_SYNC_IO"]
        REC["Thread 3 (Prio 12->23) Recorder + Thread 1 (Prio 10) 100Hz Sim Bridge<br/>Drains SPSC Ring -> Direct /dev/zram0 · DCMD_ZRAM_SNAPSHOT"]
        DISP["dev-zram Tri-Node Resmgr (/dev/zram0 · .snap · .stats)<br/>16x PTHREAD_PRIO_INHERIT Stripes · Lock-Dropped Stack liblz4<br/>Prio-8 Pre-Warmed libzstd · 12-Class mmap Slab (0 runtime malloc)"]
        QNX6 <--> DISP
        REC <--> DISP
    end

    RT -. "Lock-Free SPSC Ring (0 Syscalls)" .-> REC
```

---

## Live QNX 8.0 Benchmark & Isolation Results (`Measured on QNX 8.0 QEMU + KVM`)

All metrics below were **measured on QNX 8.0 QEMU + KVM** (`QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, 2 vCPUs, hardware `ClockCycles()` timing, commit `789cf3c`) and stored in [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/).

### 1. A/B Freedom-From-Interference RT Isolation Proof ([`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json))

2,000 cycles (`4.0 s` at `500 Hz` / `2,000 us` period) of the `mlockall(MCL_CURRENT | MCL_FUTURE)` wired Priority-25 `qnx-arm-rt-ctrl` control loop pinned to **Core 1 (`--rt-core 1`)**, comparing idle **Core 0** vs. extreme **Core 0** `/dev/zram0` saturation (`--runmask 0x1`):

| Condition (`Measured on QNX 8.0 QEMU + KVM`) | Core-0 `dev-zram` Contention Load | `p50` Jitter | `mean` Jitter | `p99` Jitter | `max` Jitter | Deadline Misses (`>2000 us`) | Runtime `malloc` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Condition A (`baseline_idle`)** | `0` writes (`/dev/zram0` idle on Core 0) | **`48.18 us`** | `67.85 us` | `358.42 us` | `683.34 us` | **`0 / 2,000`** | **`0`** |
| **Condition B (`heavy_zram_contention`)** | **`16,083` writes**, **`9,651` Zstd compactions**, **`15` CoW snapshots (`35 us`)**, `1,181` CoW faults (`10.59 MB` slab used) | **`101.12 us`** (`+52.94 us`) | `177.22 us` | `1,314.13 us` | `1,726.24 us` | **`0 / 2,000`** | **`0`** |

*(Note: Multi-hundred-microsecond `p99`/`max` tail jitter reflects unpinned Windows 11 / WSL2 / QEMU+KVM virtual-CPU exits rather than bare-metal QNX hardware; across both conditions, Core 1 suffered **zero missed 2 ms deadlines** and `dev-zram` executed **`0` runtime `malloc()` calls**.)*

### 2. Primary Evaluation: 13-File Real-Data Corpus & 4 KB `lz4` CLI Sanity Check ([`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json))

*Dataset URLs, SHA-256 hashes, and licenses are recorded in [`dataset_attributions.json`](examples/real_qnx8_qemu/dataset_attributions.json). `runtime_malloc_calls = 0` across the entire `11.51 MB` benchmark.*

| Category (`11.51 MB` / `13` Files Total) | Data Source & License | Orig / Non-Zero Bytes | `liblz4` (`With 0s` / `No 0s`) | 4 KB `lz4` CLI Check | `libzstd` L3 (`With 0s` / `No 0s`) | CRC32 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`qnx_slog2`** (`real_qnx_slog2.txt`) | Real QNX 8.0 VM `slog2info` (`QNX SDP 8.0`) | `69,986` / `69,986` (`0` zero pg) | **`4.57x` / `4.57x`** | `4.50x` | **`6.86x` / `6.86x`** | `PASSED` |
| **`qnx_traces`** (`.kev` + `traceprinter` `.txt`) | Real QNX 8.0 VM `tracelogger` (`QNX SDP 8.0`) | `1,988,717` / `1,988,717` (`0` zero pg) | **`2.71x` / `2.71x`** | `2.68x` | **`4.45x` / `4.45x`** | `PASSED` |
| **`qnx_binaries_cores`** (`procnto`, `libc`, `bzip2`, `dumper` `.core`) | Real QNX 8.0 VM (`QNX SDP 8.0`) | `3,780,192` / `3,182,176` (`146` zero pg) | **`1.74x` / `1.47x`** | `1.73x` | **`2.24x` / `1.88x`** | `PASSED` |
| **`public_can_bus`** (`comma2k19` 87k CAN + `OpenDBC` `.dbc`) | `commaai/comma2k19` & `opendbc` (`MIT`) | `2,904,566` / `2,904,566` (`0` zero pg) | **`1.88x` / `1.88x`** | `1.87x` | **`2.54x` / `2.54x`** | `PASSED` |
| **`robotics_telemetry`** (`19,631` SO-100 6-DOF frames) | HF `lerobot/svla_so100_pickplace` (`Apache-2.0`) | `1,413,432` / `1,413,432` (`0` zero pg) | **`1.87x` / `1.87x`** | `1.86x` | **`2.62x` / `2.62x`** | `PASSED` |
| **`simulated_episode`** (Noisy 6-DOF MuJoCo raw telemetry) | Simulated MuJoCo Episode (`MIT`) | `768,000` / `768,000` (`0` zero pg) | **`1.51x` / `1.51x`** | `1.50x` | **`1.59x` / `1.59x`** | `PASSED` |
| **`control_media`** (Dashcam PNG + JPEG negative control) | `commaai/comma2k19` (`MIT`) | `581,424` / `581,424` (`0` zero pg) | **`1.00x` / `1.00x`** | `1.00x` | **`1.00x` / `1.00x`** | `PASSED` |
| **Overall 13-File Corpus** | **All Sources Combined (`0` `malloc` calls)** | **`11,506,317` / `10,908,301`** | **`1.82x` / `1.73x`** | **`1.81x`** | **`2.35x` / `2.23x`** | **`13/13 PASS`** |

### 3. Mounted `fs-qnx6`, 50k Slab Churn & Synthetic Stress (`Measured on QNX 8.0 QEMU + KVM`)

- **Mounted `/mnt/zram` Power-Safe `fs-qnx6.so` ([`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt)):** `3,375,104 B` (`3.22 MiB` of `slog2`, ELF, and ring files) -> `429,437 B` compressed (`508,288 B` slab arena used / `16 MiB`, **`runtime_malloc_calls = 0`**, **`7.86x` ratio / `84.94%` net slab RAM saved**), verified with `cksum` CRC32 and concurrent `SH_DENYNO` `zramctl status` (`0` `EBUSY`). *(Note: priority-aware fast-path classification applies strictly to direct `/dev/zram0` clients via `ctp->info.priority`; writes through `/mnt/zram` carry `devb-loopback` worker priorities.)*
- **50,000-Op Host Slab Churn & Synthetic QNX Stress ([`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json)):** Host ASan/UBSan/LeakSanitizer 50,000-op variable-entropy churn hit all `12/12` slab classes (`286` deterministic `ENOSPC` reclaims, `100%` arena refill -> `0 B` reset, `runtime_malloc_calls = 0`, `glibc_heap_delta = 0 B`). On QNX 8.0 QEMU, `zram-bench` achieved `4.60x` payload compression (`54.98%` net slab RAM saved including CoW + slab backing pages), **`5 us` `DCMD_ZRAM_SNAPSHOT` latency** (`14 us` via `zramctl snapshot` CLI), and `runtime_malloc_calls = 0`.

### 4. 3-Thread Simulated 6-DOF Robot Arm Flight Recorder ([`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json), `Measured on QNX 8.0 QEMU + KVM`)

| Metric | Measured Value (`QNX 8.0 QEMU + KVM`) | Architectural Scope & Verification |
| :--- | :--- | :--- |
| **Wired RT Loop (`Thread 2`, Core 1)** | **`500 Hz` (`2,990` frames / `6.0 s`)** | `--rt-core 1`, `mlockall=true`, `SCHED_FIFO` Prio 25, **zero socket/file I/O** (`100 Hz` sim bridge + Prio-12 Recorder + `dev-zram --runmask 0x1` on Core 0) |
| **Deadlines & SPSC Ring Drops** | **`0` Missed Deadlines · `0` SPSC Drops** | `p50 = 744.44 us`, `p99 = 1,304.92 us` wakeup jitter (`0` execution overruns) |
| **QNX-Internal Collision Halt** | **`0.24 us` (`qnx_internal_detect_to_halt_cmd`)** | Pure QNX-side time from threshold detection (`t = 3.986 s`) to active-damping halt torque publication |
| **Zero-Copy CoW Snapshot (`Thread 3`)** | **`37.0 us` (`< 100 us`)** | Measured via `ClockCycles()` under concurrent recording; `942` post-collision CoW splits |
| **Simulated Episode Storage & Replay** | **`4.17x` (`0 B` Flash Writes)** | `8,388,608 B -> 2,009,694 B` (noisy simulated 6-DOF frames); **`1,500 / 1,500`** `.snap` frames CRC32-verified + [`arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4) (`0.46 MiB`) |

---

## Quickstart

```bash
# 1. Host unit + 50,000-op zero-malloc slab churn & sanitizer tests
make test-host

# 2. Dual-architecture QNX SDP 8.0 cross-compile (x86_64 & aarch64le, 0 warnings)
set +u && source ~/qnx800/qnxsdp-env.sh && set -u
make qnx

# 3. Live QNX 8.0 QEMU verification: QNX6 mount, real-data corpus & A/B RT isolation
./scripts/check_env.sh
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
./scripts/verify_rt_isolation.sh

# 4. Simulated 6-DOF robot arm flight recorder (--runmask 0x1 Core 0 vs --rt-core 1 Core 1)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify \
  --render-mp4 examples/real_qnx8_qemu/arm_demo_backup.mp4
./scripts/stop_qemu.sh

# 5. Interactive dev-zram Studio web inspector
cd web && npm install && npm test && npm run dev
```

---

## Toolchain & Evidence of QNX Use

- **Verified Toolchain:** **QNX SDP 8.0** (`qcc 12.2.0` `gcc_ntox86_64` & `gcc_ntoaarch64le`, `-O2 -Wall -Wextra -Werror -std=gnu11 -llz4 -lzstd`), **QNX OS 8.0.0** (`procnto-smp-instr`, 2 vCPUs via `mkqnximage`), **QEMU `8.2.2` + KVM**, WSL2 `Ubuntu-24.04` (`gcc 13.3.0`, `lz4 1.9.4`, `Python 3.12` + `MuJoCo` + `ffmpeg`, `Node.js v20.20.2`, Google `claat`).
- **Judge Technical Q&A:** See [`submission/JUDGE_QA_CHEATSHEET.md`](submission/JUDGE_QA_CHEATSHEET.md) for architectural deep-dives on WCET, slab fragmentation, priority inheritance, and ISO 26262 freedom from interference.

| File / Artifact | QNX OS 8.0 APIs & SDP Utilities Used | Purpose & Verification Evidence |
| :--- | :--- | :--- |
| [`include/zram_protocol.h`](include/zram_protocol.h) | `<devctl.h>`, `__DIOF`, `__DIOT`, `__DIOTF`, `__DION` | Typed QNX `devctl()` protocol + `slab_arena_bytes`, `slab_used_bytes`, `runtime_malloc_calls` telemetry |
| [`src/dev_zram.c`](src/dev_zram.c) | `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `thread_pool_create()`, `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT)`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `ctp->info.priority`, `TraceEvent()` | Core-pinnable (`--runmask`) QNX 8.0 Resource Manager exposing `/dev/zram0` (`fs-qnx6` mountable), `/dev/zram0.snap`, and `/dev/zram0.stats` |
| [`src/zram_store.c`](src/zram_store.c) & [`src/zram_lz4.c`](src/zram_lz4.c) | `mmap(MAP_ANON)`, `PTHREAD_PRIO_INHERIT` (16 stripes), `ClockCycles()`, `<lz4/lz4.h>`, `<zstd/zstd.h>` | Zero-runtime-`malloc` 12-class slab store (`LZ4_compress_fast_extState` + pre-warmed `ZSTD_CCtx`/`DCtx`) & `5–37 us` lazy CoW snapshots |
| [`src/qnx_arm_rt_ctrl.c`](src/qnx_arm_rt_ctrl.c) | `mlockall(MCL_CURRENT\|MCL_FUTURE)`, `ThreadCtl(_NTO_TCTL_RUNMASK)`, `SCHED_FIFO` (Prio 25), `ClockPeriod(250 us)`, `clock_nanosleep(TIMER_ABSTIME)` | Wired Core-1 `500 Hz` RT controller + `--isolation-bench` A/B jitter harness + lock-free SPSC flight recorder |
| [`scripts/`](scripts/) & [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/) | `mkqnximage`, `devb-loopback`, `fs-qnx6.so`, `mkqnx6fs`, `slog2info`, `dumper`, `pidin`, `tracelogger`, `traceprinter` | `rt_isolation_ab_report.json`, `real_data_report.json`, `dataset_attributions.json`, `qnx6_mount_verify.txt`, `zram_bench_report.json`, `physical_ai_episode_report.json`, `qnx8_kernel_trace_excerpt.txt` |
| [`docs/codelab/`](docs/codelab/) & [`docs/codelab-site/`](docs/codelab-site/) | Official Google `claat` + `qnx/codelabs` metadata standard | Step-by-step QNX 8.0 Resource Manager tutorial (`dev-zram-compressed-ram-resmgr`) |

---

## License

Released under the [MIT License](LICENSE).
