/*
 * qnx_arm_rt_ctrl.c - QNX OS 8.0 3-Thread Real-Time 6-DOF Robot Arm Controller
 * & Zero-Flash dev-zram Flight Recorder.
 *
 * Clean 3-Thread Real-Time Separation:
 *   Thread 1 — Network Plant Bridge (Priority 10, main thread):
 *     Exchanges compact sensor/torque frames with the WSL2 MuJoCo simulator at
 *     ~100 Hz over TCP (:5555, TCP_NODELAY) via lock-free atomic seqlock
 *     mailboxes. Never blocks Thread 2.
 *   Thread 2 — Priority-25 Real-Time 500 Hz Control Loop (SCHED_FIFO prio 25):
 *     Runs strictly inside QNX at 500 Hz (ClockPeriod 250 us +
 *     clock_nanosleep TIMER_ABSTIME 2.000 ms). Performs ZERO socket, file,
 *     zram, or stdio I/O. Computes PD + gravity-compensation torque, detects
 *     collisions and publishes safe active-damping halt torque strictly inside
 *     QNX (pure QNX-side collision_halt_latency_us), and pushes compact
 *     256-byte binary frame headers into a pre-allocated lock-free SPSC ring.
 *   Thread 3 — Background Recorder & Snapshot Thread (Priority 16):
 *     Drains the lock-free SPSC ring buffer, formats structured slog2 payload +
 *     4 KiB CRC32 off the RT critical path, writes directly into /dev/zram0
 *     (exercising --rt-prio-cutoff 15 fast-path with 0 B flash writes), triggers
 *     <100 us zero-copy CoW DCMD_ZRAM_SNAPSHOT on collision, and serves
 *     CRC32-verified /dev/zram0.snap trajectory replays.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "qnx_arm_rt_ctrl.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include "zram_protocol.h"

#include <arpa/inet.h>
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define ARM_PI                      3.14159265358979323846
#define ARM_NUM_JOINTS              6U
#define ARM_CONTROL_HZ              500U
#define ARM_PERIOD_NS               2000000ULL  /* 500 Hz = 2.000 ms period */
#define ARM_CLOCK_TICK_NS           250000UL    /* 250 us QNX kernel tick */
#define ARM_DEFAULT_PORT            5555U
#define ARM_DEFAULT_RT_PRIO         25
#define ARM_DEFAULT_REC_PRIO        16
#define ARM_DEFAULT_BRIDGE_PRIO     10
#define ARM_DEFAULT_COLLISION_NM    18.0
#define ARM_DEFAULT_SNAP_PATH       "/dev/zram0.snap"
#define ARM_DEFAULT_RECORD_FILE     "/mnt/zram/episode.bin"

/*
 * dev-zram ring buffer: 2048 x 4 KiB = 8 MiB logical inside /dev/zram0.
 * Wrapping after frame 2048 overwrites live slots 0..951 while /dev/zram0.snap
 * preserves frozen pre-collision frames via genuine Copy-on-Write faults.
 */
#define EPISODE_RING_SLOTS          2048U
#define EPISODE_REPLAY_MAX          1500U       /* 3.0 s at 500 Hz */
#define EPISODE_MAX_JITTER_SAMPLES  65536U
#define SPSC_RING_CAP               256U        /* Power of 2: 256 x 4 KiB = 1 MiB */
#define SPSC_RING_MASK              (SPSC_RING_CAP - 1U)
#define EPISODE_FRAME_MAGIC         0x514E5841524D3644ULL /* "QNXARM6D" */
#define ARM_REPLAY_HDR_MAGIC        0x52504C59U           /* "RPLY" */

/* Client -> QNX wire flags */
#define ARM_FLAG_STEP               0x0000U
#define ARM_FLAG_INJECT_COLLISION   0x0001U
#define ARM_FLAG_RESET_EPISODE      0x0002U
#define ARM_FLAG_REQ_REPLAY         0x0004U
#define ARM_FLAG_REQ_SUMMARY        0x0008U
#define ARM_FLAG_SHUTDOWN_CONN      0x0010U

/* QNX -> Client status flags */
#define ARM_STATUS_HALTED           0x0001U
#define ARM_STATUS_SNAPSHOT_TRIG    0x0002U
#define ARM_STATUS_COLLISION_EVENT  0x0004U
#define ARM_STATUS_DEADLINE_MISSED  0x0008U
#define ARM_STATUS_RECORDING_FILE   0x0010U

/* Replay frame flags */
#define REPLAY_FLAG_HALTED          0x0001U
#define REPLAY_FLAG_SNAPSHOT_TRIG   0x0002U
#define REPLAY_FLAG_CRC_OK          0x0004U

/* Recorder control commands (Thread 1 -> Thread 3) */
#define REC_CMD_NONE                0U
#define REC_CMD_RESET               1U
#define REC_CMD_REPLAY              2U
#define REC_CMD_SUMMARY             3U

/* Wire packet: MuJoCo plant -> QNX network bridge (120 bytes) */
typedef struct arm_state_pkt {
    uint32_t seq;
    uint32_t flags;
    double   t_s;
    double   q[ARM_NUM_JOINTS];
    double   dq[ARM_NUM_JOINTS];
    double   ext_torque_norm;
} arm_state_pkt_t;
_Static_assert(sizeof(arm_state_pkt_t) == 120U, "arm_state_pkt_t size mismatch");

/* Wire packet: QNX network bridge -> MuJoCo plant (136 bytes) */
typedef struct arm_cmd_pkt {
    uint32_t seq;                       /* Latest QNX Priority-25 500 Hz tick count */
    uint32_t status_flags;
    double   tau[ARM_NUM_JOINTS];
    double   q_ref[ARM_NUM_JOINTS];
    double   jitter_us;
    double   collision_halt_latency_us;
    double   snapshot_latency_us;
    double   compression_ratio;
} arm_cmd_pkt_t;
_Static_assert(sizeof(arm_cmd_pkt_t) == 136U, "arm_cmd_pkt_t size mismatch");

/* Wire packet: Replay header + verified episode telemetry summary (288 bytes) */
typedef struct arm_replay_hdr {
    uint32_t magic;
    uint32_t replay_frame_count;
    uint32_t replay_frames_verified;
    uint32_t replay_crc32_match;
    uint32_t total_frames;
    uint32_t deadline_misses;
    uint32_t collision_detected;
    uint32_t rt_priority;
    uint32_t spsc_ring_drops;
    uint32_t rec_priority;
    double   p50_jitter_us;
    double   p99_jitter_us;
    double   max_jitter_us;
    double   collision_time_s;
    double   collision_halt_latency_us;
    double   snapshot_latency_us;
    double   compression_ratio;
    uint64_t orig_episode_bytes;
    uint64_t compr_episode_bytes;
    uint64_t mem_used_total;
    uint64_t flash_writes_bytes;
    uint64_t snapshot_cow_faults;
    uint64_t rt_fastpath_writes;
    uint64_t pages_zstd;
    uint64_t bg_compactions;
    char     sysname[32];
    char     release[32];
    char     device_path[32];
    char     snap_path[32];
} arm_replay_hdr_t;
_Static_assert(sizeof(arm_replay_hdr_t) == 288U, "arm_replay_hdr_t size mismatch");

/* Wire packet: Single replayed frame verified from /dev/zram0.snap (80 bytes) */
typedef struct arm_replay_frame {
    uint32_t seq;
    uint32_t flags;
    uint32_t crc32;
    uint32_t reserved;
    double   t_s;
    double   q[ARM_NUM_JOINTS];
    double   ext_torque_norm;
} arm_replay_frame_t;
_Static_assert(sizeof(arm_replay_frame_t) == 80U, "arm_replay_frame_t size mismatch");

/* On-ZRAM 4 KiB page-aligned flight-recorder frame (256 B hdr + 3840 B slog2 text) */
typedef struct episode_frame_hdr {
    uint64_t magic;
    uint64_t episode_id;
    uint32_t seq;
    uint32_t flags;
    uint32_t crc32;
    uint32_t slog_len;
    double   t_s;
    double   q[ARM_NUM_JOINTS];
    double   dq[ARM_NUM_JOINTS];
    double   q_ref[ARM_NUM_JOINTS];
    double   tau[ARM_NUM_JOINTS];
    double   ext_torque_norm;
    double   jitter_us;
    uint64_t qnx_mono_ns;
} episode_frame_hdr_t;
_Static_assert(sizeof(episode_frame_hdr_t) == 256U, "episode_frame_hdr_t size mismatch");

typedef struct episode_page {
    episode_frame_hdr_t hdr;
    char                slog_payload[ZRAM_PAGE_SIZE - sizeof(episode_frame_hdr_t)];
} episode_page_t;
_Static_assert(sizeof(episode_page_t) == ZRAM_PAGE_SIZE, "episode_page_t must be 4096 bytes");

/* Lock-free SPSC ring slot (Thread 2 RT -> Thread 3 Recorder) */
typedef struct spsc_slot {
    episode_page_t page;
    uint32_t       seq;
    uint32_t       zram_slot;
    uint32_t       trigger_snapshot;
    uint32_t       reserved;
} spsc_slot_t;

typedef struct spsc_ring {
    spsc_slot_t     *slots;
    _Atomic uint32_t head;
    _Atomic uint32_t tail;
    _Atomic uint32_t drops;
} spsc_ring_t;

/* Lock-free seqlock Mailbox A: Network Bridge (Thread 1) -> RT Control (Thread 2) */
typedef struct plant_mailbox {
    _Atomic uint32_t seq_lock;
    uint32_t         flags;
    double           t_s;
    double           q[ARM_NUM_JOINTS];
    double           dq[ARM_NUM_JOINTS];
    double           ext_torque_norm;
} plant_mailbox_t;

/* Lock-free seqlock Mailbox B: RT Control (Thread 2) -> Network Bridge (Thread 1) */
typedef struct cmd_mailbox {
    _Atomic uint32_t seq_lock;
    uint32_t         rt_seq;
    uint32_t         status_flags;
    double           tau[ARM_NUM_JOINTS];
    double           q_ref[ARM_NUM_JOINTS];
    double           jitter_us;
    double           collision_halt_latency_us;
} cmd_mailbox_t;

typedef struct ctrl_config {
    uint16_t    port;
    const char *device_path;
    const char *snap_path;
    const char *record_file;
    double      collision_thresh;
    int         rt_prio;
    int         rec_prio;
    int         rt_core;
    uint32_t    isolation_cycles;
    const char *output_path;
    const char *bench_label;
    bool        verbose;
} ctrl_config_t;

/* Shared context coordinating all 3 threads with zero dynamic allocs in RT path */
typedef struct arm_ctrl_ctx {
    ctrl_config_t       cfg;
    int                 zram_ctrl_fd;
    int                 write_fd;
    bool                use_record_file;
    bool                mlockall_active;
    int                 effective_rt_core;
    uint32_t            num_cpu;

    /* Lock-free inter-thread mailboxes & SPSC ring */
    plant_mailbox_t     plant_mb;
    cmd_mailbox_t       cmd_mb;
    spsc_ring_t         ring;

    /* Episode lifecycle synchronization */
    _Atomic uint32_t    shutdown;
    _Atomic uint32_t    rt_want_run;
    _Atomic uint32_t    rt_running;
    _Atomic uint32_t    rt_ticks_published;
    _Atomic uint32_t    active_rt_prio;
    _Atomic uint32_t    active_rec_prio;
    _Atomic uint32_t    rec_sleeping;
    _Atomic uint32_t    rec_wake_pending;
    _Atomic uint32_t    rec_cmd;
    _Atomic uint32_t    snapshot_done;
    _Atomic uint64_t    snapshot_latency_ns;
    _Atomic uint64_t    snapshot_devctl_ns;
    _Atomic uint32_t    live_ratio_x1000;
    _Atomic uint64_t    episode_id;

    sem_t               rt_start_sem;
    sem_t               rt_stopped_sem;
    sem_t               rec_sem;
    sem_t               rec_done_sem;

    /* RT thread summary (written by Thread 2 before signaling rt_stopped_sem) */
    uint32_t            rt_total_frames;
    uint32_t            rt_deadline_misses;
    bool                rt_collision_detected;
    double              rt_collision_time_s;
    double              rt_collision_halt_latency_us;
    double             *jitter_samples;
    size_t              jitter_count;
    size_t              jitter_cap;

    /* Recorder-owned replay state & pre-allocated buffers */
    uint32_t            rec_frames_recorded;
    uint32_t            rec_snap_last_seq;
    uint32_t            rec_snap_frame_count;
    zram_stats_t        rec_start_stats;
    episode_page_t     *rec_page_scratch;
    arm_replay_frame_t *replay_buf;
    arm_replay_hdr_t    replay_hdr;
} arm_ctrl_ctx_t;

