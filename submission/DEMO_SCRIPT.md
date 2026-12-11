# `dev-zram` Demo Video Script — Target Runtime: `2:35` (Strictly Under `3:00`)

> **Compliance & Pacing Rules (Verified Before Recording):**
> - **Total Runtime:** **`2:35` (`155 seconds`)** in six beats following a Low-Level Software flow: Problem -> Live QNX Proof -> Same-RAM Baseline -> `SIGKILL` Crash-Restart -> Example Client -> Why QNX. Calm pace of `~120 WPM` (word counts include spoken QNX/C identifiers).
> - **Audio & Visual Policy:** **ZERO background music** and **ZERO third-party corporate logos or trademarks**.
> - **Measurement & Scope Labels:** Keep a lower-third reading **`Measured on QNX 8.0 QEMU + KVM`** on every results shot. Cite NHTSA `21V-035` as Linux eMMC wear evidence (never implying QNX). State that `devb-ram` and `dev-zram` reserve the **same RAM upfront** (the win is data per reserved MiB). Label the arm as **simulated robot episodes**. Use `< 50 us` as the single snapshot headline.

---

## Timing Breakdown (`155s` = `2:35` Total, `321` Words)

| Beat | Timestamp | Duration | Words / Rate | Focus |
| :--- | :--- | :--- | :--- | :--- |
| **1. What, Who For & Problem** | `0:00 – 0:15` | `15s` | `37w` (`148 WPM`) | What `dev-zram` is + who it's for (QNX 8.0 vehicles/robots/medical) + `21V-035` Linux flash wear & physical RAM |
| **2. Live QNX Terminal Proof** | `0:15 – 0:55` | `40s` | `79w` (`119 WPM`) | `pidin`, `/dev/zram0*`, `procmgr_ability` in `slog2`, `/mnt/zram` `fs-qnx6` mount, `test-store-qnx` `6/6` PASS |
| **3. Same-RAM Capacity & Cost** | `0:55 – 1:15` | `20s` | `42w` (`126 WPM`) | `16 MiB devb-ram` vs `16 MiB dev-zram`: `2.92x` / `1.70x`, up to `20%` throughput cost |
| **4. `SIGKILL` Crash-Restart** | `1:15 – 1:30` | `15s` | `32w` (`128 WPM`) | `2x SIGKILL`, `22.26 ms` restart, `0` misses on Core 1 |
| **5. Example Client: 6-DOF Arm & CoW Replay** | `1:30 – 2:15` | `45s` | `89w` (`119 WPM`) | `45.80 us` p50, `0.17 us` halt, `15.0 us` snapshot, `4.21x`, `1,500/1,500` CRC32 replay |
| **6. Why QNX & Codelab Close** | `2:15 – 2:35` | `20s` | `42w` (`126 WPM`) | Microkernel benefits + official-format `claat` codelab |

---

## Beat-by-Beat Script

### Beat 1 — `0:00 – 0:15` (`15s`, `37 words`) | What We Built, Who It's For & Problem
- **On Screen:**
  - `0:00 – 0:06`: Crisp title card (`6s` readable hold over sentence 1) -> `0:06 – 0:15`: Live Interactive Explainer (`48 × 4 KiB` compressed slab grid + plain-English use cases highlighting `NHTSA Recall 21V-035` Linux flash wear and QNX physical RAM with no swap / discontinued demand paging).
- **Voiceover:**
  > *"`dev-zram` is a compressed RAM disk and crash flight recorder for QNX 8.0 vehicles, robots, and medical devices. Continuous logging wears out flash — like recall 21V-035 on Linux — while QNX keeps all memory in fixed physical RAM."*

---

### Beat 2 — `0:15 – 0:55` (`40s`, `79 words` @ `119 WPM`) | Live QNX Terminal Proof
- **On Screen (QNX 8.0 QEMU SSH terminal, large font):**
  - `uname -a` -> `QNX noname 8.0.0 ... x86_64`; `pidin -p dev-zram` (static `RECEIVE` threads); `ls -la /dev/zram0*`.
  - `slog2info | grep -i dev-zram` -> `procmgr_ability sandbox locked (denied: SPAWN,FORK,PATHSPACE,MOUNTIFS,...)`.
  - `mount -t qnx6 /dev/lo0 /mnt/zram && df -k /mnt/zram` + `zramctl status /dev/zram0` (`7.82x`, `0 EBUSY`).
  - `test-store-qnx` tail: `runtime_malloc_calls=0` and `=== ALL v2 TESTS PASSED (100%, target=QNX) ===`.
