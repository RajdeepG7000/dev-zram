# Devpost Submission Pack — `dev-zram` (QNX Global Hackathon 2026)

## Project Name
`dev-zram`

## Tagline (Elevator Pitch)
A user-space compressed RAM POSIX block/storage Resource Manager (`/dev/zram0`), mountable power-safe `fs-qnx6` filesystem (`/mnt/zram`), and `<100 us` Copy-on-Write flight-recorder snapshot engine (`/dev/zram0.snap`) for QNX OS 8.0.

## Target Tracks & Bonus Prizes
- **Primary Track:** Low-Level Software
- **Bonus Prize ($3,500):** Best Use of QNX-Specific Technologies
- **Bonus Prize ($3,500):** Best Codelab / Tutorial (`docs/codelab/dev-zram-compressed-ram-resmgr.md` & `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html` — *Written in the official qnx/codelabs format, ready to contribute upstream.*)
- *(Overall Contender: Grand Prize)*

---

## Full Project Story (Copy-Paste into Devpost)

### Inspiration
We found no existing compressed RAM block device for QNX. Three documented engineering realities motivated us to build **`dev-zram`** for **QNX OS 8.0**:

1. **35% Developer Time Spent on "Software Plumbing":** QNX's [*2026 Under the Hood: SDV Developer Report*](https://qnx.software/en/press-release/2026/qnx-research-finds-automotive-developers-spend-more-than-a-third-of-their-time-on-software-plumbing) found that automotive developers spend an average of **35% of their effort** on foundational software integration work below the application layer rather than building differentiating features.
2. **Automotive eMMC Flash Endurance Limits ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` Vehicles):** Continuous diagnostic logging and caching wore out soldered `8 GB` eMMC NAND flash chips on 2012–2018 Tesla Model S/X MCUv1 units *(note: Tesla MCUv1 ran **Linux**, not QNX — cited strictly as real-world evidence of automotive eMMC flash wear knocking out rearview cameras and defrosters)*.
3. **Tight RAM Carve-Outs & Discontinued Demand Paging in QNX OS 8.0:** Hypervisor cockpit partitions (`.qvmconf`) and robotics controllers operate under fixed physical DRAM budgets, and [**QNX SDP 8.0 officially discontinued On-Demand Paging**](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) to eliminate page-fault scheduling jitter.

Existing QNX 8.0 RAM/compressed drivers leave a clear gap for runtime telemetry: `devb-ram` / `io-blk ramdisk=` mounts `fs-qnx6` and caps size, **but allocates 100% uncompressed `1:1` physical DRAM upfront (`calloc`)**; `/dev/shmem` is flat and uncompressed without per-mount physical RAM quotas; and `fs-qcfs`, `fs-squash`, and `devb-cnd` are strictly **read-only**. We built **`dev-zram`** — a user-space approach that keeps compression off the kernel's page-fault path as an **ephemeral writable compressed POSIX block/storage Resource Manager** (never process VM anonymous swap!).

### What It Does
1. **Multi-Threaded QNX 8.0 Resource Manager & Mountable `fs-qnx6.so` (`/mnt/zram`):**
   - Exposes `/dev/zram0` (`S_IFREG | 0660`), `/dev/zram0.snap` (`S_IFREG | 0444`), and `/dev/zram0.stats` (`S_IFREG | 0444`) via `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, and `thread_pool_create()`.
   - Implements `IOFUNC_PC_SYNC_IO` + `io_sync`, `<sys/dcmd_cam.h>` `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` scatter-gather `pread`/`pwrite`, and `SH_DENYNO` concurrent open sharing so **`devb-loopback` + `mkqnx6fs` + `fs-qnx6.so`** mount cleanly at `/mnt/zram` while `zramctl` queries live stats without `EBUSY`.