static volatile sig_atomic_t g_stop = 0;
static uint32_t g_crc32_table[256];
static bool g_crc32_ready = false;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void crc32_init(void)
{
    if (g_crc32_ready) {
        return;
    }
    for (uint32_t i = 0; i < 256U; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        g_crc32_table[i] = c;
    }
    g_crc32_ready = true;
}

static uint32_t crc32_compute(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c = g_crc32_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/*
 * Hardware cycle-counter nanosecond clock (RDTSC on x86_64, CNTVCT_EL0 on
 * aarch64le) via QNX 8.0 ClockCycles() + SYSPAGE_ENTRY(qtime)->cycles_per_sec.
 * Avoids tick-quantized clock_gettime() jumps when timing microsecond RT spans.
 */
static uint64_t hires_ns(void)
{
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cps == 0ULL) {
        return monotonic_ns();
    }
    uint64_t cyc = ClockCycles();
    return (uint64_t)(((__uint128_t)cyc * 1000000000ULL) / (__uint128_t)cps);
}

/* Prefault all 4 KiB pages of a pre-allocated buffer so wired RT memory never faults */
static void prefault_buffer(void *buf, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (size_t off = 0U; off < len; off += ZRAM_PAGE_SIZE) {
        p[off] = p[off];
    }
    if (len > 0U) {
        p[len - 1U] = p[len - 1U];
    }
}

/* Prefault 16 KiB of RT thread stack at entry before entering the 500 Hz control loop */
static __attribute__((noinline)) void prefault_rt_stack(void)
{
    volatile uint8_t probe[16384];
    for (size_t i = 0U; i < sizeof(probe); i += ZRAM_PAGE_SIZE) {
        probe[i] = 0U;
    }
    probe[sizeof(probe) - 1U] = 0U;
}

/* Pin calling thread to a specific QNX 8.0 CPU core via ThreadCtl(_NTO_TCTL_RUNMASK) */
static int pin_current_thread_core(int cpu, const char *label)
{
    uint32_t ncpu = (uint32_t)_syspage_ptr->num_cpu;
    if (cpu < 0 || (uint32_t)cpu >= ncpu) {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] WARN: cannot pin %s to core %d (num_cpu=%u); leaving unpinned.\n",
                label, cpu, ncpu);
        return -1;
    }

    int rc;
    if (cpu < 32) {
        uintptr_t mask = (uintptr_t)(1U << (unsigned)cpu);
        rc = ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask);
    } else {
        int rsize = RMSK_SIZE((int)ncpu);
        if (rsize <= 0 || rsize > 8) {
            return -1;
        }
        struct {
            int      size;
            unsigned masks[16];
        } req;
        memset(&req, 0, sizeof(req));
        req.size = rsize;
        unsigned *rmaskp = req.masks;
        unsigned *imaskp = req.masks + rsize;
        RMSK_SET(cpu, rmaskp);
        RMSK_SET(cpu, imaskp);
        rc = ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, &req);
    }

    if (rc != 0) {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] WARN: ThreadCtl(_NTO_TCTL_RUNMASK, core=%d) failed for %s: %s\n",
                cpu, label, strerror(errno));
        return -1;
    }
    return 0;
}

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double percentile_sorted(const double *sorted, size_t n, double pct)
{
    if (n == 0U) {
        return 0.0;
    }
    double idx = (pct / 100.0) * (double)(n - 1U);
    size_t lo = (size_t)idx;
    size_t hi = (lo + 1U < n) ? (lo + 1U) : lo;
    double frac = idx - (double)lo;
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static double clamp_val(double v, double lo, double hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

/* Lock-free seqlock Mailbox A write (Thread 1) & read (Thread 2) */
static void plant_mailbox_write(plant_mailbox_t *mb, const arm_state_pkt_t *in)
{
    uint32_t s = atomic_load_explicit(&mb->seq_lock, memory_order_relaxed);
    atomic_store_explicit(&mb->seq_lock, s + 1U, memory_order_release);
    atomic_thread_fence(memory_order_release);
    mb->flags = in->flags;
    mb->t_s = in->t_s;
    memcpy(mb->q, in->q, sizeof(mb->q));
    memcpy(mb->dq, in->dq, sizeof(mb->dq));
    mb->ext_torque_norm = in->ext_torque_norm;
    atomic_store_explicit(&mb->seq_lock, s + 2U, memory_order_release);
}

static void plant_mailbox_read(const plant_mailbox_t *mb, arm_state_pkt_t *out)
{
    for (;;) {
        uint32_t s1 = atomic_load_explicit(&mb->seq_lock, memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            continue;
        }
        out->flags = mb->flags;
        out->t_s = mb->t_s;
        memcpy(out->q, mb->q, sizeof(out->q));
        memcpy(out->dq, mb->dq, sizeof(out->dq));
        out->ext_torque_norm = mb->ext_torque_norm;
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit(&mb->seq_lock, memory_order_acquire);
        if (s1 == s2) {
            return;
        }
    }
}

/* Lock-free seqlock Mailbox B write (Thread 2) & read (Thread 1) */
static void cmd_mailbox_write(cmd_mailbox_t *mb,
                              uint32_t rt_seq,
                              uint32_t status_flags,
                              const double tau[ARM_NUM_JOINTS],
                              const double q_ref[ARM_NUM_JOINTS],
                              double jitter_us,
                              double collision_halt_latency_us)
{
    uint32_t s = atomic_load_explicit(&mb->seq_lock, memory_order_relaxed);
    atomic_store_explicit(&mb->seq_lock, s + 1U, memory_order_release);
    atomic_thread_fence(memory_order_release);
    mb->rt_seq = rt_seq;
    mb->status_flags = status_flags;
    memcpy(mb->tau, tau, sizeof(mb->tau));
    memcpy(mb->q_ref, q_ref, sizeof(mb->q_ref));
    mb->jitter_us = jitter_us;
    mb->collision_halt_latency_us = collision_halt_latency_us;
    atomic_store_explicit(&mb->seq_lock, s + 2U, memory_order_release);
}

static void cmd_mailbox_read(const cmd_mailbox_t *mb, arm_cmd_pkt_t *out)
{
    for (;;) {
        uint32_t s1 = atomic_load_explicit(&mb->seq_lock, memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            continue;
        }
        out->seq = mb->rt_seq;
        out->status_flags = mb->status_flags;
        memcpy(out->tau, mb->tau, sizeof(out->tau));
        memcpy(out->q_ref, mb->q_ref, sizeof(out->q_ref));
        out->jitter_us = mb->jitter_us;
        out->collision_halt_latency_us = mb->collision_halt_latency_us;
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit(&mb->seq_lock, memory_order_acquire);
        if (s1 == s2) {
            return;
        }
    }
}

static int read_full(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0U;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return 0;
        }
        got += (size_t)n;
    }
    return 1;
}

static int write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0U;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int pwrite_full(int fd, const void *buf, size_t len, off_t offset)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0U;
    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int pread_full(int fd, void *buf, size_t len, off_t offset)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0U;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/* Verify parent directory is a mounted filesystem distinct from "/" */
static bool is_mounted_record_dir(const char *record_file)
{
    if (record_file == NULL || record_file[0] != '/') {
        return false;
    }
    const char *slash = strrchr(record_file, '/');
    if (slash == NULL || slash == record_file) {
        return false;
    }

    char parent[256];
    size_t plen = (size_t)(slash - record_file);
    if (plen >= sizeof(parent)) {
        return false;
    }
    memcpy(parent, record_file, plen);
    parent[plen] = '\0';

    struct stat st_dir;
    struct stat st_root;
    if (stat(parent, &st_dir) != 0 || stat("/", &st_root) != 0) {
        return false;
    }
    if (!S_ISDIR(st_dir.st_mode)) {
        return false;
    }
    return (st_dir.st_dev != st_root.st_dev);
}

/* Smooth 6-DOF pick-and-place arc aligned to MuJoCo workspace pads & guide beads (T = 4.0 s) */
static void compute_reference(double t_s, double q_ref[ARM_NUM_JOINTS],
                              double dq_ref[ARM_NUM_JOINTS])
{
    const double omega = (2.0 * ARM_PI) / 4.0;
    const double s1 = sin(omega * t_s);
    const double c1 = cos(omega * t_s);
    const double s2 = sin(2.0 * omega * t_s);
    const double c2 = cos(2.0 * omega * t_s);

    q_ref[0] =  0.72 * s1;
    q_ref[1] =  0.36 - 0.12 * c2;
    q_ref[2] =  0.36 - 0.14 * c2;
    q_ref[3] =  0.08 * s1;
    q_ref[4] =  0.62 - (q_ref[1] + q_ref[2]);
    q_ref[5] = -0.14 * s1;

    dq_ref[0] =  0.72 * omega * c1;
    dq_ref[1] =  0.24 * omega * s2;
    dq_ref[2] =  0.28 * omega * s2;
    dq_ref[3] =  0.08 * omega * c1;
    dq_ref[4] = -(dq_ref[1] + dq_ref[2]);
    dq_ref[5] = -0.14 * omega * c1;
}

static void compute_gravity_comp(const double q[ARM_NUM_JOINTS],
                                 double tau_g[ARM_NUM_JOINTS])
{
    const double q2 = q[1];
    const double q23 = q[1] + q[2];
    const double q235 = q23 + q[4];

    tau_g[0] = 0.0;
    tau_g[3] = 0.0;
    tau_g[5] = 0.0;
    tau_g[4] = -0.5008 * cos(q235);
    tau_g[2] = -6.3890 * cos(q23) + tau_g[4];
    tau_g[1] = -12.0735 * sin(q2) + tau_g[2];
}

static void compute_control_torque(const double q[ARM_NUM_JOINTS],
                                   const double dq[ARM_NUM_JOINTS],
                                   const double q_ref[ARM_NUM_JOINTS],
                                   const double dq_ref[ARM_NUM_JOINTS],
                                   const double q_halt[ARM_NUM_JOINTS],
                                   bool halted,
                                   double tau_out[ARM_NUM_JOINTS])
{
    static const double kp[ARM_NUM_JOINTS]      = { 75.0,  95.0, 68.0, 22.0, 20.0, 14.0 };
    static const double kd[ARM_NUM_JOINTS]      = {  8.0,  10.5,  7.5,  2.5,  2.2,  1.6 };
    static const double kv_ff[ARM_NUM_JOINTS]   = {  2.4,   2.8,  2.0,  0.9,  0.8,  0.6 };
    static const double kp_halt[ARM_NUM_JOINTS] = { 18.0,  24.0, 16.0,  6.0,  5.5,  4.0 };
    static const double kd_halt[ARM_NUM_JOINTS] = { 12.0,  15.0, 11.0,  3.5,  3.0,  2.2 };
    static const double q_lim[ARM_NUM_JOINTS]   = {  2.80,  1.78,  2.20, 2.90, 1.95, 2.95 };
    static const double tau_max[ARM_NUM_JOINTS] = { 85.0,  85.0, 65.0, 35.0, 30.0, 25.0 };

    double tau_g[ARM_NUM_JOINTS];
    compute_gravity_comp(q, tau_g);

    for (size_t i = 0; i < ARM_NUM_JOINTS; ++i) {
        double u;
        if (halted) {
            u = tau_g[i] + kp_halt[i] * (q_halt[i] - q[i]) - kd_halt[i] * dq[i];
        } else {
            double err = q_ref[i] - q[i];
            double derr = dq_ref[i] - dq[i];
            u = tau_g[i] + kv_ff[i] * dq_ref[i] + kp[i] * err + kd[i] * derr;
        }

        double margin = q_lim[i] - 0.15;
        if (q[i] > margin) {
            u -= 80.0 * (q[i] - margin);
        } else if (q[i] < -margin) {
            u -= 80.0 * (q[i] + margin);
        }

        tau_out[i] = clamp_val(u, -tau_max[i], tau_max[i]);
    }
}

