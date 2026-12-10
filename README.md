# `dev-zram` — Compressed RAM Disk & Copy-on-Write Flight Recorder for QNX OS 8.0

**`dev-zram` is a compressed RAM disk for QNX OS 8.0: a user-space resource manager that exposes `/dev/zram0`, which applications write to directly or mount as a power-safe `fs-qnx6` filesystem, so logs, kernel traces, crash dumps, and telemetry stay in RAM instead of wearing out flash.** Given the same `16 MiB` of reserved RAM as QNX's stock `devb-ram` driver, it stored **`2.92x` more live QNX `slog2` logs** (`1.70x` on mixed logs, traces, and ELF binaries), takes Copy-on-Write snapshots in **`< 50 us` worst-case measured**, and makes **zero runtime `malloc` calls**. Because it is an ordinary QNX process, you can **`SIGKILL` it mid-write and it restarts in `~22 ms`** while a `500 Hz` control loop on another core misses **zero deadlines** — all measured on QNX 8.0 QEMU + KVM.

[![Target OS](https://img.shields.io/badge/Target-QNX%20OS%208.0-0ea5e9)](#toolchain--evidence-of-qnx-80-use)
[![Toolchain](https://img.shields.io/badge/QNX%20SDP%208.0-qcc%2012.2.0-2dd4bf)](#toolchain--evidence-of-qnx-80-use)
[![Runtime Verified](https://img.shields.io/badge/Runtime--verified-x86__64%20QEMU%20%2B%20KVM-818cf8)](#honest-scope--limitations)
[![Allocator](https://img.shields.io/badge/Runtime%20malloc%28%29-0%20Calls-f59e0b)](#6-rtos-design-realities--how-dev-zram-handles-them)
[![License: MIT](https://img.shields.io/badge/License-MIT-34d399)](LICENSE)

![dev-zram Live QNX 8.0 6-DOF Arm & CoW Snapshot Replay](docs/assets/hero_arm_demo.gif)

*Example client: a simulated 6-DOF robot arm whose `500 Hz` QNX control loop records every frame into `/dev/zram0`; on collision, a CoW snapshot freezes the last `1,500` frames and replays them byte-exact from `/dev/zram0.snap`. (`720x405`, `12 FPS` excerpt of [`arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4); still frame: [`hero_arm_preview.png`](docs/assets/hero_arm_preview.png).)*

> **Live GitHub Pages — Interactive Visual Explainer & Official `claat` Codelab:**
> - **Interactive Slab & CoW Explainer:** <https://rajdeepg7000.github.io/dev-zram/>
> - **Step-by-Step QNX 8.0 Codelab:** <https://rajdeepg7000.github.io/dev-zram/codelab/> (source: [`docs/codelab/dev-zram-compressed-ram-resmgr.md`](docs/codelab/dev-zram-compressed-ram-resmgr.md) — *Written in the official qnx/codelabs format, ready to contribute upstream.*)

---

## Headline Results (`Measured on QNX 8.0 QEMU + KVM`)

| Proof | Result | Evidence File |
| :--- | :--- | :--- |
| **Same `16 MiB` reserved RAM vs stock `devb-ram`** | **`2.92x`** logical capacity on live `slog2` logs (`46.64 MiB` vs `16.0 MiB`); **`1.70x`** on mixed `slog2` + trace + ELF (`27.12 MiB` vs `16.0 MiB`) | [`baseline_vs_devbram_report.json`](examples/real_qnx8_qemu/baseline_vs_devbram_report.json) |
| **Microkernel fault containment** | `2x` `SIGKILL` of `dev-zram` mid-write → **`22.26 ms`** mean restart, `3` distinct PIDs, post-restart I/O verified, **`0`** deadline misses on Core 1 | [`crash_isolation_report.json`](examples/real_qnx8_qemu/crash_isolation_report.json) |
| **Native on-target unit tests** | `test-store-qnx`: **`6/6`** suites pass on QNX 8.0, incl. 8-thread `PTHREAD_PRIO_INHERIT` stress and 50,000-op churn (`runtime_malloc_calls=0`) | [`qnx_target_unit_tests.txt`](examples/real_qnx8_qemu/qnx_target_unit_tests.txt) |
| **Core-isolation A/B interference test** | `p99` jitter delta **`+8.90 us`** on a Core-1 `500 Hz` loop under `162,816` writes + `20,096` reads on Core 0; **`0`** misses | [`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json) |
| **CoW snapshot latency** | **`< 50 us` worst-case measured** (`1 us` idle, `5 us` bench, `15.0 us` arm episode, `46 us` under 162k-write saturation) | [`hello_cow_snap_output.txt`](examples/real_qnx8_qemu/hello_cow_snap_output.txt) |
| **13-file real-data corpus** | `1.81x` LZ4 (matches `1.80x` 4 KB `lz4` CLI) / `2.33x` Zstd over `11.32 MB`; camera media honestly `1.00x` | [`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json) |

---

## Code Map

- **Core Resource Manager & Backing Store (`src/`, `include/` — `3,475` lines):**
  - [`src/dev_zram.c`](src/dev_zram.c) (`1,509`): Multi-threaded QNX 8.0 Resource Manager (`/dev/zram0`, `.stats`, `.snap`), `procmgr_ability()` lockdown, `slog2`, `DCMD_CAM_DEVINFO`, static OCB/thread pool.
  - [`src/zram_store.c`](src/zram_store.c) (`1,676`): 4 KiB compressed page store, startup `mmap` 12-class zero-`malloc` slab arena, 16 `PTHREAD_PRIO_INHERIT` stripes, `< 50 us` CoW snapshots, idle Zstd compaction.
  - [`src/zram_store.h`](src/zram_store.h) (`77`): Internal C API for the compressed page store, snapshots, and background compaction.
  - [`src/zram_lz4.c`](src/zram_lz4.c) (`55`): Zero-heap stack-state wrapper (`LZ4_compress_fast_extState`) around QNX SDP 8.0 `liblz4`.
  - [`src/zram_lz4.h`](src/zram_lz4.h) (`27`): Internal header for stack-allocated LZ4 fast-path compression/decompression.
  - [`include/zram_protocol.h`](include/zram_protocol.h) (`131`): Public `<devctl.h>` command codes (`DCMD_ZRAM_*`), wire structs, and statistics schema.
- **Admin CLI, Benchmarks, Demo Controller & Tests (`src/zramctl.c`, `tools/`, `tests/`, `examples/`, `demos/`, `web/`):**
  - [`src/zramctl.c`](src/zramctl.c) (`536`): Companion `devctl` admin CLI (`status`, `snapshot`, `compact`, `discard`, `mem-limit`, `reset`).
  - [`tools/zram_bench.c`](tools/zram_bench.c) (`2,343`, moved from `src/`): On-target QNX benchmark tool (synthetic profiles, `--files` real-data corpus, `--raw-bench` `devb-ram` comparison).
  - [`tools/qnx_arm_rt_ctrl.c`](tools/qnx_arm_rt_ctrl.c) (`2,312`, moved from `src/`): Example 3-thread QNX 8.0 500 Hz `mlockall` RT robot controller, SPSC flight recorder, and `--isolation-bench` harness.
  - [`tests/test_store_host.c`](tests/test_store_host.c) (`852`): Unit, 8-thread concurrency, CoW snapshot, and 50,000-op slab churn test suite (runs on both Linux host and QNX 8.0 target).
  - [`examples/hello_ram.c`](examples/hello_ram.c) (`71`): Minimal from-scratch Codelab Stage 1 RAM Resource Manager (`/dev/hello_ram`).
  - [`examples/mini_zram_resmgr.c`](examples/mini_zram_resmgr.c) (`156`): Codelab Stage 2 compressed RAM Resource Manager (`/dev/zram_mini` + `.stats`, `liblz4`, `procmgr_ability()`).
  - [`examples/hello_cow_snap.c`](examples/hello_cow_snap.c) (`119`): Standalone Codelab tutorial client demonstrating `DCMD_ZRAM_SNAPSHOT` CoW immutability.
  - [`demos/physical_ai_arm/mujoco_arm_demo.py`](demos/physical_ai_arm/mujoco_arm_demo.py) (`1,664`): Host-side MuJoCo 6-DOF physics plant, 100 Hz TCP client, and off-screen HUD MP4 renderer.
  - [`web/src/`](web/src) (`3,302` across `9` TS/TSX files): Single-page interactive 4 KiB slab, Copy-on-Write, and `16 MiB` RAM comparison explainer.
- **Codebase Total:** **`14,603` lines** (Core driver & store: `3,475`; all 12 C/Header/Python files: `11,301`; `web/src/`: `3,302`).
---

## Why `dev-zram` Exists

1. **Flash wears out under continuous logging ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` vehicles):** Continuous diagnostic logging and caching exhausted the soldered `8 GB` eMMC on 2012–2018 Tesla Model S/X MCUv1 units, disabling rearview cameras and defrosters. *(Tesla MCUv1 ran **Linux**, not QNX — cited strictly as field evidence of automotive eMMC wear.)*
2. **All memory stays in physical RAM (no swap, no demand paging):** QNX keeps all memory in physical RAM (there's no swap), and SDP 8.0 also discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for more predictable timing, while hypervisor guests (`.qvmconf`) and robotics controllers run inside fixed physical RAM carve-outs. Adding transparent MMU page-fault or swap compression would reintroduce unbounded worst-case execution time (`WCET`) jitter.

`dev-zram` therefore compresses **explicit, opt-in storage** (`/dev/zram0`, `/mnt/zram` via `fs-qnx6.so`, and `/dev/zram0.snap`) inside an MMU-isolated, `procmgr_ability()`-sandboxed user-space resource manager — never anonymous process memory, and never on the kernel's page-fault path.

### How `dev-zram` Compares to Existing QNX OS 8.0 Storage Options

| QNX 8.0 Storage Option | Writable at Runtime? | Compressed in RAM? | RAM Reservation | Tradeoff for Logs, Traces & Core Dumps |
| :--- | :--- | :--- | :--- | :--- |
| **`devb-ram` / `io-blk ramdisk=`** | Yes (`fs-qnx6`) | **No (`1:1` raw)** | Fixed, upfront | Every reserved MiB holds exactly one MiB of data |
| **`/dev/shmem`** | Yes (flat objects) | **No (`1:1` raw)** | None per directory | No per-mount RAM cap, `fs-qnx6` semantics, or CoW snapshots |
| **`fs-qcfs` / `fs-squash` / `devb-cnd`** | **No (Read-Only)** | Yes | Static image | Cannot absorb runtime `slog2` logs, `.kev` captures, or flight-recorder rings |
| **Soldered eMMC / NVMe / QSPI** | Yes (`fs-qnx6`) | No | Partition size | Consumes finite flash P/E endurance and adds millisecond write-amplification spikes |
| **`dev-zram` (This Project)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`liblz4` + `libzstd` + zero-page dedup)** | **Fixed, upfront (same as `devb-ram`)** + hard `--mem-limit` (`ENOSPC`) | Stores **`1.70–2.92x`** more data per reserved MiB on real QNX data, `< 50 us` CoW snapshots, **`0`** flash wear; camera media stays `1.00x` |

---

## Same Reserved RAM, More Data: `16 MiB devb-ram` vs `16 MiB dev-zram` ([`baseline_vs_devbram_report.json`](examples/real_qnx8_qemu/baseline_vs_devbram_report.json))

> [!IMPORTANT]
> **Both drivers reserve and prefault their full `16 MiB` (`16,777,216 B`) physical RAM arena upfront**, and `dev-zram` makes zero runtime `malloc` calls after that. The win is **more logical data stored per reserved MiB** — not a smaller boot-time DRAM footprint.

Both stores were filled with real QNX 8.0 data in 4 KiB `pwrite()` calls until `ENOSPC` / device end, then benchmarked with `8 MiB` of 4 KiB `pwrite()` + `pread()` timed by `ClockCycles()` (`zram-bench --raw-bench`, zero `zram`-specific `devctl()` calls, CRC32 verified on both). Drivers: `devb-ram blk cache=512k,delwri=0 ram capacity=32768` (`/dev/hd1`) vs `dev-zram --size 128M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1`.

| Workload (`16 MiB` reserved each) | Driver | Data Stored Until Full | Write (`p50` / `p99`) | Read (`p50` / `p99`) |
| :--- | :--- | :--- | :--- | :--- |
| **Live QNX `slog2info` logs** | `devb-ram` | `16.0 MiB` | `104.87 MB/s` (`30.91` / `153.86 us`) | `137.39 MB/s` (`24.46` / `101.58 us`) |
| | **`dev-zram`** | **`46.64 MiB` (`2.92x`)** | `111.57 MB/s` (**`+6.39%`**; `30.08` / `138.33 us`) | `119.85 MB/s` (**`-12.77%`**; `27.67` / `144.80 us`) |
| **Mixed live QNX (`slog2` + decoded trace + `procnto-smp-instr` ELF)** | `devb-ram` | `16.0 MiB` | `113.57 MB/s` (`29.47` / `113.24 us`) | `137.25 MB/s` (`24.98` / `97.95 us`) |
| | **`dev-zram`** | **`27.12 MiB` (`1.70x`)** | `90.70 MB/s` (**`-20.14%`**; `36.59` / `193.51 us`) | `122.86 MB/s` (**`-10.48%`**; `30.08` / `121.65 us`) |

At `ENOSPC`, `dev-zram`'s slab held `16,772,523 B` (`slog2`) and `16,765,215 B` (mixed) of its `16,777,216 B` arena with `runtime_malloc_calls = 0` — the hard limit is enforced to the byte. **Cost:** up to `20%` lower write throughput and `10–13%` lower read throughput on mixed data, in exchange for `1.70–2.92x` capacity.

---

## Microkernel Fault Containment: `2x SIGKILL` Crash-Restart ([`crash_isolation_report.json`](examples/real_qnx8_qemu/crash_isolation_report.json))

On QNX, a storage driver is just a process. While a Priority-25 `mlockall()`-wired `500 Hz` loop ran on Core 1 for `2,500` cycles (`5.0 s`) and a Core-0 client streamed writes into `/dev/zram0`, `scripts/verify_crash_isolation.sh` killed `dev-zram` with `SIGKILL` twice and restarted it:

| Metric | Measured Value |
| :--- | :--- |
| Forced crashes / successful restarts | **`2` / `2`** (`dev-zram` PIDs `1228822 -> 1658904 -> 2121752`) |
| Restart recovery (until `/dev/zram0` + `.stats` online and passing write/readback) | `21.76 ms`, `22.75 ms` (**mean `22.26 ms`**) |
| Client behavior | `73` write batches succeeded, `1` clean error observed during the outage, `kernel_panic = false` |
| Post-restart integrity | `post_restart_io_verified = true` (fresh CoW snapshot `1 us`), `runtime_malloc_calls = 0` |
| Core-1 `500 Hz` RT loop during both crashes | **`0` deadline misses**, `p50 = 43.46 us`, `p99 = 212.79 us`, `max = 1,068.85 us` |

**Native QNX unit tests ([`qnx_target_unit_tests.txt`](examples/real_qnx8_qemu/qnx_target_unit_tests.txt)):** the full host test suite (`tests/test_store_host.c`) is cross-compiled as `test-store-qnx` and passes **`6/6` suites natively on QNX 8.0** (`target=QNX`): LZ4 bounds, zero-dedup/raw fallback, Zstd + CoW snapshot, unaligned RMW + `ENOSPC`, 8-thread concurrent stress, and the 50,000-op slab churn (`classes=12/12`, `runtime_malloc_calls=0`).

---

## 6 RTOS Design Realities & How `dev-zram` Handles Them

| # | RTOS Design Reality | Naive Compression Trap | `dev-zram` QNX OS 8.0 Engineering Solution |
| :- | :--- | :--- | :--- |
| **1** | **Microkernel IPC vs. MMU Page Faults** | Transparent swap stalls arbitrary instructions on hidden MMU faults | Explicit `MsgSendv` block I/O to user-space `dev-zram`, plus a zero-syscall lock-free SPSC ring decoupling `500 Hz` RT producers from storage threads |
| **2** | **Hard-RT vs. Compressible Data** | Mixing control stacks with compressed pages risks unpredictable tail latency | RT threads wire code, stacks, and rings via `mlockall(MCL_CURRENT \| MCL_FUTURE)` + prefaulting; only opt-in logs, traces, cores, and telemetry touch `/dev/zram0` |
| **3** | **Priority Inversion & Lock Contention** | Compressing under a global mutex blocks RT callers | Codecs run outside locks; **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (tuned `64 -> 16` to cut `SyncMutexLock` traps 4x during snapshots) + `_NTO_TCTL_RUNMASK` core pinning (`--runmask 0x1` vs `--rt-core 1`) |
| **4** | **Incompressible Data** | Compressing JPEG/H.264/encrypted streams wastes CPU and bloats storage | 64-bit zero-page short-circuit + stack `LZ4_stream_t` fast path + `4,032 B` raw abort (`4096 B` cap, zero expansion) + `ZRAM_SLOT_ZSTD_INELIGIBLE` memoization |
| **5** | **Bounded Memory & Zero Fragmentation** | Per-page `malloc()`/`free()` and dynamic thread/OCB allocation cause heap jitter | Startup `mmap(MAP_PRIVATE \| MAP_ANON)` **12-class slab arena** (`128..4096 B`, exact `ZRAM_PAGE_SIZE / cap_slots` accounting) + `POOL_FLAG_RESERVE` + static 64-slot OCB bitmap: **`runtime_malloc_calls = 0`**, deterministic `ENOSPC` |
| **6** | **Freedom From Interference (ISO 26262 context)** | Monolithic `Ring 0` drivers share kernel memory with safety-critical scheduling | Runs as an MMU-isolated user-space process (`Ring 3`) locked down post-attach via **`procmgr_ability()`** (`DENY` & `LOCK` on `SPAWN, FORK, PATHSPACE, MOUNTIFS, SETUID, SETGID, CHROOT, REBOOT, MEM_PHYS`). This **supports** freedom-from-interference arguments via MMU isolation, `procmgr_ability()`, core pinning, and empirical A/B + crash-restart tests — formal ISO 26262 certification requires safety-process qualification |

---

## System Architecture

```mermaid
flowchart TB
    subgraph Core1["Core 1: Wired Hard-RT Domain (--rt-core 1, mlockall)"]
        RT["Thread 2: 500 Hz SCHED_FIFO Prio-25 Loop<br/>ClockPeriod(250 us) · TIMER_ABSTIME · Zero I/O &amp; Zero snprintf<br/>0.17 us QNX-Internal Detect->Halt · 256 B Lock-Free SPSC Push"]
    end

    subgraph Core0["Core 0: Housekeeping, Filesystem &amp; Sandboxed Storage (--runmask 0x1)"]
        QNX6["Mounted Power-Safe Filesystem (/mnt/zram)<br/>devb-loopback + io-blk.so + fs-qnx6.so<br/>7.82x Payload Ratio · SH_DENYNO"]
        REC["Thread 3 (Prio 16) Recorder + Thread 1 (Prio 10) 100 Hz Bridge<br/>Drains SPSC Ring -> Direct /dev/zram0 · DCMD_ZRAM_SNAPSHOT"]
        DISP["dev-zram Static Resmgr (/dev/zram0 · .snap · .stats)<br/>POOL_FLAG_RESERVE · 64-Slot Static OCB · procmgr_ability() Sandbox<br/>16x PTHREAD_PRIO_INHERIT Stripes · 12-Class mmap Slab (0 malloc) · slog2"]
        QNX6 <--> DISP
        REC <--> DISP
    end

    RT -. "Lock-Free SPSC Ring (0 Syscalls)" .-> REC
```

---

## Detailed Live QNX 8.0 Results (`Measured on QNX 8.0 QEMU + KVM`)

All metrics were **measured on QNX 8.0 QEMU + KVM** (`QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, 2 vCPUs, hardware `ClockCycles()` timing) and stored in [`examples/real_qnx8_qemu/`](examples/real_qnx8_qemu/).

### 1. A/B Core-Isolation Interference Test ([`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json))

2,000 cycles (`4.0 s` at `500 Hz` / `2,000 us` period) of the `mlockall()`-wired Priority-25 `qnx-arm-rt-ctrl` loop pinned to **Core 1**, comparing idle **Core 0** vs. heavy Core-0 `/dev/zram0` write+read+snapshot load (`--runmask 0x1`):

| Condition | Core-0 `dev-zram` Load | `p50` Jitter | `mean` Jitter | `p99` Jitter | `max` Jitter | Deadline Misses (`>2000 us`) | Runtime `malloc` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Condition A (`baseline_idle`)** | `0` ops (`/dev/zram0` idle) | **`48.53 us`** | `58.37 us` | **`246.90 us`** | `1,003.29 us` | **`0 / 2,000`** | **`0`** |
| **Condition B (`heavy_zram_contention`)** | **`162,816` writes**, **`20,096` reads**, `315` Zstd compactions, **`27` CoW snapshots (`46 us`)**, `2,048` CoW faults (`13.47 MB` slab) | **`32.58 us`** | `51.43 us` | **`255.80 us`** (`+8.90 us`) | `998.20 us` | **`0 / 2,000`** | **`0`** |

### 2. 13-File Real-Data Corpus & 4 KB `lz4` CLI Sanity Check ([`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json))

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

### 3. Mounted `fs-qnx6`, Slab Churn & Sub-100 us `ClockCycles()` Synthetic Stress

- **Mounted `/mnt/zram` power-safe `fs-qnx6.so` ([`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt)):** `3,375,104 B` (`3.22 MiB` of `slog2`, ELF, and ring files) -> `431,447 B` compressed payload (**`7.82x`**) in `549,947 B` of physical slab (**`83.71%` fewer slab bytes than logical data**, i.e. `6.14x` data per slab MiB), `runtime_malloc_calls = 0`, verified with `cksum` CRC32 and concurrent `SH_DENYNO` `zramctl status` (`0` `EBUSY`). *(Priority-aware fast-path classification applies strictly to direct `/dev/zram0` clients via `ctp->info.priority`; `/mnt/zram` writes carry `devb-loopback` worker priorities.)*
- **Slab churn & synthetic QNX stress ([`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json)):** The 50,000-op variable-entropy churn (host ASan/UBSan/LeakSanitizer and natively on QNX) hits `12/12` classes (`286` `ENOSPC` reclaims, `100%` refill -> `0 B` reset, `runtime_malloc_calls = 0`). On QNX 8.0, CoW-safe Zstd + strict `ZRAM_PAGE_SIZE / cap_slots` accounting achieved **`4.51x` payload ratio** and **`69.05%` fewer slab bytes than logical data** (`3.23x` data per slab MiB, including 12-class backing-page share & `80` raw RNG pages), **`5 us` `DCMD_ZRAM_SNAPSHOT`**, and per-4 KiB **`p50 = 3.08–25.70 us` W / `3.57–7.70 us` R (`p99 < 100 us` across all 6 profiles; `166.77–490.03 MB/s`)**.

### 4. Example Client: 3-Thread Simulated 6-DOF Robot Arm Flight Recorder ([`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json))

| Metric | Measured Value (`QNX 8.0 QEMU + KVM`) | Scope & Verification |
| :--- | :--- | :--- |
| **Wired RT loop (Thread 2, Core 1)** | **`500 Hz` (`2,995` frames / `6.0 s`)** | `--rt-core 1`, `mlockall=true`, `SCHED_FIFO` Prio 25, zero socket/file/`snprintf` I/O (`100 Hz` bridge + Prio-16 recorder + `dev-zram --runmask 0x1` on Core 0) |
| **Period jitter & deadlines** | **`0` missed deadlines · `0` SPSC drops** | **`p50 = 45.80 us`**, **`p99 = 188.69 us`**, **`max = 1,073.56 us`** (`< 2,000 us` period) |
| **QNX-internal collision halt** | **`0.17 us`** (`qnx_internal_detect_to_halt_cmd`) | Simulated rail-mounted safety bumper contacts the arm at `t = 3.99 s` -> active-damping halt torque |
| **CoW snapshot (Thread 3)** | **`15.0 us`** | `947` post-collision CoW faults; **`2,995 / 2,995` (`100%`) `rt_fastpath_writes`** (Prio 16 > cutoff 15) |
| **Episode storage & replay** | **`4.21x`** (`0 B` flash writes) | `8,388,608 B -> 1,992,179 B`; **`1,500 / 1,500`** `.snap` frames CRC32-verified; [`arm_demo_backup.mp4`](examples/real_qnx8_qemu/arm_demo_backup.mp4) (`1280x720 @ 30 FPS`, `9.50 s`, `285` frames, `0.98 MiB`) with per-frame live HUD |

*The arm, its physics, and its sensor noise are **simulated robot episodes** (MuJoCo); the control loop, recorder, `dev-zram`, and all timings run on QNX 8.0.*

---

## Quickstart

```bash
# 1. Preflight check + host unit & 50,000-op zero-malloc slab churn tests
./scripts/check_env.sh && make test-host

# 2. QNX SDP 8.0 cross-compile (12 binaries: 6 for x86_64 + 6 for aarch64le)
set +u && source ~/qnx800/qnxsdp-env.sh && set -u
make qnx

# 3. Live QNX 8.0 QEMU verification: QNX6 mount, hello-cow-snap, real-data corpus & A/B RT isolation
./scripts/start_qemu.sh
./scripts/verify_qnx_qemu.sh
./scripts/bench_real_data.sh
./scripts/verify_rt_isolation.sh

# 4. Credibility proofs: native QNX unit tests, devb-ram baseline, SIGKILL crash-restart
./scripts/verify_qnx_target_tests.sh
./scripts/verify_baseline_vs_devbram.sh
./scripts/verify_crash_isolation.sh

# 5. Simulated 6-DOF robot arm flight recorder (auto-creates .venv if missing + renders HUD MP4)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify --render-mp4
./scripts/stop_qemu.sh

# 6. Interactive visual explainer (web/)
cd web && npm install && npm test && npm run dev
```

---

## Toolchain & Evidence of QNX 8.0 Use

- **Verified Toolchain:** **QNX SDP 8.0** (`qcc 12.2.0` `gcc_ntox86_64` & `gcc_ntoaarch64le`, `-O2 -Wall -Wextra -Werror -std=gnu11 -llz4 -lzstd -lslog2`), **QNX OS 8.0.0** (`procnto-smp-instr`, 2 vCPUs via `mkqnximage`), **QEMU `8.2.2` + KVM**, WSL2 `Ubuntu-24.04`, Google `claat`.
- **Judge Technical Q&A:** See [`submission/JUDGE_QA_CHEATSHEET.md`](submission/JUDGE_QA_CHEATSHEET.md) for deep-dives on WCET, upfront RAM reservation, slab accounting, priority inheritance, crash-restart, `procmgr_ability()` sandboxing, and freedom-from-interference scope.

### 15-Point QNX-Specific API & Technology Evidence Matrix

| # | QNX OS 8.0 Technology / API | Source / Script Location | Captured Live QNX 8.0 Verification Proof |
| :- | :--- | :--- | :--- |
| **1** | **Multi-Threaded Resmgr (`ChannelCreate`, `dispatch_create_channel`, `resmgr_attach`, `POOL_FLAG_RESERVE`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`uname_pidin.txt`](examples/real_qnx8_qemu/uname_pidin.txt) (`pid 1228823`, static `tids 1..7`) & [`crash_isolation_report.json`](examples/real_qnx8_qemu/crash_isolation_report.json) (`2x SIGKILL`, `22.26 ms` restart) |
| **2** | **Static OCB Pool & Stateless I/O (`iofunc_funcs_t`, `_IO_XTYPE_OFFSET`, `SH_DENYNO`)** | [`src/dev_zram.c`](src/dev_zram.c) | 64-slot bitmap OCB (`0` heap calls on `open`/`close`) + 4-thread `pread`/`pwrite` stress |
| **3** | **Least-Privilege Capability Sandbox (`procmgr_ability()`, `PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`slog2_zram_excerpt.txt`](examples/real_qnx8_qemu/slog2_zram_excerpt.txt) (`SPAWN,FORK,PATHSPACE,MOUNTIFS,MEM_PHYS` locked) |
| **4** | **Native Structured System Logging (`<sys/slog2.h>`, `slog2_register`, `slog2f`, `-lslog2`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`slog2_zram_excerpt.txt`](examples/real_qnx8_qemu/slog2_zram_excerpt.txt) & `real_qnx_slog2.txt` (`4.34x` LZ4 / `6.45x` Zstd) |
| **5** | **Typed `<devctl.h>` Control Plane (`__DIOF`, `__DIOT`, `__DIOTF`, `DCMD_ZRAM_SNAPSHOT`)** | [`include/zram_protocol.h`](include/zram_protocol.h), [`examples/hello_cow_snap.c`](examples/hello_cow_snap.c) | [`hello_cow_snap_output.txt`](examples/real_qnx8_qemu/hello_cow_snap_output.txt) (`1 us` CoW snapshot) & [`zramctl_status.txt`](examples/real_qnx8_qemu/zramctl_status.txt) |
| **6** | **Power-Safe QNX6 Mount (`devb-loopback`, `io-blk.so`, `fs-qnx6.so`, `mkqnx6fs`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`)** | [`src/dev_zram.c`](src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) | [`qnx6_mount_verify.txt`](examples/real_qnx8_qemu/qnx6_mount_verify.txt) (`/mnt/zram` `7.82x`, `0 EBUSY`) |
| **7** | **Priority-Propagating IPC (`ctp->info.priority >= --rt-prio-cutoff`)** | [`src/dev_zram.c`](src/dev_zram.c) | [`physical_ai_episode_report.json`](examples/real_qnx8_qemu/physical_ai_episode_report.json) (`2,995/2,995` `rt_fastpath_writes`) |
| **8** | **Real-Time Priority Inheritance (`PTHREAD_PRIO_INHERIT` 16-Stripe Mutexes)** | [`src/zram_store.c`](src/zram_store.c), [`tests/test_store_host.c`](tests/test_store_host.c) | [`qnx_target_unit_tests.txt`](examples/real_qnx8_qemu/qnx_target_unit_tests.txt) (8-thread stress passes natively on QNX) |
| **9** | **CPU Core Affinity (`ThreadCtl`, `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT`, `_NTO_TCTL_RUNMASK`)** | [`src/dev_zram.c`](src/dev_zram.c), [`tools/qnx_arm_rt_ctrl.c`](tools/qnx_arm_rt_ctrl.c) | [`rt_isolation_ab_report.json`](examples/real_qnx8_qemu/rt_isolation_ab_report.json) (`+8.90 us` `p99` delta under `182k+` Core-0 ops) |
| **10** | **Wired Deterministic RT Loop (`mlockall`, `SCHED_FIFO`, `ClockPeriod(250 us)`, `TIMER_ABSTIME`)** | [`tools/qnx_arm_rt_ctrl.c`](tools/qnx_arm_rt_ctrl.c) | `500 Hz` (`p50=45.80 us`, `p99=188.69 us`, `0` misses, `0.17 us` QNX-internal halt) |
| **11** | **Hardware Cycle Timing (`ClockCycles()`, `SYSPAGE_ENTRY(qtime)->cycles_per_sec`)** | [`src/zram_store.c`](src/zram_store.c), [`tools/zram_bench.c`](tools/zram_bench.c) | [`zram_bench_report.json`](examples/real_qnx8_qemu/zram_bench_report.json) & [`baseline_vs_devbram_report.json`](examples/real_qnx8_qemu/baseline_vs_devbram_report.json) (`--raw-bench` 4 KiB `p50`/`p99`) |
| **12** | **Instrumented Microkernel Tracing (`TraceEvent`, `tracelogger`, `traceprinter`)** | [`src/dev_zram.c`](src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](scripts/verify_qnx_qemu.sh) | [`qnx8_kernel_trace_excerpt.txt`](examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt) (`pid 1228823` `USREVENT:101` + `MSG_REPLYV`) |
| **13** | **QNX Stock Drivers & Crash Cores (`devb-ram` baseline, `dumper`, `procnto-smp-instr`, `libc.so.6`)** | [`scripts/verify_baseline_vs_devbram.sh`](scripts/verify_baseline_vs_devbram.sh), [`scripts/bench_real_data.sh`](scripts/bench_real_data.sh) | [`baseline_vs_devbram_report.json`](examples/real_qnx8_qemu/baseline_vs_devbram_report.json) (`2.92x` / `1.70x`) & [`real_data_report.json`](examples/real_qnx8_qemu/real_data_report.json) (`dumper` core `2.07x` LZ4) |
| **14** | **Native QNX SDP 8.0 Codecs (`<lz4/lz4.h>` `-llz4` & `<zstd/zstd.h>` `-lzstd`)** | [`src/zram_lz4.c`](src/zram_lz4.c), [`src/zram_store.c`](src/zram_store.c) | Stack `LZ4_compress_fast_extState` (`1.81x` vs `1.80x` CLI) + pre-warmed `ZSTD_CCtx` (`2.33x`) |
| **15** | **`qcc 12.2.0` Build (`x86_64` & `aarch64le`), `mkqnximage` & Embedded IFS Buildfile** | [`Makefile`](Makefile), [`packaging/dev_zram_ifs.build`](packaging/dev_zram_ifs.build), [`scripts/stage_qnx_guest.sh`](scripts/stage_qnx_guest.sh) | 12 zero-warning QNX 8.0 ELF binaries (`x86_64` runtime-verified; `aarch64le` cross-compiled) + `mkifs` recipe |

---

## Honest Scope & Limitations

- **Runtime platform:** Cross-compiled cleanly for `aarch64le` (e.g., Raspberry Pi 5); runtime-verified on QNX OS 8.0 `x86_64` QEMU + KVM only. All timings are from QEMU + KVM, not bare-metal hardware.
- **Upfront RAM:** Like `devb-ram`, `dev-zram` reserves its slab arena at startup; the benefit is more data per reserved MiB, not a smaller reservation.
- **Throughput cost:** Compression costs up to `20%` write and `10–13%` read throughput versus `devb-ram` on mixed data (see table above).
- **Safety:** The isolation tests support freedom-from-interference arguments; they are not an ISO 26262 certification.
- **Robot arm:** A demonstration client using simulated robot episodes; `dev-zram` itself is workload-agnostic.

---

## License

Released under the [MIT License](LICENSE).
