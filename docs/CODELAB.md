# Building a Real-Time Compressed RAM Resource Manager (`dev-zram`) on QNX OS 8.0

Welcome to this hands-on systems engineering codelab! In ~50 minutes, you will design, cross-compile, mount, benchmark, kernel-trace, and close-loop test **`dev-zram`** — a priority-aware, Copy-on-Write snapshot-capable **ephemeral writable compressed POSIX block/storage Resource Manager** built natively for **QNX OS 8.0** (`QNX SDP 8.0`).

**What You Will Build & Learn:**
- **Microkernel Compressed Storage (Off the Page-Fault Path):** Why QNX OS 8.0 discontinued on-demand paging/swap to guarantee zero page-fault jitter, and how a user-space Resource Manager (`dev-zram`) delivers `3x–5x` ephemeral RAM storage density with zero eMMC flash wear.
- **Mounting QNX's Power-Safe Filesystem (`fs-qnx6.so` on `/mnt/zram`):** Solving the four real-world `devb-loopback` + `io-blk.so` integration requirements (`IOFUNC_PC_SYNC_IO` + `io_sync`, the `S_IFREG` vs `S_IFBLK` `st_size >> 9` geometry trap, `DCMD_CAM_DEVINFO`, 512-byte boot probes, and `SH_DENYNO` concurrency).
- **Priority-Aware Dual-Tier Compression (`LZ4` + Idle `libzstd`) & `<100 us` CoW Snapshots:** Keeping real-time callers (`ctp->info.priority >= 15`) on a deterministic microsecond LZ4 fast path while a Priority-8 background compactor (`--bg-zstd`) recompresses cold pages with `libzstd`, plus reference-counted `<100 us` zero-copy incident snapshots (`/dev/zram0.snap`).
- **Live Physical AI 6-Axis Robot Arm Black-Box Flight Recorder:** Driving a 3D 6-DOF MuJoCo robot arm from a `500 Hz` (`2 ms`) Priority-25 `SCHED_FIFO` controller (`qnx-arm-rt-ctrl`) inside QNX 8.0 QEMU — triggering a `<1 ms` collision halt, `<100 us` `DCMD_ZRAM_SNAPSHOT` freeze (`0` flash writes), and byte-exact trajectory replay in `dev-zram Studio`.

---

## Module 1: Why Writable Compressed RAM Storage on QNX OS 8.0? (6 min)

Three converging industry realities make ephemeral compressed RAM storage one of the highest-leverage building blocks missing from embedded **QNX OS 8.0** deployments today:

1. **35% Engineering Time Lost to OS Plumbing (*QNX Under the Hood 2026* Study):** Embedded and automotive software teams report spending **35% of engineering cycles** rebuilding foundational infrastructure ("software plumbing") instead of differentiating control and AI logic.
2. **Automotive eMMC Flash Wear-Out (NHTSA Recall `21V-035` — `134,951` Vehicles):** Continuous high-frequency diagnostic logging (`slog2`, telemetry frames, flight-recorder traces) burned out soldered `8 GB` automotive eMMC flash chips in the field, disabling safety-critical rearview backup cameras and defrosters.
3. **Single-Chip AI Cockpits & Physical AI under Deterministic Memory Rules:** On `QNX Hypervisor 8.0` cockpit SoCs and humanoid/industrial robotics controllers, static `.qvmconf` guest RAM carve-outs tightly cap QNX's physical DRAM budget. At the same time, **QNX SDP 8.0 officially discontinued On-Demand Paging / Anonymous Swap** so `procnto` guarantees deterministic zero page-fault scheduling jitter.

> [!IMPORTANT] Ephemeral Writable Compressed Storage — NEVER Anonymous Swap
> `dev-zram` is strictly an **ephemeral writable compressed POSIX block/storage Resource Manager** (`/dev/zram0` and `/mnt/zram`), **never** process virtual-memory anonymous swap. Every byte of RTOS code, stack, and heap remains locked in deterministic physical RAM; `dev-zram` compresses high-volume *storage* payloads (`slog2` logs, `.kev` kernel traces, IPC ring buffers, and 500 Hz robot black-box episodes) inside an MMU-isolated user-space process completely off `procnto`'s page-fault path.

<!-- QNX_ZRAM_ARCH_SVG -->

### How `dev-zram` Fits into the QNX OS 8.0 Storage Landscape