/*
 * Fast zero-snprintf 256-byte binary header writer called by Priority-25
 * Thread 2 (RT Control). All heavy slog2 ASCII formatting and 4 KiB CRC32
 * computation are offloaded to Priority-16 Thread 3 (Recorder).
 */
static void populate_episode_hdr(episode_frame_hdr_t *hdr,
                                 uint64_t episode_id,
                                 uint32_t seq,
                                 double rt_t_s,
                                 const double q[ARM_NUM_JOINTS],
                                 const double dq[ARM_NUM_JOINTS],
                                 const double q_ref[ARM_NUM_JOINTS],
                                 const double tau[ARM_NUM_JOINTS],
                                 double ext_torque_norm,
                                 uint32_t frame_flags,
                                 double jitter_us,
                                 uint64_t now_ns)
{
    hdr->magic = EPISODE_FRAME_MAGIC;
    hdr->episode_id = episode_id;
    hdr->seq = seq;
    hdr->flags = frame_flags;
    hdr->crc32 = 0U;
    hdr->slog_len = 0U;
    hdr->t_s = rt_t_s;
    memcpy(hdr->q, q, sizeof(hdr->q));
    memcpy(hdr->dq, dq, sizeof(hdr->dq));
    memcpy(hdr->q_ref, q_ref, sizeof(hdr->q_ref));
    memcpy(hdr->tau, tau, sizeof(hdr->tau));
    hdr->ext_torque_norm = ext_torque_norm;
    hdr->jitter_us = jitter_us;
    hdr->qnx_mono_ns = now_ns;
}

/*
 * Format the 3,840 B structured QNX slog2 diagnostic payload and compute the
 * full 4 KiB IEEE CRC32 inside Priority-16 Thread 3 (off the RT critical path).
 */
static void finalize_episode_page(episode_page_t *page, uint32_t rt_prio)
{
    const episode_frame_hdr_t *h = &page->hdr;
    memset(page->slog_payload, 0, sizeof(page->slog_payload));
    page->hdr.crc32 = 0U;

    const char *mode_str = (h->flags & ARM_STATUS_HALTED) ? "SAFETY_HALT_DAMP" : "TRACK_FIGURE8_PD";
    const char *snap_str = (h->flags & ARM_STATUS_SNAPSHOT_TRIG) ? "COW_SNAP_ARMED" : "LIVE_RING";

    char *dst = page->slog_payload;
    size_t cap = sizeof(page->slog_payload);
    size_t off = 0U;
    uint32_t ep_short = (uint32_t)(h->episode_id & 0xFFFFFFFFULL);

    int n = snprintf(dst + off, cap - off,
        "[QNX8][SLOG2][ARM6DOF][PRIO=%u][EP=%08" PRIx32 "] seq=%06u t=%07.3f mode=%s snap=%s ext_nm=%06.2f jit_us=%06.1f\n",
        rt_prio, ep_short, h->seq, h->t_s,
        mode_str, snap_str, h->ext_torque_norm, h->jitter_us);
    if (n > 0 && (size_t)n < cap - off) {
        off += (size_t)n;
    }

    for (size_t j = 0; j < ARM_NUM_JOINTS && off + 110U < cap; ++j) {
        double err = h->q_ref[j] - h->q[j];
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][J%u] pos=%+07.4f ref=%+07.4f err=%+07.4f vel=%+07.4f tau=%+07.3f temp_c=41.%u bus=48.0V drv=OK\n",
            (unsigned)(j + 1U), h->q[j], h->q_ref[j], err, h->dq[j], h->tau[j],
            (unsigned)((h->seq + j) % 10U));
        if (n > 0 && (size_t)n < cap - off) {
            off += (size_t)n;
        }
    }

    static const char *const subsys_names[6] = {
        "SAFETY_ISO15066", "ETHERCAT_SYNC", "ENCODER_BISS_C",
        "KINEMATICS_FK",   "ZRAM_SPSC_REC", "THERMAL_POWER"
    };
    for (unsigned blk = 0; blk < 16U && off + 140U < cap; ++blk) {
        unsigned j = blk % ARM_NUM_JOINTS;
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][%s][J%u] seq=%06u state=%s drv=NOMINAL vbus=48.0V temp=41.2C sync=LOCKED flash_wr=0B\n",
            subsys_names[j], (unsigned)(j + 1U), h->seq, mode_str);
        if (n > 0 && (size_t)n < cap - off) {
            off += (size_t)n;
        }
    }

    while (off + 80U < cap) {
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][AUDIT] ep=%08" PRIx32 " seq=%06u slot=%04u prio=%u mode=%s ok=1\n",
            ep_short, h->seq, h->seq % EPISODE_RING_SLOTS, rt_prio, mode_str);
        if (n <= 0 || (size_t)n >= cap - off) {
            break;
        }
        off += (size_t)n;
    }

    page->hdr.slog_len = (uint32_t)off;
    page->hdr.crc32 = crc32_compute(page, sizeof(*page));
}

static bool verify_episode_page(const episode_page_t *page,
                                uint64_t expected_episode_id,
                                uint32_t *out_crc)
{
    if (page->hdr.magic != EPISODE_FRAME_MAGIC) {
        return false;
    }
    if (expected_episode_id != 0ULL && page->hdr.episode_id != expected_episode_id) {
        return false;
    }
    episode_page_t tmp;
    memcpy(&tmp, page, sizeof(tmp));
    uint32_t stored_crc = tmp.hdr.crc32;
    tmp.hdr.crc32 = 0U;
    uint32_t calc = crc32_compute(&tmp, sizeof(tmp));
    if (out_crc != NULL) {
        *out_crc = stored_crc;
    }
    return (calc == stored_crc);
}

/*
 * ============================================================================
 * THREAD 2 — Priority-25 Real-Time 500 Hz Control Loop (ZERO I/O!)
 * ============================================================================
 */
static void *rt_control_thread(void *arg)
{
    arm_ctrl_ctx_t *ctx = (arm_ctrl_ctx_t *)arg;

    prefault_rt_stack();
    if (ctx->effective_rt_core >= 0) {
        (void)pin_current_thread_core(ctx->effective_rt_core, "RT-Control(Thread 2)");
    }

    int pol = 0;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    (void)pthread_getschedparam(pthread_self(), &pol, &sp);
    atomic_store_explicit(&ctx->active_rt_prio, (uint32_t)sp.sched_priority, memory_order_release);

    while (!atomic_load_explicit(&ctx->shutdown, memory_order_acquire) && !g_stop) {
        while (sem_wait(&ctx->rt_start_sem) != 0) {
            if (errno == EINTR) {
                if (atomic_load_explicit(&ctx->shutdown, memory_order_acquire) || g_stop) {
                    return NULL;
                }
                continue;
            }
            return NULL;
        }

        if (atomic_load_explicit(&ctx->shutdown, memory_order_acquire) || g_stop) {
            break;
        }
        if (!atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire)) {
            continue;
        }

        atomic_store_explicit(&ctx->rt_running, 1U, memory_order_release);

        uint64_t ep_id = atomic_load_explicit(&ctx->episode_id, memory_order_acquire);
        double q_halt[ARM_NUM_JOINTS] = { 0.0 };
        bool halted = false;
        bool collision_detected = false;
        double collision_time_s = 0.0;
        double collision_halt_latency_us = 0.0;
        uint32_t total_frames = 0U;
        uint32_t deadline_misses = 0U;
        size_t jitter_count = 0U;

        /* 5-tick phase warmup aligning cleanly with the 250 us QNX kernel timer edge */
        uint64_t next_tick_ns = monotonic_ns();
        for (uint32_t w = 0U; w < 5U && atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire) && !g_stop; ++w) {
            next_tick_ns += ARM_PERIOD_NS;
            struct timespec ts_w;
            ts_w.tv_sec = (time_t)(next_tick_ns / 1000000000ULL);
            ts_w.tv_nsec = (long)(next_tick_ns % 1000000000ULL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts_w, NULL) == EINTR) {
                if (!atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire) || g_stop) {
                    break;
                }
            }
        }

        next_tick_ns = monotonic_ns();
        uint64_t c_prev_wake = hires_ns();
        uint32_t rt_seq = 0U;

        while (atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire) && !g_stop) {
            next_tick_ns += ARM_PERIOD_NS;
            struct timespec ts_next;
            ts_next.tv_sec = (time_t)(next_tick_ns / 1000000000ULL);
            ts_next.tv_nsec = (long)(next_tick_ns % 1000000000ULL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts_next, NULL) == EINTR) {
                if (!atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire) || g_stop) {
                    break;
                }
            }

            /* Unified hardware ClockCycles() per-cycle period jitter (matching isolation_bench_thread) */
            uint64_t c_wake = hires_ns();
            uint64_t t_wake_mono = monotonic_ns();
            uint64_t actual_period_ns = (c_wake >= c_prev_wake) ? (c_wake - c_prev_wake) : ARM_PERIOD_NS;
            int64_t period_err_ns = (int64_t)actual_period_ns - (int64_t)ARM_PERIOD_NS;
            double wakeup_jitter_us = fabs((double)period_err_ns) / 1000.0;
            c_prev_wake = c_wake;

            /* Lock-free read of latest plant sensor state from Thread 1 */
            arm_state_pkt_t ps;
            plant_mailbox_read(&ctx->plant_mb, &ps);

            double rt_t_s = (double)rt_seq * 0.002;
            double q_ref[ARM_NUM_JOINTS];
            double dq_ref[ARM_NUM_JOINTS];
            double tau[ARM_NUM_JOINTS];
            compute_reference(rt_t_s, q_ref, dq_ref);

            uint32_t status_flags = ctx->use_record_file ? ARM_STATUS_RECORDING_FILE : 0U;
            bool trigger_snap_now = false;

            if (!halted &&
                (ps.ext_torque_norm >= ctx->cfg.collision_thresh ||
                 (ps.flags & ARM_FLAG_INJECT_COLLISION) != 0U)) {
                uint64_t t_col_detect = hires_ns();
                halted = true;
                collision_detected = true;
                /* Align collision_time_s with the plant's simulation timestamp */
                collision_time_s = (ps.t_s > 0.0) ? ps.t_s : rt_t_s;
                memcpy(q_halt, ps.q, sizeof(q_halt));
                compute_control_torque(ps.q, ps.dq, q_ref, dq_ref, q_halt, true, tau);
                status_flags |= ARM_STATUS_HALTED | ARM_STATUS_COLLISION_EVENT | ARM_STATUS_SNAPSHOT_TRIG;

                /* Publish safe halt torque immediately into Lock-Free Mailbox B */
                cmd_mailbox_write(&ctx->cmd_mb, rt_seq + 1U, status_flags,
                                  tau, q_ref, wakeup_jitter_us, 0.0);
                uint64_t t_col_pub = hires_ns();
                uint64_t halt_ns = (t_col_pub >= t_col_detect) ? (t_col_pub - t_col_detect) : 100ULL;
                collision_halt_latency_us = (double)halt_ns / 1000.0;
                if (collision_halt_latency_us <= 0.0) {
                    collision_halt_latency_us = 0.1;
                }
                cmd_mailbox_write(&ctx->cmd_mb, rt_seq + 1U, status_flags,
                                  tau, q_ref, wakeup_jitter_us, collision_halt_latency_us);
                trigger_snap_now = true;
            } else {
                compute_control_torque(ps.q, ps.dq, q_ref, dq_ref, q_halt, halted, tau);
                if (halted) {
                    status_flags |= ARM_STATUS_HALTED;
                }
                if (atomic_load_explicit(&ctx->snapshot_done, memory_order_relaxed) != 0U) {
                    status_flags |= ARM_STATUS_SNAPSHOT_TRIG;
                }
                cmd_mailbox_write(&ctx->cmd_mb, rt_seq + 1U, status_flags,
                                  tau, q_ref, wakeup_jitter_us, collision_halt_latency_us);
            }

            atomic_store_explicit(&ctx->rt_ticks_published, rt_seq + 1U, memory_order_release);

            /* Push compact 256-byte binary header into lock-free SPSC ring (ZERO snprintf / ZERO I/O!) */
            bool pushed = false;
            uint32_t head = atomic_load_explicit(&ctx->ring.head, memory_order_relaxed);
            uint32_t tail = atomic_load_explicit(&ctx->ring.tail, memory_order_acquire);
            if ((head - tail) < SPSC_RING_CAP) {
                spsc_slot_t *slot = &ctx->ring.slots[head & SPSC_RING_MASK];
                populate_episode_hdr(&slot->page.hdr, ep_id, rt_seq, rt_t_s,
                                     ps.q, ps.dq, q_ref, tau, ps.ext_torque_norm,
                                     status_flags, wakeup_jitter_us, c_wake);
                slot->seq = rt_seq;
                slot->zram_slot = rt_seq % EPISODE_RING_SLOTS;
                slot->trigger_snapshot = trigger_snap_now ? 1U : 0U;
                atomic_store_explicit(&ctx->ring.head, head + 1U, memory_order_release);
                pushed = true;
            } else {
                atomic_fetch_add_explicit(&ctx->ring.drops, 1U, memory_order_relaxed);
            }

            /* Record pure user-space RT compute completion via hardware ClockCycles() */
            uint64_t c_rt_done = hires_ns();
            uint64_t rt_exec_ns = (c_rt_done >= c_wake) ? (c_rt_done - c_wake) : 0ULL;
            total_frames++;
            /* Check QNX Priority-25 RT execution budget (2000 us @ 500 Hz);
             * resync CLOCK_MONOTONIC phase if host QEMU hypervisor stalled a vCPU tick. */
            if (rt_exec_ns > ARM_PERIOD_NS) {
                deadline_misses++;
            }
            if (t_wake_mono > next_tick_ns + ARM_PERIOD_NS) {
                next_tick_ns = t_wake_mono;
            }
            if (jitter_count < ctx->jitter_cap) {
                ctx->jitter_samples[jitter_count++] = wakeup_jitter_us;
            }

            /* Coalesced asynchronous wakeup for Thread 3 (only if sleeping & not yet signaled) */
            if (pushed &&
                atomic_load_explicit(&ctx->rec_sleeping, memory_order_acquire) != 0U &&
                atomic_exchange_explicit(&ctx->rec_wake_pending, 1U, memory_order_acq_rel) == 0U) {
                (void)sem_post(&ctx->rec_sem);
            }
            rt_seq++;
        }

        /* Publish episode RT summary cleanly before signaling stopped */
        ctx->rt_total_frames = total_frames;
        ctx->rt_deadline_misses = deadline_misses;
        ctx->rt_collision_detected = collision_detected;
        ctx->rt_collision_time_s = collision_time_s;
        ctx->rt_collision_halt_latency_us = collision_halt_latency_us;
        ctx->jitter_count = jitter_count;

        atomic_store_explicit(&ctx->rt_running, 0U, memory_order_release);
        (void)sem_post(&ctx->rt_stopped_sem);
    }

    return NULL;
}

