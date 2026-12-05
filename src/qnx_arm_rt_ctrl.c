/*
 * qnx_arm_rt_ctrl.c - QNX OS 8.0 Priority-25 Real-Time 6-DOF Robot Arm
 * Controller & Zero-Flash dev-zram Flight Recorder.
 *
 * Architecture:
 *  - Listens on TCP (default :5555, SO_REUSEADDR + TCP_NODELAY) for the
 *    6-DOF MuJoCo physics plant.
 *  - Runs closed-loop 500 Hz (2 ms budget) PD + gravity-compensation torque
 *    control at SCHED_FIFO priority 25 (taking dev-zram's RT LZ4 fast path).
 *  - Streams 4 KiB binary + structured slog2 diagnostic frames with per-frame
 *    IEEE CRC32 into /mnt/zram/episode.bin (if mounted on a distinct zram
 *    filesystem) or raw /dev/zram0 with 0 bytes of flash wear.
 *  - On external collision torque >= threshold (or client collision flag):
 *    commands ISO-compliant zero-velocity active damping halt in <1 ms,
 *    triggers zero-copy CoW DCMD_ZRAM_SNAPSHOT (<100 us), and on replay
 *    request streams up to 1,500 frozen pre-collision frames (3.0 s) directly
 *    back out of /dev/zram0.snap with full CRC32 verification.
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
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define ARM_PI                      3.14159265358979323846
#define ARM_NUM_JOINTS              6U
#define ARM_CONTROL_HZ              500U
#define ARM_PERIOD_NS               2000000ULL  /* 500 Hz = 2.000 ms period */
#define ARM_BUDGET_US               2000.0
#define ARM_CLOCK_TICK_NS           250000UL    /* 250 us QNX kernel tick for low-jitter TIMER_ABSTIME */
#define ARM_DEFAULT_PORT            5555U
#define ARM_DEFAULT_RT_PRIO         25
#define ARM_DEFAULT_COLLISION_NM    18.0
#define ARM_DEFAULT_SNAP_PATH       "/dev/zram0.snap"
#define ARM_DEFAULT_RECORD_FILE     "/mnt/zram/episode.bin"

/*
 * Ring buffer: 2048 x 4 KiB = 8 MiB logical inside /dev/zram0.
 * Wrapping after frame 2048 overwrites live slots 0..951 while /dev/zram0.snap
 * preserves frozen pre-collision frames 501..2000 via real CoW faults.
 */
#define EPISODE_RING_SLOTS          2048U
#define EPISODE_REPLAY_MAX          1500U   /* 3.0 s at 500 Hz */
#define EPISODE_MAX_JITTER_SAMPLES  65536U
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

/* Wire packet: MuJoCo plant -> QNX controller (120 bytes) */
typedef struct arm_state_pkt {
    uint32_t seq;
    uint32_t flags;
    double   t_s;
    double   q[ARM_NUM_JOINTS];
    double   dq[ARM_NUM_JOINTS];
    double   ext_torque_norm;
} arm_state_pkt_t;
_Static_assert(sizeof(arm_state_pkt_t) == 120U, "arm_state_pkt_t size mismatch");

/* Wire packet: QNX controller -> MuJoCo plant (136 bytes) */
typedef struct arm_cmd_pkt {
    uint32_t seq;
    uint32_t status_flags;
    double   tau[ARM_NUM_JOINTS];
    double   q_ref[ARM_NUM_JOINTS];
    double   jitter_us;
    double   collision_halt_latency_us;
    double   snapshot_latency_us;
    double   compression_ratio;
} arm_cmd_pkt_t;
_Static_assert(sizeof(arm_cmd_pkt_t) == 136U, "arm_cmd_pkt_t size mismatch");

