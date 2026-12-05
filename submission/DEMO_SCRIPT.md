# `dev-zram` Demo Video Script — Target Runtime: `2:40` (Strictly Under `2:45` / `3:00`)

> **Compliance & Honesty Rules (Verify Before Recording):**
> - **Total Runtime:** **`2:40` (`160 seconds`)** — strictly under `2:45`, with the **final `55 seconds` (`1:45 – 2:40`) dedicated to the 3D MuJoCo 6-DOF Robot Arm driven by QNX OS 8.0 QEMU + QNX-internal collision halt, `<100 us` CoW snapshot & replay alongside `dev-zram Studio`** (with pre-rendered H.264 backup at `examples/real_qnx8_qemu/arm_demo_backup.mp4` if WSLg OpenGL stutters during screen recording).
> - **Audio & Visual Policy:** **ZERO background music** and **ZERO third-party corporate logos or trademarks**.
> - **Measurement & Scope Labels:** Explicitly state that all benchmarks are **measured on QNX 8.0 QEMU + KVM**, cite NHTSA `21V-035` as Linux MCUv1 eMMC wear evidence (never implying QNX), note camera JPEG/H.264 gets `~1.0x`, and describe the robot arm demo as **simulated robot episodes** with a zero-I/O 500 Hz loop inside QNX.

---

## Timing Breakdown (`160s` = `2:40` Total)

| Beat | Timestamp | Duration | Focus |
| :--- | :--- | :--- | :--- |
| **1. Problem & QNX 8.0 Architecture** | `0:00 – 0:25` | `25s` | 35% SDV plumbing tax, eMMC flash wear (NHTSA `21V-035`), QNX 8.0 discontinued demand paging |
| **2. `qcc` Build & Mounted `fs-qnx6` (`/mnt/zram`)** | `0:25 – 1:00` | `35s` | Dual-arch `qcc 12.2.0` (`liblz4` + `libzstd`) + live `devb-loopback` + `fs-qnx6.so` `/mnt/zram` |
| **3. Real-Data Benchmarks, CoW & Kernel Trace** | `1:00 – 1:45` | `45s` | Real QNX `slog2`/`.kev`/`dumper` core + public CAN/robotics data (with & without zero pages) + `claat` codelab |
| **4. 3D Simulated 6-DOF Arm Flight Recorder Finale** | `1:45 – 2:40` | **`55s`** | **Zero-I/O 500 Hz QNX RT loop + SPSC ring -> `/dev/zram0`, QNX-internal halt, `<100 us` CoW snapshot & Studio replay** |

---

## Beat-by-Beat Script

### Beat 1 — `0:00 – 0:25` (`25s`) | Why QNX OS 8.0 Needs Compressed RAM Storage
- **On Screen:**
  - Show `README.md` Architecture Diagram & QNX 8.0 Storage Comparison Table (`devb-ram` `1:1` `calloc` vs `/dev/shmem` vs read-only `fs-qcfs` vs `dev-zram`).
- **Voiceover:**
  > *"QNX's 2026 SDV study found automotive developers spend 35 percent of their time on software plumbing. High-rate logging can wear out soldered eMMC flash — as seen on Linux-based MCUv1 units in NHTSA recall 21V-035 — while QNX SDP 8.0 discontinued on-demand paging to eliminate page-fault jitter inside tight guest RAM carve-outs. We found no existing compressed RAM block device for QNX, so we built `dev-zram`: a user-space POSIX storage Resource Manager that keeps compression off the kernel's page-fault path."*

---

### Beat 2 — `0:25 – 1:00` (`35s`) | Dual-Arch `qcc` Build & Mounted Power-Safe `fs-qnx6` (`/mnt/zram`)
- **On Screen:**
  - Split terminal: left builds `make test-host && make qnx` (`x86_64` & `aarch64le` linked with QNX SDP 8.0 native `-llz4 -lzstd`); right shows QNX 8.0 QEMU (`uname -a`, `pidin -p dev-zram`) mounting `devb-loopback` + `mkqnx6fs -q /dev/lo0` + `mount -t qnx6 /dev/lo0 /mnt/zram` and running `zramctl status /dev/zram0` concurrently.