2. **SDK `liblz4` Fast Path, Idle `libzstd` Compaction & `<100 us` CoW Snapshots:**
   - Uses **QNX SDP 8.0 native `liblz4` (`<lz4/lz4.h>`, `-llz4`)** + 64-bit zero-page deduplication (`0 B` heap allocated) + raw `4096 B` fallback (`>= 4032 B` so already-compressed JPEG/PNG/H.264 media stays `1.00x` with zero expansion), protected by 16 `PTHREAD_PRIO_INHERIT` lock stripes (`ZRAM_NUM_LOCK_STRIPES = 16U`) and a hard `--mem-limit` (`ENOSPC`) cap.
   - For **direct `/dev/zram0` clients**, inspects `ctp->info.priority` (`>= --rt-prio-cutoff`) to keep real-time writers on the fast path while a Priority-8 background thread (`--bg-zstd`) compacts cold LZ4 pages with **QNX SDP 8.0 native `libzstd` (`<zstd/zstd.h>`, `-lzstd`)** with the stripe mutex dropped. *(Writes through `/mnt/zram` reflect `devb-loopback` worker thread priorities.)*
   - Lazy shared-slot Copy-on-Write (`ZRAM_SLOT_BLOB_SHARED`) powers **`DCMD_ZRAM_SNAPSHOT`**, freezing `/dev/zram0.snap` in **`7.0–19 us`** *(measured on QNX 8.0 QEMU + KVM via `ClockCycles()`)* with zero payload byte copying.
3. **3-Thread QNX-Internal Robot Arm Flight Recorder (`simulated robot episodes`):**
   - `src/qnx_arm_rt_ctrl.c` separates a `SCHED_OTHER` Priority-10 `100 Hz` TCP MuJoCo plant bridge, a **Priority-25 `500 Hz` `SCHED_FIFO` QNX control loop (`ClockPeriod(250 us)`, `TIMER_ABSTIME`) that performs zero socket/file I/O** and pushes 4 KiB frames into a lock-free SPSC ring buffer, and a Priority-12 recorder thread writing to `/dev/zram0` (`0 B` flash writes) and triggering `DCMD_ZRAM_SNAPSHOT` on collision for CRC32-verified `/dev/zram0.snap` replay.
4. **`dev-zram Studio` (`web/`) & Official `claat` Codelab (`docs/codelab-site/`):**
   - React 19 + TypeScript + Vite 6 + Tailwind CSS 4 inspector visualizing real-data ratios (with and without zero pages + 4 KB `lz4` CLI sanity check), 5-state 4 KiB page heatmaps, and simulated 6-DOF incident replays.
   - Step-by-step codelab (`docs/codelab/dev-zram-compressed-ram-resmgr.md` exported via Google `claat`). Written in the official qnx/codelabs format, ready to contribute upstream.

### Real-Data Benchmark & QNX 8.0 Verification Results (`Measured on QNX 8.0 QEMU + KVM`)
- **13-File Real-Data Corpus & 4 KB `lz4` CLI Sanity Check (`11.38 MB`, `13/13` CRC32 Verified, `Measured on QNX 8.0 QEMU + KVM`):**
  - **Overall Corpus (`11,383,748 B` total / `10,785,732 B` non-zero):** `liblz4` **`1.82x` with zeros / `1.72x` without zeros** (matching host 4 KB `lz4` CLI sanity check **`1.81x`** within `0.01x`!) -> `libzstd` (L3) **`2.34x` with zeros / `2.22x` without zeros**.
  - **Real QNX 8.0 VM `slog2info` (`real_qnx_slog2.txt`, QNX SDP 8.0 Runtime):** `4.81x` `liblz4` (`4.72x` CLI) / **`7.39x` `libzstd`** (`0` zero pages, `81.77 MB/s` read, `p50=28.20 us`).
  - **Real QNX 8.0 VM `tracelogger` & `traceprinter` (`1.83 MB`, QNX SDP 8.0 Runtime):** `2.72x` `liblz4` (`2.69x` CLI) / **`4.48x` `libzstd`** (`0` zero pages; decoded text reaches `4.95x` Zstd, raw `.kev` reaches `3.36x` Zstd).
  - **Real QNX 8.0 ELF Binaries & `dumper` Crash Core (`3.78 MB` total / `3.18 MB` non-zero, QNX SDP 8.0):** `1.74x` with zeros / `1.47x` without zeros (`liblz4`, CLI `1.73x`) -> **`2.24x` / `1.88x` (`libzstd`)** (`qnx8_process_dump.core`: `2.68x` with zeros / `1.93x` without zeros).
  - **Public Automotive CAN (`comma2k19` + `OpenDBC`, MIT) & Robotics (`HF LeRobot SO-100`, Apache-2.0):** CAN achieves `1.88x` `liblz4` (`1.87x` CLI) / **`2.54x` `libzstd`**; LeRobot 6-DOF achieves `1.87x` `liblz4` (`1.86x` CLI) / **`2.62x` `libzstd`** (`0` zero pages).
  - **Simulated MuJoCo 6-DOF w/ Sensor Noise (MIT) & Camera Media Control (`comma2k19` PNG+JPEG, MIT):** Noisy raw episode achieves `1.51x` `liblz4` / `1.59x` `libzstd`; already-compressed camera media stays at **`1.00x`** (`140 / 143` pages capped raw with zero bloat — confirming `dev-zram` targets telemetry, logs, traces, binaries, and core dumps rather than compressed video).