| QNX 8.0 Storage Mechanism | Writable? | Compressed in RAM? | Quota Enforcement | Tradeoff for Logs, Traces & Robotics Black-Boxes |
| :--- | :--- | :--- | :--- | :--- |
| **`devb-ram` / `io-blk ramdisk=`** | Yes (`fs-qnx6`) | **No (`1:1` raw)** | Fixed upfront size | Allocates **100% uncompressed physical DRAM upfront (`calloc`)**, even when the stored logs and traces are highly compressible |
| **`/dev/shmem`** | Yes (flat files) | **No (`1:1` raw)** | None per directory | Flat uncompressed memory objects; lacks per-mount physical RAM caps, block FS semantics, or CoW snapshots |
| **`fs-qcfs` / `fs-squash` / `devb-cnd`** | **No (Read-Only)** | Yes | Read-only image | Strictly **read-only** boot/asset images — cannot absorb live runtime `slog2` logs, `.kev` captures, or 500 Hz telemetry |
| **Raw eMMC / NVMe / QSPI** | Yes (`fs-qnx6`) | No | Partition size | Causes flash cell wear-out (Recall `21V-035`) and millisecond write-amplification latency spikes |
| **`dev-zram` (This Codelab)** | **Yes (`fs-qnx6` + POSIX)** | **Yes (`LZ4` + `libzstd` + Zero Dedup)** | **Hard `--mem-limit` (`ENOSPC`)** | Dynamic 4 KiB page allocation, priority-aware RT fast path, `<100 us` CoW snapshots (`/dev/zram0.snap`), and **`0` flash wear** |

---

## Module 2: Setting Up WSL2, QNX SDP 8.0 & QEMU Target (7 min)

You can run every step on a **Windows 11 laptop with WSL2 (`Ubuntu-24.04`, `WSLg` enabled)** and hardware KVM acceleration, or on native Ubuntu 22.04/24.04 Linux.

### 1. Prepare Native Linux Storage & Host Dependencies

Keep your workspace inside WSL2's native `ext4` filesystem (`~/projects/dev-zram`) rather than `/mnt/c/...` so `qcc` cross-builds and QEMU disk I/O run at full speed:

```bash
sudo apt update && sudo apt install -y \
  build-essential libzstd-dev git openssh-client python3 python3-venv nodejs npm qemu-system-x86

cd ~/projects/dev-zram
```

### 2. Source QNX SDP 8.0 Safely in `set -u` Scripts

Install **QNX SDP 8.0** into `~/qnx800` via QNX Software Center. Wrap `qnxsdp-env.sh` in `set +u` / `set -u` when using strict Bash modes, and verify `qcc 12.2.0` targets both `x86_64` and `aarch64le`:

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

qcc -V
```

> [!WARNING] Never Overwrite `QNX_HOST` in SSH/SCP Scripts!
> Sourcing `qnxsdp-env.sh` exports `QNX_HOST=/home/<user>/qnx800/host/linux/x86_64` (`qcc` uses `QNX_HOST` to locate compiler binaries). Never name your SSH target IP variable `QNX_HOST`! Always use `TARGET_HOST=127.0.0.1` and `TARGET_PORT=2222`.

### 3. Boot the Multi-Port QNX 8.0 `x86_64` QEMU Target

Run the environment checker and QEMU launcher. `scripts/start_qemu.sh` builds a 2-vCPU instrumented QNX 8.0 image (`procnto-smp-instr`) via `mkqnximage` if needed and boots `qemu-system-x86_64 -enable-kvm` with port forwards for SSH (`2222`), the `500 Hz` Physical AI controller (`5555`), and live telemetry (`8787`):

```bash
./scripts/check_env.sh
./scripts/start_qemu.sh
ssh -p 2222 root@127.0.0.1 "uname -a"
```

---

## Module 3: Dual-Tier Priority-Aware Page Store & `<100 us` CoW Snapshots (9 min)

### 1. Wire Protocol & `<devctl.h>` Control Commands (`include/zram_protocol.h`)

`dev-zram` v2 tracks five per-page compression states (`free`, `zero`, `compressed` LZ4, `raw`, and `zstd`) and exposes six strongly-typed `<devctl.h>` commands over QNX IPC:

```c
#include <stdint.h>
#ifdef __QNX__
#include <devctl.h>
#endif