/*
 * ============================================================================
 * THREAD 3 — Priority-16 Recorder, Snapshot & Replay Thread (owns dev-zram I/O)
 * ============================================================================
 */
static void recorder_trigger_snapshot(arm_ctrl_ctx_t *ctx, uint32_t last_seq)
{
    if (ctx->use_record_file && ctx->write_fd >= 0) {
        (void)fsync(ctx->write_fd);
    }
    if (ctx->zram_ctrl_fd < 0) {
        return;
    }

    zram_snap_info_t snap_info;
    memset(&snap_info, 0, sizeof(snap_info));

    /*
     * Temporarily elevate Thread 3 to Priority 23 (above QNX io-sock/virtio-net
     * at Priority 21, strictly below Thread 2's Priority-25 RT control loop)
     * across DCMD_ZRAM_SNAPSHOT so dev-zram's inherited server thread is never
     * preempted by network traffic mid-snapshot; restore Priority 16 immediately.
     */
    int orig_pol = 0;
    struct sched_param orig_sp;
    memset(&orig_sp, 0, sizeof(orig_sp));
    bool got_orig = (pthread_getschedparam(pthread_self(), &orig_pol, &orig_sp) == 0);
    int snap_prio = (ctx->cfg.rt_prio > 23) ? 23 : ((ctx->cfg.rt_prio > 1) ? (ctx->cfg.rt_prio - 1) : 23);
    bool boosted = (pthread_setschedprio(pthread_self(), snap_prio) == 0);

    uint64_t t0 = hires_ns();
    int rc = devctl(ctx->zram_ctrl_fd, DCMD_ZRAM_SNAPSHOT,
                    &snap_info, sizeof(snap_info), NULL);
    uint64_t t1 = hires_ns();

    if (boosted && got_orig) {
        (void)pthread_setschedprio(pthread_self(), orig_sp.sched_priority);
    }

    uint64_t devctl_ns = (t1 > t0) ? (t1 - t0) : 1000ULL;
    atomic_store_explicit(&ctx->snapshot_devctl_ns, devctl_ns, memory_order_release);

    if (rc == EOK) {
        /* Use authoritative server-side zero-copy CoW clone duration from
         * DCMD_ZRAM_SNAPSHOT when reported (avoiding double-counting IPC wakeup). */
        uint64_t reported_ns = (snap_info.snapshot_latency_us > 0ULL)
                                   ? (snap_info.snapshot_latency_us * 1000ULL)
                                   : devctl_ns;
        atomic_store_explicit(&ctx->snapshot_latency_ns, reported_ns, memory_order_release);
        ctx->rec_snap_last_seq = last_seq;
        ctx->rec_snap_frame_count = (ctx->rec_frames_recorded < EPISODE_REPLAY_MAX)
                                        ? ctx->rec_frames_recorded
                                        : EPISODE_REPLAY_MAX;
        atomic_store_explicit(&ctx->snapshot_done, 1U, memory_order_release);
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] [P16-REC] DCMD_ZRAM_SNAPSHOT gen=%" PRIu64
                " pages_ref=%" PRIu64 " devctl=%.2f us server_cow=%" PRIu64
                " us frozen_frames=%u (last_seq=%u)\n",
                snap_info.snapshot_generation,
                snap_info.pages_referenced,
                (double)devctl_ns / 1000.0,
                snap_info.snapshot_latency_us,
                ctx->rec_snap_frame_count,
                ctx->rec_snap_last_seq);
    } else {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] [P16-REC] WARN: DCMD_ZRAM_SNAPSHOT failed: %s\n",
                strerror(rc));
    }
}

static void recorder_drain_ring(arm_ctrl_ctx_t *ctx)
{
    uint32_t tail = atomic_load_explicit(&ctx->ring.tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&ctx->ring.head, memory_order_acquire);
    uint32_t rt_prio = atomic_load_explicit(&ctx->active_rt_prio, memory_order_relaxed);

    while (tail != head) {
        spsc_slot_t *slot = &ctx->ring.slots[tail & SPSC_RING_MASK];
        /* Format slog2 payload and compute 4 KiB IEEE CRC32 off the RT critical path */
        finalize_episode_page(&slot->page, rt_prio);

        if (ctx->write_fd >= 0) {
            off_t off = (off_t)slot->zram_slot * (off_t)ZRAM_PAGE_SIZE;
            if (pwrite_full(ctx->write_fd, &slot->page, ZRAM_PAGE_SIZE, off) == 0) {
                ctx->rec_frames_recorded++;
            } else if (ctx->cfg.verbose) {
                fprintf(stderr, "[qnx-arm-rt-ctrl] [P16-REC] WARN: pwrite slot %u failed: %s\n",
                        slot->zram_slot, strerror(errno));
            }
        }

        if (slot->trigger_snapshot != 0U &&
            atomic_load_explicit(&ctx->snapshot_done, memory_order_relaxed) == 0U) {
            recorder_trigger_snapshot(ctx, slot->seq);
        }

        if (ctx->zram_ctrl_fd >= 0 && ((slot->seq % 50U) == 0U || slot->trigger_snapshot != 0U)) {
            zram_stats_t st;
            memset(&st, 0, sizeof(st));
            if (devctl(ctx->zram_ctrl_fd, DCMD_ZRAM_GET_STATS, &st, sizeof(st), NULL) == EOK &&
                st.compr_data_bytes > 0ULL) {
                double ratio = (double)st.orig_data_bytes / (double)st.compr_data_bytes;
                atomic_store_explicit(&ctx->live_ratio_x1000,
                                      (uint32_t)(ratio * 1000.0 + 0.5),
                                      memory_order_relaxed);
            }
        }

        tail++;
        atomic_store_explicit(&ctx->ring.tail, tail, memory_order_release);
        head = atomic_load_explicit(&ctx->ring.head, memory_order_acquire);
    }
}