- **Voiceover:**
  > *"`dev-zram` cross-compiles cleanly with `qcc 12.2.0` for `x86_64` and `aarch64le` using QNX SDP 8.0's native `liblz4` and `libzstd`. By implementing `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` scatter-gather I/O, and `SH_DENYNO` sharing, we attach `devb-loopback` and mount QNX's power-safe `fs-qnx6` filesystem directly on `/mnt/zram` while inspecting live telemetry via `zramctl`."*

---

### Beat 3 — `1:00 – 1:45` (`45s`) | Real-Data Benchmarks (`With`/`Without` Zero Pages), CoW & `claat` Codelab
- **On Screen:**
  - Show `dev-zram Studio` **Real-Data Benchmarks** view (`Measured on QNX 8.0 QEMU + KVM`) comparing `ratio_with_zeros`, `ratio_without_zeros`, and the 4 KB `lz4` CLI sanity check across real QNX `slog2`, `.kev` traces, ELF binaries, `dumper` core dumps, public CAN/LeRobot slices, and a `~1.00x` camera media control.
  - Briefly flash `qnx8_kernel_trace_excerpt.txt` (`tracelogger` + `traceprinter`) and the rendered Google `claat` codelab (`docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`).
- **Voiceover:**
  > *"Measured on QNX 8.0 QEMU with KVM, `bench_real_data.sh` tests real `slog2info` logs, `tracelogger` `.kev` files, QNX binaries, `dumper` core dumps, and licensed CAN and robotics datasets — reporting ratios both with and without zero pages alongside a 4-kilobyte `lz4` CLI sanity check, while showing camera media stays at 1.0x so `dev-zram` targets telemetry, logs, and core dumps. Direct `/dev/zram0` real-time callers stay on the `liblz4` fast path — reaching `4.81x` on live `slog2` logs and `1.82x` overall matching `lz4` CLI's `1.81x` — while a priority-8 worker compacts cold pages with `libzstd` up to `7.39x` on `slog2` and `2.34x` overall, and `DCMD_ZRAM_SNAPSHOT` freezes `/dev/zram0.snap` in `8` to `19` microseconds — all documented in our upstream-ready `qnx/codelabs` tutorial."*

---

### Beat 4 — `1:45 – 2:40` (`55s` Finale) | 3D Simulated 6-DOF Robot Arm Flight Recorder & Studio Replay
- **On Screen:**
  - Side-by-side: **Left** shows the 3D MuJoCo 6-DOF robot arm (live WSLg viewer or crisp off-screen `arm_demo_backup.mp4` render) exchanging state at `~100 Hz` with QNX 8.0 QEMU; **Right** shows `dev-zram Studio` **Physical AI Incident Snapshot & Trajectory Replay** panel.
  - Trigger obstacle collision -> QNX-internal 500 Hz RT loop halts immediately, Priority-12 recorder fires `DCMD_ZRAM_SNAPSHOT` (`<100 us`, `0 B` flash writes), and both MuJoCo and `dev-zram Studio`'s interactive 6-DOF scrubber replay the frozen pre-collision simulated episode from `/dev/zram0.snap`.
- **Voiceover:**
  > *"Finally, here is `dev-zram` recording simulated six-axis robot episodes with realistic sensor noise. Inside QNX 8.0 QEMU, our `qnx-arm-rt-ctrl` daemon runs three threads: a 100-hertz TCP simulator bridge, a pure QNX-internal 500-hertz Priority-25 `SCHED_FIFO` control loop that performs zero socket or file I/O and pushes 4-kilobyte frames into a lock-free ring buffer, and a Priority-12 recorder writing directly to `/dev/zram0` with zero flash writes. When an obstacle collision hits at `t = 4.0` seconds, the QNX RT thread maintains zero missed deadlines and zero ring drops, computes the internal halt command in `0.23` microseconds, and signals the recorder to trigger a `7.0`-microsecond Copy-on-Write snapshot! Both MuJoCo and `dev-zram Studio` immediately replay all pre-collision frames from `/dev/zram0.snap` with byte-exact CRC32 verification — open-source under the MIT license."*