#define ZRAM_PAGE_SIZE           4096U
#define ZRAM_RAW_FALLBACK_BYTES  4032U
#define ZRAM_PAGEMAP_MAX_ENTRIES 256U

typedef enum zram_page_state {
    ZRAM_PAGE_FREE       = 0,
    ZRAM_PAGE_ZERO       = 1, /* All-zero 4 KiB page: 0 heap bytes allocated   */
    ZRAM_PAGE_COMPRESSED = 2, /* Real-time LZ4 fast-path payload (< 4032 B)    */
    ZRAM_PAGE_RAW        = 3, /* Uncompressed 4096 B cap (high-entropy stream) */
    ZRAM_PAGE_ZSTD       = 4  /* Idle background libzstd level-3 compacted     */
} zram_page_state_t;

#ifdef __QNX__
typedef struct zram_snap_info {
    uint64_t disksize_bytes;
    uint64_t pages_total;
    uint64_t pages_referenced;
    uint64_t snapshot_latency_us;
    uint64_t snapshot_generation;
} zram_snap_info_t;

#define ZRAM_DCMD_CLASS        _DCMD_MISC
#define DCMD_ZRAM_GET_STATS    __DIOF(ZRAM_DCMD_CLASS,  0x40, zram_stats_t)
#define DCMD_ZRAM_RESET        __DION(ZRAM_DCMD_CLASS,  0x41)
#define DCMD_ZRAM_DISCARD      __DIOT(ZRAM_DCMD_CLASS,  0x42, zram_range_t)
#define DCMD_ZRAM_SET_MEMLIMIT __DIOT(ZRAM_DCMD_CLASS,  0x43, uint64_t)
#define DCMD_ZRAM_GET_PAGEMAP  __DIOTF(ZRAM_DCMD_CLASS, 0x44, zram_pagemap_req_t)
#define DCMD_ZRAM_SNAPSHOT     __DIOF(ZRAM_DCMD_CLASS,  0x45, zram_snap_info_t)
#define DCMD_ZRAM_SNAPSHOT_NOW __DION(ZRAM_DCMD_CLASS,  0x45)
#endif
```

### 2. Priority-Aware Real-Time Fast Path vs. Idle `libzstd` Compaction

In QNX OS 8.0, synchronous message passing (`MsgSendv`) delivers the calling client thread's scheduling priority directly to the resource manager inside `ctp->info.priority`. `dev-zram` exploits this microkernel metadata to deliver **both** hard real-time write latency **and** deep archival compression ratios:

1. **Real-Time Callers (`ctp->info.priority >= --rt-prio-cutoff`, default `15`):** A Priority-25 robotics control loop or `slog2` writer *always* executes the deterministic microsecond fast path (`64-bit Zero Scan -> C11 LZ4 -> 4096 B Raw Fallback`), incrementing `rt_fastpath_writes` and never invoking heavier entropy coding on the `MsgSendv` critical path.
2. **Background Idle `libzstd` Compactor (`--bg-zstd`, Priority `8`):** A low-priority housekeeping thread scans cold `ZRAM_PAGE_COMPRESSED` (LZ4) pages, retains a reference to the LZ4 blob, **drops the stripe mutex**, decompresses and re-compresses the page with QNX SDP 8.0's native `libzstd` (`ZSTD_compress()` level 3), then re-locks and swaps the slot to `ZRAM_PAGE_ZSTD` only if Zstd saves `>= 64` bytes **and** the slot still points at the same LZ4 blob (so a concurrent RT write always wins).
3. **64-Stripe `PTHREAD_PRIO_INHERIT` Mutexes:** Every lock stripe is initialized with `pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT)` under `#ifdef __QNX__`, ensuring that if a Priority-25 thread touches a stripe momentarily held by the Priority-8 compactor during pointer swap, `procnto` immediately boosts the holder to Priority 25.

### 3. Sub-100 Microsecond Zero-Copy Copy-on-Write Snapshots (`DCMD_ZRAM_SNAPSHOT`)

When a robot arm detects a collision or an automotive ADAS node triggers an incident event, copying `16–32 MiB` of ring buffers to flash takes tens of milliseconds — far too slow when power may drop or control loops must stay active.

