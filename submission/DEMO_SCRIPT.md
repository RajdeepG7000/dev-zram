# `dev-zram` Demo Video Script — Target Runtime: `2:40` (Strictly Under `2:45` / `3:00`)

> **Compliance & Honesty Rules (Verify Before Recording):**
> - **Total Runtime:** **`2:40` (`160 seconds`)** — strictly under `2:45`, with the **final `55 seconds` (`1:45 – 2:40`) dedicated to the 3D MuJoCo 6-DOF Robot Arm driven by QNX OS 8.0 QEMU + A/B RT isolation proof, QNX-internal collision halt, `<100 us` CoW snapshot & replay alongside `dev-zram Studio`** (`examples/real_qnx8_qemu/arm_demo_backup.mp4` ready as crisp 720p30 backup).
> - **Audio & Visual Policy:** **ZERO background music** and **ZERO third-party corporate logos or trademarks**.
> - **Measurement & Scope Labels:** State explicitly that all benchmarks are **measured on QNX 8.0 QEMU + KVM**, contrast MMU swap jitter vs. opt-in user-space storage, cite NHTSA `21V-035` as Linux MCUv1 eMMC wear evidence (never implying QNX), note camera media gets `1.00x`, and describe the robot arm demo as **simulated robot episodes**.

---

## Timing Breakdown (`160s` = `2:40` Total)

| Beat | Timestamp | Duration | Focus |
| :--- | :--- | :--- | :--- |
| **1. RTOS Reality & Why Opt-In Storage** | `0:00 – 0:25` | `25s` | Why QNX 8.0 rejects MMU swap faults; 35% plumbing study, eMMC wear (`21V-035`) & zero-malloc `dev-zram` |
| **2. Zero-Malloc Slab & Mounted `fs-qnx6`** | `0:25 – 1:00` | `35s` | 50k churn (`0` `malloc` calls), dual-arch `qcc 12.2.0` & live `devb-loopback` + `fs-qnx6.so` `/mnt/zram` |
| **3. Real-Data Corpus, A/B RT Isolation & Codelab** | `1:00 – 1:45` | `45s` | 13-file real corpus (with/without zeros + 4K `lz4` CLI), Core-0 vs Core-1 A/B jitter (`0` misses) & `claat` codelab |
| **4. 3D Simulated 6-DOF Arm Finale** | `1:45 – 2:40` | **`55s`** | **Wired `mlockall` Core-1 500 Hz QNX RT loop + SPSC -> `/dev/zram0`, `0.24 us` halt, `37 us` snapshot & replay** |

---

## Beat-by-Beat Script

### Beat 1 — `0:00 – 0:25` (`25s`) | Why Opt-In User-Space Compression Instead of Swap
- **On Screen:**
  - Show `README.md` opening + "6 RTOS Design Realities" table & QNX 8.0 Storage Comparison (`devb-ram` `1:1` `calloc` vs read-only `fs-qcfs` vs `dev-zram`).
- **Voiceover:**
  > *"QNX OS 8.0 rejects transparent MMU swap compression because page faults inject unbounded WCET jitter into real-time threads. Meanwhile, QNX's 2026 SDV report shows teams spend 35 percent of their effort on OS plumbing, and continuous logging wore out soldered eMMC flash on Linux-based MCUv1 units in NHTSA recall 21V-035. We found no existing compressed RAM block device for QNX, so we built `dev-zram` — compressing opt-in ephemeral block and file storage inside an isolated user-space Resource Manager completely off `procnto`'s page-fault path."*

---

### Beat 2 — `0:25 – 1:00` (`35s`) | Zero-Malloc 12-Class Slab & Mounted `fs-qnx6` (`/mnt/zram`)
- **On Screen:**
  - Left terminal: `make test-host && make qnx` showing `50,000 ops | runtime_malloc_calls=0 | glibc_heap_delta=0B` + `x86_64` & `aarch64le` builds.
  - Right terminal (QNX 8.0 QEMU): `devb-loopback` + `mkqnx6fs -q /dev/lo0` + `mount -t qnx6 /dev/lo0 /mnt/zram` + concurrent `zramctl status /dev/zram0` (`7.86x`, `84.94%` saved, `runtime_malloc_calls=0`).
- **Voiceover:**
  > *"`dev-zram` pre-allocates a single `mmap` arena with 12 fixed slab classes and stack-resident QNX SDP 8.0 `liblz4` plus pre-warmed `libzstd` contexts — achieving zero runtime `malloc` calls across 50,000 variable-entropy churn operations. On QNX 8.0 QEMU, implementing `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, and `SH_DENYNO` lets us mount QNX's power-safe `fs-qnx6` filesystem at `/mnt/zram` at `7.86x` compression with zero flash wear."*

---

### Beat 3 — `1:00 – 1:45` (`45s`) | 13-File Real-Data Corpus, A/B RT Isolation & `claat` Codelab
- **On Screen:**
  - Show `dev-zram Studio` **Real-Data Benchmarks** (`11.51 MB` corpus: `1.82x`/`1.73x` LZ4 matching 4 KB `lz4` CLI `1.81x`; `2.35x`/`2.23x` Zstd; `slog2` `4.57x`/`6.86x`; camera media control `1.00x`) and the **A/B RT Isolation** panel (`Condition A` `p50=48.18 us` vs `Condition B` `p50=101.12 us`, `0` missed deadlines across `16,083` Core-0 writes).
  - Briefly flash `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`.
- **Voiceover:**
  > *"Measured on QNX 8.0 QEMU with KVM, our 13-file real-data corpus — live `slog2info`, `.kev` traces, `dumper` crash cores, and licensed CAN and LeRobot telemetry — hits `1.82x` LZ4 matching `lz4` CLI's `1.81x` and `2.35x` with idle `libzstd`, while camera media stays at `1.00x` via raw fallback. Pinning `dev-zram` to Core 0 and a wired `mlockall` Priority-25 500-hertz loop to Core 1 proves zero missed deadlines even under 16,000 concurrent writes and 15 Copy-on-Write snapshots — all documented in our upstream-ready `qnx/codelabs` tutorial."*

---

### Beat 4 — `1:45 – 2:40` (`55s` Finale) | 3D Simulated 6-DOF Arm Flight Recorder & Studio Replay
- **On Screen:**
  - Side-by-side: **Left** shows the 3D MuJoCo 6-DOF arm (`arm_demo_backup.mp4` / live WSLg) exchanging state at `100 Hz` with QNX 8.0 QEMU; **Right** shows `dev-zram Studio` **Physical AI Incident Snapshot & Trajectory Replay** panel.
  - Obstacle collision @ `t = 4.0s` -> `0.24 us` QNX-internal halt command -> `37.0 us` `DCMD_ZRAM_SNAPSHOT` -> live 1,500-frame `.snap` trajectory replay!
- **Voiceover:**
  > *"Finally, watch `dev-zram` record simulated six-axis robot episodes with realistic sensor noise. On Core 1, our `mlockall`-wired Priority-25 500-hertz QNX control loop performs zero socket or file I/O, pushing 4-kilobyte frames into a lock-free ring buffer drained on Core 0 into `/dev/zram0` with zero flash writes. When an obstacle collision strikes, the QNX RT loop maintains zero missed deadlines and zero ring drops, computes the internal halt command in `0.24` microseconds, and triggers a `37`-microsecond Copy-on-Write snapshot — replaying all 1,500 pre-collision frames from `/dev/zram0.snap` with 100 percent CRC32 verification."*