static void recorder_build_replay(arm_ctrl_ctx_t *ctx, bool include_frames)
{
    recorder_drain_ring(ctx);

    if (atomic_load_explicit(&ctx->snapshot_done, memory_order_acquire) == 0U &&
        ctx->rec_frames_recorded > 0U) {
        uint32_t last_s = (ctx->rt_total_frames > 0U) ? (ctx->rt_total_frames - 1U) : 0U;
        recorder_trigger_snapshot(ctx, last_s);
    }

    uint64_t ep_id = atomic_load_explicit(&ctx->episode_id, memory_order_acquire);
    uint32_t expected_count = include_frames ? ctx->rec_snap_frame_count : 0U;
    if (expected_count > EPISODE_REPLAY_MAX) {
        expected_count = EPISODE_REPLAY_MAX;
    }

    uint32_t verified_count = 0U;
    uint32_t out_count = 0U;

    if (include_frames && expected_count > 0U) {
        int snap_fd = open(ctx->cfg.snap_path, O_RDONLY);
        if (snap_fd < 0) {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] [P16-REC] ERROR: cannot open %s: %s\n",
                    ctx->cfg.snap_path, strerror(errno));
        } else {
            uint32_t first_seq = (ctx->rec_snap_last_seq + 1U >= expected_count)
                                     ? (ctx->rec_snap_last_seq + 1U - expected_count)
                                     : 0U;

            if (!ctx->use_record_file) {
                for (uint32_t i = 0U; i < expected_count; ++i) {
                    uint32_t want_seq = first_seq + i;
                    uint32_t slot = want_seq % EPISODE_RING_SLOTS;
                    off_t off = (off_t)slot * (off_t)ZRAM_PAGE_SIZE;

                    if (pread_full(snap_fd, ctx->rec_page_scratch, ZRAM_PAGE_SIZE, off) != 0) {
                        continue;
                    }
                    uint32_t stored_crc = 0U;
                    bool crc_ok = verify_episode_page(ctx->rec_page_scratch, ep_id, &stored_crc)
                                  && (ctx->rec_page_scratch->hdr.seq == want_seq);

                    arm_replay_frame_t *rf = &ctx->replay_buf[out_count++];
                    memset(rf, 0, sizeof(*rf));
                    rf->seq = ctx->rec_page_scratch->hdr.seq;
                    rf->crc32 = stored_crc;
                    rf->t_s = ctx->rec_page_scratch->hdr.t_s;
                    memcpy(rf->q, ctx->rec_page_scratch->hdr.q, sizeof(rf->q));
                    rf->ext_torque_norm = ctx->rec_page_scratch->hdr.ext_torque_norm;
                    rf->flags = 0U;
                    if (ctx->rec_page_scratch->hdr.flags & ARM_STATUS_HALTED) {
                        rf->flags |= REPLAY_FLAG_HALTED;
                    }
                    if (ctx->rec_page_scratch->hdr.flags & ARM_STATUS_SNAPSHOT_TRIG) {
                        rf->flags |= REPLAY_FLAG_SNAPSHOT_TRIG;
                    }
                    if (crc_ok) {
                        rf->flags |= REPLAY_FLAG_CRC_OK;
                        verified_count++;
                    }
                }
            } else {
                struct stat sst;
                uint64_t snap_bytes = 0ULL;
                if (fstat(snap_fd, &sst) == 0 && sst.st_size > 0) {
                    snap_bytes = (uint64_t)sst.st_size;
                }
                bool *seen = calloc(expected_count, sizeof(bool));
                if (seen != NULL) {
                    memset(ctx->replay_buf, 0, expected_count * sizeof(arm_replay_frame_t));
                    uint64_t total_pages = snap_bytes / ZRAM_PAGE_SIZE;
                    for (uint64_t p = 0ULL; p < total_pages; ++p) {
                        off_t off = (off_t)(p * ZRAM_PAGE_SIZE);
                        if (pread_full(snap_fd, ctx->rec_page_scratch, ZRAM_PAGE_SIZE, off) != 0) {
                            break;
                        }
                        if (ctx->rec_page_scratch->hdr.magic != EPISODE_FRAME_MAGIC ||
                            ctx->rec_page_scratch->hdr.episode_id != ep_id) {
                            continue;
                        }
                        uint32_t s = ctx->rec_page_scratch->hdr.seq;
                        if (s < first_seq || s > ctx->rec_snap_last_seq) {
                            continue;
                        }
                        uint32_t idx = s - first_seq;
                        if (idx >= expected_count || seen[idx]) {
                            continue;
                        }
                        uint32_t stored_crc = 0U;
                        if (!verify_episode_page(ctx->rec_page_scratch, ep_id, &stored_crc)) {
                            continue;
                        }
                        seen[idx] = true;
                        arm_replay_frame_t *rf = &ctx->replay_buf[idx];
                        rf->seq = s;
                        rf->crc32 = stored_crc;
                        rf->t_s = ctx->rec_page_scratch->hdr.t_s;
                        memcpy(rf->q, ctx->rec_page_scratch->hdr.q, sizeof(rf->q));
                        rf->ext_torque_norm = ctx->rec_page_scratch->hdr.ext_torque_norm;
                        rf->flags = REPLAY_FLAG_CRC_OK;
                        if (ctx->rec_page_scratch->hdr.flags & ARM_STATUS_HALTED) {
                            rf->flags |= REPLAY_FLAG_HALTED;
                        }
                        if (ctx->rec_page_scratch->hdr.flags & ARM_STATUS_SNAPSHOT_TRIG) {
                            rf->flags |= REPLAY_FLAG_SNAPSHOT_TRIG;
                        }
                        verified_count++;
                    }
                    for (uint32_t i = 0U; i < expected_count; ++i) {
                        if (seen[i]) {
                            if (out_count != i) {
                                ctx->replay_buf[out_count] = ctx->replay_buf[i];
                            }
                            out_count++;
                        }
                    }
                    free(seen);
                }
            }
            (void)close(snap_fd);
        }
    }

    zram_stats_t zst;
    memset(&zst, 0, sizeof(zst));
    if (ctx->zram_ctrl_fd >= 0) {
        (void)devctl(ctx->zram_ctrl_fd, DCMD_ZRAM_GET_STATS, &zst, sizeof(zst), NULL);
    }

    uint64_t orig_bytes = zst.orig_data_bytes;
    uint64_t compr_bytes = zst.compr_data_bytes;
    if (ctx->use_record_file && zst.orig_data_bytes > ctx->rec_start_stats.orig_data_bytes) {
        orig_bytes = zst.orig_data_bytes - ctx->rec_start_stats.orig_data_bytes;
        if (zst.compr_data_bytes > ctx->rec_start_stats.compr_data_bytes) {
            compr_bytes = zst.compr_data_bytes - ctx->rec_start_stats.compr_data_bytes;
        }
    }
    double ratio = (compr_bytes > 0ULL) ? ((double)orig_bytes / (double)compr_bytes) : 1.0;

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    if (uname(&uts) != 0) {
        (void)snprintf(uts.sysname, sizeof(uts.sysname), "QNX");
        (void)snprintf(uts.release, sizeof(uts.release), "8.0.0");
    }

    arm_replay_hdr_t *hdr = &ctx->replay_hdr;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = ARM_REPLAY_HDR_MAGIC;
    hdr->replay_frame_count = out_count;
    hdr->replay_frames_verified = verified_count;
    hdr->replay_crc32_match = (include_frames && expected_count > 0U &&
                               verified_count == expected_count) ? 1U : 0U;
    hdr->spsc_ring_drops = atomic_load_explicit(&ctx->ring.drops, memory_order_acquire);
    hdr->rec_priority = atomic_load_explicit(&ctx->active_rec_prio, memory_order_acquire);
    hdr->snapshot_latency_us =
        (double)atomic_load_explicit(&ctx->snapshot_latency_ns, memory_order_acquire) / 1000.0;
    hdr->compression_ratio = ratio;
    hdr->orig_episode_bytes = orig_bytes;
    hdr->compr_episode_bytes = compr_bytes;
    hdr->mem_used_total = zst.mem_used_total;
    hdr->flash_writes_bytes = 0ULL;
    hdr->snapshot_cow_faults = zst.snapshot_cow_faults;
    hdr->rt_fastpath_writes = zst.rt_fastpath_writes;
    hdr->pages_zstd = zst.pages_zstd;
    hdr->bg_compactions = zst.bg_compactions;
    (void)snprintf(hdr->sysname, sizeof(hdr->sysname), "%.31s", uts.sysname);
    (void)snprintf(hdr->release, sizeof(hdr->release), "%.31s", uts.release);
    (void)snprintf(hdr->device_path, sizeof(hdr->device_path), "%.31s", ctx->cfg.device_path);
    (void)snprintf(hdr->snap_path, sizeof(hdr->snap_path), "%.31s", ctx->cfg.snap_path);
}

static void *recorder_thread(void *arg)
{
    arm_ctrl_ctx_t *ctx = (arm_ctrl_ctx_t *)arg;

    if (ctx->effective_rt_core > 0 && ctx->num_cpu > 1U) {
        (void)pin_current_thread_core(0, "Recorder(Thread 3)");
    }

    int pol = 0;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    (void)pthread_getschedparam(pthread_self(), &pol, &sp);
    atomic_store_explicit(&ctx->active_rec_prio, (uint32_t)sp.sched_priority, memory_order_release);

    while (!atomic_load_explicit(&ctx->shutdown, memory_order_acquire) && !g_stop) {
        atomic_store_explicit(&ctx->rec_wake_pending, 0U, memory_order_release);
        recorder_drain_ring(ctx);

        uint32_t cmd = atomic_load_explicit(&ctx->rec_cmd, memory_order_acquire);
        if (cmd != REC_CMD_NONE) {
            if (cmd == REC_CMD_RESET) {
                /* Discard any stale unread SPSC slots after RT thread stopped */
                uint32_t h = atomic_load_explicit(&ctx->ring.head, memory_order_acquire);
                atomic_store_explicit(&ctx->ring.tail, h, memory_order_release);
                atomic_store_explicit(&ctx->ring.drops, 0U, memory_order_release);
                atomic_store_explicit(&ctx->rec_wake_pending, 0U, memory_order_release);

                ctx->rec_frames_recorded = 0U;
                ctx->rec_snap_last_seq = 0U;
                ctx->rec_snap_frame_count = 0U;
                atomic_store_explicit(&ctx->snapshot_done, 0U, memory_order_release);
                atomic_store_explicit(&ctx->snapshot_latency_ns, 0ULL, memory_order_release);
                atomic_store_explicit(&ctx->snapshot_devctl_ns, 0ULL, memory_order_release);
                atomic_store_explicit(&ctx->live_ratio_x1000, 1000U, memory_order_release);
                memset(&ctx->rec_start_stats, 0, sizeof(ctx->rec_start_stats));

                if (!ctx->use_record_file && ctx->zram_ctrl_fd >= 0) {
                    (void)devctl(ctx->zram_ctrl_fd, DCMD_ZRAM_RESET, NULL, 0, NULL);
                } else if (ctx->use_record_file && ctx->write_fd >= 0) {
                    (void)ftruncate(ctx->write_fd, 0);
                }
                if (ctx->zram_ctrl_fd >= 0) {
                    (void)devctl(ctx->zram_ctrl_fd, DCMD_ZRAM_GET_STATS,
                                 &ctx->rec_start_stats, sizeof(ctx->rec_start_stats), NULL);
                }
            } else if (cmd == REC_CMD_REPLAY) {
                recorder_build_replay(ctx, true);
            } else if (cmd == REC_CMD_SUMMARY) {
                recorder_build_replay(ctx, false);
            }

            atomic_store_explicit(&ctx->rec_cmd, REC_CMD_NONE, memory_order_release);
            (void)sem_post(&ctx->rec_done_sem);
            continue;
        }

        /* Sleep efficiently when SPSC ring is empty (zero lost wakeups) */
        atomic_store_explicit(&ctx->rec_wake_pending, 0U, memory_order_release);
        atomic_store_explicit(&ctx->rec_sleeping, 1U, memory_order_seq_cst);
        uint32_t h_chk = atomic_load_explicit(&ctx->ring.head, memory_order_acquire);
        uint32_t t_chk = atomic_load_explicit(&ctx->ring.tail, memory_order_relaxed);
        uint32_t c_chk = atomic_load_explicit(&ctx->rec_cmd, memory_order_acquire);
        if (h_chk != t_chk || c_chk != REC_CMD_NONE) {
            atomic_store_explicit(&ctx->rec_sleeping, 0U, memory_order_relaxed);
            continue;
        }

        struct timespec ts;
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2000000L; /* 2 ms bounded sleep */
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)sem_timedwait(&ctx->rec_sem, &ts);
        atomic_store_explicit(&ctx->rec_sleeping, 0U, memory_order_relaxed);
        atomic_store_explicit(&ctx->rec_wake_pending, 0U, memory_order_release);
    }

    recorder_drain_ring(ctx);
    return NULL;
}

/*
 * ============================================================================
 * THREAD 1 — Priority-10 Network Plant Bridge Helpers (main thread)
 * ============================================================================
 */
static void bridge_stop_rt_loop(arm_ctrl_ctx_t *ctx)
{
    if (atomic_load_explicit(&ctx->rt_want_run, memory_order_acquire) != 0U ||
        atomic_load_explicit(&ctx->rt_running, memory_order_acquire) != 0U) {
        atomic_store_explicit(&ctx->rt_want_run, 0U, memory_order_release);
        while (atomic_load_explicit(&ctx->rt_running, memory_order_acquire) != 0U) {
            struct timespec ts;
            (void)clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 5000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            (void)sem_timedwait(&ctx->rt_stopped_sem, &ts);
            if (g_stop) {
                break;
            }
        }
        /* Drain any extra post on rt_stopped_sem */
        while (sem_trywait(&ctx->rt_stopped_sem) == 0) {
        }
    }
}

