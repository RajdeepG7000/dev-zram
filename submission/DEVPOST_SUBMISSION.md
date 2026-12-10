# Devpost Submission Pack — `dev-zram` (QNX Global Hackathon 2026)

## Project Name
`dev-zram`

## Tagline (Elevator Pitch)
A crash-restartable compressed RAM disk for QNX OS 8.0 that stores `1.70–2.92x` more real QNX logs, traces, and binaries than `devb-ram` in the same reserved RAM — with `< 50 us` Copy-on-Write snapshots, zero runtime `malloc`, and zero flash wear.

## Live Links (Paste into Devpost Fields)
- **Public GitHub Repository:** https://github.com/RajdeepG7000/dev-zram
- **Live Interactive Visual Explainer:** https://rajdeepg7000.github.io/dev-zram/
- **Best Codelab / Tutorial URL:** https://rajdeepg7000.github.io/dev-zram/codelab/
- **Demo Video URL (< 3:00):** *(paste public YouTube URL)*

## Thumbnail / Gallery & 4-Screenshot Checklist
- **Thumbnail (Shot 1):** `docs/assets/hero_arm_preview.png` (`1280x720`, 6-DOF collision-halt frame with live QNX HUD)
- **Shot 2 (Interactive Slab & CoW Explainer):** `https://rajdeepg7000.github.io/dev-zram/` showing the 48-page 4 KiB slab grid after `Freeze Snapshot` + `Overwrite (CoW)` alongside the `16 MiB devb-ram` vs `16 MiB dev-zram` (`2.92x`) bar chart
- **Shot 3 (Live QNX 8.0 QEMU Terminal):** `uname -a`, `pidin -p dev-zram`, `slog2info` (`procmgr_ability sandbox locked`), `/mnt/zram` `fs-qnx6` mount (`7.82x`), and `test-store-qnx` `6/6` PASS (`runtime_malloc_calls=0`)
- **Shot 4 (Official `claat` Codelab):** `https://rajdeepg7000.github.io/dev-zram/codelab/` showing the architecture SVG and Step 12 (`devb-ram` baseline & `SIGKILL` crash-restart)
- **Animated preview / video:** `docs/assets/hero_arm_demo.gif` (`720x405`, `12 FPS`, `1.37 MiB`) & `examples/real_qnx8_qemu/arm_demo_backup.mp4` (`1280x720 @ 30 FPS`, `9.50 s`)

## Target Tracks & Bonus Prizes
- **Primary Track:** Low-Level Software
- **Bonus Prize ($3,500):** Best Use of QNX-Specific Technologies
- **Bonus Prize ($3,500):** Best Codelab / Tutorial (`docs/codelab/dev-zram-compressed-ram-resmgr.md` & `docs/codelab-site/dev-zram-compressed-ram-resmgr/index.html` — *Written in the official qnx/codelabs format, ready to contribute upstream.*)

---

## Full Project Story (Copy-Paste into Devpost)

**`dev-zram` is a compressed RAM disk for QNX OS 8.0.** It is a user-space resource manager exposing `/dev/zram0`, which applications write to directly or mount as a power-safe `fs-qnx6` filesystem (`/mnt/zram`), so logs, kernel traces, crash dumps, and telemetry stay in RAM instead of wearing out flash. Given the same `16 MiB` of reserved RAM as QNX's stock `devb-ram`, it stored **`2.92x`** more live QNX `slog2` logs and **`1.70x`** more mixed logs + traces + ELF binaries; and because it is an ordinary QNX process, we `SIGKILL`ed it twice mid-write and it restarted in **`22.26 ms`** while a `500 Hz` control loop on another core missed **zero** deadlines. Every number below was **measured on QNX 8.0 QEMU + KVM**.

### Inspiration
We found no existing compressed RAM block device for QNX. Two documented realities motivated **`dev-zram`**:

1. **Flash wears out under continuous logging ([NHTSA Recall `21V-035`](https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035), `134,951` vehicles):** Continuous diagnostic logging and caching wore out the soldered `8 GB` eMMC on 2012–2018 Tesla Model S/X MCUv1 units, knocking out rearview cameras and defrosters *(Tesla MCUv1 ran **Linux**, not QNX — cited strictly as real-world evidence of automotive eMMC wear)*.
2. **All memory stays in physical RAM (no swap, no demand paging):** QNX keeps all memory in physical RAM (there's no swap), and SDP 8.0 also discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for more predictable timing, while hypervisor cockpit guests (`.qvmconf`) and robotics controllers run in fixed physical RAM carve-outs.

Existing options leave a gap for runtime telemetry: `devb-ram` / `io-blk ramdisk=` stores data `1:1` uncompressed; `/dev/shmem` is flat and uncompressed without per-mount caps; and `fs-qcfs`, `fs-squash`, and `devb-cnd` are **read-only**. `dev-zram` fills that gap as a **writable compressed storage resource manager** that never touches the kernel's page-fault path.

### What It Does & How We Built It
1. **Static, zero-heap resource manager with privilege lockdown (`src/dev_zram.c`, `src/zram_store.c`):**
   - Reserves a single `mmap(MAP_PRIVATE | MAP_ANON)` arena at startup serving **12 fixed size classes** (`128..4096 B`, exact `ZRAM_PAGE_SIZE / cap_slots` accounting), with `POOL_FLAG_RESERVE` static workers, a 64-slot static `iofunc_funcs_t` OCB bitmap, stack `LZ4_stream_t` (`<lz4/lz4.h>`), and pre-warmed `ZSTD_CCtx`/`ZSTD_DCtx` (`<zstd/zstd.h>`) — **`runtime_malloc_calls = 0`**.
   - Logs to `slogger2` (`<sys/slog2.h>`) and locks down privileges post-attach via **`procmgr_ability()`** (`DENY` & `LOCK` on `SPAWN, FORK, PATHSPACE, MOUNTIFS, SETUID, SETGID, CHROOT, REBOOT, MEM_PHYS`).
2. **Mountable `fs-qnx6.so`, priority inheritance & CoW snapshots:**
   - Implements `IOFUNC_PC_SYNC_IO` + `io_sync`, `DCMD_CAM_DEVINFO`, `_IO_XTYPE_OFFSET` `pread`/`pwrite`, `SH_DENYNO` sharing, and `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT` core pinning.
   - Codecs run **outside** 16 `PTHREAD_PRIO_INHERIT` stripe mutexes; direct `/dev/zram0` clients are classified by `ctp->info.priority`; CoW-safe `--bg-zstd` skips shared slots; `DCMD_ZRAM_SNAPSHOT` freezes `/dev/zram0.snap` in **`< 50 us` worst-case measured** (`1–46 us` from idle to 162k-write saturation).
3. **Example client — core-isolated `500 Hz` flight recorder (simulated robot episodes):**
   - `tools/qnx_arm_rt_ctrl.c` wires memory via `mlockall()`, pins a zero-I/O Priority-25 `SCHED_FIFO` loop to **Core 1**, and pushes frames over a lock-free SPSC ring to a Priority-16 Core-0 recorder writing to `/dev/zram0` (`0 B` flash writes).
4. **Credibility tooling:** `zram-bench --raw-bench` (device-agnostic apples-to-apples benchmark against `devb-ram`), `scripts/verify_crash_isolation.sh` (`SIGKILL` crash-restart), and `test-store-qnx` (the full unit suite running natively on QNX).
5. **Interactive Visual Explainer (`web/`), GitHub Pages CI & official `claat` codelab (`docs/codelab-site/`):**
   - Single-page interactive 4 KiB slab + Copy-on-Write visualizer and `16 MiB` `devb-ram` comparison + `.github/workflows/pages.yml` publishing `/` and `/codelab/`.
   - 8-step `28 min` hands-on codelab with vector SVG diagram: readers write a ~65-line `/dev/hello_ram` Resource Manager from a blank `.c` file (`examples/hello_ram.c`), add `liblz4` + `procmgr_ability()` (`examples/mini_zram_resmgr.c`), run `examples/hello_cow_snap.c` CoW snapshots + `/mnt/zram` `fs-qnx6` mount, and verify `devb-ram` + `SIGKILL` recovery. Written in the official qnx/codelabs format, ready to contribute upstream.

### Live QNX 8.0 Results (`Measured on QNX 8.0 QEMU + KVM`)
- **Same `16 MiB` reserved RAM vs `devb-ram` (`baseline_vs_devbram_report.json`):** *Both drivers reserve and prefault their full `16 MiB` upfront; the win is more data per reserved MiB, not a smaller reservation.*
  - Live QNX `slog2` logs: `devb-ram = 16.0 MiB` (`104.87 MB/s` W, `137.39 MB/s` R) vs **`dev-zram = 46.64 MiB` (`2.92x`)** (`111.57 MB/s` W `+6.39%`, `119.85 MB/s` R `-12.77%`).
  - Mixed live QNX (`slog2` + decoded trace + `procnto-smp-instr` ELF): `devb-ram = 16.0 MiB` (`113.57 MB/s` W, `137.25 MB/s` R) vs **`dev-zram = 27.12 MiB` (`1.70x`)** (`90.70 MB/s` W `-20.14%`, `122.86 MB/s` R `-10.48%`).
- **`2x SIGKILL` crash-restart (`crash_isolation_report.json`):** `2` forced crashes, `3` distinct PIDs (`1228822 -> 1658904 -> 2121752`), **`22.26 ms` mean restart recovery**, `post_restart_io_verified = true`, `kernel_panic = false`; Core-1 `500 Hz` loop **`0` misses** (`p50=43.46 us`, `p99=212.79 us`, `max=1,068.85 us`).
- **Native on-target unit tests (`qnx_target_unit_tests.txt`):** `test-store-qnx` passes **`6/6`** suites on QNX 8.0, including 8-thread `PTHREAD_PRIO_INHERIT` stress and 50,000-op slab churn (`runtime_malloc_calls=0`).
- **A/B core-isolation interference test (`rt_isolation_ab_report.json`):** Over `2,000` cycles at `500 Hz` on Core 1, idle Core 0 measured `p50=48.53 us / p99=246.90 us / max=1,003.29 us` vs `162,816` Core-0 writes + `20,096` reads + `315` Zstd compactions + `27` CoW snapshots (`46 us`) at `p50=32.58 us / p99=255.80 us` (**`+8.90 us` `p99` delta**), `max=998.20 us`, **`0` missed deadlines**.
- **13-file real-data corpus (`real_data_report.json`, `11,320,234 B` / `11.32 MB`, `13/13` CRC32 PASS):** `liblz4` **`1.81x` with zeros / `1.72x` without** (4 KB `lz4` CLI: **`1.80x`**), `libzstd` **`2.33x` / `2.21x`**. QNX `slog2`: `4.34x` / **`6.45x`**; QNX traces: `2.71x` / **`4.47x`**; QNX ELF + `dumper` core: `1.74x` / `2.24x`; MIT CAN: `1.88x` / `2.54x`; Apache-2.0 `LeRobot`: `1.87x` / `2.62x`; simulated MuJoCo: `1.51x` / `1.59x`; camera PNG/JPEG control: **`1.00x`**.
- **Mounted `/mnt/zram` QNX6 & synthetic stress:** QNX6 mount **`7.82x`** payload ratio (`83.71%` fewer slab bytes than logical data, `0 EBUSY`); `zram-bench` **`4.51x`** payload / `69.05%` fewer slab bytes (`3.23x` data per slab MiB), `5 us` snapshot, `p99 < 100 us` per 4 KiB across all 6 profiles.
- **Example client — simulated 6-DOF arm (`physical_ai_episode_report.json`):** `2,995` frames @ `500 Hz`, **`p50=45.80 us / p99=188.69 us / max=1,073.56 us`**, **`0` misses, `0` SPSC drops**, collision at `t=3.99 s`, **`0.17 us` QNX-internal halt**, **`15.0 us` CoW snapshot** (`947` CoW faults), `2,995/2,995` `rt_fastpath_writes`, `8,388,608 B -> 1,992,179 B` (**`4.21x`**, `0 B` flash), `1,500/1,500` CRC32 replay.

### Challenges We Ran Into
- Making `devb-loopback` + `fs-qnx6.so` accept a resource manager as a block device (`IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`, `S_IFREG` geometry, 512-byte boot probes).
- Keeping snapshots fast: `64` lock stripes meant `130` `SyncMutexLock` traps per snapshot (`101 us` under load); `16` stripes brought it under `50 us`.
- Measuring honestly: building a device-agnostic `--raw-bench` so `devb-ram` and `dev-zram` are compared with the identical tool, data, and reservation.

### What We Learned
On a microkernel, a storage driver is just a process: it can be sandboxed with `procmgr_ability()`, pinned to a core, killed, and restarted without touching the rest of the system — and that is something you can measure, not just claim.

### Honest Scope
- Cross-compiled cleanly for `aarch64le` (e.g., Raspberry Pi 5); runtime-verified on QNX OS 8.0 `x86_64` QEMU + KVM only.
- Isolation tests **support** freedom-from-interference arguments via MMU isolation, `procmgr_ability()`, core pinning, and empirical A/B + crash-restart tests; formal ISO 26262 certification requires safety-process qualification.
- The robot arm is a demonstration client running **simulated robot episodes**.

### What's Next
Bare-metal runtime validation on `aarch64le` hardware, upstreaming the codelab to `qnx/codelabs`, and an optional persistent flush of `/dev/zram0.snap` to flash only when an incident occurs.

### Built With (Devpost Tags)
`qnx`, `qnx-sdp-8.0`, `c`, `qcc`, `liblz4`, `zstd`, `fs-qnx6`, `devb-ram`, `slog2`, `mkqnximage`, `tracelogger`, `traceprinter`, `dumper`, `qemu`, `kvm`, `wsl2`, `mujoco`, `claat`, `react`, `typescript`, `vite`, `tailwindcss`

---

## Evidence of QNX 8.0 Use & QNX-Specific API Matrix

| # | QNX OS 8.0 Technology / API | Source / Script Location | Captured Live QNX 8.0 Verification Proof |
| :- | :--- | :--- | :--- |
| **1** | **Static Multi-Threaded Resmgr (`ChannelCreate`, `dispatch_create_channel`, `resmgr_attach`, `POOL_FLAG_RESERVE`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c) | [`uname_pidin.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/uname_pidin.txt) (`pid 1228823`) & [`crash_isolation_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/crash_isolation_report.json) (`2x SIGKILL`, `22.26 ms` restart) |
| **2** | **Zero-Heap OCB Pool & Stateless I/O (`iofunc_funcs_t`, `_IO_XTYPE_OFFSET`, `SH_DENYNO`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c) | 64-slot bitmap OCB (`0` heap calls on `open`/`close`) + 4-thread `pread`/`pwrite` stress |
| **3** | **Least-Privilege Capability Sandbox (`procmgr_ability()`, `PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c) | [`slog2_zram_excerpt.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/slog2_zram_excerpt.txt) (`SPAWN,FORK,PATHSPACE,MOUNTIFS,MEM_PHYS` locked) |
| **4** | **Native Structured System Logging (`<sys/slog2.h>`, `slog2_register`, `slog2f`, `-lslog2`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c) | [`slog2_zram_excerpt.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/slog2_zram_excerpt.txt) & `real_qnx_slog2.txt` (`4.34x` LZ4 / `6.45x` Zstd) |
| **5** | **Typed `<devctl.h>` Control Plane (`__DIOF`, `__DIOT`, `__DIOTF`, `DCMD_ZRAM_SNAPSHOT`)** | [`include/zram_protocol.h`](https://github.com/RajdeepG7000/dev-zram/blob/main/include/zram_protocol.h), [`examples/hello_cow_snap.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/hello_cow_snap.c) | [`hello_cow_snap_output.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/hello_cow_snap_output.txt) (`1 us` CoW snapshot) & [`zramctl_status.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/zramctl_status.txt) |
| **6** | **Mounted Power-Safe `fs-qnx6.so` (`devb-loopback`, `io-blk.so`, `mkqnx6fs`, `IOFUNC_PC_SYNC_IO`, `DCMD_CAM_DEVINFO`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](https://github.com/RajdeepG7000/dev-zram/blob/main/scripts/verify_qnx_qemu.sh) | [`qnx6_mount_verify.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/qnx6_mount_verify.txt) (`/mnt/zram` `7.82x`, `0 EBUSY`) |
| **7** | **Priority-Propagating IPC (`ctp->info.priority >= --rt-prio-cutoff`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c) | [`physical_ai_episode_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/physical_ai_episode_report.json) (`2,995/2,995` `rt_fastpath_writes`) |
| **8** | **Real-Time Priority Inheritance (`PTHREAD_PRIO_INHERIT` 16-Stripe Mutexes)** | [`src/zram_store.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/zram_store.c), [`tests/test_store_host.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/tests/test_store_host.c) | [`qnx_target_unit_tests.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/qnx_target_unit_tests.txt) (8-thread stress passes natively on QNX) |
| **9** | **CPU Core Affinity (`ThreadCtl`, `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT`, `_NTO_TCTL_RUNMASK`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c), [`tools/qnx_arm_rt_ctrl.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/tools/qnx_arm_rt_ctrl.c) | [`rt_isolation_ab_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/rt_isolation_ab_report.json) (`+8.90 us` `p99` delta under `182k+` Core-0 ops) |
| **10** | **Wired Deterministic RT Loop (`mlockall`, `SCHED_FIFO`, `ClockPeriod(250 us)`, `TIMER_ABSTIME`)** | [`tools/qnx_arm_rt_ctrl.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/tools/qnx_arm_rt_ctrl.c) | `500 Hz` (`p50=45.80 us`, `p99=188.69 us`, `0` misses, `0.17 us` QNX-internal halt) |
| **11** | **Hardware Cycle Timing (`ClockCycles()`, `SYSPAGE_ENTRY(qtime)->cycles_per_sec`)** | [`src/zram_store.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/zram_store.c), [`tools/zram_bench.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/tools/zram_bench.c) | [`zram_bench_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/zram_bench_report.json) & [`baseline_vs_devbram_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/baseline_vs_devbram_report.json) |
| **12** | **Instrumented Microkernel Tracing (`TraceEvent`, `tracelogger`, `traceprinter`)** | [`src/dev_zram.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/dev_zram.c), [`scripts/verify_qnx_qemu.sh`](https://github.com/RajdeepG7000/dev-zram/blob/main/scripts/verify_qnx_qemu.sh) | [`qnx8_kernel_trace_excerpt.txt`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt) (`pid 1228823` `USREVENT:101` + `MSG_REPLYV`) |
| **13** | **QNX Stock Drivers & Crash Cores (`devb-ram` baseline, `dumper`, `procnto-smp-instr`, `libc.so.6`)** | [`scripts/verify_baseline_vs_devbram.sh`](https://github.com/RajdeepG7000/dev-zram/blob/main/scripts/verify_baseline_vs_devbram.sh), [`scripts/bench_real_data.sh`](https://github.com/RajdeepG7000/dev-zram/blob/main/scripts/bench_real_data.sh) | [`baseline_vs_devbram_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/baseline_vs_devbram_report.json) (`2.92x` / `1.70x`) & [`real_data_report.json`](https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/real_data_report.json) |
| **14** | **Native QNX SDP 8.0 Codecs (`<lz4/lz4.h>` `-llz4` & `<zstd/zstd.h>` `-lzstd`)** | [`src/zram_lz4.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/zram_lz4.c), [`src/zram_store.c`](https://github.com/RajdeepG7000/dev-zram/blob/main/src/zram_store.c) | Stack `LZ4_compress_fast_extState` (`1.81x` vs `1.80x` CLI) + pre-warmed `ZSTD_CCtx` (`2.33x`) |
| **15** | **`qcc 12.2.0` (`x86_64` & `aarch64le`), `mkqnximage` & Embedded IFS Buildfile** | [`Makefile`](https://github.com/RajdeepG7000/dev-zram/blob/main/Makefile), [`packaging/dev_zram_ifs.build`](https://github.com/RajdeepG7000/dev-zram/blob/main/packaging/dev_zram_ifs.build), [`scripts/stage_qnx_guest.sh`](https://github.com/RajdeepG7000/dev-zram/blob/main/scripts/stage_qnx_guest.sh) | 12 zero-warning QNX 8.0 ELF binaries (`x86_64` runtime-verified; `aarch64le` cross-compiled) + `mkifs` recipe + MIT [`LICENSE`](https://github.com/RajdeepG7000/dev-zram/blob/main/LICENSE) |