In `src/zram_store.c`, every compressed/raw page buffer carries a reference count (`refcount`). Calling `devctl(fd, DCMD_ZRAM_SNAPSHOT, ...)` (or `zramctl snapshot /dev/zram0`):
- Atomically clones the compact 4 KiB page-slot metadata table and increments buffer `refcount`s in **`<100 microseconds`** with **zero payload byte copying**!
- Immediately exposes a frozen, byte-exact read-only snapshot at **`/dev/zram0.snap`**.
- Any subsequent writes to live `/dev/zram0` allocate a fresh buffer and decrement the shared `refcount` (`snapshot_cow_faults++`), keeping `/dev/zram0.snap` 100% immutable for forensic inspection or trajectory replay.

---

## Module 4: Mounting QNX's Power-Safe Filesystem (`fs-qnx6.so` on `/mnt/zram`) (8 min)

Exposing raw `pread()`/`pwrite()` on `/dev/zram0` is great for custom daemons, but legacy applications expect a real POSIX directory tree (`/mnt/zram`) backed by QNX's transactionally power-safe **`fs-qnx6.so`** filesystem via **`devb-loopback`**.

Getting `devb-loopback` + `io-blk.so` + `mkqnx6fs` + `fs-qnx6.so` to mount cleanly atop a custom user-space Resource Manager on QNX OS 8.0 requires solving **four subtle QNX `io-blk` contracts** in `src/dev_zram.c`:

1. **`IOFUNC_PC_SYNC_IO` & `io_sync` Handler:** `devb-loopback`'s `setupfd()` checks `fpathconf(_PC_SYNC_IO)` and issues `fsync()`. Setting `block_node.mount.conf = IOFUNC_PC_SYNC_IO` and registering `io_funcs.sync = zram_io_sync` (returning `EOK`) prevents `setupfd()` from rejecting the backing store with `EINVAL` or falling back to read-only.
2. **The `S_IFREG` vs. `S_IFBLK` `st_size >> 9` Geometry Trap:** When `devb-loopback` attaches to a file path (`fd=/dev/zram0`), it inspects `fstat()`. By exposing `S_IFREG | 0660` with `attr.nbytes = disksize_bytes`, `mount.blocksize = 4096`, logical `st_blocks = disksize_bytes / 512` (never compressed bytes!), and handling `<sys/dcmd_cam.h>`'s `DCMD_CAM_DEVINFO` (`DEV_NON_ROTATING`, 4096-byte sectors), `mkqnx6fs` and `io-blk.so` compute exact logical disk geometry every time.
3. **512-Byte Boot Probe & Arbitrary Multi-IOV Scatter-Gather Transfers:** `io-blk.so` probes sector 0 with a 512-byte `_IO_XTYPE_OFFSET` `pread(fd, buf, 512, 0)` and later issues large multi-part `MsgSendv` scatter-gather flushes (`512 KiB+`). Looping `resmgr_msgread()` and `resmgr_msgwrite()` in chunks removes any fixed message-buffer ceiling.
4. **Concurrent Open Share Mode (`SH_DENYNO` / `denyno`):** Supporting concurrent `SH_DENYNO` opens alongside `/dev/zram0.stats` and `/dev/zram0.snap` lets operators run `zramctl status /dev/zram0` and `zramctl snapshot /dev/zram0` live without hitting `EBUSY` while `/mnt/zram` is actively mounted!

```sh
# Inside QNX OS 8.0: attach devb-loopback, format QNX6, and mount /mnt/zram
devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 \
  loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
mkqnx6fs -q /dev/lo0
mount -t qnx6 /dev/lo0 /mnt/zram
```

> [!WARNING] No `mkdir` Needed (or Possible) on a Read-Only IFS Root
> On `mkqnximage` QEMU targets the root filesystem is a read-only IFS, so `mkdir /mnt/zram` fails with `ENOSYS`. You don't need it: QNX mountpoints live in the process manager's pathname space, so `mount -t qnx6 /dev/lo0 /mnt/zram` creates `/mnt/zram` directly.

---

## Module 5: Host Testing & Dual-Architecture Cross-Compilation (`qcc`) (5 min)

### 1. Run Host Unit, Zstd Compaction & CoW Stress Tests (`gcc`)

Validate LZ4 + `libzstd` round-trip compression, 64-bit zero-page deduplication, unaligned cross-page Read-Modify-Write (`RMW`), `<100 us` CoW snapshot immutability under concurrent mutation, `ENOSPC` memory caps, and multi-threaded stress on Linux before deploying to QNX:

```bash
make test-host
```

### 2. Cross-Compile All QNX 8.0 Binaries (`x86_64` & `aarch64le`)

Compile `dev-zram`, `zramctl`, `zram-bench`, and `qnx-arm-rt-ctrl` for both `x86_64` (QEMU / industrial x86 IPCs) and `aarch64le` (Raspberry Pi 4/5 & automotive ARMv8 SoCs) using `qcc 12.2.0` (`-O2 -Wall -Wextra -Werror -std=gnu11`) linked against QNX SDP 8.0's native `-lzstd`:

```bash
set +u
source ~/qnx800/qnxsdp-env.sh
set -u

make qnx
ls -lh build/x86_64/ build/aarch64le/
```

---

## Module 6: Live QNX 8.0 QEMU Benchmark, CoW Snapshot & `/mnt/zram` Verification (7 min)

Deploy all QNX 8.0 binaries to the live VM and run the automated end-to-end verification pipeline (`scripts/verify_qnx_qemu.sh`), which validates the 6-profile benchmark, `--bg-zstd` background compaction, `<100 us` CoW snapshots, live `devb-loopback` + `fs-qnx6.so` `/mnt/zram` file integrity, and `tracelogger` kernel tracing:

```bash
./scripts/verify_qnx_qemu.sh
```

First, inspect the live QNX OS 8.0 target state (`examples/real_qnx8_qemu/uname_pidin.txt`) showing all three device nodes (`/dev/zram0`, `/dev/zram0.snap`, `/dev/zram0.stats`) and `dev-zram` (`pid 905239`) with its Priority-8 idle `libzstd` compactor thread (`tid 2` in `CONDVAR`) alongside four Priority-10 worker threads in `RECEIVE`:

```text
$ uname -a
QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64

$ ls -la /dev/zram0*
-rw-rw----  1 root root 33554432 2026-12-04 19:22 /dev/zram0
-r--r--r--  1 root root 33554432 2026-12-04 19:22 /dev/zram0.snap
-r--r--r--  1 root root      705 2026-12-04 19:22 /dev/zram0.stats

$ pidin -p dev-zram
     pid tid name                         prio STATE          Blocked
  905239   1 tmp/dev-zram                  10r SIGWAITINFO
  905239   2 tmp/dev-zram                   8r CONDVAR        (0x5df8e3b048)
  905239   5 tmp/dev-zram                  10r RECEIVE        1
  905239   6 tmp/dev-zram                  10r RECEIVE        1
  905239   8 tmp/dev-zram                  10r RECEIVE        1
  905239   9 tmp/dev-zram                  10r RECEIVE        1
```

Across all **6 embedded QNX profiles** (`zram_bench_report.json`), Priority-8 idle `libzstd` compaction (`896` Zstd pages, `944` background compactions) lifted effective compression to **`4.50x`** (**`77.19%` RAM saved**: `5,144,576 B` original → `1,142,033 B` compressed, `1,173,248 B` total RAM used), while `DCMD_ZRAM_SNAPSHOT` froze `/dev/zram0.snap` in **`34 us`** (`16` CoW faults verified byte-exact):

| QNX 8.0 Profile (`1,048,576 B` Input) | Fast-Path Stored | Fast-Path Ratio | Write (`MB/s`) | Read (`MB/s`) | Write `p50 / p99` (`us`) | Read `p50 / p99` (`us`) | CRC32 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`zero_bss`** (Zeroed BSS & Shmem) | `0 B` | **`4096.00x`** | `60.34` | `49.66` | `28.11 / 489.55` | `30.55 / 540.76` | `PASSED` |
| **`can_telemetry`** (CAN-FD Sensor Frames) | `383,713 B` | **`2.73x`** | `43.26` | `54.17` | `39.47 / 563.38` | `28.62 / 487.84` | `PASSED` |
| **`qnx_slog2`** (QNX `slog2` System Logs) | `207,935 B` | **`5.04x`** | `42.48` | `56.92` | `70.42 / 545.91` | `28.34 / 582.27` | `PASSED` |
| **`elf_binary`** (ELF64 Code & RODATA) | `502,652 B` | **`2.09x`** | `39.79` | `41.07` | `87.80 / 439.21` | `85.13 / 500.46` | `PASSED` |
| **`random_entropy`** (Encrypted / RNG Stream) | `1,048,576 B` | **`1.00x`** (Raw) | `65.33` | `55.29` | `28.27 / 430.49` | `32.10 / 412.75` | `PASSED` |
| **`robot_episode`** (Physical AI 500Hz Episode) | `400,774 B` | **`2.62x`** | `41.72` | `45.98` | `85.55 / 429.16` | `47.64 / 449.70` | `PASSED` |

