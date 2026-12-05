# Devpost Submission Pack — `dev-zram` (QNX Global Hackathon 2026)

## Project Name
`dev-zram`

## Tagline (Elevator Pitch)
Priority-aware compressed RAM Resource Manager (`/dev/zram0`), mountable power-safe `fs-qnx6` filesystem (`/mnt/zram`), `<100 us` Copy-on-Write black-box snapshot engine (`/dev/zram0.snap`), and 500 Hz Physical AI 6-Axis Robot Arm flight recorder for QNX OS 8.0.

## Target Tracks & Prizes
- **Main Hackathon Entry:** QNX OS 8.0 Systems, Automotive & Physical AI / Robotics Infrastructure
- **Bonus Prize ($3,500):** Best Codelab / Tutorial (`docs/CODELAB.md` & self-contained offline `docs/codelab.html`)

---

## Full Project Story (Copy-Paste into Devpost)

### Inspiration
Three real-world engineering facts inspired **`dev-zram`**:

1. **35% Engineering Time Lost to OS Plumbing (*QNX Under the Hood 2026* Study):** Embedded and automotive engineering teams report spending **35% of their time** rebuilding missing foundational OS "software plumbing" instead of core control and AI features.
2. **Automotive eMMC Flash Burnout (NHTSA Recall `21V-035` — `134,951` Vehicles):** Continuous diagnostic logging (`slog2`, telemetry frames, anomaly dumps) wore out soldered `8 GB` automotive eMMC flash chips in the field, disabling safety-critical rearview backup cameras and defrosters.
3. **Single-Chip AI Cockpits (`QNX Hypervisor 8.0` + AI/Android) & Physical AI under Deterministic Memory Rules:** Static `.qvmconf` guest RAM carve-outs squeeze QNX's physical DRAM ceiling, while **QNX SDP 8.0 officially discontinued On-Demand Paging / Anonymous Swap** so `procnto` guarantees zero page-fault scheduling jitter.

When we looked at QNX OS 8.0's built-in storage options for high-rate runtime telemetry, a clear gap stood out: `devb-ram` / `io-blk ramdisk=` mounts `fs-qnx6` and caps size, **but pre-allocates 100% uncompressed `1:1` physical DRAM upfront (`calloc`)**; `/dev/shmem` is flat and uncompressed without per-mount physical RAM quotas; and `fs-qcfs`, `fs-squash`, and `devb-cnd` are strictly **read-only**. We built **`dev-zram`** — an MMU-isolated, user-space **ephemeral writable compressed POSIX block/storage Resource Manager** (never anonymous process swap!) that achieves `3x–5x` RAM storage density completely off `procnto`'s page-fault path, with **`0` flash wear**.

### What It Does
`dev-zram` delivers a complete compressed RAM storage, power-safe filesystem, and Physical AI black-box snapshot stack for **QNX OS 8.0**:

1. **Mountable QNX Power-Safe Filesystem (`/mnt/zram` via `devb-loopback` + `fs-qnx6.so`):**
   - Exposes `/dev/zram0` as a multi-threaded QNX 8.0 Resource Manager (`ChannelCreate`, `dispatch_create_channel`, `resmgr_attach`, `thread_pool_create`) supporting `IOFUNC_PC_SYNC_IO`, `io_sync`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` stateless `pread`/`pwrite`, and `SH_DENYNO` concurrent access — mounting QNX's transactional **`fs-qnx6.so`** filesystem directly at `/mnt/zram` while `zramctl` and `/dev/zram0.stats` run live without `EBUSY`.
2. **Priority-Aware Dual-Tier Compression (`LZ4` + Idle `libzstd`) & `<100 us` CoW Snapshots:**
   - **Priority-Aware Fast Path (`ctp->info.priority >= 15`):** Real-time QNX callers always take the deterministic microsecond fast path (`64-bit Zero Dedup -> C11 LZ4 -> 4096 B Raw Cap`), protected by 64 `PTHREAD_PRIO_INHERIT` lock stripes and a hard `--mem-limit` (`ENOSPC`) ceiling.
   - **Idle Background `libzstd` Compactor (`--bg-zstd`):** A Priority-8 housekeeping thread recompresses cold LZ4 pages using QNX SDP 8.0's native `libzstd` (`ZSTD_compress` level 3, `ZRAM_PAGE_ZSTD`) outside the critical path.
   - **Sub-100 us Zero-Copy Incident Snapshots (`DCMD_ZRAM_SNAPSHOT` + `/dev/zram0.snap`):** Reference-counted 4 KiB page slots freeze the entire device in **`<100 microseconds`** with zero payload copying, exposing an immutable `/dev/zram0.snap` view while live `/dev/zram0` splits mutated pages via Copy-on-Write (`snapshot_cow_faults`).
3. **Live Physical AI 6-Axis Robot Arm Flight Recorder (`src/qnx_arm_rt_ctrl.c` + `demos/physical_ai_arm/`):**
   - A **`500 Hz` (`2 ms`) Priority-25 `SCHED_FIFO` controller** running inside QNX OS 8.0 QEMU drives a 3D **6-DOF articulated robot arm in MuJoCo** (60 FPS WSLg viewer + deterministic `--headless-verify` + optional ROS 2 `JointState` telemetry) over `TCP_NODELAY`, streaming black-box trajectory frames into `dev-zram` with **`0` bytes of flash writes**.
   - Upon obstacle collision, QNX halts the arm via active damping in **`<1 ms`**, fires `DCMD_ZRAM_SNAPSHOT` in **`<100 us`**, and streams the frozen pre-collision 3-second (`1,500`-frame) trajectory straight from `/dev/zram0.snap` with 100% CRC32 verification.
4. **Interactive `dev-zram Studio` (`web/`) & Step-by-Step Codelab (`docs/`):**
   - **React 19 + TypeScript + Vite 6 + Tailwind CSS 4** dashboard featuring a 5-state 256-page heatmap (`zero`, `lz4`, `zstd`, `raw`, `free`), 6-profile `MsgSend` latency charts, an ECU DRAM calculator, and an interactive **6-DOF Physical AI Trajectory Replay Scrubber**.
   - Paired with an 8-module hands-on tutorial (`docs/CODELAB.md` & offline `docs/codelab.html` with embedded vector SVG and `file://` clipboard fallback).

### How We Built It & QNX 8.0 Engineering Challenges Solved
- **Solving the 4 `devb-loopback` + `fs-qnx6.so` Contracts:** To make `mkqnx6fs` and `io-blk.so` mount `/dev/zram0` cleanly, we implemented `IOFUNC_PC_SYNC_IO` + `io_sync` (so `setupfd()` `fsync()` succeeds), avoided the `S_IFBLK` `st_size >> 9 == 0` sector trap by advertising `S_IFREG | 0660` with logical `st_blocks = disksize_bytes / 512` + `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`), supported 512-byte sector-0 `_IO_XTYPE_OFFSET` boot probes + multi-IOV scatter-gather `resmgr_msgread`/`resmgr_msgwrite` loops (`512 KiB+`), and enabled `SH_DENYNO` concurrent opens.
- **Zero Priority Inversion During Background Zstd Compaction:** By reading `ctp->info.priority` on every `io_write`, high-priority RT threads bypass Zstd completely while the Priority-8 compactor runs `ZSTD_compress()` with the stripe lock *dropped* and re-acquires the `PTHREAD_PRIO_INHERIT` stripe mutex only for an O(1) swap, which it skips if an RT write replaced the page in the meantime.
- **Deterministic WSL2 + QNX SDP 8.0 Automation:** Handled `qnxsdp-env.sh`'s `set +u` requirement and `QNX_HOST` environment variable collision (`TARGET_HOST=127.0.0.1`), dual-arch `qcc 12.2.0` (`x86_64` & `aarch64le`) `-Wall -Wextra -Werror` builds, and lock-free `/system/bin/tracelogger` `.kev` trace verification.