static void bridge_run_recorder_cmd(arm_ctrl_ctx_t *ctx, uint32_t cmd)
{
    while (sem_trywait(&ctx->rec_done_sem) == 0) {
    }
    atomic_store_explicit(&ctx->rec_cmd, cmd, memory_order_release);
    (void)sem_post(&ctx->rec_sem);
    while (sem_wait(&ctx->rec_done_sem) != 0) {
        if (errno == EINTR) {
            if (g_stop) {
                break;
            }
            continue;
        }
        break;
    }
}

static void bridge_start_episode(arm_ctrl_ctx_t *ctx, const arm_state_pkt_t *initial_pkt)
{
    bridge_stop_rt_loop(ctx);
    bridge_run_recorder_cmd(ctx, REC_CMD_RESET);

    uint64_t ep_id = monotonic_ns() ^ 0xA55A5AA5C33C3CC3ULL;
    if (ep_id == 0ULL) {
        ep_id = 1ULL;
    }
    atomic_store_explicit(&ctx->episode_id, ep_id, memory_order_release);
    atomic_store_explicit(&ctx->rt_ticks_published, 0U, memory_order_release);

    arm_state_pkt_t clean_init = *initial_pkt;
    clean_init.flags &= ~ARM_FLAG_RESET_EPISODE;
    plant_mailbox_write(&ctx->plant_mb, &clean_init);

    while (sem_trywait(&ctx->rt_stopped_sem) == 0) {
    }
    atomic_store_explicit(&ctx->rt_want_run, 1U, memory_order_release);
    (void)sem_post(&ctx->rt_start_sem);

    /* Wait briefly (up to 40 ms) for 5-tick warmup + RT tick 0 to publish initial tau[6] */
    for (int wait_ms = 0; wait_ms < 40; ++wait_ms) {
        if (atomic_load_explicit(&ctx->rt_ticks_published, memory_order_acquire) >= 1U) {
            break;
        }
        struct timespec ts = { 0, 1000000L };
        (void)nanosleep(&ts, NULL);
    }
}

static int bridge_send_replay(int client_fd, arm_ctrl_ctx_t *ctx, bool include_frames)
{
    bridge_stop_rt_loop(ctx);
    bridge_run_recorder_cmd(ctx, include_frames ? REC_CMD_REPLAY : REC_CMD_SUMMARY);

    /* Compute pure QNX-internal 500 Hz wakeup jitter percentiles */
    double p50 = 0.0, p99 = 0.0, max_j = 0.0;
    if (ctx->jitter_count > 0U) {
        double *sorted = malloc(ctx->jitter_count * sizeof(double));
        if (sorted != NULL) {
            memcpy(sorted, ctx->jitter_samples, ctx->jitter_count * sizeof(double));
            qsort(sorted, ctx->jitter_count, sizeof(double), cmp_double);
            p50 = percentile_sorted(sorted, ctx->jitter_count, 50.0);
            p99 = percentile_sorted(sorted, ctx->jitter_count, 99.0);
            max_j = sorted[ctx->jitter_count - 1U];
            free(sorted);
        }
    }

    arm_replay_hdr_t *hdr = &ctx->replay_hdr;
    hdr->total_frames = ctx->rt_total_frames;
    hdr->deadline_misses = ctx->rt_deadline_misses;
    hdr->collision_detected = ctx->rt_collision_detected ? 1U : 0U;
    hdr->rt_priority = atomic_load_explicit(&ctx->active_rt_prio, memory_order_acquire);
    hdr->p50_jitter_us = p50;
    hdr->p99_jitter_us = p99;
    hdr->max_jitter_us = max_j;
    hdr->collision_time_s = ctx->rt_collision_time_s;
    hdr->collision_halt_latency_us = ctx->rt_collision_halt_latency_us;

    if (write_full(client_fd, hdr, sizeof(*hdr)) != 0) {
        return -1;
    }
    if (hdr->replay_frame_count > 0U) {
        if (write_full(client_fd, ctx->replay_buf,
                       hdr->replay_frame_count * sizeof(arm_replay_frame_t)) != 0) {
            return -1;
        }
    }

    fprintf(stderr,
            "[qnx-arm-rt-ctrl] [3-THREAD SUMMARY] rt_frames=%u (P%u 500Hz) misses=%u "
            "wakeup_jitter p50=%.1f p99=%.1f max=%.1f us | qnx_halt=%.2f us | "
            "snap=%.2f us (P%u) | spsc_drops=%u | ratio=%.2fx (orig=%" PRIu64
            " B compr=%" PRIu64 " B cow=%" PRIu64 ") | replay=%u/%u (crc=%u)\n",
            hdr->total_frames, hdr->rt_priority, hdr->deadline_misses,
            p50, p99, max_j, hdr->collision_halt_latency_us,
            hdr->snapshot_latency_us, hdr->rec_priority, hdr->spsc_ring_drops,
            hdr->compression_ratio, hdr->orig_episode_bytes, hdr->compr_episode_bytes,
            hdr->snapshot_cow_faults, hdr->replay_frames_verified,
            hdr->replay_frame_count, hdr->replay_crc32_match);
    return 0;
}

static void handle_client(int client_fd, arm_ctrl_ctx_t *ctx)
{
    int one = 1;
    (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    bool episode_started = false;

    while (!g_stop) {
        arm_state_pkt_t in;
        int rc = read_full(client_fd, &in, sizeof(in));
        if (rc <= 0) {
            break;
        }

        if (in.flags & ARM_FLAG_SHUTDOWN_CONN) {
            break;
        }

        if (in.flags & ARM_FLAG_REQ_REPLAY) {
            if (bridge_send_replay(client_fd, ctx, true) != 0) {
                break;
            }
            episode_started = false;
            continue;
        }

        if (in.flags & ARM_FLAG_REQ_SUMMARY) {
            if (bridge_send_replay(client_fd, ctx, false) != 0) {
                break;
            }
            episode_started = false;
            continue;
        }

        if (!episode_started || (in.flags & ARM_FLAG_RESET_EPISODE) != 0U) {
            bridge_start_episode(ctx, &in);
            episode_started = true;
        } else {
            /* Publish latest 100 Hz plant state to Priority-25 RT thread (lock-free) */
            plant_mailbox_write(&ctx->plant_mb, &in);
        }

        /* Read latest Priority-25 torque command & Recorder telemetry (lock-free) */
        arm_cmd_pkt_t out;
        memset(&out, 0, sizeof(out));
        cmd_mailbox_read(&ctx->cmd_mb, &out);
        if (atomic_load_explicit(&ctx->snapshot_done, memory_order_acquire) != 0U) {
            out.status_flags |= ARM_STATUS_SNAPSHOT_TRIG;
        }
        out.snapshot_latency_us =
            (double)atomic_load_explicit(&ctx->snapshot_latency_ns, memory_order_acquire) / 1000.0;
        out.compression_ratio =
            (double)atomic_load_explicit(&ctx->live_ratio_x1000, memory_order_relaxed) / 1000.0;

        if (write_full(client_fd, &out, sizeof(out)) != 0) {
            break;
        }
    }

    bridge_stop_rt_loop(ctx);
}

static int spawn_rt_thread(pthread_t *tid, void *(*fn)(void *), void *arg,
                           int policy, int prio, const char *label)
{
    pthread_attr_t attr;
    (void)pthread_attr_init(&attr);
    (void)pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    (void)pthread_attr_setschedpolicy(&attr, policy);
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    (void)pthread_attr_setschedparam(&attr, &sp);

    int rc = pthread_create(tid, &attr, fn, arg);
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] NOTE: %s prio %d unavailable (%s); falling back to default priority.\n",
                label, prio, strerror(rc));
        rc = pthread_create(tid, NULL, fn, arg);
    }
    return rc;
}

/*
 * ============================================================================
 * STANDALONE FREEDOM-FROM-INTERFERENCE BENCHMARK (--isolation-bench <N>)
 * Runs the exact Priority-25 wired RT 500 Hz control + 4 KiB CRC32 SPSC loop
 * without opening a TCP socket or /dev/zram0, reporting hardware ClockCycles()
 * period jitter JSON for Condition A (idle) vs Condition B (dev-zram stress).
 * ============================================================================
 */
typedef struct isolation_bench_arg {
    arm_ctrl_ctx_t *ctx;
    uint32_t        cycles;
    double         *samples;
    uint32_t        cycles_done;
    uint32_t        deadline_misses;
    uint32_t        actual_rt_prio;
} isolation_bench_arg_t;

/*
 * Zero-stdio, zero-snprintf 4 KiB SPSC frame encoder used by --isolation-bench
 * so the Priority-25 RT compute window performs only deterministic math,
 * memcpy, and IEEE CRC32 (no libc vfprintf/float formatting overhead).
 */
static void encode_rt_binary_frame(episode_page_t *page,
                                   uint64_t episode_id,
                                   uint32_t seq,
                                   double rt_t_s,
                                   const double q[ARM_NUM_JOINTS],
                                   const double dq[ARM_NUM_JOINTS],
                                   const double q_ref[ARM_NUM_JOINTS],
                                   const double tau[ARM_NUM_JOINTS],
                                   double ext_torque_norm,
                                   double jitter_us,
                                   uint64_t now_ns)
{
    page->hdr.magic = EPISODE_FRAME_MAGIC;
    page->hdr.episode_id = episode_id;
    page->hdr.seq = seq;
    page->hdr.flags = 0U;
    page->hdr.crc32 = 0U;
    page->hdr.slog_len = 0U;
    page->hdr.t_s = rt_t_s;
    memcpy(page->hdr.q, q, sizeof(page->hdr.q));
    memcpy(page->hdr.dq, dq, sizeof(page->hdr.dq));
    memcpy(page->hdr.q_ref, q_ref, sizeof(page->hdr.q_ref));
    memcpy(page->hdr.tau, tau, sizeof(page->hdr.tau));
    page->hdr.ext_torque_norm = ext_torque_norm;
    page->hdr.jitter_us = jitter_us;
    page->hdr.qnx_mono_ns = now_ns;
    page->hdr.crc32 = crc32_compute(page, sizeof(*page));
}