And in `examples/real_qnx8_qemu/qnx6_mount_verify.txt`, mounting QNX's power-safe `fs-qnx6.so` at `/mnt/zram`, writing multi-megabyte `slog2`, ELF, and ring-buffer files, verifying `cksum` CRC32s, and running `zramctl status /dev/zram0` concurrently (`SH_DENYNO`, zero `EBUSY`) achieved **`7.91x` compression (`87.22%` RAM saved)**:

```text
$ devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &
$ mkqnx6fs -q /dev/lo0
$ mount -t qnx6 /dev/lo0 /mnt/zram
$ zramctl status /dev/zram0
Original Data:      3.21 MiB (3366912 B)
Compressed Data:    415.51 KiB (425485 B)
Total RAM Used:     420.08 KiB (430160 B)
Compression Ratio:  7.91x (RAM saved: 87.22%)
```

---

## Module 7: Live Physical AI 6-Axis Robot Arm Black-Box Showcase (5 min)

To demonstrate why priority-aware compressed RAM + `<100 us` CoW snapshots matter for **Physical AI and Embodied Robotics on QNX OS 8.0**, `demos/physical_ai_arm/` pairs a 3D **6-DOF articulated robot arm in MuJoCo** (WSL2 `WSLg` 60 FPS interactive viewer or `--headless-verify`) with **`qnx-arm-rt-ctrl`** (`src/qnx_arm_rt_ctrl.c`) running inside QNX OS 8.0 QEMU at **`500 Hz` (`2,000 us` period, Priority 25 `SCHED_FIFO`)**:

```bash
# Headless deterministic 6.0s verification (3,000 frames @ 500 Hz + collision @ t=4.0s)
./demos/physical_ai_arm/run_physical_ai_demo.sh --headless-verify

# Interactive 60 FPS 3D MuJoCo viewer on Windows 11 WSLg (press Space/C to inject collision!)
./demos/physical_ai_arm/run_physical_ai_demo.sh
```

### Closed-Loop Real-Time Flight Recorder Sequence

1. **500 Hz Deterministic Control + Zero-Flash Recording:** Every `2 ms`, MuJoCo sends joint positions `q[6]`, velocities `dq[6]`, and external contact torque over `TCP_NODELAY` (`:5555`) to QNX 8.0's Priority-25 `qnx-arm-rt-ctrl`, which computes PD joint torques `tau[6]` and streams CRC32-protected binary + diagnostic episode frames into `/dev/zram0` via the RT LZ4 fast path (`0` bytes written to flash!).
2. **`<1 ms` Active-Damping Collision Halt + `<100 us` CoW Freeze:** At `t = 4.0 s` (when the arm contacts an obstacle and external torque exceeds threshold), `qnx-arm-rt-ctrl` commands an immediate zero-velocity damping halt in **`<1 ms`** and invokes `devctl(zram_fd, DCMD_ZRAM_SNAPSHOT, ...)` in **`<100 us`**, freezing the pre-collision 3-second (`1,500`-frame) black-box window inside `/dev/zram0.snap`.
3. **Byte-Exact Forensic Trajectory Replay:** The client streams the frozen pre-collision frames straight out of `/dev/zram0.snap`, verifying every per-frame CRC32 checksum and replaying the exact 6-DOF motion leading up to impact!

### Verified Live QNX 8.0 Closed-Loop Telemetry (`physical_ai_episode_report.json`)