### Accomplishments That We're Proud Of
- **Mounted Power-Safe `fs-qnx6.so` at `/mnt/zram` (`7.91x` Compression, `87.22%` RAM Saved):** Verified live on QNX OS 8.0 (`x86_64` QEMU) via `devb-loopback` + `mkqnx6fs` + `mount -t qnx6 /dev/lo0 /mnt/zram`, writing multi-MB `slog2`, ELF, and ring-buffer files (`3,366,912 B` -> `425,485 B`) with CRC32 `cksum` verification and zero `EBUSY` during concurrent `zramctl status` inspection.
- **Dual-Tier `LZ4` + `libzstd` Compaction (`4.50x`, `77.19%` Saved) & `34 us` CoW Snapshots:** Across all 6 embedded profiles (`zero_bss`, `can_telemetry`, `qnx_slog2`, `elf_binary`, `random_entropy`, `robot_episode`), Priority-8 `libzstd` background compaction (`896` Zstd pages, `944` compactions) lifted overall compression to **`4.50x`**, while `DCMD_ZRAM_SNAPSHOT` froze `/dev/zram0.snap` in **`34 us`** (`62 us` via `zramctl snapshot` CLI) with 100% CoW immutability.
- **Live 500 Hz Physical AI 6-Axis Robot Arm Flight Recorder (`0` Missed Deadlines, `393.55 us` Halt, `76.0 us` Snapshot, `0 B` Flash):** Over `3,000` frames (`6.0 s`, `ClockPeriod(250 us)` + `TIMER_ABSTIME` `2.000 ms` period at `SCHED_FIFO` Priority 25), QNX maintained **`0` deadline misses** (`p50=351.3 us`, `p99=514.85 us` wakeup jitter), halted the 6-DOF MuJoCo arm in **`393.55 us`** (`< 1 ms`) on a `110.18 N*m` collision at `t = 4.0 s`, froze `1,500` pre-collision frames in **`76.0 us`** (`4.73x` episode compression, `8,388,608 B -> 1,774,820 B`, **`0` flash writes**), and verified `1,500 / 1,500` replayed frames from `/dev/zram0.snap` by IEEE CRC32.

### What's Next for `dev-zram`
- Hardware deployment benchmarks on **Raspberry Pi 5 (`aarch64le`)** connected to physical CAN-FD and EtherCAT actuators.
- Optional AES-XTS per-page encryption before raw fallback for tamper-evident automotive black-box incident snapshots.

---

## Built With (Devpost Tags)
`qnx`, `qnx-sdp-8.0`, `c`, `qcc`, `fs-qnx6`, `zstd`, `lz4`, `mkqnximage`, `tracelogger`, `traceprinter`, `qemu`, `kvm`, `wsl2`, `mujoco`, `robotics`, `physical-ai`, `react`, `typescript`, `vite`, `tailwindcss`

---

## Evidence of QNX Use Checklist
- [x] **Native QNX 8.0 Resource Manager (`src/dev_zram.c`, `include/zram_protocol.h`, `src/zram_store.c`)**: `#ifdef __QNX__`, `ChannelCreate()`, `dispatch_create_channel()`, `resmgr_attach()`, `thread_pool_create()`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET`, `<devctl.h>` (`DCMD_ZRAM_SNAPSHOT`), `ctp->info.priority`, `PTHREAD_PRIO_INHERIT`, QNX SDP 8.0 `libzstd`, and `TraceEvent()`.
- [x] **QNX 8.0 Real-Time 500 Hz Robot Controller (`src/qnx_arm_rt_ctrl.c`)**: Priority-25 `SCHED_FIFO` control loop, `<1 ms` collision halt, `<100 us` `DCMD_ZRAM_SNAPSHOT`, and `/dev/zram0.snap` trajectory replay.
- [x] **Dual-Architecture QNX SDP 8.0 Cross-Build (`Makefile`)**: Zero-warning `qcc 12.2.0` builds for `gcc_ntox86_64` and `gcc_ntoaarch64le` (`dev-zram`, `zramctl`, `zram-bench`, `qnx-arm-rt-ctrl`).
- [x] **Live Mounted `fs-qnx6.so` & Kernel Trace Captures (`scripts/`, `examples/real_qnx8_qemu/`)**: Real `devb-loopback` + `mkqnx6fs` + `mount -t qnx6 /dev/lo0 /mnt/zram` (`qnx6_mount_verify.txt`), `zram_bench_report.json`, `physical_ai_episode_report.json`, `uname_pidin.txt`, `zram0_stats.txt`, `zramctl_status.txt`, and `qnx8_kernel_trace_excerpt.txt`.
- [x] **Open-Source MIT Repo & Offline Codelab**: Root `LICENSE` (MIT) + `docs/CODELAB.md` & `docs/codelab.html`.