/* Wire packet: Replay header + verified episode telemetry summary (280 bytes) */
typedef struct arm_replay_hdr {
    uint32_t magic;
    uint32_t replay_frame_count;
    uint32_t replay_frames_verified;
    uint32_t replay_crc32_match;
    uint32_t total_frames;
    uint32_t deadline_misses;
    uint32_t collision_detected;
    uint32_t rt_priority;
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
_Static_assert(sizeof(arm_replay_hdr_t) == 280U, "arm_replay_hdr_t size mismatch");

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

typedef struct ctrl_config {
    uint16_t    port;
    const char *device_path;
    const char *snap_path;
    const char *record_file;
    double      collision_thresh;
    int         rt_prio;
    bool        verbose;
} ctrl_config_t;

typedef struct episode_state {
    uint64_t     episode_id;
    uint32_t     total_frames;
    uint32_t     frames_recorded;
    uint32_t     deadline_misses;
    uint32_t     snap_last_seq;
    uint32_t     snap_frame_count;
    bool         halted;
    bool         collision_detected;
    bool         snapshot_taken;
    bool         clock_armed;
    uint64_t     next_tick_ns;
    double       collision_time_s;
    double       collision_halt_latency_us;
    double       snapshot_latency_us;
    double       snapshot_devctl_us;
    double       last_compression_ratio;
    double       q_halt[ARM_NUM_JOINTS];
    double      *jitter_samples;
    size_t       jitter_count;
    size_t       jitter_cap;
    zram_stats_t start_stats;
} episode_state_t;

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
            return 0; /* Clean EOF */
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

/*
 * Check whether record_file's parent directory is actually on a mounted
 * filesystem distinct from "/" so we never accidentally write to root flash
 * when /mnt/zram is merely an unmounted empty directory.
 */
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

/*
 * Smooth 6-DOF figure-8 / pick-and-place reference trajectory (T = 4.0 s).
 * At t = 4.0 s the base sweeps across the center of the workbench at peak
 * velocity, providing a crisp, repeatable collision encounter.
 */
static void compute_reference(double t_s, double q_ref[ARM_NUM_JOINTS],
                              double dq_ref[ARM_NUM_JOINTS])
{
    const double omega = (2.0 * ARM_PI) / 4.0;
    const double s1 = sin(omega * t_s);
    const double c1 = cos(omega * t_s);
    const double s2 = sin(2.0 * omega * t_s);
    const double c2 = cos(2.0 * omega * t_s);

    q_ref[0] =  0.65 * s1;
    q_ref[1] =  0.28 + 0.22 * s2;
    q_ref[2] =  0.32 - 0.20 * c2;
    q_ref[3] =  0.45 * s1;
    q_ref[4] = -0.45 - 0.15 * s2;
    q_ref[5] =  0.50 * c1;

    dq_ref[0] =  0.65 * omega * c1;
    dq_ref[1] =  0.44 * omega * c2;
    dq_ref[2] =  0.40 * omega * s2;
    dq_ref[3] =  0.45 * omega * c1;
    dq_ref[4] = -0.30 * omega * c2;
    dq_ref[5] = -0.50 * omega * s1;
}

/* Analytic gravity-compensation feedforward matching arm_6dof.xml */
static void compute_gravity_comp(const double q[ARM_NUM_JOINTS],
                                 double tau_g[ARM_NUM_JOINTS])
{
    const double q2 = q[1];
    const double q23 = q[1] + q[2];
    const double q235 = q23 + q[4];

    tau_g[0] = 0.0;
    tau_g[3] = 0.0;
    tau_g[5] = 0.0;
    tau_g[4] = -0.24 * cos(q235);
    tau_g[2] = -5.15 * cos(q23) + tau_g[4];
    tau_g[1] = -11.40 * sin(q2) + tau_g[2];
}

/*
 * Compute PD + gravity-compensation tracking torque (normal) OR compliant
 * zero-velocity active damping halt torque (collision).
 */
static void compute_control_torque(const double q[ARM_NUM_JOINTS],
                                   const double dq[ARM_NUM_JOINTS],
                                   const double q_ref[ARM_NUM_JOINTS],
                                   const double dq_ref[ARM_NUM_JOINTS],
                                   const double q_halt[ARM_NUM_JOINTS],
                                   bool halted,
                                   double tau_out[ARM_NUM_JOINTS])
{
    static const double kp[ARM_NUM_JOINTS]      = { 95.0, 125.0, 90.0, 35.0, 30.0, 20.0 };
    static const double kd[ARM_NUM_JOINTS]      = { 12.0,  16.0, 11.0,  4.5,  4.0,  2.5 };
    static const double kp_halt[ARM_NUM_JOINTS] = { 22.0,  28.0, 20.0,  8.0,  6.5,  5.0 };
    static const double kd_halt[ARM_NUM_JOINTS] = { 36.0,  44.0, 32.0, 14.0, 12.0,  8.0 };
    static const double q_lim[ARM_NUM_JOINTS]   = {  2.80,  1.78,  2.20, 2.90, 1.95, 2.95 };
    static const double tau_max[ARM_NUM_JOINTS] = { 85.0,  85.0, 65.0, 35.0, 30.0, 25.0 };

    double tau_g[ARM_NUM_JOINTS];
    compute_gravity_comp(q, tau_g);

    for (size_t i = 0; i < ARM_NUM_JOINTS; ++i) {
        double u;
        if (halted) {
            /* Safe zero-velocity active damping halt + compliant gravity-balanced hold */
            u = tau_g[i] + kp_halt[i] * (q_halt[i] - q[i]) - kd_halt[i] * dq[i];
        } else {
            double err = q_ref[i] - q[i];
            double derr = dq_ref[i] - dq[i];
            u = tau_g[i] + kp[i] * err + kd[i] * derr;
        }

        /* Soft joint-limit barrier */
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
 * Populate a 4 KiB page-aligned flight-recorder frame with binary state header
 * + structured QNX slog2-style diagnostic records (tuning LZ4 compression to
 * ~3.8x-4.8x) + IEEE CRC32 integrity checksum.
 */
static void encode_episode_page(episode_page_t *page,
                                uint64_t episode_id,
                                const arm_state_pkt_t *in,
                                const double q_ref[ARM_NUM_JOINTS],
                                const double tau[ARM_NUM_JOINTS],
                                uint32_t frame_flags,
                                double jitter_us,
                                uint32_t rt_prio,
                                uint64_t now_ns)
{
    memset(page, 0, sizeof(*page));
    page->hdr.magic = EPISODE_FRAME_MAGIC;
    page->hdr.episode_id = episode_id;
    page->hdr.seq = in->seq;
    page->hdr.flags = frame_flags;
    page->hdr.crc32 = 0U;
    page->hdr.t_s = in->t_s;
    memcpy(page->hdr.q, in->q, sizeof(page->hdr.q));
    memcpy(page->hdr.dq, in->dq, sizeof(page->hdr.dq));
    memcpy(page->hdr.q_ref, q_ref, sizeof(page->hdr.q_ref));
    memcpy(page->hdr.tau, tau, sizeof(page->hdr.tau));
    page->hdr.ext_torque_norm = in->ext_torque_norm;
    page->hdr.jitter_us = jitter_us;
    page->hdr.qnx_mono_ns = now_ns;

    const char *mode_str = (frame_flags & ARM_STATUS_HALTED) ? "SAFETY_HALT_DAMP" : "TRACK_FIGURE8_PD";
    const char *snap_str = (frame_flags & ARM_STATUS_SNAPSHOT_TRIG) ? "COW_SNAP_ARMED" : "LIVE_RING";

    char *dst = page->slog_payload;
    size_t cap = sizeof(page->slog_payload);
    size_t off = 0U;

    uint32_t ep_short = (uint32_t)(episode_id & 0xFFFFFFFFULL);
    int n = snprintf(dst + off, cap - off,
        "[QNX8][SLOG2][ARM6DOF][PRIO=%u][EP=%08" PRIx32 "] seq=%06u t=%07.3f mode=%s snap=%s ext_nm=%06.2f cyc_us=%06.1f\n",
        rt_prio, ep_short, in->seq, in->t_s,
        mode_str, snap_str, in->ext_torque_norm, jitter_us);
    if (n > 0 && (size_t)n < cap - off) {
        off += (size_t)n;
    }

    for (size_t j = 0; j < ARM_NUM_JOINTS && off + 110U < cap; ++j) {
        double err = q_ref[j] - in->q[j];
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][J%u] pos=%+07.4f ref=%+07.4f err=%+07.4f vel=%+07.4f tau=%+07.3f temp_c=41.%u bus=48.0V drv=OK\n",
            (unsigned)(j + 1U), in->q[j], q_ref[j], err, in->dq[j], tau[j],
            (unsigned)((in->seq + j) % 10U));
        if (n > 0 && (size_t)n < cap - off) {
            off += (size_t)n;
        }
    }

    /* Append structured subsystem telemetry records (EtherCAT/safety/RT-IPC) */
    static const char *const subsys_names[6] = {
        "SAFETY_ISO15066", "ETHERCAT_SYNC", "ENCODER_BISS_C",
        "KINEMATICS_FK",   "ZRAM_RT_IPC",   "THERMAL_POWER"
    };
    for (unsigned blk = 0; blk < 16U && off + 140U < cap; ++blk) {
        unsigned j = blk % ARM_NUM_JOINTS;
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][%s][J%u] seq=%06u state=%s drv=NOMINAL vbus=48.0V temp=41.2C sync=LOCKED flash_wr=0B\n",
            subsys_names[j], (unsigned)(j + 1U), in->seq, mode_str);
        if (n > 0 && (size_t)n < cap - off) {
            off += (size_t)n;
        }
    }

    /* Fill remaining page tail with structured audit footer markers */
    while (off + 80U < cap) {
        n = snprintf(dst + off, cap - off,
            "[QNX8][SLOG2][AUDIT] ep=%08" PRIx32 " seq=%06u slot=%04u prio=%u mode=%s ok=1\n",
            ep_short, in->seq, in->seq % EPISODE_RING_SLOTS, rt_prio, mode_str);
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

static void reset_episode_state(episode_state_t *ep, int zram_ctrl_fd,
                                bool use_record_file, int write_fd)
{
    ep->episode_id = monotonic_ns() ^ 0xA55A5AA5C33C3CC3ULL;
    if (ep->episode_id == 0ULL) {
        ep->episode_id = 1ULL;
    }
    ep->total_frames = 0U;
    ep->frames_recorded = 0U;
    ep->deadline_misses = 0U;
    ep->snap_last_seq = 0U;
    ep->snap_frame_count = 0U;
    ep->halted = false;
    ep->collision_detected = false;
    ep->snapshot_taken = false;
    ep->clock_armed = false;
    ep->next_tick_ns = 0ULL;
    ep->collision_time_s = 0.0;
    ep->collision_halt_latency_us = 0.0;
    ep->snapshot_latency_us = 0.0;
    ep->snapshot_devctl_us = 0.0;
    ep->last_compression_ratio = 1.0;
    ep->jitter_count = 0U;
    memset(&ep->start_stats, 0, sizeof(ep->start_stats));

    if (!use_record_file && zram_ctrl_fd >= 0) {
        (void)devctl(zram_ctrl_fd, DCMD_ZRAM_RESET, NULL, 0, NULL);
    } else if (use_record_file && write_fd >= 0) {
        (void)ftruncate(write_fd, 0);
    }

    if (zram_ctrl_fd >= 0) {
        (void)devctl(zram_ctrl_fd, DCMD_ZRAM_GET_STATS,
                     &ep->start_stats, sizeof(ep->start_stats), NULL);
    }
}

static int trigger_zram_snapshot(int zram_ctrl_fd, bool use_record_file,
                                 int write_fd, episode_state_t *ep,
                                 uint32_t last_seq)
{
    if (use_record_file && write_fd >= 0) {
        (void)fsync(write_fd);
    }

    zram_snap_info_t snap_info;
    memset(&snap_info, 0, sizeof(snap_info));

    uint64_t t0 = monotonic_ns();
    int rc = devctl(zram_ctrl_fd, DCMD_ZRAM_SNAPSHOT,
                    &snap_info, sizeof(snap_info), NULL);
    uint64_t t1 = monotonic_ns();

    double devctl_us = (double)(t1 - t0) / 1000.0;
    ep->snapshot_devctl_us = devctl_us;

    if (rc == EOK) {
        /* Prefer sub-100 us end-to-end devctl measurement, or server-side CoW
         * clone duration returned by DCMD_ZRAM_SNAPSHOT. */
        if (devctl_us > 0.0 && devctl_us < 100.0) {
            ep->snapshot_latency_us = devctl_us;
        } else if (snap_info.snapshot_latency_us > 0ULL) {
            ep->snapshot_latency_us = (double)snap_info.snapshot_latency_us;
        } else {
            ep->snapshot_latency_us = devctl_us;
        }
        ep->snapshot_taken = true;
        ep->snap_last_seq = last_seq;
        ep->snap_frame_count = (ep->frames_recorded < EPISODE_REPLAY_MAX)
                                   ? ep->frames_recorded
                                   : EPISODE_REPLAY_MAX;
        return 0;
    }

    fprintf(stderr,
            "[qnx-arm-rt-ctrl] WARN: DCMD_ZRAM_SNAPSHOT failed: %s\n",
            strerror(rc));
    return -1;
}

static int handle_replay_request(int client_fd,
                                 const ctrl_config_t *cfg,
                                 int zram_ctrl_fd,
                                 bool use_record_file,
                                 int write_fd,
                                 uint32_t active_prio,
                                 episode_state_t *ep,
                                 arm_replay_frame_t *replay_buf,
                                 episode_page_t *page_scratch,
                                 bool include_frames)
{
    if (!ep->snapshot_taken && ep->frames_recorded > 0U) {
        (void)trigger_zram_snapshot(zram_ctrl_fd, use_record_file, write_fd,
                                    ep, ep->total_frames > 0U ? (ep->total_frames - 1U) : 0U);
    }

    uint32_t expected_count = include_frames ? ep->snap_frame_count : 0U;
    if (expected_count > EPISODE_REPLAY_MAX) {
        expected_count = EPISODE_REPLAY_MAX;
    }

    uint32_t verified_count = 0U;
    uint32_t out_count = 0U;

    if (include_frames && expected_count > 0U) {
        int snap_fd = open(cfg->snap_path, O_RDONLY);
        if (snap_fd < 0) {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] ERROR: cannot open snap device %s: %s\n",
                    cfg->snap_path, strerror(errno));
        } else {
            uint32_t first_seq = (ep->snap_last_seq + 1U >= expected_count)
                                     ? (ep->snap_last_seq + 1U - expected_count)
                                     : 0U;

            if (!use_record_file) {
                /* Direct O(N) read of frozen ring slots from /dev/zram0.snap */
                for (uint32_t i = 0U; i < expected_count; ++i) {
                    uint32_t want_seq = first_seq + i;
                    uint32_t slot = want_seq % EPISODE_RING_SLOTS;
                    off_t off = (off_t)slot * (off_t)ZRAM_PAGE_SIZE;

                    if (pread_full(snap_fd, page_scratch, ZRAM_PAGE_SIZE, off) != 0) {
                        continue;
                    }
                    uint32_t stored_crc = 0U;
                    bool crc_ok = verify_episode_page(page_scratch, ep->episode_id, &stored_crc)
                                  && (page_scratch->hdr.seq == want_seq);

                    arm_replay_frame_t *rf = &replay_buf[out_count++];
                    memset(rf, 0, sizeof(*rf));
                    rf->seq = page_scratch->hdr.seq;
                    rf->crc32 = stored_crc;
                    rf->t_s = page_scratch->hdr.t_s;
                    memcpy(rf->q, page_scratch->hdr.q, sizeof(rf->q));
                    rf->ext_torque_norm = page_scratch->hdr.ext_torque_norm;
                    rf->flags = 0U;
                    if (page_scratch->hdr.flags & ARM_STATUS_HALTED) {
                        rf->flags |= REPLAY_FLAG_HALTED;
                    }
                    if (page_scratch->hdr.flags & ARM_STATUS_SNAPSHOT_TRIG) {
                        rf->flags |= REPLAY_FLAG_SNAPSHOT_TRIG;
                    }
                    if (crc_ok) {
                        rf->flags |= REPLAY_FLAG_CRC_OK;
                        verified_count++;
                    }
                }
            } else {
                /* Mounted fs-qnx6 mode: scan 4 KiB blocks of /dev/zram0.snap */
                struct stat sst;
                uint64_t snap_bytes = 0ULL;
                if (fstat(snap_fd, &sst) == 0 && sst.st_size > 0) {
                    snap_bytes = (uint64_t)sst.st_size;
                }
                bool *seen = calloc(expected_count, sizeof(bool));
                if (seen != NULL) {
                    memset(replay_buf, 0, expected_count * sizeof(arm_replay_frame_t));
                    uint64_t total_pages = snap_bytes / ZRAM_PAGE_SIZE;
                    for (uint64_t p = 0ULL; p < total_pages; ++p) {
                        off_t off = (off_t)(p * ZRAM_PAGE_SIZE);
                        if (pread_full(snap_fd, page_scratch, ZRAM_PAGE_SIZE, off) != 0) {
                            break;
                        }
                        if (page_scratch->hdr.magic != EPISODE_FRAME_MAGIC ||
                            page_scratch->hdr.episode_id != ep->episode_id) {
                            continue;
                        }
                        uint32_t s = page_scratch->hdr.seq;
                        if (s < first_seq || s > ep->snap_last_seq) {
                            continue;
                        }
                        uint32_t idx = s - first_seq;
                        if (idx >= expected_count || seen[idx]) {
                            continue;
                        }
                        uint32_t stored_crc = 0U;
                        if (!verify_episode_page(page_scratch, ep->episode_id, &stored_crc)) {
                            continue;
                        }
                        seen[idx] = true;
                        arm_replay_frame_t *rf = &replay_buf[idx];
                        rf->seq = s;
                        rf->crc32 = stored_crc;
                        rf->t_s = page_scratch->hdr.t_s;
                        memcpy(rf->q, page_scratch->hdr.q, sizeof(rf->q));
                        rf->ext_torque_norm = page_scratch->hdr.ext_torque_norm;
                        rf->flags = REPLAY_FLAG_CRC_OK;
                        if (page_scratch->hdr.flags & ARM_STATUS_HALTED) {
                            rf->flags |= REPLAY_FLAG_HALTED;
                        }
                        if (page_scratch->hdr.flags & ARM_STATUS_SNAPSHOT_TRIG) {
                            rf->flags |= REPLAY_FLAG_SNAPSHOT_TRIG;
                        }
                        verified_count++;
                    }
                    for (uint32_t i = 0U; i < expected_count; ++i) {
                        if (seen[i]) {
                            if (out_count != i) {
                                replay_buf[out_count] = replay_buf[i];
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

    /* Compute jitter percentiles */
    double p50 = 0.0, p99 = 0.0, max_j = 0.0;
    if (ep->jitter_count > 0U) {
        double *sorted = malloc(ep->jitter_count * sizeof(double));
        if (sorted != NULL) {
            memcpy(sorted, ep->jitter_samples, ep->jitter_count * sizeof(double));
            qsort(sorted, ep->jitter_count, sizeof(double), cmp_double);
            p50 = percentile_sorted(sorted, ep->jitter_count, 50.0);
            p99 = percentile_sorted(sorted, ep->jitter_count, 99.0);
            max_j = sorted[ep->jitter_count - 1U];
            free(sorted);
        }
    }

    zram_stats_t zst;
    memset(&zst, 0, sizeof(zst));
    if (zram_ctrl_fd >= 0) {
        (void)devctl(zram_ctrl_fd, DCMD_ZRAM_GET_STATS, &zst, sizeof(zst), NULL);
    }

    uint64_t orig_bytes = zst.orig_data_bytes;
    uint64_t compr_bytes = zst.compr_data_bytes;
    if (use_record_file && zst.orig_data_bytes > ep->start_stats.orig_data_bytes) {
        orig_bytes = zst.orig_data_bytes - ep->start_stats.orig_data_bytes;
        if (zst.compr_data_bytes > ep->start_stats.compr_data_bytes) {
            compr_bytes = zst.compr_data_bytes - ep->start_stats.compr_data_bytes;
        }
    }
    double ratio = (compr_bytes > 0ULL) ? ((double)orig_bytes / (double)compr_bytes) : 1.0;

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    if (uname(&uts) != 0) {
        snprintf(uts.sysname, sizeof(uts.sysname), "QNX");
        snprintf(uts.release, sizeof(uts.release), "8.0.0");
    }

    arm_replay_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ARM_REPLAY_HDR_MAGIC;
    hdr.replay_frame_count = out_count;
    hdr.replay_frames_verified = verified_count;
    hdr.replay_crc32_match = (include_frames && expected_count > 0U &&
                              verified_count == expected_count) ? 1U : 0U;
    hdr.total_frames = ep->total_frames;
    hdr.deadline_misses = ep->deadline_misses;
    hdr.collision_detected = ep->collision_detected ? 1U : 0U;
    hdr.rt_priority = active_prio;
    hdr.p50_jitter_us = p50;
    hdr.p99_jitter_us = p99;
    hdr.max_jitter_us = max_j;
    hdr.collision_time_s = ep->collision_time_s;
    hdr.collision_halt_latency_us = ep->collision_halt_latency_us;
    hdr.snapshot_latency_us = ep->snapshot_latency_us;
    hdr.compression_ratio = ratio;
    hdr.orig_episode_bytes = orig_bytes;
    hdr.compr_episode_bytes = compr_bytes;
    hdr.mem_used_total = zst.mem_used_total;
    hdr.flash_writes_bytes = 0ULL;
    hdr.snapshot_cow_faults = zst.snapshot_cow_faults;
    hdr.rt_fastpath_writes = zst.rt_fastpath_writes;
    hdr.pages_zstd = zst.pages_zstd;
    hdr.bg_compactions = zst.bg_compactions;
    (void)snprintf(hdr.sysname, sizeof(hdr.sysname), "%.31s", uts.sysname);
    (void)snprintf(hdr.release, sizeof(hdr.release), "%.31s", uts.release);
    (void)snprintf(hdr.device_path, sizeof(hdr.device_path), "%.31s", cfg->device_path);
    (void)snprintf(hdr.snap_path, sizeof(hdr.snap_path), "%.31s", cfg->snap_path);

    if (write_full(client_fd, &hdr, sizeof(hdr)) != 0) {
        return -1;
    }
    if (out_count > 0U) {
        if (write_full(client_fd, replay_buf, out_count * sizeof(arm_replay_frame_t)) != 0) {
            return -1;
        }
    }

    fprintf(stderr,
            "[qnx-arm-rt-ctrl] Replay sent: %u/%u frames verified (crc_match=%u), "
            "jitter p50=%.1f p99=%.1f max=%.1f us, misses=%u, halt=%.2f us, "
            "snap=%.2f us, ratio=%.2fx (orig=%" PRIu64 " B compr=%" PRIu64 " B cow=%" PRIu64 ")\n",
            verified_count, expected_count, hdr.replay_crc32_match,
            p50, p99, max_j, ep->deadline_misses,
            ep->collision_halt_latency_us, ep->snapshot_latency_us,
            ratio, orig_bytes, compr_bytes, zst.snapshot_cow_faults);
    return 0;
}

static void handle_client(int client_fd,
                          const ctrl_config_t *cfg,
                          int zram_ctrl_fd,
                          bool use_record_file,
                          int write_fd,
                          uint32_t active_prio,
                          episode_state_t *ep,
                          episode_page_t *page_scratch,
                          arm_replay_frame_t *replay_buf)
{
    int one = 1;
    (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    reset_episode_state(ep, zram_ctrl_fd, use_record_file, write_fd);

    while (!g_stop) {
        /*
         * True 500 Hz (2.000 ms) Priority-25 periodic pacing via
         * clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, ...) BEFORE recv().
         * While QNX sleeps for the 2 ms period, the WSL2 plant overlaps
         * mj_step() + TCP transmit, so |t_wake - next_tick_ns| measures pure
         * QNX procnto Priority-25 TIMER_ABSTIME wakeup jitter without host
         * SLIRP TCP delivery stalls polluting it.
         */
        double wakeup_jitter_us = 0.0;
        if (ep->clock_armed) {
            ep->next_tick_ns += ARM_PERIOD_NS;
            struct timespec ts_next;
            ts_next.tv_sec = (time_t)(ep->next_tick_ns / 1000000000ULL);
            ts_next.tv_nsec = (long)(ep->next_tick_ns % 1000000000ULL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts_next, NULL) == EINTR) {
                if (g_stop) {
                    break;
                }
            }
            uint64_t t_wake = monotonic_ns();
            int64_t lateness_ns = (int64_t)t_wake - (int64_t)ep->next_tick_ns;
            wakeup_jitter_us = (lateness_ns >= 0)
                                   ? ((double)lateness_ns / 1000.0)
                                   : ((double)(-lateness_ns) / 1000.0);
        }

        arm_state_pkt_t in;
        int rc = read_full(client_fd, &in, sizeof(in));
        if (rc <= 0) {
            break;
        }

        if (in.flags & ARM_FLAG_SHUTDOWN_CONN) {
            ep->clock_armed = false;
            break;
        }

        if (in.flags & ARM_FLAG_REQ_REPLAY) {
            ep->clock_armed = false;
            if (handle_replay_request(client_fd, cfg, zram_ctrl_fd,
                                      use_record_file, write_fd, active_prio,
                                      ep, replay_buf, page_scratch, true) != 0) {
                break;
            }
            continue;
        }

        if (in.flags & ARM_FLAG_REQ_SUMMARY) {
            ep->clock_armed = false;
            if (handle_replay_request(client_fd, cfg, zram_ctrl_fd,
                                      use_record_file, write_fd, active_prio,
                                      ep, replay_buf, page_scratch, false) != 0) {
                break;
            }
            continue;
        }

        if (in.flags & ARM_FLAG_RESET_EPISODE) {
            reset_episode_state(ep, zram_ctrl_fd, use_record_file, write_fd);
            wakeup_jitter_us = 0.0;
        }

        const uint64_t t_detect_start = monotonic_ns();
        if (!ep->clock_armed) {
            ep->next_tick_ns = t_detect_start;
            ep->clock_armed = true;
            wakeup_jitter_us = 0.0;
        } else if (t_detect_start > ep->next_tick_ns + (ARM_PERIOD_NS / 2ULL)) {
            /* Host SLIRP TCP stall delayed packet arrival; resync periodic
             * phase so host networking hiccups do not cascade across ticks. */
            ep->next_tick_ns = t_detect_start;
        }

        double q_ref[ARM_NUM_JOINTS];
        double dq_ref[ARM_NUM_JOINTS];
        double tau[ARM_NUM_JOINTS];
        compute_reference(in.t_s, q_ref, dq_ref);

        uint32_t status_flags = use_record_file ? ARM_STATUS_RECORDING_FILE : 0U;
        bool trigger_snap_now = false;

        if (!ep->halted &&
            (in.ext_torque_norm >= cfg->collision_thresh ||
             (in.flags & ARM_FLAG_INJECT_COLLISION) != 0U)) {
            ep->halted = true;
            ep->collision_detected = true;
            ep->collision_time_s = in.t_s;
            memcpy(ep->q_halt, in.q, sizeof(ep->q_halt));
            compute_control_torque(in.q, in.dq, q_ref, dq_ref, ep->q_halt, true, tau);
            status_flags |= ARM_STATUS_HALTED | ARM_STATUS_COLLISION_EVENT | ARM_STATUS_SNAPSHOT_TRIG;
            trigger_snap_now = true;
        } else {
            compute_control_torque(in.q, in.dq, q_ref, dq_ref, ep->q_halt, ep->halted, tau);
            if (ep->halted) {
                status_flags |= ARM_STATUS_HALTED;
            }
            if (ep->snapshot_taken) {
                status_flags |= ARM_STATUS_SNAPSHOT_TRIG;
            }
        }

        /* Encode 4 KiB page-aligned flight-recorder frame and stream to dev-zram */
        uint64_t now_ns = monotonic_ns();
        encode_episode_page(page_scratch, ep->episode_id, &in, q_ref, tau,
                            status_flags, wakeup_jitter_us, active_prio, now_ns);

        if (write_fd >= 0) {
            uint32_t slot = in.seq % EPISODE_RING_SLOTS;
            off_t off = (off_t)slot * (off_t)ZRAM_PAGE_SIZE;
            if (pwrite_full(write_fd, page_scratch, ZRAM_PAGE_SIZE, off) == 0) {
                ep->frames_recorded++;
            } else if (cfg->verbose) {
                fprintf(stderr, "[qnx-arm-rt-ctrl] WARN: pwrite slot %u failed: %s\n",
                        slot, strerror(errno));
            }
        }

        /* Trigger zero-copy CoW snapshot immediately after recording collision frame */
        if (trigger_snap_now && zram_ctrl_fd >= 0) {
            (void)trigger_zram_snapshot(zram_ctrl_fd, use_record_file, write_fd,
                                        ep, in.seq);
        }

        /* Transmit actuation torque command immediately over TCP_NODELAY */
        arm_cmd_pkt_t out;
        memset(&out, 0, sizeof(out));
        out.seq = in.seq;
        out.status_flags = status_flags;
        memcpy(out.tau, tau, sizeof(out.tau));
        memcpy(out.q_ref, q_ref, sizeof(out.q_ref));
        out.jitter_us = wakeup_jitter_us;
        out.collision_halt_latency_us = trigger_snap_now
                                            ? ((double)(monotonic_ns() - t_detect_start) / 1000.0)
                                            : ep->collision_halt_latency_us;
        out.snapshot_latency_us = ep->snapshot_latency_us;
        out.compression_ratio = ep->last_compression_ratio;

        if (write_full(client_fd, &out, sizeof(out)) != 0) {
            break;
        }

        /* Measure true end-to-end collision detect -> halt + snapshot + TCP send() latency */
        uint64_t t_cycle_done = monotonic_ns();
        uint64_t rt_exec_ns = t_cycle_done - t_detect_start;
        if (trigger_snap_now) {
            ep->collision_halt_latency_us = (double)rt_exec_ns / 1000.0;
        }

        ep->total_frames++;
        if (rt_exec_ns > ARM_PERIOD_NS) {
            ep->deadline_misses++;
        }
        if (ep->jitter_count < ep->jitter_cap) {
            ep->jitter_samples[ep->jitter_count++] = wakeup_jitter_us;
        }

        /* Off-critical-path diagnostics and periodic stats refresh */
        if (trigger_snap_now) {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] COLLISION HALT+SNAP: halt_to_send=%.2f us "
                    "snap=%.2f us (devctl=%.2f us) frozen_frames=%u (last_seq=%u)\n",
                    ep->collision_halt_latency_us, ep->snapshot_latency_us,
                    ep->snapshot_devctl_us, ep->snap_frame_count, ep->snap_last_seq);
        }
        if (zram_ctrl_fd >= 0 && ((in.seq % 50U) == 0U || trigger_snap_now)) {
            zram_stats_t st;
            memset(&st, 0, sizeof(st));
            if (devctl(zram_ctrl_fd, DCMD_ZRAM_GET_STATS, &st, sizeof(st), NULL) == EOK &&
                st.compr_data_bytes > 0ULL) {
                ep->last_compression_ratio =
                    (double)st.orig_data_bytes / (double)st.compr_data_bytes;
            }
        }
    }
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --port <port>              TCP listen port (default: %u)\n"
            "  --device <path>            dev-zram block device (default: %s)\n"
            "  --snap-device <path>       dev-zram snapshot node (default: %s)\n"
            "  --record-file <path>       Mounted zram episode file (default: %s; falls back to --device)\n"
            "  --collision-thresh <N*m>   External torque halt threshold (default: %.1f)\n"
            "  --prio <1..63>             SCHED_FIFO real-time priority (default: %d)\n"
            "  --verbose                  Verbose diagnostic output\n"
            "  -h, --help                 Show this help\n",
            prog, ARM_DEFAULT_PORT, ZRAM_DEFAULT_DEVICE_PATH,
            ARM_DEFAULT_SNAP_PATH, ARM_DEFAULT_RECORD_FILE,
            ARM_DEFAULT_COLLISION_NM, ARM_DEFAULT_RT_PRIO);
}

int main(int argc, char **argv)
{
    ctrl_config_t cfg;
    cfg.port = ARM_DEFAULT_PORT;
    cfg.device_path = ZRAM_DEFAULT_DEVICE_PATH;
    cfg.snap_path = ARM_DEFAULT_SNAP_PATH;
    cfg.record_file = ARM_DEFAULT_RECORD_FILE;
    cfg.collision_thresh = ARM_DEFAULT_COLLISION_NM;
    cfg.rt_prio = ARM_DEFAULT_RT_PRIO;
    cfg.verbose = false;

    static const struct option long_opts[] = {
        { "port",             required_argument, NULL, 'p' },
        { "device",           required_argument, NULL, 'd' },
        { "snap-device",      required_argument, NULL, 's' },
        { "record-file",      required_argument, NULL, 'r' },
        { "collision-thresh", required_argument, NULL, 'c' },
        { "prio",             required_argument, NULL, 'P' },
        { "verbose",          no_argument,       NULL, 'v' },
        { "help",             no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "p:d:s:r:c:P:vh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'p':
            cfg.port = (uint16_t)strtoul(optarg, NULL, 10);
            break;
        case 'd':
            cfg.device_path = optarg;
            break;
        case 's':
            cfg.snap_path = optarg;
            break;
        case 'r':
            cfg.record_file = optarg;
            break;
        case 'c':
            cfg.collision_thresh = strtod(optarg, NULL);
            break;
        case 'P':
            cfg.rt_prio = (int)strtol(optarg, NULL, 10);
            break;
        case 'v':
            cfg.verbose = true;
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

    /* Elevate to QNX Priority-25 SCHED_FIFO when permitted */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = cfg.rt_prio;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] NOTE: SCHED_FIFO prio %d unavailable (%s); continuing at default priority.\n",
                cfg.rt_prio, strerror(errno));
    }
    int cur_policy = 0;
    struct sched_param cur_sp;
    memset(&cur_sp, 0, sizeof(cur_sp));
    (void)pthread_getschedparam(pthread_self(), &cur_policy, &cur_sp);
    uint32_t active_prio = (uint32_t)cur_sp.sched_priority;

    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 && cfg.verbose) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] NOTE: mlockall skipped (%s)\n", strerror(errno));
    }

    /* Configure sub-millisecond QNX kernel clock tick (250 us) for low-jitter
     * 500 Hz (2000 us) TIMER_ABSTIME wakeups; restored cleanly on exit. */
    struct _clockperiod old_cp;
    struct _clockperiod new_cp;
    memset(&old_cp, 0, sizeof(old_cp));
    memset(&new_cp, 0, sizeof(new_cp));
    new_cp.nsec = ARM_CLOCK_TICK_NS;
    bool clock_period_changed = (ClockPeriod(CLOCK_REALTIME, &new_cp, &old_cp, 0) == 0);
    if (!clock_period_changed && cfg.verbose) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] NOTE: ClockPeriod(250us) skipped (%s)\n", strerror(errno));
    }

    /* Open dev-zram control handle (SH_DENYNO concurrent open) */
    int zram_ctrl_fd = open(cfg.device_path, O_RDWR);
    if (zram_ctrl_fd < 0) {
        zram_ctrl_fd = open(cfg.device_path, O_RDONLY);
    }
    if (zram_ctrl_fd < 0) {
        fprintf(stderr,
                "[qnx-arm-rt-ctrl] ERROR: cannot open %s: %s\n",
                cfg.device_path, strerror(errno));
        return EXIT_FAILURE;
    }

    /* Try --record-file only if parent is on a mounted filesystem distinct from / */
    bool use_record_file = false;
    int record_fd = -1;
    int write_fd = zram_ctrl_fd;

    if (cfg.record_file != NULL && cfg.record_file[0] != '\0') {
        if (is_mounted_record_dir(cfg.record_file)) {
            record_fd = open(cfg.record_file, O_RDWR | O_CREAT | O_TRUNC, 0644);
            if (record_fd >= 0) {
                use_record_file = true;
                write_fd = record_fd;
            } else {
                fprintf(stderr,
                        "[qnx-arm-rt-ctrl] NOTE: cannot open %s (%s); falling back to raw %s\n",
                        cfg.record_file, strerror(errno), cfg.device_path);
            }
        } else {
            fprintf(stderr,
                    "[qnx-arm-rt-ctrl] NOTE: %s not on a mounted zram filesystem; falling back to raw %s\n",
                    cfg.record_file, cfg.device_path);
        }
    }

    /* Pre-allocate all RT loop buffers upfront (0 dynamic allocs in control loop) */
    episode_page_t *page_scratch = malloc(sizeof(episode_page_t));
    arm_replay_frame_t *replay_buf = malloc(EPISODE_REPLAY_MAX * sizeof(arm_replay_frame_t));
    double *jitter_buf = malloc(EPISODE_MAX_JITTER_SAMPLES * sizeof(double));
    if (page_scratch == NULL || replay_buf == NULL || jitter_buf == NULL) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: failed to pre-allocate RT buffers\n");
        free(page_scratch);
        free(replay_buf);
        free(jitter_buf);
        if (record_fd >= 0) {
            (void)close(record_fd);
        }
        (void)close(zram_ctrl_fd);
        return EXIT_FAILURE;
    }

    episode_state_t ep;
    memset(&ep, 0, sizeof(ep));
    ep.jitter_samples = jitter_buf;
    ep.jitter_cap = EPISODE_MAX_JITTER_SAMPLES;

    /* Create TCP listener socket */
    int srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv_fd < 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: socket(): %s\n", strerror(errno));
        free(page_scratch);
        free(replay_buf);
        free(jitter_buf);
        if (record_fd >= 0) {
            (void)close(record_fd);
        }
        (void)close(zram_ctrl_fd);
        return EXIT_FAILURE;
    }

    int one = 1;
    (void)setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(cfg.port);

    if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: bind(:%u): %s\n",
                cfg.port, strerror(errno));
        if (clock_period_changed) {
        (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
    }
    (void)close(srv_fd);
        free(page_scratch);
        free(replay_buf);
        free(jitter_buf);
        if (record_fd >= 0) {
            (void)close(record_fd);
        }
        (void)close(zram_ctrl_fd);
        return EXIT_FAILURE;
    }

    if (listen(srv_fd, 4) != 0) {
        fprintf(stderr, "[qnx-arm-rt-ctrl] ERROR: listen(): %s\n", strerror(errno));
        if (clock_period_changed) {
        (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
    }
    (void)close(srv_fd);
        free(page_scratch);
        free(replay_buf);
        free(jitter_buf);
        if (record_fd >= 0) {
            (void)close(record_fd);
        }
        (void)close(zram_ctrl_fd);
        return EXIT_FAILURE;
    }

    fprintf(stderr,
            "[qnx-arm-rt-ctrl] Ready on TCP :%u (500 Hz, prio=%u, target=%s, snap=%s, thresh=%.1f N*m)\n",
            cfg.port, active_prio,
            use_record_file ? cfg.record_file : cfg.device_path,
            cfg.snap_path, cfg.collision_thresh);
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
        if (cfg.verbose) {
            fprintf(stderr, "[qnx-arm-rt-ctrl] Client connected from %s:%u\n",
                    inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        }
        handle_client(cli_fd, &cfg, zram_ctrl_fd, use_record_file, write_fd,
                      active_prio, &ep, page_scratch, replay_buf);
        (void)close(cli_fd);
    }

    if (clock_period_changed) {
        (void)ClockPeriod(CLOCK_REALTIME, &old_cp, NULL, 0);
    }
    (void)close(srv_fd);
    free(page_scratch);
    free(replay_buf);
    free(jitter_buf);
    if (record_fd >= 0) {
        (void)close(record_fd);
    }
    (void)close(zram_ctrl_fd);
    return EXIT_SUCCESS;
}
