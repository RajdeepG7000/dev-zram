# Judge Technical Q&A Cheatsheet — `dev-zram` on QNX OS 8.0

*All empirical metrics cited below were **measured on QNX 8.0 QEMU + KVM** (`QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, hardware `ClockCycles()` timing) and stored in `examples/real_qnx8_qemu/`.*

---

### Q1. Why not implement transparent anonymous swap or MMU page-fault compression?
- **Architectural Reason:** QNX keeps all memory in physical RAM (there's no swap), and SDP 8.0 also discontinued [on-demand paging](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/kernel.html) for more predictable timing — trapping arbitrary pointer dereferences on an MMU page fault would inject decompression and lock delays directly into worst-case execution time (`WCET`) analysis.
- **Our Design:** `dev-zram` never touches `procnto`'s virtual-memory fault path. Hard-RT code, stacks, and control state stay wired in physical DRAM (`mlockall(MCL_CURRENT | MCL_FUTURE)`), while applications **explicitly opt in** to compressed storage via POSIX `write`/`pwrite` on `/dev/zram0` or file I/O on `/mnt/zram` (`fs-qnx6.so`), keeping compression on explicit storage IPC boundaries (`MsgSendv`).

### Q2. Doesn't `dev-zram` also reserve its RAM upfront, just like `devb-ram`? Then what do you actually save?
- **Yes — and we say so explicitly.** Both `devb-ram` and `dev-zram` reserve and prefault a fixed physical arena at startup, and `dev-zram` makes zero runtime `malloc` calls afterward. The benefit is **more logical data stored per reserved MiB**, not a smaller boot-time DRAM footprint.
- **Measured apples-to-apples (`baseline_vs_devbram_report.json`):** With `16 MiB` (`16,777,216 B`) reserved for each and identical `zram-bench --raw-bench` 4 KiB I/O (no `zram`-specific `devctl()` calls):
  - Live QNX `slog2` logs: `devb-ram` stores `16.0 MiB` vs **`dev-zram` `46.64 MiB` (`2.92x`)**; throughput `104.87 -> 111.57 MB/s` W (`+6.39%`), `137.39 -> 119.85 MB/s` R (`-12.77%`).
  - Mixed live QNX (`slog2` + decoded trace + `procnto-smp-instr` ELF): `16.0 MiB` vs **`27.12 MiB` (`1.70x`)**; throughput `113.57 -> 90.70 MB/s` W (`-20.14%`), `137.25 -> 122.86 MB/s` R (`-10.48%`).
  - At `ENOSPC`, `dev-zram`'s slab held `16,772,523 B` / `16,765,215 B` of its `16,777,216 B` arena, `runtime_malloc_calls = 0`.

### Q3. Can `dev-zram` fragment the heap or call `malloc()`/`calloc()` on `io_write`, `open()`, or thread bursts?
- **Static zero-heap resource manager (`src/dev_zram.c`, `src/zram_store.c`, `src/zram_lz4.c`):**
  1. **Page store & codecs:** `zram_store_create()` pre-allocates and prefaults a single `mmap(..., MAP_PRIVATE | MAP_ANON, ...)` arena bounded by `mem_limit_bytes`, an out-of-band `zram_blob_t` pool, stack-allocated `LZ4_stream_t` (`LZ4_compress_fast_extState`), and pre-warmed `ZSTD_CCtx` / `ZSTD_DCtx[16]` contexts.
  2. **Dispatch & open/close paths:** `thread_pool_create()` uses `POOL_FLAG_RESERVE` with `lo_water = hi_water = maximum = num_threads`, and `iofunc_funcs_t` registers a static 64-slot bitmap OCB allocator (`zram_ocb_calloc`/`zram_ocb_free`), so even `open()`/`close()` perform zero `libc` heap calls.
- **Exact slab accounting:** **12 fixed size classes** (`128..4096 B`), each slot charged its physical backing-page share (`ZRAM_PAGE_SIZE / cap_slots`), emptied 4 KiB pages returned in O(1). The 50,000-op variable-entropy churn passes under host ASan/LeakSanitizer/UBSan **and natively on QNX 8.0** (`qnx_target_unit_tests.txt`, `target=QNX`): `12/12` classes, `100%` refill -> `0 B` reset, **`runtime_malloc_calls = 0`**. On `zram-bench`, CoW-safe Zstd achieves `4.51x` payload and `69.05%` fewer slab bytes than logical data (`3.23x` data per slab MiB).

### Q4. What happens if `dev-zram` crashes? Does it take the system down?
- **No — measured (`crash_isolation_report.json`).** `scripts/verify_crash_isolation.sh` ran a Priority-25 `mlockall()` `500 Hz` loop on Core 1 for `2,500` cycles while a Core-0 client streamed writes, then killed `dev-zram` with `SIGKILL` twice:
  - `2/2` restarts succeeded across `3` distinct PIDs (`1228822 -> 1658904 -> 2121752`), recovery `21.76 ms` and `22.75 ms` (**mean `22.26 ms`**) until `/dev/zram0` and `.stats` were back online and passing write/readback.
  - The client saw `1` clean error during the outage (`73` batches succeeded), `post_restart_io_verified = true`, `kernel_panic = false`.
  - Core 1: **`0` deadline misses**, `p50 = 43.46 us`, `p99 = 212.79 us`, `max = 1,068.85 us`.
- **Honest caveat:** `dev-zram` is a RAM disk, so data written before a crash is lost unless a snapshot was flushed elsewhere; the point is that the fault is contained to one process and recovery is fast.

### Q5. Can heavy `/dev/zram0` compression, Zstd compaction, or snapshots perturb a hard real-time control loop?
- **3-layer isolation (`src/dev_zram.c`, `tools/qnx_arm_rt_ctrl.c`):** memory wiring (`mlockall` + prefaulted stacks/rings), lock-free producer decoupling (Priority-25 loop makes zero socket/file/`snprintf` calls), and core pinning (`dev-zram --runmask 0x1` + Priority-8 `--bg-zstd` on Core 0; `--rt-core 1` for the loop).
- **Measured A/B (`rt_isolation_ab_report.json`):** Over `2,000` cycles at `500 Hz`, idle Core 0 gave `p50 = 48.53 us`, `p99 = 246.90 us`, `max = 1,003.29 us`, **`0` misses**; with `162,816` Core-0 writes, `20,096` reads, `315` Zstd compactions, and `27` CoW snapshots (`46 us`): `p50 = 32.58 us`, **`p99 = 255.80 us` (`+8.90 us`)**, `max = 998.20 us`, **`0` misses**, `runtime_malloc_calls = 0`.

### Q6. How do you prevent priority inversion, and why 16 lock stripes instead of 64? How fast are snapshots really?
- **Lock-dropped codecs + `PTHREAD_PRIO_INHERIT`:** zero detection, `LZ4_compress_fast_extState`, and background `ZSTD_compressCCtx` all run **outside** the stripe mutex; each stripe mutex guards only an O(1) slot swap and boosts a preempted holder inside `procnto`. The 8-thread concurrent stress test passes natively on QNX (`qnx_target_unit_tests.txt`).
- **Why `16` stripes:** `PTHREAD_PRIO_INHERIT` mutexes trap into `procnto` via `SyncMutexLock` (~`1.5–1.8 us` per trap under KVM). `64` stripes required `130` traps per atomic `DCMD_ZRAM_SNAPSHOT` (`101 us` under load); `16` stripes (still `4x` our 4-thread pool) cut traps `4x`.
- **Headline: `< 50 us` worst-case snapshot latency measured.** Exact range `1–46 us`: `1 us` in `hello-cow-snap`, `5 us` in `zram-bench`, `15.0 us` in the 6-DOF arm episode (`947` CoW faults), `46 us` under 162k-write saturation.

### Q7. Is caller priority preserved when writing files through `/mnt/zram` (`fs-qnx6.so`)?
- **No — only direct `/dev/zram0` clients.** Direct `write()`/`pwrite()` on `/dev/zram0` (e.g., our Priority-16 recorder: **`2,995 / 2,995` `rt_fastpath_writes`**) delivers the client's priority in `ctp->info.priority` (`>= --rt-prio-cutoff`, default `15`). Writes under `/mnt/zram` pass through `fs-qnx6.so` / `io-blk.so` / `devb-loopback` workers and carry the block driver's priority. Synchronous writes always use `liblz4`; `libzstd` runs asynchronously at Priority 8.

### Q8. What happens with incompressible data (JPEG, H.264, RNG) or when `--mem-limit` is reached?
- **Entropy cutoff (`ZRAM_RAW_FALLBACK_BYTES = 4032U`):** any 4 KiB page whose LZ4 output reaches `>= 4,032 B` is stored raw in a `4096 B` slot (zero header overhead) and marked `ZRAM_SLOT_ZSTD_INELIGIBLE`. Confirmed on real `comma2k19` dashcam PNG+JPEG controls (`1.00x`).
- **Deterministic ceiling (`ENOSPC`):** limits above `slab_arena_bytes` are rejected (`EINVAL`), and writes at the ceiling recycle unshared blobs in place or return `ENOSPC` (logged once to `slog2` code `102`) — exactly what the `devb-ram` fill-to-`ENOSPC` comparison exercises.

### Q9. How does `dev-zram` enforce least privilege, and is this ISO 26262 freedom from interference?
- **MMU isolation + `procmgr_ability()` (`src/dev_zram.c`, `slog2_zram_excerpt.txt`):** Unlike monolithic Linux `zram` (`Ring 0`), `dev-zram` runs in user space (`Ring 3`), pinned to housekeeping cores. After attaching `/dev/zram0*` and starting its static pool, it calls **`procmgr_ability()`** with `PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK` across `SPAWN`, `FORK`, `PATHSPACE`, `MOUNTIFS`, `SETUID`, `SETGID`, `CHROOT`, `REBOOT`, and `MEM_PHYS`, so a faulty storage process cannot spawn processes, alter pathspace, or map physical memory.
- **Honest scope:** these mechanisms, plus the A/B and `SIGKILL` crash-restart measurements, **support** freedom-from-interference arguments. Formal ISO 26262 certification requires safety-process qualification, which this hackathon project does not claim.

### Q10. Did you run this on real hardware or `aarch64le`?
- **Cross-compiled cleanly for `aarch64le` (e.g., Raspberry Pi 5); runtime-verified on QNX OS 8.0 `x86_64` QEMU + KVM only.** All `12` QNX binaries (`dev-zram`, `zramctl`, `zram-bench`, `hello-cow-snap`, `test-store-qnx`, `qnx-arm-rt-ctrl` for both architectures) build with zero warnings under `-Werror`, and every timing is labeled **`Measured on QNX 8.0 QEMU + KVM`**.

### Q11. How realistic are your compression ratios and the robot demo?
- **Real data + independent check (`real_data_report.json`):** `11.32 MB` across `13` real files (`slog2info`, `.kev` + decoded traces, `procnto-smp-instr`/`libc.so.6`/`bzip2`, a `dumper` core, MIT `comma2k19` CAN + `OpenDBC`, Apache-2.0 `LeRobot` telemetry, simulated MuJoCo telemetry, PNG/JPEG controls), reported **with and without zero pages** (`1.81x` / `1.72x` LZ4; `2.33x` / `2.21x` Zstd) and checked against the 4 KB `lz4` CLI (`1.80x`).
- **Robot demo:** explicitly labeled **simulated robot episodes** (MuJoCo physics); the QNX control loop, recorder, and `dev-zram` are real: `2,995` frames @ `500 Hz`, `p50 = 45.80 us`, `p99 = 188.69 us`, `max = 1,073.56 us`, `0` misses, `0` SPSC drops, collision at `t = 3.99 s`, `collision_halt_scope = "qnx_internal_detect_to_halt_cmd"` = `0.17 us`, `15.0 us` snapshot, `4.21x`, `1,500/1,500` CRC32 replay.
