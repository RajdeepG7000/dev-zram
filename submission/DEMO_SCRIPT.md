# `dev-zram` Demo Video Script — Target Runtime: `2:40` (Strictly Under `2:45` / `3:00`)

> **Compliance & Recording Rules (Verify Before Recording):**
> - **Total Runtime:** **`2:40` (`160 seconds`)** — strictly under `2:45` (and well under the hard `3:00` Devpost cap), with the **final `55 seconds` (`1:45 – 2:40`) dedicated to the live 3D MuJoCo 6-DOF Robot Arm driven by QNX OS 8.0 QEMU + `<1 ms` collision halt, `<100 us` CoW snapshot & replay alongside `dev-zram Studio`**.
> - **Audio Policy:** **ZERO background music** (no copyrighted tracks, no loop ambiguity — crisp voiceover + clean live terminal/3D viewer/browser capture only).
> - **Visual & Trademark Policy:** **ZERO third-party corporate logos or trademarks** — show only our original 6-DOF MuJoCo MJCF arm (`demos/physical_ai_arm/arm_6dof.xml`), WSL2 + QNX 8.0 QEMU terminal, `dev-zram Studio`, and `docs/codelab.html`.

---

## Timing Breakdown (`160s` = `2:40` Total)

| Beat | Timestamp | Duration | Focus |
| :--- | :--- | :--- | :--- |
| **1. Problem & QNX 8.0 Reality** | `0:00 – 0:25` | `25s` | 35% plumbing tax, NHTSA `21V-035` eMMC wear-out, QNX 8.0 zero-paging `.qvmconf` squeeze |
| **2. Build & Mounted `fs-qnx6` (`/mnt/zram`)** | `0:25 – 1:00` | `35s` | Dual-arch `qcc 12.2.0` build + live `devb-loopback` + `mkqnx6fs` + `mount -t qnx6 /dev/lo0 /mnt/zram` |
| **3. Priority-Aware `LZ4`+`libzstd`, CoW & Kernel Trace** | `1:00 – 1:45` | `45s` | RT fast path vs idle Zstd, `<100 us` `/dev/zram0.snap`, `tracelogger` proof & Studio 5-state heatmap |
| **4. Live 3D Physical AI 6-DOF Arm Finale** | `1:45 – 2:40` | **`55s`** | **Live 500 Hz QNX 8.0 QEMU <-> 3D MuJoCo arm, collision halt, `<100 us` snapshot & Studio replay** |

---

## Beat-by-Beat Script

### Beat 1 — `0:00 – 0:25` (`25s`) | Three Verified Industry Problems & `dev-zram`
- **On Screen:**
  - Open `docs/codelab.html` Figure 1 (v2 Architecture Diagram) + QNX 8.0 Storage Comparison Table in `README.md`.
- **Voiceover:**
  > *"QNX's 2026 developer study shows embedded teams lose 35 percent of engineering time rebuilding OS plumbing. Meanwhile, continuous logging burned out soldered eMMC flash in 134,951 recalled vehicles under NHTSA 21V-035, and QNX OS 8.0 discontinued on-demand paging so `procnto` guarantees zero page-fault jitter inside tight `.qvmconf` RAM carve-outs. Because `devb-ram` allocates uncompressed RAM one-to-one and `fs-qcfs` is read-only, we built `dev-zram` — an ephemeral writable compressed POSIX storage Resource Manager for QNX OS 8.0."*

---

### Beat 2 — `0:25 – 1:00` (`35s`) | Dual-Arch `qcc` Build & Mounted Power-Safe `fs-qnx6` (`/mnt/zram`)
- **On Screen:**
  - Terminal in WSL2 (`~/projects/dev-zram`) split with SSH session into live QNX OS 8.0 QEMU (`uname -a` + `pidin -p dev-zram`):
    ```bash
    make test-host && make qnx
    ls -lh build/x86_64/ build/aarch64le/
    ```
  - Right pane (on QNX 8.0 QEMU) shows `devb-loopback` + `mkqnx6fs` + `mount -t qnx6 /dev/lo0 /mnt/zram`, writing `slog2` and `.kev` files into `/mnt/zram`, and running `zramctl status /dev/zram0` concurrently (`cat examples/real_qnx8_qemu/qnx6_mount_verify.txt`).
