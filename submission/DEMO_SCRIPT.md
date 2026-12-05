# `dev-zram` Demo Video Script — Target Runtime: `2:40` (Strictly Under `2:45` / `3:00`)

> **Compliance & Pacing Rules (Verified Before Recording):**
> - **Total Runtime:** **`2:40` (`160 seconds`, `292` whitespace-delimited words @ `110 WPM` allowing natural pronunciation of QNX/C identifiers)** — Beat 1 trimmed to **54 words (`130 WPM`)** for a calm, authoritative hook, and the **final `55 seconds` (`1:45 – 2:40`) dedicated to the 3D MuJoCo 6-DOF Robot Arm + keynote `arm_demo_backup.mp4` (`1280x720 @ 30 FPS`, `9.50 s`, `285` frames, `0.98 MiB`) alongside `dev-zram Studio`**.
> - **Audio & Visual Policy:** **ZERO background music** and **ZERO third-party corporate logos or trademarks**.
> - **Measurement & Scope Labels:** State explicitly that all benchmarks are **measured on QNX 8.0 QEMU + KVM**, contrast MMU swap jitter vs. opt-in user-space storage, cite NHTSA `21V-035` as Linux MCUv1 eMMC wear evidence (never implying QNX), note camera media gets `1.00x`, and describe the robot arm demo as **simulated robot episodes**.

---

## Timing Breakdown (`160s` = `2:40` Total, `292` Words)

| Beat | Timestamp | Duration | Words / Rate | Focus |
| :--- | :--- | :--- | :--- | :--- |
| **1. RTOS Hook & Problem** | `0:00 – 0:25` | `25s` | `54w` (`130 WPM`) | Why QNX 8.0 rejects MMU swap; 35% plumbing study, `21V-035` eMMC wear & `dev-zram` |
| **2. Zero-Malloc, Sandbox & `fs-qnx6`** | `0:25 – 1:00` | `35s` | `57w` (`98 WPM`) | 50k churn (`0` `malloc`), `procmgr_ability()` + `slog2`, & `/mnt/zram` `fs-qnx6.so` (`7.82x`) |
| **3. Real-Data, `+8.9 us` A/B & Codelab** | `1:00 – 1:45` | `45s` | `77w` (`103 WPM`) | 13-file corpus (`1.81x` vs `1.80x` CLI), `182k`-op A/B isolation (`0` misses) & `claat` codelab |
| **4. 3D Simulated 6-DOF Arm Finale** | `1:45 – 2:40` | **`55s`** | `104w` (`113 WPM`) | **Wired Core-1 500 Hz QNX RT (`53.47 us` p50), `0.37 us` halt, `13.0 us` snapshot & 3D violet replay** |

---

## Beat-by-Beat Script

### Beat 1 — `0:00 – 0:25` (`25s`, `54 words` @ `130 WPM`) | Why Opt-In Storage Instead of Swap
- **On Screen:**
  - Show `README.md` opening + "6 RTOS Design Realities" table & QNX 8.0 Storage Comparison (`devb-ram` `1:1` `calloc` vs read-only `fs-qcfs` vs `dev-zram`).
- **Voiceover:**
  > *"QNX OS 8.0 rejects MMU swap compression because page faults add unbounded WCET jitter. Yet QNX's 2026 study shows developers spend 35 percent of effort on OS plumbing, while heavy logging wore out eMMC flash on Linux MCUv1 units under recall 21V-035. Meet `dev-zram`, compressing opt-in ephemeral storage inside a zero-malloc QNX Resource Manager."*

---

### Beat 2 — `0:25 – 1:00` (`35s`, `57 words` @ `98 WPM`) | Static Zero-Heap Sandbox & Mounted `fs-qnx6`
- **On Screen:**
  - Left terminal: `make test-host && make qnx` (`10` `x86_64` & `aarch64le` binaries, `50,000 ops | runtime_malloc_calls=0 | glibc_heap_delta=0B`).
  - Right terminal (QNX 8.0 QEMU): `slog2_zram_excerpt.txt` (`procmgr_ability sandbox locked`, `latency_us=5`) + `qnx6_mount_verify.txt` (`mount -t qnx6 /dev/lo0 /mnt/zram`, `7.82x` / `83.71%` saved, `0 EBUSY`).
