# `dev-zram` — Zero-Malloc Compressed RAM Resource Manager, Power-Safe `fs-qnx6` Mount & CoW Flight Recorder for QNX OS 8.0

QNX OS 8.0 deliberately rejects transparent MMU page-fault and anonymous swap compression because trapping arbitrary pointer dereferences injects unbounded worst-case execution time (`WCET`) jitter into hard real-time threads. **`dev-zram`** solves embedded DRAM scarcity without touching `procnto`'s MMU fault path by compressing **explicit, opt-in ephemeral block and file storage** (`/dev/zram0`, `/mnt/zram` via `fs-qnx6.so`, and `/dev/zram0.snap`) inside an MMU-isolated, `procmgr_ability()`-sandboxed, zero-runtime-`malloc` user-space Resource Manager (`runtime_malloc_calls = 0`).

[![Target OS](https://img.shields.io/badge/Target-QNX%20OS%208.0-0ea5e9)](#toolchain--evidence-of-qnx-80-use)
[![Toolchain](https://img.shields.io/badge/QNX%20SDP%208.0-qcc%2012.2.0-2dd4bf)](#toolchain--evidence-of-qnx-80-use)
[![Architectures](https://img.shields.io/badge/Arch-x86__64%20%7C%20aarch64le-818cf8)](#quickstart)
[![Allocator](https://img.shields.io/badge/Runtime%20malloc()-0%20Calls%20(12--Class%20Slab)-f59e0b)](#6-rtos-design-realities--how-dev-zram-solves-them)
[![License: MIT](https://img.shields.io/badge/License-MIT-34d399)](LICENSE)

> **Official `claat` Codelab & Live Studio:** Open [`docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`](docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html) (source: [`docs/codelab/dev-zram-compressed-ram-resmgr.md`](docs/codelab/dev-zram-compressed-ram-resmgr.md); GitHub Pages CI via [`.github/workflows/pages.yml`](.github/workflows/pages.yml) publishes `/studio/` and `/codelab/`). Written in the official qnx/codelabs format, ready to contribute upstream.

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
| **`dev-zram` (This Project)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`liblz4` + `libzstd` + Zero Dedup)** | **Hard `--mem-limit` (`ENOSPC`)** | Startup-allocated 12-class `mmap` slab (`runtime_malloc_calls = 0`), `1–13 us` CoW snapshots (`/dev/zram0.snap`), and **`0` flash wear** |

---

## 6 RTOS Design Realities & How `dev-zram` Solves Them

| # | RTOS Design Reality | Naive Compression Trap | `dev-zram` QNX OS 8.0 Engineering Solution |
| :- | :--- | :--- | :--- |
| **1** | **Microkernel IPC vs. MMU Page Faults** | Transparent swap/paging stalls arbitrary CPU instructions on hidden MMU faults | Explicit `4 KiB–512 KiB` `MsgSendv` block I/O to user-space `dev-zram`, plus a zero-IPC lock-free SPSC ring buffer decoupling `500 Hz` RT producers from storage threads |
| **2** | **Hard-RT vs. Compressible Isolation** | Mixing control stacks/heaps with compressed pages risks unpredictable tail latency | Hard-RT threads wire code, stack, and ring buffers via `mlockall(MCL_CURRENT \| MCL_FUTURE)` + prefaulting; only opt-in logs, `.kev` traces, `dumper` cores, and telemetry touch `/dev/zram0` |
| **3** | **Priority Inversion & Lock Contention** | Compressing under a global mutex or unpinned background thread blocks RT callers | Lock-dropped stack `LZ4_compress_fast_extState` & pre-warmed `ZSTD_CCtx` outside locks + **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (tuned from `64 -> 16` on QNX 8.0 QEMU to cut `SyncMutexLock` kernel traps 4x during atomic CoW snapshots while staying 4x our 4-thread pool) + `_NTO_TCTL_RUNMASK` core pinning (`--runmask 0x1` vs `--rt-core 1`) |
| **4** | **Cache-Resident Codec & Entropy Cutoff** | Trying to compress JPEG/H.264/encrypted streams wastes CPU cycles and bloats headers | 64-bit zero-page short-circuit (`0 B` allocated) + L1-resident stack `LZ4_stream_t` fast path + `4,032 B` raw abort (`ZRAM_PAGE_RAW` = `4096 B` cap) + `ZRAM_SLOT_ZSTD_INELIGIBLE` memoization |
| **5** | **Bounded Pool & Zero Fragmentation** | Per-page runtime `malloc()`/`free()` + dynamic worker/OCB `calloc` causes heap jitter | Startup `mmap(MAP_PRIVATE \| MAP_ANON)` **12-class slab arena** (`128..4096 B`, exact `ZRAM_PAGE_SIZE / cap_slots` physical share accounting) + `POOL_FLAG_RESERVE` + static 64-slot OCB bitmap: **`runtime_malloc_calls = 0`**, **50,000-op churn `glibc_heap_delta = 0 B`**, deterministic `ENOSPC` |
| **6** | **ISO 26262 Freedom From Interference** | Monolithic `Ring 0` drivers share kernel memory with safety-critical scheduling | Runs as an MMU-isolated QM user-space process (`Ring 3`) locked down post-attach via **`procmgr_ability()`** (`DENY` & `LOCK` on `SPAWN, FORK, PATHSPACE, MOUNTIFS, SETUID, SETGID, CHROOT, REBOOT, MEM_PHYS`), verified under `162,816`-write Core-0 contention (`+8.90 us` `p99` delta, `0` misses on Core 1) |

---

## System Architecture

```mermaid
flowchart TB
    subgraph Core1["Core 1: Wired Hard-RT Domain (--rt-core 1, mlockall)"]
        RT["Thread 2: 500 Hz SCHED_FIFO Prio-25 Loop<br/>ClockPeriod(250 us) · TIMER_ABSTIME · Zero I/O &amp; Zero snprintf<br/>0.37 us QNX-Internal Detect->Halt · 256 B Lock-Free SPSC Push"]
    end

    subgraph Core0["Core 0: Housekeeping, Filesystem &amp; Sandboxed Storage (--runmask 0x1)"]
        QNX6["Mounted Power-Safe Filesystem (/mnt/zram)<br/>devb-loopback + io-blk.so + fs-qnx6.so<br/>7.82x Ratio (83.71% Saved) · SH_DENYNO"]
        REC["Thread 3 (Prio 16->23) Recorder + Thread 1 (Prio 10) 100Hz Bridge<br/>Drains SPSC Ring -> Direct /dev/zram0 · DCMD_ZRAM_SNAPSHOT"]
        DISP["dev-zram Static Resmgr (/dev/zram0 · .snap · .stats)<br/>POOL_FLAG_RESERVE · 64-Slot Static OCB · procmgr_ability() Sandbox<br/>16x PTHREAD_PRIO_INHERIT Stripes · 12-Class mmap Slab (0 malloc) · slog2"]
        QNX6 <--> DISP
        REC <--> DISP
    end

    RT -. "Lock-Free SPSC Ring (0 Syscalls)" .-> REC
```

---

## Live QNX 8.0 Benchmark & Isolation Results (`Measured on QNX 8.0 QEMU + KVM`)

All metrics below were **measured on QNX 8.0 QEMU + KVM** (`QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, 2 vCPUs, hardware `ClockCycles()` timing, commit `3fbb04a`) and stored in [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/).

### 1. A/B Freedom-From-Interference RT Isolation Proof ([`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json))

2,000 cycles (`4.0 s` at `500 Hz` / `2,000 us` period) of the `mlockall(MCL_CURRENT | MCL_FUTURE)` wired Priority-25 `qnx-arm-rt-ctrl` control loop pinned to **Core 1 (`--rt-core 1`)**, comparing idle **Core 0** vs. intense **Core 0** `/dev/zram0` write+read+snapshot saturation (`--runmask 0x1`):

| Condition (`Measured on QNX 8.0 QEMU + KVM`) | Core-0 `dev-zram` Contention Load | `p50` Jitter | `mean` Jitter | `p99` Jitter | `max` Jitter | Deadline Misses (`>2000 us`) | Runtime `malloc` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Condition A (`baseline_idle`)** | `0` ops (`/dev/zram0` idle on Core 0) | **`48.53 us`** | `58.37 us` | **`246.90 us`** | `1,003.29 us` | **`0 / 2,000`** | **`0`** |
| **Condition B (`heavy_zram_contention`)** | **`162,816` writes**, **`20,096` reads**, `315` Zstd compactions, **`27` CoW snapshots (`46 us`)**, `2,048` CoW faults (`13.47 MB` slab) | **`32.58 us`** | `51.43 us` | **`255.80 us`** (`+8.90 us`!) | `998.20 us` | **`0 / 2,000`** | **`0`** |

### 2. Primary Evaluation: 13-File Real-Data Corpus & 4 KB `lz4` CLI Sanity Check ([`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json))

*Dataset URLs, SHA-256 hashes, and licenses are recorded in [`dataset_attributions.json`](examples/real_qnx8_qemu/dataset_attributions.json). `runtime_malloc_calls = 0` across all `11.32 MB`.*

| Category (`11.32 MB` / `13` Files Total) | Data Source & License | Orig / Non-Zero Bytes | `liblz4` (`With 0s` / `No 0s`) | 4 KB `lz4` CLI Check | `libzstd` L3 (`With 0s` / `No 0s`) | CRC32 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`qnx_slog2`** (`real_qnx_slog2.txt`) | Real QNX 8.0 VM `slog2info` (`QNX SDP 8.0`) | `68,599` / `68,599` (`0` zero pg) | **`4.34x` / `4.34x`** | `4.27x` | **`6.45x` / `6.45x`** | `PASSED` |
| **`qnx_traces`** (`.kev` + `traceprinter` `.txt`) | Real QNX 8.0 VM `tracelogger` (`QNX SDP 8.0`) | `1,804,021` / `1,804,021` (`0` zero pg) | **`2.71x` / `2.71x`** | `2.69x` | **`4.47x` / `4.47x`** | `PASSED` |
| **`qnx_binaries_cores`** (`procnto`, `libc`, `bzip2`, `dumper` `.core`) | Real QNX 8.0 VM (`QNX SDP 8.0`) | `3,780,192` / `3,182,176` (`146` zero pg) | **`1.74x` / `1.47x`** | `1.73x` | **`2.24x` / `1.88x`** | `PASSED` |
| **`public_can_bus`** (`comma2k19` 87k CAN + `OpenDBC` `.dbc`) | `commaai/comma2k19` & `opendbc` (`MIT`) | `2,904,566` / `2,904,566` (`0` zero pg) | **`1.88x` / `1.88x`** | `1.87x` | **`2.54x` / `2.54x`** | `PASSED` |
| **`robotics_telemetry`** (`19,631` SO-100 6-DOF frames) | HF `lerobot/svla_so100_pickplace` (`Apache-2.0`) | `1,413,432` / `1,413,432` (`0` zero pg) | **`1.87x` / `1.87x`** | `1.86x` | **`2.62x` / `2.62x`** | `PASSED` |
| **`simulated_episode`** (Noisy 6-DOF MuJoCo raw telemetry) | Simulated MuJoCo Episode (`MIT`) | `768,000` / `768,000` (`0` zero pg) | **`1.51x` / `1.51x`** | `1.50x` | **`1.59x` / `1.59x`** | `PASSED` |
| **`control_media`** (Dashcam PNG + JPEG negative control) | `commaai/comma2k19` (`MIT`) | `581,424` / `581,424` (`0` zero pg) | **`1.00x` / `1.00x`** | `1.00x` | **`1.00x` / `1.00x`** | `PASSED` |
| **Overall 13-File Corpus** | **All Sources Combined (`0` `malloc` calls)** | **`11,320,234` / `10,722,218`** | **`1.81x` / `1.72x`** | **`1.80x`** | **`2.33x` / `2.21x`** | **`13/13 PASS`** |

### 3. Mounted `fs-qnx6`, 50k Slab Churn & Sub-100 us `ClockCycles()` Synthetic Stress

- **Mounted `/mnt/zram` Power-Safe `fs-qnx6.so` ([`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt)):** `3,375,104 B` (`3.22 MiB` of `slog2`, ELF, and ring files) -> `431,447 B` compressed (`549,947 B` / `537.06 KiB` physical slab used, **`runtime_malloc_calls = 0`**, **`7.82x` payload ratio / `83.71%` net slab RAM saved**), verified with `cksum` CRC32 and concurrent `SH_DENYNO` `zramctl status` (`0` `EBUSY`). *(Note: priority-aware fast-path classification applies strictly to direct `/dev/zram0` clients via `ctp->info.priority`; `/mnt/zram` writes carry `devb-loopback` worker priorities.)*
- **50,000-Op Host Slab Churn & Synthetic QNX Stress ([`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json)):** Host ASan/UBSan/LeakSanitizer 50,000-op churn hit `12/12` classes (`286` `ENOSPC` reclaims, `100%` refill -> `0 B` reset, `runtime_malloc_calls = 0`, `glibc_heap_delta = 0 B`). On QNX 8.0 QEMU, CoW-safe Zstd + strict `ZRAM_PAGE_SIZE / cap_slots` slab accounting achieved **`4.51x` payload ratio (`77.8%` byte reduction) and `69.05%` net slab RAM saved** (`1.52 MiB` slab used including 12-class backing-page share & `80` raw RNG pages), **`5 us` `DCMD_ZRAM_SNAPSHOT` latency** (`1 us` in [`hello_cow_snap_output.txt`](examples/real_qnx8_qemu/hello_cow_snap_output.txt)), and hardware `ClockCycles()` per-4KiB **`p50 = 3.08–25.70 us` W / `3.57–7.70 us` R (`p99 < 100 us` across all 6 profiles; `166.77–490.03 MB/s`)**.

### 4. 3-Thread Simulated 6-DOF Robot Arm Flight Recorder ([`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json))

| Metric | Measured Value (`QNX 8.0 QEMU + KVM`) | Architectural Scope & Verification |
| :--- | :--- | :--- |
| **Wired RT Loop (`Thread 2`, Core 1)** | **`500 Hz` (`2,995` frames / `6.0 s`)** | `--rt-core 1`, `mlockall=true`, `SCHED_FIFO` Prio 25, **zero socket/file/`snprintf` I/O** (`100 Hz` bridge + Prio-16 Recorder + `dev-zram --runmask 0x1` on Core 0) |
| **Period Jitter & Deadlines** | **`0` Missed Deadlines · `0` SPSC Drops** | **`p50 = 53.47 us`**, **`p99 = 295.54 us`**, **`max = 1,034.33 us`** (`< 2,000 us` period!) |
| **QNX-Internal Collision Halt** | **`0.37 us` (`qnx_internal_detect_to_halt_cmd`)** | Grounded tabletop motorized linear-rail safety bumper pylon (`t = 3.99 s`, peak `61.40 N·m`) -> active-damping halt torque |
| **Zero-Copy CoW Snapshot (`Thread 3`)** | **`13.0 us` (`< 100 us`)** | `947` post-collision CoW splits; **`2,995 / 2,995` (`100%`) `rt_fastpath_writes`** (Prio 16 > cutoff 15) |
| **Simulated Episode Storage & Replay** | **`4.21x` (`0 B` Flash Writes)** | `8,388,608 B -> 1,992,288 B`; **`1,500 / 1,500`** `.snap` frames CRC32-verified + keynote [`arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4) (`1280x720 @ 30 FPS`, `9.50 s`, `285` frames, `0.98 MiB` — studio gradient scene, FK-aligned cyan waypoint arc, grounded linear-rail pylon, per-frame glassmorphism live HUD, frosted-glass transition slate, and glowing 3D violet replay trail) |

---

## Quickstart

```bash
# 1. Preflight check + host unit & 50,000-op zero-malloc slab churn tests
./scripts/check_env.sh && make test-host

# 2. Dual-architecture QNX SDP 8.0 cross-compile (10 binaries across x86_64 & aarch64le)
set +u && source ~/qnx800/qnxsdp-env.sh && set -u
make qnx

# 3. Live QNX 8.0 QEMU verification: QNX6 mount, hello-cow-snap, real-data corpus & A/B RT isolation
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
./scripts/verify_rt_isolation.sh

# 4. Simulated 6-DOF robot arm flight recorder (auto-creates .venv if missing + renders HUD MP4)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify \
  --render-mp4 examples/real_qnx8_qemu/arm_demo_backup.mp4
./scripts/stop_qemu.sh

# 5. Interactive dev-zram Studio web inspector
cd web && npm install && npm test && npm run dev
```

---

## Toolchain & Evidence of QNX 8.0 Use

- **Verified Toolchain:** **QNX SDP 8.0** (`qcc 12.2.0` `gcc_ntox86_64` & `gcc_ntoaarch64le`, `-O2 -Wall -Wextra -Werror -std=gnu11 -llz4 -lzstd -lslog2`), **QNX OS 8.0.0** (`procnto-smp-instr`, 2 vCPUs via `mkqnximage`), **QEMU `8.2.2` + KVM**, WSL2 `Ubuntu-24.04`, Google `claat`.
- **Judge Technical Q&A:** See [`submission/JUDGE_QA_CHEATSHEET.md`](submission/JUDGE_QA_CHEATSHEET.md) for deep-dives on WCET, slab accounting, priority inheritance, `procmgr_ability()` sandboxing, and ISO 26262 FFI.

### 15-Point QNX-Specific API & Technology Evidence Matrix

| # | QNX OS 8.0 Technology / API | Source / Script Location | Captured Live QNX 8.0 Verification Proof |
| :- | :--- | :--- | :--- |
| **1** | **Multi-Threaded Resmgr (`ChannelCreate`, `dispatch_create_channel`, `resmgr_attach`, `POOL_FLAG_RESERVE`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`uname_pidin.txt`](examples/real_qnx8_qemu/uname_pidin.txt) (`pid 1228823`, static `tids 1..7`) |
| **2** | **Static OCB Pool & Stateless I/O (`iofunc_funcs_t`, `_IO_XTYPE_OFFSET`, `SH_DENYNO`)** | [`src/dev_zram.c`](src/dev_zram.c) | 64-slot bitmap OCB (`0` heap calls on `open`/`close`) + 4-thread `pread`/`pwrite` stress |
| **3** | **Least-Privilege Capability Sandbox (`procmgr_ability()`, `PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`slog2_zram_excerpt.txt`](examples/real_qnx8_qemu/slog2_zram_excerpt.txt) (`SPAWN,FORK,PATHSPACE,MOUNTIFS,MEM_PHYS` locked) |
| **4** | **Native Structured System Logging (`<sys/slog2.h>`, `slog2_register`, `slog2f`, `-lslog2`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`slog2_zram_excerpt.txt`](examples/real_qnx8_qemu/slog2_zram_excerpt.txt) & `real_qnx_slog2.txt` (`4.34x` LZ4 / `6.45x` Zstd) |
| **5** | **Typed `<devctl.h>` Control Plane (`__DIOF`, `__DIOT`, `__DIOTF`, `DCMD_ZRAM_SNAPSHOT`)** | [`include/zram_protocol.h`](include/zram_protocol.h), [`examples/hello_cow_snap.c`](examples/hello_cow_snap.c) | [`hello_cow_snap_output.txt`](examples/real_qnx8_qemu/hello_cow_snap_output.txt) (`1 us` CoW snapshot) & [`zramctl_status.txt`](examples/real_qnx8_qemu/zramctl_status.txt) |
| **6** | **Power-Safe QNX6 Mount (`devb-loopback`, `io-blk.so`, `fs-qnx6.so`, `mkqnx6fs`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`)** | [`src/dev_zram.c`](src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) | [`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt) (`/mnt/zram` `7.82x`, `83.71%` saved, `0 EBUSY`) |
| **7** | **Priority-Propagating IPC (`ctp->info.priority >= --rt-prio-cutoff`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json) (`2,995/2,995` `rt_fastpath_writes`) |
| **8** | **Real-Time Priority Inheritance (`PTHREAD_PRIO_INHERIT` 16-Stripe Mutexes)** | [`src/zram_store.c`](src/zram_store.c) | Eliminates priority inversion while keeping CoW snapshot traps to `1–13 us` |
| **9** | **CPU Core Affinity (`ThreadCtl`, `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT`, `_NTO_TCTL_RUNMASK`)** | [`src/dev_zram.c`](src/dev_zram.c), [`src/qnx_arm_rt_ctrl.c`](src/qnx_arm_rt_ctrl.c) | [`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json) (`+8.90 us` `p99` delta under `182k+` Core-0 ops) |
| **10** | **Wired Deterministic RT Loop (`mlockall`, `SCHED_FIFO`, `ClockPeriod(250 us)`, `TIMER_ABSTIME`)** | [`src/qnx_arm_rt_ctrl.c`](src/qnx_arm_rt_ctrl.c) | `500 Hz` (`p50=53.47 us`, `p99=295.54 us`, `0` misses, `0.37 us` QNX-internal halt) |
| **11** | **Sub-Microsecond Hardware Cycle Timing (`ClockCycles()`, `SYSPAGE_ENTRY(qtime)->cycles_per_sec`)** | [`src/zram_store.c`](src/zram_store.c), [`src/zram_bench.c`](src/zram_bench.c) | [`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json) (`p50=3.08–25.70 us` W, `3.57–7.70 us` R) |
| **12** | **Instrumented Microkernel Tracing (`TraceEvent`, `tracelogger`, `traceprinter`)** | [`src/dev_zram.c`](src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) | [`qnx8_kernel_trace_excerpt.txt`](examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt) (`pid 1228823` `USREVENT:101` + `MSG_REPLYV`) |
| **13** | **QNX Crash Core Capture (`dumper`) & Target ELF Binaries (`procnto-smp-instr`, `libc.so.6`)** | [`scripts/bench_real_data.sh`](scripts/bench_real_data.sh) | [`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json) (`qnx8_process_dump.core`: `2.07x` LZ4 / `2.68x` Zstd) |
| **14** | **Native QNX SDP 8.0 Codecs (`<lz4/lz4.h>` `-llz4` & `<zstd/zstd.h>` `-lzstd`)** | [`src/zram_lz4.c`](src/zram_lz4.c), [`src/zram_store.c`](src/zram_store.c) | Stack `LZ4_compress_fast_extState` (`1.81x` vs `1.80x` CLI) + pre-warmed `ZSTD_CCtx` (`2.33x`) |
| **15** | **Dual-Arch `qcc 12.2.0` Build (`x86_64` & `aarch64le`), `mkqnximage` & Embedded IFS Buildfile** | [`Makefile`](Makefile), [`packaging/dev_zram_ifs.build`](packaging/dev_zram_ifs.build), [`scripts/stage_qnx_guest.sh`](scripts/stage_qnx_guest.sh) | 10 zero-warning QNX 8.0 ELF binaries + turnkey `mkifs` target recipe |

---

## License

Released under the [MIT License](LICENSE).
