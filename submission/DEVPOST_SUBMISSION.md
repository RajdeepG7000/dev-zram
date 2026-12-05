# Devpost Submission Pack — `dev-zram` (QNX Global Hackathon 2026)

## Project Name
`dev-zram`

## Tagline (Elevator Pitch)
Zero-runtime-`malloc` compressed RAM Resource Manager (`/dev/zram0`), mountable power-safe `fs-qnx6` filesystem (`/mnt/zram`), `<100 us` Copy-on-Write snapshot engine (`/dev/zram0.snap`), and core-isolated RT flight recorder for QNX OS 8.0.

## Target Tracks & Bonus Prizes
- **Primary Track:** Low-Level Software
- **Bonus Prize ($3,500):** Best Use of QNX-Specific Technologies
- **Bonus Prize ($3,500):** Best Codelab / Tutorial (`docs/codelab/dev-zram-compressed-ram-resmgr.md` & `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html` — *Written in the official qnx/codelabs format, ready to contribute upstream.*)
- *(Overall Contender: Grand Prize)*

---

## Full Project Story (Copy-Paste into Devpost)

QNX OS 8.0 deliberately rejects transparent MMU page-fault and anonymous swap compression because trapping arbitrary pointer dereferences injects unbounded worst-case execution time (`WCET`) jitter into hard real-time threads. **`dev-zram`** solves embedded DRAM scarcity without touching `procnto`'s MMU fault path by compressing **explicit, opt-in ephemeral block and file storage** (`/dev/zram0`, `/mnt/zram` via `fs-qnx6.so`, and `/dev/zram0.snap`) inside an MMU-isolated, zero-runtime-`malloc` user-space Resource Manager (`runtime_malloc_calls = 0`).

### Inspiration
We found no existing compressed RAM block device for QNX. Three documented engineering realities motivated **`dev-zram`**:

1. **35% Developer Time Spent on "Software Plumbing":** QNX's [*2026 Under the Hood: SDV Developer Report*](https://qnx.software/en/press-release/2026/qnx-research-finds-automotive-developers-spend-more-than-a-third-of-their-time-on-software-plumbing) found that automotive developers spend an average of **35% of their effort** on foundational software integration work below the application layer rather than building differentiating features.
2. **Automotive eMMC Flash Endurance Limits ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` Vehicles):** Continuous diagnostic logging and caching wore out soldered `8 GB` eMMC NAND flash chips on 2012–2018 Tesla Model S/X MCUv1 units *(note: Tesla MCUv1 ran **Linux**, not QNX — cited strictly as real-world evidence of automotive eMMC flash wear knocking out rearview cameras and defrosters)*.
3. **Tight RAM Carve-Outs & Discontinued Demand Paging in QNX OS 8.0:** Hypervisor cockpit partitions (`.qvmconf`) and robotics controllers operate under fixed physical DRAM budgets, and [**QNX SDP 8.0 officially discontinued On-Demand Paging**](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) to eliminate page-fault scheduling jitter.

Existing QNX 8.0 drivers leave a clear gap for runtime telemetry: `devb-ram` / `io-blk ramdisk=` mounts `fs-qnx6` and caps size, **but allocates 100% uncompressed `1:1` physical DRAM upfront (`calloc`)**; `/dev/shmem` is flat and uncompressed without per-mount physical RAM quotas; and `fs-qcfs`, `fs-squash`, and `devb-cnd` are strictly **read-only**. `dev-zram` provides a user-space approach that keeps compression off the kernel's page-fault path as an **ephemeral writable compressed POSIX block/storage Resource Manager**.

### What It Does & RTOS Engineering Architecture
1. **Zero-Runtime-`malloc` 12-Class Slab Arena (`src/zram_store.c`, `src/zram_lz4.c`):**
   - Pre-allocates and prefaults a single contiguous `mmap(MAP_PRIVATE | MAP_ANON)` arena at startup, carved into 4 KiB backing pages serving **12 fixed size classes** (`128..4096 B`) with an out-of-band `zram_blob_t` descriptor pool and O(1) empty-page return (`used_slots == 0` -> `free_page_head`) for zero inter-class fragmentation.
   - Uses stack-allocated `LZ4_stream_t` (`LZ4_compress_fast_extState` via QNX SDP 8.0 `<lz4/lz4.h>`) and pre-warmed `ZSTD_CCtx`/`ZSTD_DCtx` pools (`<zstd/zstd.h>`) so **`runtime_malloc_calls = 0`** across all reads, writes, discards, CoW breaks, and Zstd compactions (verified across a 50,000-op variable-entropy churn test with `glibc_heap_delta = 0 B` and ASan/UBSan clean).
2. **Mountable `fs-qnx6.so` (`/mnt/zram`), 16 `PTHREAD_PRIO_INHERIT` Stripes & `<100 us` CoW Snapshots:**
   - Exposes `/dev/zram0` (`S_IFREG | 0660`), `/dev/zram0.snap`, and `/dev/zram0.stats` with `IOFUNC_PC_SYNC_IO` + `io_sync`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` scatter-gather `pread`/`pwrite`, `SH_DENYNO` concurrent open sharing, and `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT` CPU core pinning (`--runmask`).
   - Full-page LZ4 + 64-bit zero-page checks execute **unlocked** outside **16 `PTHREAD_PRIO_INHERIT` stripe mutexes** (empirically tuned from `64 -> 16` on QNX 8.0 QEMU to cut `SyncMutexLock` kernel traps 4x during atomic CoW snapshots while staying 4x our 4-thread pool). Direct `/dev/zram0` clients inspect `ctp->info.priority` (`>= --rt-prio-cutoff`), while lazy shared-slot `DCMD_ZRAM_SNAPSHOT` freezes `/dev/zram0.snap` in **`5–37 us`** *(measured on QNX 8.0 QEMU + KVM)*.