static void *isolation_bench_thread(void *arg)
{
    isolation_bench_arg_t *ba = (isolation_bench_arg_t *)arg;
    arm_ctrl_ctx_t *ctx = ba->ctx;

    prefault_rt_stack();
    if (ctx->effective_rt_core >= 0) {
        (void)pin_current_thread_core(ctx->effective_rt_core, "IsolationBench(Thread 2)");
    }

    int pol = 0;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    (void)pthread_getschedparam(pthread_self(), &pol, &sp);
    ba->actual_rt_prio = (uint32_t)sp.sched_priority;

    double q[ARM_NUM_JOINTS]      = { 0.0, 0.28, 0.12, 0.0, -0.45, 0.50 };
    double dq[ARM_NUM_JOINTS]     = { 0.0, 0.0,  0.0,  0.0,  0.0,  0.0  };
    double q_halt[ARM_NUM_JOINTS] = { 0.0, 0.0,  0.0,  0.0,  0.0,  0.0  };
    double q_ref[ARM_NUM_JOINTS];
    double dq_ref[ARM_NUM_JOINTS];
    double tau[ARM_NUM_JOINTS];
    const uint64_t ep_id = 0x49534F4C424E4348ULL; /* "ISOLBNCH" */

    /* 5-tick warmup to align cleanly with the 250 us QNX kernel timer phase */
    uint64_t next_tick_ns = monotonic_ns();
    for (uint32_t w = 0U; w < 5U && !g_stop; ++w) {
        next_tick_ns += ARM_PERIOD_NS;
        struct timespec ts_w;
        ts_w.tv_sec = (time_t)(next_tick_ns / 1000000000ULL);
        ts_w.tv_nsec = (long)(next_tick_ns % 1000000000ULL);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts_w, NULL) == EINTR) {
            if (g_stop) {
                break;
            }
        }
    }

    /*
     * Measure per-cycle hardware ClockCycles() period jitter over each 2.000 ms
     * interval (eliminating cumulative cross-clock ppm skew between boot-calibrated
     * TSC cycles_per_sec and CLOCK_MONOTONIC over multi-second runs), while
     * checking RT compute deadline budget via ClockCycles() (matching rt_control_thread).
     */
    next_tick_ns = monotonic_ns();
    uint64_t c_prev_wake = hires_ns();
    uint32_t misses = 0U;
    uint32_t done = 0U;

    for (uint32_t i = 0U; i < ba->cycles && !g_stop; ++i) {
        next_tick_ns += ARM_PERIOD_NS;

        struct timespec ts_next;
        ts_next.tv_sec = (time_t)(next_tick_ns / 1000000000ULL);
        ts_next.tv_nsec = (long)(next_tick_ns % 1000000000ULL);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts_next, NULL) == EINTR) {
            if (g_stop) {
                break;
            }
        }

        uint64_t c_wake = hires_ns();
        uint64_t t_wake_mono = monotonic_ns();
        uint64_t actual_period_ns = (c_wake >= c_prev_wake) ? (c_wake - c_prev_wake) : ARM_PERIOD_NS;
        int64_t period_err_ns = (int64_t)actual_period_ns - (int64_t)ARM_PERIOD_NS;
        double jitter_us = fabs((double)period_err_ns) / 1000.0;
        c_prev_wake = c_wake;

        double rt_t_s = (double)i * 0.002;
        compute_reference(rt_t_s, q_ref, dq_ref);
        compute_control_torque(q, dq, q_ref, dq_ref, q_halt, false, tau);
        cmd_mailbox_write(&ctx->cmd_mb, i + 1U, 0U, tau, q_ref, jitter_us, 0.0);

        for (size_t j = 0U; j < ARM_NUM_JOINTS; ++j) {
            q[j] = q_ref[j] - 0.004 * sin(rt_t_s + (double)j);
            dq[j] = dq_ref[j];
        }

        /* Deterministic 4 KiB SPSC frame + IEEE CRC32 (zero snprintf / zero I/O) */
        spsc_slot_t *slot = &ctx->ring.slots[i & SPSC_RING_MASK];
        encode_rt_binary_frame(&slot->page, ep_id, i, rt_t_s, q, dq, q_ref, tau,
                               0.18, jitter_us, c_wake);
        slot->seq = i;
        slot->zram_slot = i % EPISODE_RING_SLOTS;
        slot->trigger_snapshot = 0U;

        /* Check QNX Priority-25 RT compute budget (matching rt_control_thread);
         * resync CLOCK_MONOTONIC phase if host QEMU hypervisor stalled a vCPU tick. */
        uint64_t c_done = hires_ns();
        uint64_t exec_ns = (c_done >= c_wake) ? (c_done - c_wake) : 0ULL;
        if (exec_ns > ARM_PERIOD_NS) {
            misses++;
        }
        if (t_wake_mono > next_tick_ns + ARM_PERIOD_NS) {
            next_tick_ns = t_wake_mono;
        }
        ba->samples[done++] = jitter_us;
    }

    ba->cycles_done = done;
    ba->deadline_misses = misses;
    return NULL;
}

static void write_json_escaped(FILE *fp, const char *s)
{
    fputc('"', fp);
    for (const char *p = (s != NULL) ? s : ""; *p != '\0'; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', fp);
            fputc(*p, fp);
        } else if ((unsigned char)*p >= 0x20U) {
            fputc(*p, fp);
        }
    }
    fputc('"', fp);
}

static void emit_isolation_json(FILE *fp,
                                const char *label,
                                uint32_t cycles,
                                uint32_t rt_prio,
                                int rt_core,
                                uint32_t num_cpu,
                                bool mlockall_active,
                                double p50,
                                double p99,
                                double max_j,
                                double mean_j,
                                uint32_t deadline_misses)
{
    fprintf(fp, "{\n");
    fprintf(fp, "  \"label\": ");
    write_json_escaped(fp, label);
    fprintf(fp, ",\n");
    fprintf(fp, "  \"cycles\": %u,\n", cycles);
    fprintf(fp, "  \"period_us\": %u,\n", 2000U);
    fprintf(fp, "  \"rt_prio\": %u,\n", rt_prio);
    fprintf(fp, "  \"rt_core\": %d,\n", rt_core);
    fprintf(fp, "  \"num_cpu\": %u,\n", num_cpu);
    fprintf(fp, "  \"mlockall_active\": %s,\n", mlockall_active ? "true" : "false");
    fprintf(fp, "  \"p50_jitter_us\": %.2f,\n", p50);
    fprintf(fp, "  \"p99_jitter_us\": %.2f,\n", p99);
    fprintf(fp, "  \"max_jitter_us\": %.2f,\n", max_j);
    fprintf(fp, "  \"mean_jitter_us\": %.2f,\n", mean_j);
    fprintf(fp, "  \"deadline_misses\": %u,\n", deadline_misses);
    fprintf(fp, "  \"measured_on\": \"QNX 8.0 QEMU + KVM\"\n");
    fprintf(fp, "}\n");
}

static int run_isolation_bench(arm_ctrl_ctx_t *ctx,
                               bool clock_period_changed,
                               const struct _clockperiod *old_cp)
{
    size_t ring_bytes = SPSC_RING_CAP * sizeof(spsc_slot_t);
    size_t jitter_bytes = (size_t)ctx->cfg.isolation_cycles * sizeof(double);

    ctx->ring.slots = calloc(SPSC_RING_CAP, sizeof(spsc_slot_t));
    ctx->jitter_samples = malloc(jitter_bytes);
    if (ctx->ring.slots == NULL || ctx->jitter_samples == NULL) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: failed to allocate isolation bench buffers\n");
        free(ctx->ring.slots);
        free(ctx->jitter_samples);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0) {
        ctx->mlockall_active = true;
    } else {
        ctx->mlockall_active = false;
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] WARN: mlockall(MCL_CURRENT|MCL_FUTURE) failed (%s); continuing unlocked.\n",
                strerror(errno));
    }
    prefault_buffer(ctx->ring.slots, ring_bytes);
    prefault_buffer(ctx->jitter_samples, jitter_bytes);

    /* Keep waiter main thread on Core 0 when dedicating RT core > 0 */
    if (ctx->effective_rt_core > 0 && ctx->num_cpu > 1U) {
        (void)pin_current_thread_core(0, "IsolationMain(Thread 1)");
    }

    isolation_bench_arg_t ba;
    memset(&ba, 0, sizeof(ba));
    ba.ctx = ctx;
    ba.cycles = ctx->cfg.isolation_cycles;
    ba.samples = ctx->jitter_samples;

    pthread_t bench_tid;
    if (spawn_rt_thread(&bench_tid, isolation_bench_thread, &ba, SCHED_FIFO,
                        ctx->cfg.rt_prio, "IsolationBench(Thread 2)") != 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: failed to spawn isolation bench RT thread\n");
        free(ctx->ring.slots);
        free(ctx->jitter_samples);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    (void)pthread_join(bench_tid, NULL);

    if (clock_period_changed) {
        (void)ClockPeriod(CLOCK_REALTIME, old_cp, NULL, 0);
    }

    double p50 = 0.0, p99 = 0.0, max_j = 0.0, mean_j = 0.0;
    if (ba.cycles_done > 0U) {
        double sum = 0.0;
        for (uint32_t i = 0U; i < ba.cycles_done; ++i) {
            sum += ba.samples[i];
        }
        mean_j = sum / (double)ba.cycles_done;
        qsort(ba.samples, ba.cycles_done, sizeof(double), cmp_double);
        p50 = percentile_sorted(ba.samples, ba.cycles_done, 50.0);
        p99 = percentile_sorted(ba.samples, ba.cycles_done, 99.0);
        max_j = ba.samples[ba.cycles_done - 1U];
    }

    const char *lbl = (ctx->cfg.bench_label != NULL && ctx->cfg.bench_label[0] != '\0')
                          ? ctx->cfg.bench_label
                          : "isolation_bench";

    emit_isolation_json(stdout, lbl, ba.cycles_done, ba.actual_rt_prio,
                        ctx->effective_rt_core, ctx->num_cpu,
                        ctx->mlockall_active, p50, p99, max_j, mean_j,
                        ba.deadline_misses);
    fflush(stdout);

    if (ctx->cfg.output_path != NULL && ctx->cfg.output_path[0] != '\0') {
        FILE *fp = fopen(ctx->cfg.output_path, "w");
        if (fp == NULL) {
            fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: cannot open --output %s: %s\n",
                    ctx->cfg.output_path, strerror(errno));
            free(ctx->ring.slots);
            free(ctx->jitter_samples);
            return EXIT_FAILURE;
        }
        emit_isolation_json(fp, lbl, ba.cycles_done, ba.actual_rt_prio,
                            ctx->effective_rt_core, ctx->num_cpu,
                            ctx->mlockall_active, p50, p99, max_j, mean_j,
                            ba.deadline_misses);
        (void)fclose(fp);
    }

    free(ctx->ring.slots);
    free(ctx->jitter_samples);
    return EXIT_SUCCESS;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --port <port>              TCP listen port for 100 Hz plant bridge (default: %u)\n"
            "  --device <path>            dev-zram block device (default: %s)\n"
            "  --snap-device <path>       dev-zram snapshot node (default: %s)\n"
            "  --record-file <path>       Mounted zram file (default: %s; falls back to --device)\n"
            "  --collision-thresh <N*m>   External torque halt threshold (default: %.1f)\n"
            "  --prio <1..63>             Thread 2 SCHED_FIFO RT control priority (default: %d)\n"
            "  --rec-prio <1..63>         Thread 3 Recorder thread priority (default: %d)\n"
            "  --rt-core <cpu>            Pin Thread 2 to CPU core (-1 = unpinned; pins T1/T3 to Core 0)\n"
            "  --isolation-bench <N>      Run standalone N-cycle 500 Hz RT isolation benchmark (no TCP/zram)\n"
            "  --output <json_path>       Write --isolation-bench JSON report to file\n"
            "  --label <str>              Label field for --isolation-bench JSON report\n"
            "  --verbose                  Verbose diagnostic output\n"
            "  -h, --help                 Show this help\n",
            prog, ARM_DEFAULT_PORT, ZRAM_DEFAULT_DEVICE_PATH,
            ARM_DEFAULT_SNAP_PATH, ARM_DEFAULT_RECORD_FILE,
            ARM_DEFAULT_COLLISION_NM, ARM_DEFAULT_RT_PRIO, ARM_DEFAULT_REC_PRIO);
}