- **Voiceover:**
  > *"`dev-zram` pre-allocates a 12-class `mmap` slab arena, static thread and OCB pools, and stack-resident QNX SDP 8.0 `liblz4` plus pre-warmed `libzstd`, achieving zero runtime `malloc` calls across 50,000 churn operations. Post-attach, it locks down capabilities via `procmgr_ability` and logs to `slogger2`. Implementing `IOFUNC_PC_SYNC_IO` and `DCMD_CAM_DEVINFO` lets `devb-loopback` mount QNX's power-safe `fs-qnx6` filesystem at `/mnt/zram` at `7.82x` compression."*

---

### Beat 3 — `1:00 – 1:45` (`45s`, `76 words` @ `101 WPM`) | Real-Data Corpus, A/B Isolation & `claat` Codelab
- **On Screen:**
  - In `dev-zram Studio`, use the sticky view bar: show **Real-Data Benchmarks** (`11.32 MB` corpus: `1.81x` LZ4 matching 4 KB `lz4` CLI `1.80x` green `MATCH` pill, `2.33x` Zstd, camera media `1.00x`) -> switch to **A/B RT Isolation** (`Condition A` `p99=246.90 us` vs `Condition B` `p99=255.80 us` = `+8.90 us` delta across `162,816` writes + `20,096` reads, `0` misses).
  - Flash `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html` showing the vector SVG & `hello-cow-snap` step.
- **Voiceover:**
  > *"Measured on QNX 8.0 QEMU with KVM, our 13-file real-data corpus of live `slog2info`, `.kev` traces, `dumper` crash cores, and licensed CAN and LeRobot telemetry hits `1.81x` LZ4 matching `lz4` CLI's `1.80x` and `2.33x` with CoW-safe `libzstd`, while camera media stays at `1.00x`. Pinning `dev-zram` to Core 0 and a wired `mlockall` 500-hertz loop to Core 1 yields just an `8.9`-microsecond `p99` delta and zero missed deadlines across 182,000 storage operations, paired with our upstream-ready `qnx/codelabs` tutorial."*

---

### Beat 4 — `1:45 – 2:40` (`55s` Finale, `104 words` @ `113 WPM`) | 3D Simulated 6-DOF Arm & Replay
- **On Screen:**
  - Side-by-side: **Left** plays the keynote 3D MuJoCo 6-DOF arm (`arm_demo_backup.mp4`, `1280x720 @ 30 FPS`, `9.50 s` / `285` frames, `0.98 MiB`) with studio gradient scene, FK-aligned cyan waypoint arc, grounded tabletop motorized linear-rail safety bumper pylon (`t = 3.99 s`, peak `61.40 N·m`), per-frame glassmorphism live HUD, frosted-glass transition slate, and glowing 3D violet replay trail; **Right** shows `dev-zram Studio` **Physical AI Incident Snapshot & Trajectory Replay** scrubber.
- **Voiceover:**
  > *"Finally, watch `dev-zram` record `2,995` frames of simulated six-axis robot episodes at `4.21x` compression. On Core 1, our `mlockall`-wired Priority-25 500-hertz QNX control loop tracks the cyan waypoint arc at `53.5` microseconds median jitter with zero socket, file, or `snprintf` calls, pushing headers over a lock-free ring to a Priority-16 Core-0 recorder writing to `/dev/zram0` with zero flash writes. At `t = 3.99` seconds, the grounded linear-rail safety pylon slides into contact: QNX maintains zero missed deadlines, computes the halt command in `0.37` microseconds, and triggers a `13.0`-microsecond Copy-on-Write snapshot, replaying all 1,500 pre-collision frames along the violet trail with 100 percent CRC32 verification."*