- **Mounted Power-Safe `fs-qnx6.so` at `/mnt/zram` (`Measured on QNX 8.0 QEMU + KVM`):** `3,366,912 B -> 339,150 B` (**`9.93x` with zeros / `89.79%` RAM saved**), verified with `cksum` CRC32 and concurrent `SH_DENYNO` `zramctl status` (`0` `EBUSY`).
- **3-Thread Simulated 6-DOF Robot Arm Flight Recorder (`Measured on QNX 8.0 QEMU + KVM`):** `500 Hz` QNX-internal `SCHED_FIFO` Priority-25 loop (`3,002` frames, **`0` missed deadlines**, **`0` SPSC ring drops**, `p50=959.8 us` / `p99=1,187.26 us` KVM wakeup jitter), **`0.23 us` QNX-internal collision detect-to-halt-command latency**, **`7.0 us` `DCMD_ZRAM_SNAPSHOT` CoW freeze**, `4.40x` framed episode compression (`0 B` flash writes), `1,500 / 1,500` CRC32-verified `.snap` replay, and crisp `0.46 MiB` off-screen H.264 render (`arm_demo_backup.mp4`).

### Built With (Devpost Tags)
`qnx`, `qnx-sdp-8.0`, `c`, `qcc`, `liblz4`, `zstd`, `fs-qnx6`, `mkqnximage`, `tracelogger`, `traceprinter`, `dumper`, `slog2`, `qemu`, `kvm`, `wsl2`, `mujoco`, `claat`, `react`, `typescript`, `vite`, `tailwindcss`

---

## Evidence of QNX Use Checklist
- [x] **Native QNX 8.0 Resource Manager (`src/dev_zram.c`, `include/zram_protocol.h`, `src/zram_store.c`, `src/zram_lz4.c`)**: `#ifdef __QNX__`, `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `thread_pool_create()`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `<devctl.h>` (`DCMD_ZRAM_SNAPSHOT`), `ctp->info.priority`, `PTHREAD_PRIO_INHERIT`, QNX SDP 8.0 native `liblz4` & `libzstd`, and `TraceEvent()`.
- [x] **3-Thread QNX 8.0 `500 Hz` Internal RT Controller (`src/qnx_arm_rt_ctrl.c`)**: `SCHED_FIFO` Priority 25, `ClockPeriod(250 us)`, `clock_nanosleep(TIMER_ABSTIME)`, lock-free SPSC ring buffer (zero I/O on RT thread), QNX-internal collision halt, and `/dev/zram0.snap` replay.
- [x] **Dual-Architecture QNX SDP 8.0 Cross-Build (`Makefile`)**: Zero-warning `qcc 12.2.0` (`-Vgcc_ntox86_64` & `-Vgcc_ntoaarch64le`) builds linked with `-llz4 -lzstd`.
- [x] **Real QNX 8.0 Data & Public Dataset Benchmarks (`scripts/bench_real_data.sh`, `examples/real_qnx8_qemu/`)**: Live `slog2info`, raw `.kev` + decoded `traceprinter` traces, QNX 8.0 binaries, `dumper` crash core dumps, license-verified public robotics/CAN datasets, 4 KB `lz4` CLI sanity check, and mounted `fs-qnx6.so` `/mnt/zram` verification.
- [x] **Official `claat` Codelab & MIT License**: Root `LICENSE` (MIT) + `docs/codelab/dev-zram-compressed-ram-resmgr.md` & `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`.