3. **Wired Core-Isolated `500 Hz` Robot Flight Recorder (`simulated robot episodes`):**
   - `src/qnx_arm_rt_ctrl.c` wires pages via `mlockall(MCL_CURRENT | MCL_FUTURE)` + stack/buffer prefaulting and pins its zero-I/O Priority-25 `500 Hz` `SCHED_FIFO` loop to **Core 1 (`--rt-core 1`)**, pushing 4 KiB frames via a lock-free SPSC ring buffer to a Core-0 recorder writing to `dev-zram` (`--runmask 0x1`, `0 B` flash writes).
4. **`dev-zram Studio` (`web/`) & Official `claat` Codelab (`docs/codelab-site/`):**
   - React 19 + TypeScript + Vite 6 + Tailwind CSS 4 inspector visualizing A/B RT isolation jitter, zero-malloc slab telemetry, 13-file real-data ratios (with/without zeros + 4 KB `lz4` CLI sanity check), and simulated 6-DOF incident replays.
   - Step-by-step codelab exported via Google `claat`. Written in the official qnx/codelabs format, ready to contribute upstream.

### Live QNX 8.0 Results (`Measured on QNX 8.0 QEMU + KVM`, Commit `789cf3c`)
- **A/B Freedom-From-Interference RT Isolation (`rt_isolation_ab_report.json`):** Over `2,000` cycles (`4.0 s` @ `500 Hz`, Core 1 `mlockall=true` Priority-25), Condition A (`dev-zram` idle) measured `p50=48.18 us / p99=358.42 us / max=683.34 us` with **`0` missed deadlines**, while Condition B (`16,083` Core-0 writes, `9,651` Zstd compactions, `15` CoW snapshots @ `35 us`) measured `p50=101.12 us / p99=1,314.13 us / max=1,726.24 us` with **`0` missed deadlines** and **`runtime_malloc_calls = 0`**.
- **13-File Real-Data Corpus (`real_data_report.json`, `11.51 MB`, `13/13` CRC32 PASS, `0` `malloc` calls):** Overall `liblz4` **`1.82x` with zeros / `1.73x` without zeros** (4 KB `lz4` CLI sanity check: **`1.81x`**) -> `libzstd` **`2.35x` / `2.23x`**. Live QNX `slog2`: `4.57x` LZ4 / **`6.86x` Zstd**; QNX `.kev`+decoded traces: `2.71x` / **`4.45x`**; QNX ELF+`dumper` `.core`: `1.74x`/`1.47x` LZ4 & `2.24x`/`1.88x` Zstd; MIT CAN (`comma2k19`+`OpenDBC`): `1.88x` / **`2.54x`**; Apache-2.0 HF `LeRobot`: `1.87x` / **`2.62x`**; noisy simulated MuJoCo: `1.51x` / `1.59x`; MIT camera PNG/JPEG control: **`1.00x`** (`4096 B` raw cap, confirming compressed video stays `~1.0x`).
- **Mounted `/mnt/zram` QNX6 (`qnx6_mount_verify.txt`):** `3.22 MiB -> 419.37 KiB` compressed (`496.38 KiB` slab used, **`7.86x` / `84.94%` saved**, `runtime_malloc_calls = 0`, `0` `EBUSY`).
- **3-Thread Simulated 6-DOF Arm (`physical_ai_episode_report.json`):** `2,990` frames (`0` missed deadlines, `0` SPSC drops), **`0.24 us` QNX-internal detect->halt**, **`37.0 us` CoW snapshot**, `4.17x` (`0 B` flash writes), `1,500/1,500` `.snap` CRC32 replay + `0.46 MiB` `arm_demo_backup.mp4`.

### Built With (Devpost Tags)
`qnx`, `qnx-sdp-8.0`, `c`, `qcc`, `liblz4`, `zstd`, `fs-qnx6`, `mkqnximage`, `tracelogger`, `traceprinter`, `dumper`, `slog2`, `qemu`, `kvm`, `wsl2`, `mujoco`, `claat`, `react`, `typescript`, `vite`, `tailwindcss`

---

## Evidence of QNX Use Checklist
- [x] **Zero-Malloc QNX 8.0 Resource Manager (`src/dev_zram.c`, `src/zram_store.c`, `src/zram_lz4.c`)**: `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT)`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `<devctl.h>` (`DCMD_ZRAM_SNAPSHOT`), `PTHREAD_PRIO_INHERIT` (16 stripes), `ClockCycles()`, SDK `liblz4` + `libzstd`, and `TraceEvent()`.
- [x] **Wired Core-Pinned `500 Hz` RT Controller & A/B Isolation Harness (`src/qnx_arm_rt_ctrl.c`)**: `mlockall(MCL_CURRENT | MCL_FUTURE)`, `ThreadCtl(_NTO_TCTL_RUNMASK)`, `SCHED_FIFO` Priority 25, `ClockPeriod(250 us)`, `clock_nanosleep(TIMER_ABSTIME)`, `--isolation-bench`.
- [x] **Dual-Architecture `qcc 12.2.0` Build & Live QEMU Captures (`Makefile`, `scripts/`, `examples/real_qnx8_qemu/`)**: `rt_isolation_ab_report.json`, `real_data_report.json`, `qnx6_mount_verify.txt`, `zram_bench_report.json`, `physical_ai_episode_report.json`, `qnx8_kernel_trace_excerpt.txt`.
- [x] **Official `claat` Codelab, Judge Q&A & MIT License**: Root `LICENSE`, `submission/JUDGE_QA_CHEATSHEET.md`, and `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`.