| Metric | Live QNX 8.0 QEMU Value | Verification Detail |
| :--- | :--- | :--- |
| **QNX RT Control Loop** | **`500 Hz` (`3,000` frames / `6.0 s`)** | `qnx-arm-rt-ctrl` (`SCHED_FIFO` prio 25, `ClockPeriod(250 us)`, `TIMER_ABSTIME` `2.000 ms` period) |
| **Wakeup Jitter & Deadlines** | **`p50 = 351.3 us`, `p99 = 514.85 us`** | `max = 859.7 us` against `2,000 us` budget — **`0` missed RT deadlines** |
| **Collision Halt Actuation** | **`393.55 us` (`< 1 ms`)** | Full detect -> active-damping compute -> `dev-zram` write -> CoW snapshot -> TCP `send()` at `t = 4.0 s` |
| **CoW Incident Snapshot** | **`76.0 us` (`< 100 us`)** | Zero-copy `DCMD_ZRAM_SNAPSHOT` (`952` post-collision CoW page splits, `3,000` RT fast-path writes) |
| **Black-Box Compression & Replay** | **`4.73x` (`0 B` Flash Writes)** | `8,388,608 B` -> `1,774,820 B` (`1,991` Zstd pages), **`1,500 / 1,500` `/dev/zram0.snap` frames CRC32-verified** |

---

## Module 8: Kernel Trace Proof (`tracelogger`) & `dev-zram Studio` Replay UI (3 min)

### 1. Inspecting Real `procnto-smp-instr` Microkernel Traces

Inspect `examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt` (captured via `/system/bin/tracelogger -w -n 0 -F 2 -s 2 -f /dev/shmem/zram_trace.kev` and decoded with host `traceprinter`) to observe `dev-zram`'s `MSG_RECEIVEV`, `USREVENT` (`TraceEvent()`), and `MSG_REPLYV` kernel transitions across CPU cores:

```bash
head -n 45 examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt
```

Here is an authentic slice from `examples/real_qnx8_qemu/qnx8_kernel_trace_excerpt.txt` (`TRACEPRINTER version 1.02`, `TRACE_SYS_RELEASE:: 8.0.0`, `TRACE_CYCLES_PER_SEC:: 3477138303` / `3.477 GHz` TSC) showing `dev-zram` (`pid 905239`, worker thread `zram-worker`) recording caller priority inside its `USREVENT:EVENT:101` trace marker and replying `4096` bytes via `MSG_REPLYV/15`:

```trace
t:0x105b02799a CPU:00 PROCESS  :PROCCREATE_NAME  ppid:905238 pid:905239 name:tmp/dev-zram
...
t:0x105b4b67e9 CPU:01 USREVENT :EVENT:101        STR:"zram read off=0xf000 len=4096 prio=10"
t:0x105b4b71d4 CPU:01 KER_CALL :MSG_REPLYV/15    rcvid:0x00000001 sparts:1 status:0x0000000000001000
t:0x105b4b77a6 CPU:01 COMM     :REPLY_MESSAGE    tid:1 pid:8089625
t:0x105b4b7fac CPU:01 KER_CALL :MSG_RECEIVEV/14  chid:0x00000001 rparts:1
t:0x105b4b867f CPU:01 KER_EXIT :MSG_SENDV/11     status:4096
t:0x105b4be7e1 CPU:00 PROCESS  :PROCTHREAD_NAME  pid:905239 tid:3 name:zram-worker
```

### 2. Exploring Page Compaction & 6-DOF Incident Replay in `dev-zram Studio` (`web/`)

Launch the upgraded **React 19 + TypeScript + Vite 6 + Tailwind CSS 4** telemetry studio:

```bash
cd ~/projects/dev-zram/web
npm install
npm test
npm run build
npm run dev
```

Inside **`dev-zram Studio · QNX SDP 8.0`**, you can inspect:
- **Dual-Tier 256-Page 4 KiB Heatmap:** Color-coded across all 5 states (`zero` = cyan, `compressed` LZ4 = emerald, `zstd` compacted = violet, `raw` = amber, `free` = slate), plus `<100 us` CoW snapshot and mounted `/mnt/zram` QNX6 verification badges.
- **6-Profile Throughput & `MsgSend` Latency Comparison:** Including the `robot_episode` (*Physical AI 500Hz Episode*) workload alongside `zero_bss`, `can_telemetry`, `qnx_slog2`, `elf_binary`, and `random_entropy`.
- **Physical AI Incident Snapshot & Trajectory Replay Panel:** Scrub or play through the frozen `/dev/zram0.snap` pre-collision 6-DOF joint trajectories and external collision torque spike with live 6-joint angle gauges!

When finished testing on QEMU, shut down the background VM cleanly:

```bash
cd ~/projects/dev-zram
./scripts/stop_qemu.sh
```