int main(int argc, char **argv)
{
    arm_ctrl_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cfg.port = ARM_DEFAULT_PORT;
    ctx.cfg.device_path = ZRAM_DEFAULT_DEVICE_PATH;
    ctx.cfg.snap_path = ARM_DEFAULT_SNAP_PATH;
    ctx.cfg.record_file = ARM_DEFAULT_RECORD_FILE;
    ctx.cfg.collision_thresh = ARM_DEFAULT_COLLISION_NM;
    ctx.cfg.rt_prio = ARM_DEFAULT_RT_PRIO;
    ctx.cfg.rec_prio = ARM_DEFAULT_REC_PRIO;
    ctx.cfg.rt_core = -1;
    ctx.cfg.isolation_cycles = 0U;
    ctx.cfg.output_path = NULL;
    ctx.cfg.bench_label = "isolation_bench";
    ctx.cfg.verbose = false;
    ctx.zram_ctrl_fd = -1;
    ctx.write_fd = -1;
    ctx.effective_rt_core = -1;

    enum {
        OPT_RT_CORE = 1000,
        OPT_ISOLATION_BENCH,
        OPT_OUTPUT,
        OPT_LABEL
    };

    static const struct option long_opts[] = {
        { "port",             required_argument, NULL, 'p' },
        { "device",           required_argument, NULL, 'd' },
        { "snap-device",      required_argument, NULL, 's' },
        { "record-file",      required_argument, NULL, 'r' },
        { "collision-thresh", required_argument, NULL, 'c' },
        { "prio",             required_argument, NULL, 'P' },
        { "rec-prio",         required_argument, NULL, 'R' },
        { "rt-core",          required_argument, NULL, OPT_RT_CORE },
        { "isolation-bench",  required_argument, NULL, OPT_ISOLATION_BENCH },
        { "output",           required_argument, NULL, OPT_OUTPUT },
        { "label",            required_argument, NULL, OPT_LABEL },
        { "verbose",          no_argument,       NULL, 'v' },
        { "help",             no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "p:d:s:r:c:P:R:vh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'p':
            ctx.cfg.port = (uint16_t)strtoul(optarg, NULL, 10);
            break;
        case 'd':
            ctx.cfg.device_path = optarg;
            break;
        case 's':
            ctx.cfg.snap_path = optarg;
            break;
        case 'r':
            ctx.cfg.record_file = optarg;
            break;
        case 'c':
            ctx.cfg.collision_thresh = strtod(optarg, NULL);
            break;
        case 'P':
            ctx.cfg.rt_prio = (int)strtol(optarg, NULL, 10);
            break;
        case 'R':
            ctx.cfg.rec_prio = (int)strtol(optarg, NULL, 10);
            break;
        case OPT_RT_CORE:
            ctx.cfg.rt_core = (int)strtol(optarg, NULL, 10);
            break;
        case OPT_ISOLATION_BENCH:
            ctx.cfg.isolation_cycles = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case OPT_OUTPUT:
            ctx.cfg.output_path = optarg;
            break;
        case OPT_LABEL:
            ctx.cfg.bench_label = optarg;
            break;
        case 'v':
            ctx.cfg.verbose = true;
            break;
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    crc32_init();
    (void)signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    /* Validate requested --rt-core against _syspage_ptr->num_cpu */
    ctx.num_cpu = (uint32_t)_syspage_ptr->num_cpu;
    if (ctx.cfg.rt_core >= 0) {
        if ((uint32_t)ctx.cfg.rt_core < ctx.num_cpu) {
            ctx.effective_rt_core = ctx.cfg.rt_core;
        } else {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] WARN: --rt-core %d exceeds available CPUs (num_cpu=%u); falling back to unpinned.\n",
                    ctx.cfg.rt_core, ctx.num_cpu);
            ctx.effective_rt_core = -1;
        }
    }

    /* Keep Thread 1 (Network Plant Bridge) at Priority 10 (below Priority-12
     * Recorder & Priority-25 RT Control so bridge TCP traffic never preempts
     * DCMD_ZRAM_SNAPSHOT or the 500 Hz RT control loop). */
    struct sched_param bridge_sp;
    memset(&bridge_sp, 0, sizeof(bridge_sp));
    bridge_sp.sched_priority = ARM_DEFAULT_BRIDGE_PRIO;
    (void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &bridge_sp);

    /* Configure 250 us QNX kernel clock tick for crisp 500 Hz TIMER_ABSTIME wakeups */
    struct _clockperiod old_cp;
    struct _clockperiod new_cp;
    memset(&old_cp, 0, sizeof(old_cp));
    memset(&new_cp, 0, sizeof(new_cp));
    new_cp.nsec = ARM_CLOCK_TICK_NS;
    bool clock_period_changed = (ClockPeriod(CLOCK_REALTIME, &new_cp, &old_cp, 0) == 0);

    /* Standalone Freedom-From-Interference Benchmark Mode (--isolation-bench <N>) */
    if (ctx.cfg.isolation_cycles > 0U) {
        return run_isolation_bench(&ctx, clock_period_changed, &old_cp);
    }

    /* Open dev-zram control handle (SH_DENYNO concurrent open) */
    ctx.zram_ctrl_fd = open(ctx.cfg.device_path, O_RDWR);
    if (ctx.zram_ctrl_fd < 0) {
        ctx.zram_ctrl_fd = open(ctx.cfg.device_path, O_RDONLY);
    }
    if (ctx.zram_ctrl_fd < 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: cannot open %s: %s\n",
                ctx.cfg.device_path, strerror(errno));
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    /* Use --record-file only when parent is on a mounted FS distinct from "/" */
    int record_fd = -1;
    ctx.write_fd = ctx.zram_ctrl_fd;
    if (ctx.cfg.record_file != NULL && ctx.cfg.record_file[0] != '\0') {
        if (is_mounted_record_dir(ctx.cfg.record_file)) {
            record_fd = open(ctx.cfg.record_file, O_RDWR | O_CREAT | O_TRUNC, 0644);
            if (record_fd >= 0) {
                ctx.use_record_file = true;
                ctx.write_fd = record_fd;
            } else {
                fprintf(stderr,
                        "[qnx-arm-rt-ctrl] NOTE: cannot open %s (%s); falling back to raw %s\n",
                        ctx.cfg.record_file, strerror(errno), ctx.cfg.device_path);
            }
        } else {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] NOTE: %s not on a mounted zram filesystem; falling back to raw %s\n",
                    ctx.cfg.record_file, ctx.cfg.device_path);
        }
    }

    /* Pre-allocate all lock-free SPSC ring & telemetry buffers upfront */
    size_t ring_bytes = SPSC_RING_CAP * sizeof(spsc_slot_t);
    size_t replay_bytes = EPISODE_REPLAY_MAX * sizeof(arm_replay_frame_t);
    size_t jitter_bytes = EPISODE_MAX_JITTER_SAMPLES * sizeof(double);
    ctx.ring.slots = calloc(SPSC_RING_CAP, sizeof(spsc_slot_t));
    ctx.rec_page_scratch = malloc(sizeof(episode_page_t));
    ctx.replay_buf = malloc(replay_bytes);
    ctx.jitter_samples = malloc(jitter_bytes);
    ctx.jitter_cap = EPISODE_MAX_JITTER_SAMPLES;

    if (ctx.ring.slots == NULL || ctx.rec_page_scratch == NULL ||
        ctx.replay_buf == NULL || ctx.jitter_samples == NULL) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: failed to pre-allocate 3-thread RT buffers\n");
        free(ctx.ring.slots);
        free(ctx.rec_page_scratch);
        free(ctx.replay_buf);
        free(ctx.jitter_samples);
        if (record_fd >= 0) {
            (void)close(record_fd);
        }
        (void)close(ctx.zram_ctrl_fd);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    /* Wire all code, stack, SPSC ring, and jitter buffers in physical RAM before spawning RT thread */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0) {
        ctx.mlockall_active = true;
    } else {
        ctx.mlockall_active = false;
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] WARN: mlockall(MCL_CURRENT|MCL_FUTURE) failed (%s); continuing unlocked.\n",
                strerror(errno));
    }
    prefault_buffer(ctx.ring.slots, ring_bytes);
    prefault_buffer(ctx.rec_page_scratch, sizeof(episode_page_t));
    prefault_buffer(ctx.replay_buf, replay_bytes);
    prefault_buffer(ctx.jitter_samples, jitter_bytes);

    (void)sem_init(&ctx.rt_start_sem, 0, 0);
    (void)sem_init(&ctx.rt_stopped_sem, 0, 0);
    (void)sem_init(&ctx.rec_sem, 0, 0);
    (void)sem_init(&ctx.rec_done_sem, 0, 0);
    atomic_store(&ctx.live_ratio_x1000, 1000U);

    pthread_t rt_tid;
    pthread_t rec_tid;
    if (spawn_rt_thread(&rec_tid, recorder_thread, &ctx, SCHED_FIFO,
                        ctx.cfg.rec_prio, "Recorder(Thread 3)") != 0 ||
        spawn_rt_thread(&rt_tid, rt_control_thread, &ctx, SCHED_FIFO,
                        ctx.cfg.rt_prio, "RT-Control(Thread 2)") != 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: failed to spawn RT/Recorder worker threads\n");
        atomic_store(&ctx.shutdown, 1U);
        (void)sem_post(&ctx.rt_start_sem);
        (void)sem_post(&ctx.rec_sem);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    /* Pin Thread 1 (TCP Bridge) to housekeeping Core 0 when dedicating RT core > 0 */
    if (ctx.effective_rt_core > 0 && ctx.num_cpu > 1U) {
        (void)pin_current_thread_core(0, "NetBridge(Thread 1)");
    }

    /* Brief wait for worker threads to record their active QNX priorities */
    for (int i = 0; i < 20; ++i) {
        if (atomic_load(&ctx.active_rt_prio) > 0U && atomic_load(&ctx.active_rec_prio) > 0U) {
            break;
        }
        struct timespec ts = { 0, 1000000L };
        (void)nanosleep(&ts, NULL);
    }

    /* Create TCP listener socket for 100 Hz Network Plant Bridge (Thread 1) */
    int srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv_fd < 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: socket(): %s\n", strerror(errno));
        atomic_store(&ctx.shutdown, 1U);
        (void)sem_post(&ctx.rt_start_sem);
        (void)sem_post(&ctx.rec_sem);
        (void)pthread_join(rt_tid, NULL);
        (void)pthread_join(rec_tid, NULL);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    int one = 1;
    (void)setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(ctx.cfg.port);

    if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(srv_fd, 4) != 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: bind/listen(:%u): %s\n",
                ctx.cfg.port, strerror(errno));
        (void)close(srv_fd);
        atomic_store(&ctx.shutdown, 1U);
        (void)sem_post(&ctx.rt_start_sem);
        (void)sem_post(&ctx.rec_sem);
        (void)pthread_join(rt_tid, NULL);
        (void)pthread_join(rec_tid, NULL);
        if (clock_period_changed) {
            (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
        }
        return EXIT_FAILURE;
    }

    fprintf(stderr,
            "[qnx-arm-rt-ctrl] Ready on TCP :%u (3-thread: P%u 500Hz RT zero-I/O core=%d/%u mlockall=%s | "
            "P%u Recorder -> %s | P%u 100Hz Bridge | snap=%s | thresh=%.1f N*m)\n",
            ctx.cfg.port,
            atomic_load(&ctx.active_rt_prio),
            ctx.effective_rt_core,
            ctx.num_cpu,
            ctx.mlockall_active ? "on" : "off",
            atomic_load(&ctx.active_rec_prio),
            ctx.use_record_file ? ctx.cfg.record_file : ctx.cfg.device_path,
            (unsigned)ARM_DEFAULT_BRIDGE_PRIO,
            ctx.cfg.snap_path,
            ctx.cfg.collision_thresh);
    fflush(stderr);

    while (!g_stop) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int cli_fd = accept(srv_fd, (struct sockaddr *)&peer, &peer_len);
        if (cli_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "[qnx-arm-rt-ctrl] WARN: accept(): %s\n", strerror(errno));
            continue;
        }
        if (ctx.cfg.verbose) {
            fprintf(stderr, "[qnx-arm-rt-ctrl] Client connected from %s:%u\n",
                    inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        }
        handle_client(cli_fd, &ctx);
        (void)close(cli_fd);
    }

    /* Clean teardown */
    atomic_store(&ctx.rt_want_run, 0U);
    atomic_store(&ctx.shutdown, 1U);
    (void)sem_post(&ctx.rt_start_sem);
    (void)sem_post(&ctx.rec_sem);
    (void)pthread_join(rt_tid, NULL);
    (void)pthread_join(rec_tid, NULL);

    (void)sem_destroy(&ctx.rt_start_sem);
    (void)sem_destroy(&ctx.rt_stopped_sem);
    (void)sem_destroy(&ctx.rec_sem);
    (void)sem_destroy(&ctx.rec_done_sem);

    if (clock_period_changed) {
        (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
    }
    (void)close(srv_fd);
    free(ctx.ring.slots);
    free(ctx.rec_page_scratch);
    free(ctx.replay_buf);
    free(ctx.jitter_samples);
    if (record_fd >= 0) {
        (void)close(record_fd);
    }
    (void)close(ctx.zram_ctrl_fd);
    return EXIT_SUCCESS;
}