- **Voiceover:**
  > *"This is `dev-zram`, live on QNX 8.0 in QEMU. It's a user-space resource manager exposing `/dev/zram0`. At startup it reserves one fixed slab arena, a static thread pool, and static open-context blocks, so it makes zero runtime `malloc` calls. Then `procmgr_ability` permanently drops its spawn, fork, pathspace, and physical-memory rights. Because it answers `fs-qnx6`'s sync and device-info contracts, `devb-loopback` mounts a power-safe filesystem on it at `/mnt/zram`. And the full unit suite, including 50,000-operation churn, passes natively on QNX."*

---

### Beat 3 — `0:55 – 1:15` (`20s`, `42 words` @ `126 WPM`) | Same-RAM Capacity & Cost
- **On Screen:**
  - Interactive explainer (`https://rajdeepg7000.github.io/dev-zram/`): **Same 16 MiB Reserved RAM** bar comparison (`16.0 MiB` `devb-ram` vs `46.64 MiB` `dev-zram` = `2.92x` on live `slog2`; toggle to `16.0 MiB` vs `27.12 MiB` = `1.70x` on mixed `slog2` + trace + ELF), with the throughput detail line visible (`+6.39%` W / `-12.77%` R on `slog2`; `-20.14%` W / `-10.48%` R on mixed).
  - Caption: *"Both reserve 16 MiB upfront — more data per reserved MiB, not less reserved RAM."*
- **Voiceover:**
  > *"Honest baseline: QNX's stock `devb-ram` and `dev-zram` each reserve the same 16 mebibytes upfront. Filled with live QNX logs, `devb-ram` holds 16; `dev-zram` holds 46.6 — 2.92 times more. Mixed traces and ELF binaries: 1.7 times, for up to 20 percent lower throughput."*

---

### Beat 4 — `1:15 – 1:30` (`15s`, `32 words` @ `128 WPM`) | `SIGKILL` Crash-Restart
- **On Screen:**
  - Split view: Live QNX 8.0 SSH PTY running `slay -f -Q -s SIGKILL dev-zram` twice (`pidin` verifies three distinct PIDs across two live respawns + `hello-cow-snap` `[PASS]`) next to the interactive explainer (`kill -9 Driver` + `22.26 ms` recovery proof card from `crash_isolation_report.json` PIDs `1228822 -> 1658904 -> 2121752`, `0` deadline misses on Core-1 `500 Hz`).
- **Voiceover:**
  > *"Now we `SIGKILL` `dev-zram` mid-write — twice. On a microkernel, the driver is just a process: it restarts in 22 milliseconds, the kernel never panics, and Core 1's 500-hertz loop misses zero deadlines."*

---

### Beat 5 — `1:30 – 2:15` (`45s`, `89 words` @ `119 WPM`) | Example Client: 6-DOF Arm & CoW Replay
- **On Screen:**
  - Full-screen `examples/real_qnx8_qemu/arm_demo_backup.mp4` (`1280x720 @ 30 FPS`, `9.50 s`; play once at normal speed, then once at half speed through the collision — or run live WSLg interactive mode with `[6]` Slide Rail Hazard / `[7]` Replay `.snap` / `[8]` Reset / `[9]` Pause, or `--headless-verify`): live HUD clock and torque meter, collision-halt frame (`docs/assets/hero_arm_preview.png` moment), frosted-glass transition slate, violet replay trail with the `FROM /dev/zram0.snap | CRC32 1500/1500 OK` badge.
  - Lower-third: *"Simulated robot episodes · QNX control loop, recorder & dev-zram measured on QNX 8.0 QEMU + KVM"*.
- **Voiceover:**
  > *"Here's one example client: a simulated six-axis robot arm. Its QNX control loop runs at 500 hertz on Core 1, wired with `mlockall` and free of socket, file, or print calls — 45.8 microseconds median jitter, zero misses. A Core-0 recorder streams every frame into `/dev/zram0` at 4.21 times compression, with zero flash writes. At 3.99 seconds a safety bumper strikes. QNX computes the halt in 0.17 microseconds, and a Copy-on-Write snapshot freezes the last 1,500 pre-collision frames in 15 microseconds. We replay them byte-exact from `/dev/zram0.snap`, every frame CRC-verified."*

---

### Beat 6 — `2:15 – 2:35` (`20s`, `42 words` @ `126 WPM`) | Why QNX & Codelab Close
- **On Screen:**
  - Live Codelab (`https://rajdeepg7000.github.io/dev-zram/codelab/` or `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html`) scrolling past the architecture SVG and the "Proving It: devb-ram Baseline and SIGKILL Crash-Restart" step -> end card with `https://github.com/RajdeepG7000/dev-zram` and `MIT License`.
- **Voiceover:**
  > *"Sandboxing, core pinning, priority inheritance, crash-restart: QNX gives a storage driver all of this as an ordinary process. Everything you saw was measured on QNX 8.0 QEMU with KVM, and our official-format codelab walks you through building it yourself. This is `dev-zram`."*