- **Voiceover:**
  > *"`make qnx` cross-compiles zero-warning QNX 8.0 binaries with `qcc 12.2.0` for both `x86_64` and `aarch64le`. Inside live QNX OS 8.0 on QEMU, `dev-zram` implements `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` scatter-gather I/O, and `SH_DENYNO` sharing — letting us attach `devb-loopback`, format `mkqnx6fs`, and mount QNX's power-safe `fs-qnx6` filesystem directly on `/mnt/zram` with zero flash wear and live `zramctl` inspection."*

---

### Beat 3 — `1:00 – 1:45` (`45s`) | Dual-Tier `LZ4` + `libzstd`, `<100 us` CoW Snapshots & Kernel Trace
- **On Screen:**
  - Terminal displays `zram-bench` output (`examples/real_qnx8_qemu/zram_bench_stdout.txt`) and `qnx8_kernel_trace_excerpt.txt` (`MSG_SENDV` -> `USREVENT` -> `MSG_REPLYV`).
  - Switch to browser showing `dev-zram Studio · QNX SDP 8.0` KPI strip + 256-page 4 KiB Heatmap highlighting cyan (`zero`), emerald (`lz4`), and violet (`zstd`) compacted pages.
- **Voiceover:**
  > *"Using `ctp->info.priority`, real-time QNX callers at priority 15 and above always take a microsecond zero-dedup and LZ4 fast path protected by 64 `PTHREAD_PRIO_INHERIT` lock stripes, while a priority-8 idle thread compacts cold pages with QNX SDP 8.0's native `libzstd`. Across six embedded profiles including a 500-hertz robotics stream, dual-tier compaction reaches `4.50x` compression and `77.19%` RAM saved with 100 percent CRC32 integrity, `34`-microsecond Copy-on-Write snapshots on `/dev/zram0.snap`, and priority-tagged IPC verified by `tracelogger` and `traceprinter`."*

---

### Beat 4 — `1:45 – 2:40` (`55s` Finale) | Live 3D MuJoCo 6-Axis Robot Arm + `<100 us` Black-Box Replay
- **On Screen:**
  - Side-by-side view:
    - **Left:** Live 60 FPS **3D MuJoCo 6-DOF Robot Arm** (`./demos/physical_ai_arm/run_physical_ai_demo.sh`) smoothly tracking a figure-8 / pick-and-place trajectory driven at **`500 Hz` (`2 ms`)** by `qnx-arm-rt-ctrl` (Priority-25 `SCHED_FIFO`) inside QNX OS 8.0 QEMU.
    - **Right:** `dev-zram Studio` **Physical AI Incident Snapshot & Trajectory Replay** panel + QNX controller console.
  - At `~2:03`: Trigger external obstacle collision! Arm halts immediately (`<1 ms`), console logs `DCMD_ZRAM_SNAPSHOT` (`<100 us`, `0 B` flash writes), and MuJoCo + `dev-zram Studio`'s interactive 6-DOF Replay Scrubber replay the frozen 3-second pre-collision trajectory straight from `/dev/zram0.snap`!
  - Final 6 seconds (`2:34 – 2:40`): Flash offline `docs/codelab.html` copy-code button + MIT GitHub repo root.
- **Voiceover:**
  > *"Finally, watch `dev-zram` power a Physical AI black-box flight recorder. On the left, a 3D six-axis robot arm in MuJoCo is driven closed-loop at 500 hertz over TCP by our Priority-25 `SCHED_FIFO` controller inside QNX 8.0 QEMU, streaming every 2-millisecond telemetry frame into `dev-zram` with zero flash writes. Now we inject a `110` newton-meter obstacle collision at `t = 4.0` seconds: QNX maintains zero missed deadlines, halts the arm via active damping in `393.55` microseconds, and fires `DCMD_ZRAM_SNAPSHOT`, freezing `1,500` pre-collision frames in `76` microseconds at `4.73x` compression! Both the 3D viewer and `dev-zram Studio`'s trajectory scrubber immediately replay the immutable incident from `/dev/zram0.snap` with byte-exact CRC32 verification — backed by our eight-module offline codelab under the MIT license."*
