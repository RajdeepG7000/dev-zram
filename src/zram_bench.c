/*
 * zram_bench.c - QNX OS 8.0 Target Benchmark & Byte-Exact Integrity Suite v2
 * for dev-zram (/dev/zram0 + /dev/zram0.snap + /dev/zram0.stats).
 *
 * Exercises:
 *  1. 512B boot probe + 128 KiB scatter-gather (>64 KiB resmgr_msgread/write)
 *  2. Hard mem_limit enforcement (DCMD_ZRAM_SET_MEMLIMIT -> ENOSPC + failed_writes)
 *  3. Unaligned cross-page Read-Modify-Write (RMW) pread/pwrite verification
 *  4. 4-thread concurrent pread/pwrite stress with CRC32 verification
 *  5. 6 embedded QNX workload profiles (zero_bss, can_telemetry, qnx_slog2,
 *     elf_binary, random_entropy, robot_episode) with p50/p99 latency & MB/s
 *  6. Priority-8 idle Zstd compaction (--bg-zstd -> ZRAM_PAGE_ZSTD) +
 *     <100 us zero-copy CoW Snapshot (DCMD_ZRAM_SNAPSHOT -> /dev/zram0.snap)
 *     byte-exact immutability verification after live mutation
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "zram_bench.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include "zram_protocol.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <share.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define PROFILE_PAGES        256U
#define PROFILE_BYTES        ((size_t)PROFILE_PAGES * ZRAM_PAGE_SIZE)
#define NUM_PROFILES         6U
#define CONCURRENT_THREADS   4U
#define PAGES_PER_THREAD     128U
#define OPS_PER_THREAD       512U

typedef struct profile_result {
    const char *name;
    const char *label;
    uint64_t    input_bytes;
    uint64_t    stored_bytes;
    double      ratio;
    double      write_mbps;
    double      read_mbps;
    double      p50_write_us;
    double      p99_write_us;
    double      p50_read_us;
    double      p99_read_us;
    bool        verified;
} profile_result_t;

static uint32_t crc32_table[256];
static bool crc32_ready = false;

static void crc32_init(void)
{
    if (crc32_ready) {
        return;
    }
    for (uint32_t i = 0; i < 256U; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        crc32_table[i] = c;
    }
    crc32_ready = true;
}

static uint32_t crc32_compute(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c = crc32_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

static inline uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)(ms % 1000U) * 1000000L;
    (void)nanosleep(&ts, NULL);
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

/* Generate deterministic realistic 4 KiB page for each of the 6 QNX profiles */
static void generate_profile_page(int profile_id, uint32_t page_idx,
                                  uint8_t out[ZRAM_PAGE_SIZE])
{
    switch (profile_id) {
    case 0: /* zero_bss: zero-initialized .bss / shared memory pages */
        memset(out, 0, ZRAM_PAGE_SIZE);
        break;

    case 1: { /* can_telemetry: 64-byte CAN-FD automotive sensor frames */
        memset(out, 0, ZRAM_PAGE_SIZE);
        for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += 64U) {
            uint8_t *f = out + off;
            uint32_t seq = page_idx * 64U + (uint32_t)(off / 64U);
            uint32_t can_id = 0x110U + (seq & 0x07U);
            uint64_t t_us = 1700000000ULL + (uint64_t)seq * 250ULL;
            int16_t speed_cms = (int16_t)(1850 + (int)(seq % 45U));
            int16_t steer_mdeg = (int16_t)((int)(seq % 90U) - 45);
            int16_t yaw_rate = (int16_t)((int)(seq % 17U) - 8);
            uint16_t rpm = (uint16_t)(2100U + (seq % 120U));

            memcpy(f + 0, &can_id, sizeof(can_id));
            f[4] = 64U;
            f[5] = 0x03U;
            memcpy(f + 8, &t_us, sizeof(t_us));
            memcpy(f + 16, &speed_cms, sizeof(speed_cms));
            memcpy(f + 18, &steer_mdeg, sizeof(steer_mdeg));
            memcpy(f + 20, &yaw_rate, sizeof(yaw_rate));
            memcpy(f + 22, &rpm, sizeof(rpm));
            memset(f + 24, 0xAA, 8U);
            memset(f + 32, 0x00, 28U);
            uint32_t crc = crc32_compute(f, 60U);
            memcpy(f + 60, &crc, sizeof(crc));
        }
        break;
    }

    case 2: { /* qnx_slog2: QNX 8.0 slog2info structured system log lines */
        size_t pos = 0U;
        uint32_t line = 0U;
        static const char *subsys[4] = {
            "dev-zram", "io-pkt-v6", "devb-loopback", "sensor-fusion"
        };
        while (pos < ZRAM_PAGE_SIZE) {
            char tmp[160];
            uint32_t seq = page_idx * 40U + line++;
            int n = snprintf(
                tmp, sizeof(tmp),
                "Dec 04 17:20:%02u.%03u %s.41002 worker-%u INFO "
                "[msg_iov] page=%u status=EOK latency_us=%u prio=10r\n",
                (seq / 1000U) % 60U,
                seq % 1000U,
                subsys[seq & 3U],
                seq & 3U,
                (seq * 7U) & 0x1FFFU,
                12U + (seq % 19U));
            if (n <= 0) {
                break;
            }
            size_t avail = ZRAM_PAGE_SIZE - pos;
            size_t copy = ((size_t)n < avail) ? (size_t)n : avail;
            memcpy(out + pos, tmp, copy);
            pos += copy;
        }
        break;
    }

    case 3: { /* elf_binary: Embedded AArch64/x86_64 ELF code + rodata + symtab */
        uint64_t rng = 0x454C463634514E58ULL ^ ((uint64_t)page_idx * 0x10003ULL);
        static const uint8_t prologues[4][8] = {
            { 0xFD, 0x7B, 0xBF, 0xA9, 0xFD, 0x03, 0x00, 0x91 },
            { 0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56 },
            { 0x00, 0x00, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6 },
            { 0x48, 0x8B, 0x47, 0x10, 0x48, 0x85, 0xC0, 0x74 }
        };
        for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += 32U) {
            uint64_t r = splitmix64(&rng);
            memcpy(out + off, prologues[r & 3U], 8U);
            uint32_t reloc = (uint32_t)(r >> 16) & 0x0003FFFFU;
            memcpy(out + off + 8U, &reloc, 4U);
            memset(out + off + 12U, 0, 4U);
            memcpy(out + off + 16U, prologues[(r >> 8) & 3U], 8U);
            uint64_t sym_off = ((r >> 32) & 0xFFFULL) * 8ULL;
            memcpy(out + off + 24U, &sym_off, 8U);
        }
        break;
    }

    case 5: { /* robot_episode: Physical AI 500 Hz 6-DOF arm flight-recorder frames */
        memset(out, 0, ZRAM_PAGE_SIZE);
        for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += 256U) {
            uint8_t *rec = out + off;
            uint32_t step = page_idx * 16U + (uint32_t)(off / 256U);
            uint32_t magic = 0x514E5841U; /* 'QNXA' */
            uint64_t t_us = (uint64_t)step * 2000ULL; /* 500 Hz = 2000 us */
            int32_t q_mrad[6];
            int32_t dq_mrad_s[6];
            int32_t tau_mnm[6];
            for (int j = 0; j < 6; ++j) {
                int32_t wave = (int32_t)((step * (uint32_t)(j + 3)) % 628U) - 314;
                q_mrad[j]    = wave * 2;
                dq_mrad_s[j] = (int32_t)((step + (uint32_t)j * 11U) % 80U) - 40;
                tau_mnm[j]   = wave * 15;
            }
            memcpy(rec + 0,  &magic, sizeof(magic));
            memcpy(rec + 4,  &step, sizeof(step));
            memcpy(rec + 8,  &t_us, sizeof(t_us));
            memcpy(rec + 16, q_mrad, sizeof(q_mrad));
            memcpy(rec + 40, dq_mrad_s, sizeof(dq_mrad_s));
            memcpy(rec + 64, tau_mnm, sizeof(tau_mnm));
            (void)snprintf((char *)(rec + 88), 160U,
                           "arm6dof seq=%06u mode=TRACK_FIG8 prio=25f "
                           "ext_tau=%.2fNm safety=NOMINAL flash_wr=0B\n",
                           step, 1.25 + (double)(step % 9U) * 0.11);
            uint32_t crc = crc32_compute(rec, 252U);
            memcpy(rec + 252, &crc, sizeof(crc));
        }
        break;
    }

    default: { /* random_entropy: high-entropy encrypted / RNG stream */
        uint64_t rng = 0xD1B54A32D192ED03ULL ^
                       ((uint64_t)(page_idx + 1U) * 0x9E3779B97F4A7C15ULL);
        for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += sizeof(uint64_t)) {
            uint64_t v = splitmix64(&rng);
            memcpy(out + off, &v, sizeof(v));
        }
        break;
    }
    }
}

static void json_escape_print(FILE *fp, const char *s)
{
    fputc('"', fp);
    if (s != NULL) {
        for (const char *p = s; *p != '\0'; ++p) {
            unsigned char c = (unsigned char)*p;
            if (c == '"' || c == '\\') {
                fputc('\\', fp);
                fputc((int)c, fp);
            } else if (c >= 0x20U) {
                fputc((int)c, fp);
            } else {
                fprintf(fp, "\\u%04x", (unsigned)c);
            }
        }
    }
    fputc('"', fp);
}

/* Phase 0: Verify 512-byte boot probe & >64 KiB large transfer (Upgrade 1) */
static bool verify_loopback_io_primitives(int fd)
{
    const size_t large_len = 128U * 1024U; /* 128 KiB > ZRAM_RESMGR_MSG_MAX */
    uint8_t *wbuf = malloc(large_len);
    uint8_t *rbuf = calloc(1, large_len);
    if (wbuf == NULL || rbuf == NULL) {
        free(wbuf);
        free(rbuf);
        return false;
    }

    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        free(wbuf);
        free(rbuf);
        return false;
    }

    for (uint32_t p = 0; p < (large_len / ZRAM_PAGE_SIZE); ++p) {
        generate_profile_page((int)(p % 5U), p + 500U, wbuf + (size_t)p * ZRAM_PAGE_SIZE);
    }

    bool ok = (pwrite(fd, wbuf, large_len, 0) == (ssize_t)large_len) &&
              (fsync(fd) == 0);

    uint8_t boot_probe[512];
    if (ok) {
        ok = (pread(fd, boot_probe, sizeof(boot_probe), 0) == (ssize_t)sizeof(boot_probe)) &&
             (memcmp(boot_probe, wbuf, sizeof(boot_probe)) == 0);
    }
    if (ok) {
        ok = (pread(fd, rbuf, large_len, 0) == (ssize_t)large_len) &&
             (crc32_compute(rbuf, large_len) == crc32_compute(wbuf, large_len));
    }

    printf("[%-4s] 512B boot probe + 128 KiB large I/O + fsync check\n",
           ok ? "PASS" : "FAIL");
    free(wbuf);
    free(rbuf);
    return ok;
}

/* Phase 1: Verify hard mem_limit enforcement returns ENOSPC + failed_writes++ */
static bool verify_mem_limit_enospc(int fd, uint64_t orig_mem_limit)
{
    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        return false;
    }

    uint64_t tight_limit = 16ULL * ZRAM_PAGE_SIZE;
    if (devctl(fd, DCMD_ZRAM_SET_MEMLIMIT, &tight_limit,
               sizeof(tight_limit), NULL) != EOK) {
        return false;
    }

    uint8_t page[ZRAM_PAGE_SIZE];
    uint8_t verify_buf[ZRAM_PAGE_SIZE];
    uint32_t crcs[16];
    size_t ok_writes = 0U;
    bool hit_enospc = false;

    for (uint32_t i = 0; i < 24U; ++i) {
        generate_profile_page(4, 1000U + i, page);
        ssize_t wr = pwrite(fd, page, ZRAM_PAGE_SIZE,
                            (off_t)i * (off_t)ZRAM_PAGE_SIZE);
        if (wr == (ssize_t)ZRAM_PAGE_SIZE) {
            if (i < 16U) {
                crcs[i] = crc32_compute(page, ZRAM_PAGE_SIZE);
            }
            ok_writes++;
        } else if (wr < 0 && errno == ENOSPC) {
            hit_enospc = true;
            break;
        } else {
            (void)devctl(fd, DCMD_ZRAM_SET_MEMLIMIT, &orig_mem_limit,
                         sizeof(orig_mem_limit), NULL);
            return false;
        }
    }

    zram_stats_t st;
    memset(&st, 0, sizeof(st));
    (void)devctl(fd, DCMD_ZRAM_GET_STATS, &st, sizeof(st), NULL);

    bool intact = (ok_writes == 16U) && hit_enospc && (st.failed_writes >= 1ULL) &&
                  (st.mem_used_total <= tight_limit);

    for (size_t i = 0; intact && i < ok_writes; ++i) {
        if (pread(fd, verify_buf, ZRAM_PAGE_SIZE,
                  (off_t)i * (off_t)ZRAM_PAGE_SIZE) != (ssize_t)ZRAM_PAGE_SIZE ||
            crc32_compute(verify_buf, ZRAM_PAGE_SIZE) != crcs[i]) {
            intact = false;
        }
    }

    (void)devctl(fd, DCMD_ZRAM_SET_MEMLIMIT, &orig_mem_limit,
                 sizeof(orig_mem_limit), NULL);
    (void)devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL);

    printf("[%-4s] mem_limit ENOSPC check (cap=64 KiB, ok_pages=%zu, failed_writes=%" PRIu64 ")\n",
           intact ? "PASS" : "FAIL", ok_writes, st.failed_writes);
    return intact;
}

/* Phase 2: Verify unaligned cross-page Read-Modify-Write */
static bool verify_unaligned_rmw(int fd)
{
    const size_t region_size = 8U * ZRAM_PAGE_SIZE;
    uint8_t *shadow = calloc(1, region_size);
    uint8_t *actual = calloc(1, region_size);
    if (shadow == NULL || actual == NULL) {
        free(shadow);
        free(actual);
        return false;
    }

    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        free(shadow);
        free(actual);
        return false;
    }

    for (uint32_t p = 0; p < 8U; ++p) {
        generate_profile_page((int)(p % 6U), p, shadow + (size_t)p * ZRAM_PAGE_SIZE);
    }
    if (pwrite(fd, shadow, region_size, 0) != (ssize_t)region_size) {
        free(shadow);
        free(actual);
        return false;
    }

    static const struct {
        size_t off;
        size_t len;
    } patches[] = {
        { 4096U - 53U,  129U  },
        { 8192U - 511U, 1500U },
        { 12288U + 19U, 8217U },
        { 137U,         73U   },
        { 24576U - 9U,  4120U }
    };

    uint64_t rng = 0xCAFEBABE12345678ULL;
    uint8_t patch_buf[8300];
    bool ok = true;

    for (size_t i = 0; i < sizeof(patches) / sizeof(patches[0]); ++i) {
        for (size_t b = 0; b < patches[i].len; ++b) {
            patch_buf[b] = (uint8_t)(splitmix64(&rng) & 0xFFU);
        }
        memcpy(shadow + patches[i].off, patch_buf, patches[i].len);
        if (pwrite(fd, patch_buf, patches[i].len, (off_t)patches[i].off) !=
            (ssize_t)patches[i].len) {
            ok = false;
            break;
        }
    }

    if (ok) {
        size_t pos = 0U;
        size_t step = 1013U;
        while (pos < region_size) {
            size_t chunk = (region_size - pos < step) ? (region_size - pos) : step;
            if (pread(fd, actual + pos, chunk, (off_t)pos) != (ssize_t)chunk) {
                ok = false;
                break;
            }
            pos += chunk;
        }
    }

    uint32_t expected_crc = crc32_compute(shadow, region_size);
    uint32_t actual_crc = crc32_compute(actual, region_size);
    ok = ok && (expected_crc == actual_crc) &&
         (memcmp(shadow, actual, region_size) == 0);

    printf("[%-4s] unaligned cross-page RMW check (crc32=0x%08" PRIx32 ")\n",
           ok ? "PASS" : "FAIL", actual_crc);

    free(shadow);
    free(actual);
    return ok;
}

/* Phase 3: 4-thread concurrent pread/pwrite CRC32 stress */
typedef struct stress_worker_ctx {
    int      fd;
    uint32_t tid;
    uint32_t base_page;
    bool     ok;
} stress_worker_ctx_t;

static void *stress_worker_fn(void *arg)
{
    stress_worker_ctx_t *ctx = (stress_worker_ctx_t *)arg;
    uint32_t expected_crc[PAGES_PER_THREAD];
    bool written[PAGES_PER_THREAD];
    memset(expected_crc, 0, sizeof(expected_crc));
    memset(written, 0, sizeof(written));

    uint8_t wbuf[ZRAM_PAGE_SIZE];
    uint8_t rbuf[ZRAM_PAGE_SIZE];
    uint64_t rng = 0x7071727300000000ULL ^ ((uint64_t)(ctx->tid + 1U) * 0x9E3779B9ULL);

    for (uint32_t op = 0; op < OPS_PER_THREAD; ++op) {
        uint32_t slot = (uint32_t)(splitmix64(&rng) % PAGES_PER_THREAD);
        uint32_t abs_page = ctx->base_page + slot;
        off_t byte_off = (off_t)abs_page * (off_t)ZRAM_PAGE_SIZE;

        if (!written[slot] || (op & 1U) == 0U) {
            int prof = (int)((op + ctx->tid) % 6U);
            generate_profile_page(prof, abs_page * 31U + op, wbuf);
            memcpy(wbuf + (ZRAM_PAGE_SIZE - 8U), &op, sizeof(op));
            memcpy(wbuf + (ZRAM_PAGE_SIZE - 4U), &ctx->tid, sizeof(ctx->tid));
            if (prof == 0 && (op % 4U) == 0U) {
                memset(wbuf, 0, ZRAM_PAGE_SIZE);
            }

            if (pwrite(ctx->fd, wbuf, ZRAM_PAGE_SIZE, byte_off) !=
                (ssize_t)ZRAM_PAGE_SIZE) {
                ctx->ok = false;
                return NULL;
            }
            expected_crc[slot] = crc32_compute(wbuf, ZRAM_PAGE_SIZE);
            written[slot] = true;
        } else {
            if (pread(ctx->fd, rbuf, ZRAM_PAGE_SIZE, byte_off) !=
                (ssize_t)ZRAM_PAGE_SIZE ||
                crc32_compute(rbuf, ZRAM_PAGE_SIZE) != expected_crc[slot]) {
                ctx->ok = false;
                return NULL;
            }
        }
    }

    for (uint32_t s = 0; s < PAGES_PER_THREAD; ++s) {
        if (!written[s]) {
            continue;
        }
        off_t byte_off = (off_t)(ctx->base_page + s) * (off_t)ZRAM_PAGE_SIZE;
        if (pread(ctx->fd, rbuf, ZRAM_PAGE_SIZE, byte_off) !=
            (ssize_t)ZRAM_PAGE_SIZE ||
            crc32_compute(rbuf, ZRAM_PAGE_SIZE) != expected_crc[s]) {
            ctx->ok = false;
            return NULL;
        }
    }

    ctx->ok = true;
    return NULL;
}

static bool verify_concurrent_stress(int fd)
{
    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        return false;
    }

    pthread_t tids[CONCURRENT_THREADS];
    stress_worker_ctx_t ctx[CONCURRENT_THREADS];

    for (uint32_t t = 0; t < CONCURRENT_THREADS; ++t) {
        ctx[t].fd = fd;
        ctx[t].tid = t;
        ctx[t].base_page = t * PAGES_PER_THREAD;
        ctx[t].ok = false;
        if (pthread_create(&tids[t], NULL, stress_worker_fn, &ctx[t]) != 0) {
            for (uint32_t j = 0; j < t; ++j) {
                (void)pthread_join(tids[j], NULL);
            }
            return false;
        }
    }

    bool all_ok = true;
    for (uint32_t t = 0; t < CONCURRENT_THREADS; ++t) {
        (void)pthread_join(tids[t], NULL);
        if (!ctx[t].ok) {
            all_ok = false;
        }
    }

    printf("[%-4s] 4-thread concurrent pread/pwrite CRC32 stress (%u ops)\n",
           all_ok ? "PASS" : "FAIL", CONCURRENT_THREADS * OPS_PER_THREAD);
    return all_ok;
}

/* Phase 4: Benchmark each of the 6 embedded QNX profiles cleanly */
static bool run_profile_benchmark(int fd, int profile_id,
                                  const char *name, const char *label,
                                  profile_result_t *out)
{
    memset(out, 0, sizeof(*out));
    out->name = name;
    out->label = label;
    out->input_bytes = PROFILE_BYTES;

    uint8_t *input_img = malloc(PROFILE_BYTES);
    uint8_t *read_img = malloc(PROFILE_BYTES);
    double *w_lat = calloc(PROFILE_PAGES, sizeof(double));
    double *r_lat = calloc(PROFILE_PAGES, sizeof(double));

    if (input_img == NULL || read_img == NULL || w_lat == NULL || r_lat == NULL) {
        free(input_img);
        free(read_img);
        free(w_lat);
        free(r_lat);
        return false;
    }

    for (uint32_t p = 0; p < PROFILE_PAGES; ++p) {
        generate_profile_page(profile_id, p,
                              input_img + (size_t)p * ZRAM_PAGE_SIZE);
    }
    uint32_t expect_crc = crc32_compute(input_img, PROFILE_BYTES);

    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        free(input_img);
        free(read_img);
        free(w_lat);
        free(r_lat);
        return false;
    }

    /* Run robot_episode at QNX RT priority 25 to exercise rt_fastpath_writes */
    struct sched_param orig_sp;
    int orig_pol = SCHED_OTHER;
    bool raised_prio = false;
    if (profile_id == 5 &&
        pthread_getschedparam(pthread_self(), &orig_pol, &orig_sp) == 0) {
        if (pthread_setschedprio(pthread_self(), 25) == 0) {
            raised_prio = true;
        }
    }

    uint64_t w_total_start = monotonic_ns();
    for (uint32_t p = 0; p < PROFILE_PAGES; ++p) {
        off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;
        uint64_t t0 = monotonic_ns();
        ssize_t wr = pwrite(fd, input_img + (size_t)p * ZRAM_PAGE_SIZE,
                            ZRAM_PAGE_SIZE, off);
        uint64_t t1 = monotonic_ns();
        if (wr != (ssize_t)ZRAM_PAGE_SIZE) {
            if (raised_prio) {
                (void)pthread_setschedprio(pthread_self(), orig_sp.sched_priority);
            }
            free(input_img);
            free(read_img);
            free(w_lat);
            free(r_lat);
            return false;
        }
        w_lat[p] = (double)(t1 - t0) / 1000.0;
    }
    uint64_t w_total_ns = monotonic_ns() - w_total_start;

    if (raised_prio) {
        (void)pthread_setschedprio(pthread_self(), orig_sp.sched_priority);
    }

    zram_stats_t st;
    memset(&st, 0, sizeof(st));
    if (devctl(fd, DCMD_ZRAM_GET_STATS, &st, sizeof(st), NULL) != EOK) {
        free(input_img);
        free(read_img);
        free(w_lat);
        free(r_lat);
        return false;
    }
    out->stored_bytes = st.compr_data_bytes;
    if (out->stored_bytes > 0ULL) {
        out->ratio = (double)out->input_bytes / (double)out->stored_bytes;
    } else {
        out->ratio = (double)ZRAM_PAGE_SIZE;
    }

    uint64_t r_total_start = monotonic_ns();
    for (uint32_t p = 0; p < PROFILE_PAGES; ++p) {
        off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;
        uint64_t t0 = monotonic_ns();
        ssize_t rd = pread(fd, read_img + (size_t)p * ZRAM_PAGE_SIZE,
                           ZRAM_PAGE_SIZE, off);
        uint64_t t1 = monotonic_ns();
        if (rd != (ssize_t)ZRAM_PAGE_SIZE) {
            free(input_img);
            free(read_img);
            free(w_lat);
            free(r_lat);
            return false;
        }
        r_lat[p] = (double)(t1 - t0) / 1000.0;
    }
    uint64_t r_total_ns = monotonic_ns() - r_total_start;

    uint32_t actual_crc = crc32_compute(read_img, PROFILE_BYTES);
    out->verified = (actual_crc == expect_crc) &&
                    (memcmp(input_img, read_img, PROFILE_BYTES) == 0);

    qsort(w_lat, PROFILE_PAGES, sizeof(double), cmp_double);
    qsort(r_lat, PROFILE_PAGES, sizeof(double), cmp_double);

    double mb = (double)PROFILE_BYTES / (1024.0 * 1024.0);
    out->write_mbps = (w_total_ns > 0ULL)
                    ? (mb / ((double)w_total_ns / 1e9)) : 0.0;
    out->read_mbps  = (r_total_ns > 0ULL)
                    ? (mb / ((double)r_total_ns / 1e9)) : 0.0;
    out->p50_write_us = percentile_sorted(w_lat, PROFILE_PAGES, 50.0);
    out->p99_write_us = percentile_sorted(w_lat, PROFILE_PAGES, 99.0);
    out->p50_read_us  = percentile_sorted(r_lat, PROFILE_PAGES, 50.0);
    out->p99_read_us  = percentile_sorted(r_lat, PROFILE_PAGES, 99.0);

    printf("[%-4s] profile %-15s stored=%7" PRIu64 " B ratio=%7.2fx "
           "W=%6.1f MB/s (p50=%.1fus p99=%.1fus) R=%6.1f MB/s (p50=%.1fus p99=%.1fus)\n",
           out->verified ? "PASS" : "FAIL",
           out->name,
           out->stored_bytes,
           out->ratio,
           out->write_mbps, out->p50_write_us, out->p99_write_us,
           out->read_mbps, out->p50_read_us, out->p99_read_us);

    free(input_img);
    free(read_img);
    free(w_lat);
    free(r_lat);
    return out->verified;
}

/*
 * Phase 5: Populate composite ECU + Physical AI working set, verify idle
 * Zstd compaction (pages_zstd > 0 & bg_compactions > 0), refresh hot RT LZ4
 * frames, trigger <100 us DCMD_ZRAM_SNAPSHOT, mutate live pages to trigger CoW
 * faults, and verify byte-exact immutability of /dev/zram0.snap!
 */
static bool populate_composite_zstd_and_verify_snapshot(int fd,
                                                        const char *snap_path,
                                                        bool *out_snap_verified)
{
    *out_snap_verified = false;
    const uint32_t total_pages = 1280U; /* 5 MiB working set */
    if (devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        return false;
    }

    uint8_t (*snap_expected)[ZRAM_PAGE_SIZE] = malloc((size_t)total_pages * ZRAM_PAGE_SIZE);
    uint8_t (*live_expected)[ZRAM_PAGE_SIZE] = malloc((size_t)total_pages * ZRAM_PAGE_SIZE);
    if (snap_expected == NULL || live_expected == NULL) {
        free(snap_expected);
        free(live_expected);
        return false;
    }

    /*
     * Layout first 256 pages so heatmap showcases all 5 states:
     *   0..39   : zero_bss         -> "zero"
     *   40..87  : hot RT telemetry -> "compressed" (LZ4)
     *   88..111 : discarded        -> "free"
     *   112..183: qnx_slog2        -> "zstd" (compacted)
     *   184..239: robot_episode    -> "zstd" (compacted)
     *   240..255: random_entropy   -> "raw"
     */
    for (uint32_t p = 0; p < total_pages; ++p) {
        int prof = 1;
        if (p < 40U)        prof = 0;
        else if (p < 88U)   prof = 1;
        else if (p < 112U)  prof = 2; /* Temporary -> discarded below */
        else if (p < 184U)  prof = 2;
        else if (p < 240U)  prof = 5;
        else if (p < 256U)  prof = 4;
        else {
            uint32_t m = p % 16U;
            if (m < 3U)       prof = 0;
            else if (m < 6U)  prof = 1;
            else if (m < 10U) prof = 2;
            else if (m < 13U) prof = 5;
            else if (m < 15U) prof = 3;
            else              prof = 4;
        }
        generate_profile_page(prof, p, snap_expected[p]);
        if (pwrite(fd, snap_expected[p], ZRAM_PAGE_SIZE,
                   (off_t)p * (off_t)ZRAM_PAGE_SIZE) != (ssize_t)ZRAM_PAGE_SIZE) {
            free(snap_expected);
            free(live_expected);
            return false;
        }
    }

    /* Discard pages 88..111 (24 pages = 96 KiB -> state "free") */
    zram_range_t discard_rng = {
        .offset = 88ULL * ZRAM_PAGE_SIZE,
        .length = 24ULL * ZRAM_PAGE_SIZE
    };
    if (devctl(fd, DCMD_ZRAM_DISCARD, &discard_rng,
               sizeof(discard_rng), NULL) != EOK) {
        free(snap_expected);
        free(live_expected);
        return false;
    }
    memset(snap_expected[88], 0, 24U * ZRAM_PAGE_SIZE);

    /* Allow cold pages (>=80ms) to be compacted by --bg-zstd worker thread */
    zram_stats_t zst;
    memset(&zst, 0, sizeof(zst));
    for (int wait_step = 0; wait_step < 14; ++wait_step) {
        sleep_ms(30U);
        (void)devctl(fd, DCMD_ZRAM_GET_STATS, &zst, sizeof(zst), NULL);
        if (zst.pages_zstd >= 200ULL) {
            break;
        }
    }
    /* Fallback if dev-zram was started without --bg-zstd */
    if (zst.pages_zstd == 0ULL) {
        uint32_t manual_comp = 0U;
        (void)devctl(fd, DCMD_ZRAM_COMPACT, &manual_comp, sizeof(manual_comp), NULL);
    }

    /* Refresh pages 40..87 at QNX RT Priority 25 so they remain hot LZ4 slots */
    struct sched_param orig_sp;
    int orig_pol = SCHED_OTHER;
    bool raised = false;
    if (pthread_getschedparam(pthread_self(), &orig_pol, &orig_sp) == 0 &&
        pthread_setschedprio(pthread_self(), 25) == 0) {
        raised = true;
    }
    for (uint32_t p = 40U; p < 88U; ++p) {
        generate_profile_page((p < 64U) ? 1 : 5, p + 5000U, snap_expected[p]);
        if (pwrite(fd, snap_expected[p], ZRAM_PAGE_SIZE,
                   (off_t)p * (off_t)ZRAM_PAGE_SIZE) != (ssize_t)ZRAM_PAGE_SIZE) {
            if (raised) {
                (void)pthread_setschedprio(pthread_self(), orig_sp.sched_priority);
            }
            free(snap_expected);
            free(live_expected);
            return false;
        }
    }
    if (raised) {
        (void)pthread_setschedprio(pthread_self(), orig_sp.sched_priority);
    }

    memcpy(live_expected, snap_expected, (size_t)total_pages * ZRAM_PAGE_SIZE);

    /* Trigger <100 us zero-copy CoW incident snapshot! */
    zram_snap_info_t sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    if (devctl(fd, DCMD_ZRAM_SNAPSHOT, &sinfo, sizeof(sinfo), NULL) != EOK) {
        free(snap_expected);
        free(live_expected);
        return false;
    }

    /* Mutate 16 live pages (pages 40..55) AFTER snapshot -> must trigger 16 CoW faults */
    for (uint32_t p = 40U; p < 56U; ++p) {
        generate_profile_page(5, p + 9999U, live_expected[p]);
        if (pwrite(fd, live_expected[p], ZRAM_PAGE_SIZE,
                   (off_t)p * (off_t)ZRAM_PAGE_SIZE) != (ssize_t)ZRAM_PAGE_SIZE) {
            free(snap_expected);
            free(live_expected);
            return false;
        }
    }

    zram_stats_t after_st;
    memset(&after_st, 0, sizeof(after_st));
    (void)devctl(fd, DCMD_ZRAM_GET_STATS, &after_st, sizeof(after_st), NULL);

    /* Open /dev/zram0.snap and verify all 1,280 pages match PRE-mutation image */
    int snap_fd = sopen(snap_path, O_RDONLY, SH_DENYNO);
    if (snap_fd < 0) {
        fprintf(stderr, "zram-bench: cannot open %s: %s\n",
                snap_path, strerror(errno));
        free(snap_expected);
        free(live_expected);
        return false;
    }

    bool snap_ok = (sinfo.snapshot_latency_us < 100ULL) &&
                   (after_st.snapshot_active == 1ULL) &&
                   (after_st.snapshot_cow_faults >= 16ULL) &&
                   (after_st.pages_zstd > 0ULL) &&
                   (after_st.bg_compactions > 0ULL);

    uint8_t rbuf[ZRAM_PAGE_SIZE];
    for (uint32_t p = 0; snap_ok && p < total_pages; ++p) {
        off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;
        if (pread(snap_fd, rbuf, ZRAM_PAGE_SIZE, off) != (ssize_t)ZRAM_PAGE_SIZE ||
            crc32_compute(rbuf, ZRAM_PAGE_SIZE) !=
            crc32_compute(snap_expected[p], ZRAM_PAGE_SIZE)) {
            snap_ok = false;
            break;
        }
        if (pread(fd, rbuf, ZRAM_PAGE_SIZE, off) != (ssize_t)ZRAM_PAGE_SIZE ||
            crc32_compute(rbuf, ZRAM_PAGE_SIZE) !=
            crc32_compute(live_expected[p], ZRAM_PAGE_SIZE)) {
            snap_ok = false;
            break;
        }
    }
    (void)close(snap_fd);

    printf("[%-4s] Zstd compaction + CoW Snapshot check "
           "(pages_zstd=%" PRIu64 ", bg_compactions=%" PRIu64
           ", snap_lat=%" PRIu64 " us, cow_faults=%" PRIu64 ")\n",
           snap_ok ? "PASS" : "FAIL",
           after_st.pages_zstd,
           after_st.bg_compactions,
           sinfo.snapshot_latency_us,
           after_st.snapshot_cow_faults);

    *out_snap_verified = snap_ok;
    free(snap_expected);
    free(live_expected);
    return snap_ok;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [--device /dev/zram0] [--json /tmp/zram_bench_report.json]\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *dev_path = ZRAM_DEFAULT_DEVICE_PATH;
    const char *json_path = NULL;

    static const struct option long_opts[] = {
        { "device", required_argument, NULL, 'd' },
        { "json",   required_argument, NULL, 'j' },
        { "help",   no_argument,       NULL, 'h' },
        { NULL,     0,                 NULL,  0  }
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "d:j:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'd':
            dev_path = optarg;
            break;
        case 'j':
            json_path = optarg;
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

    char snap_path[272];
    (void)snprintf(snap_path, sizeof(snap_path), "%s.snap", dev_path);

    int fd = sopen(dev_path, O_RDWR, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zram-bench: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    (void)uname(&uts);

    zram_stats_t init_st;
    memset(&init_st, 0, sizeof(init_st));
    if (devctl(fd, DCMD_ZRAM_GET_STATS, &init_st, sizeof(init_st), NULL) != EOK) {
        fprintf(stderr, "zram-bench: DCMD_ZRAM_GET_STATS failed on %s\n", dev_path);
        (void)close(fd);
        return EXIT_FAILURE;
    }

    printf("=== dev-zram v2 QNX 8.0 Benchmark, Dual-Tier Zstd & CoW Snapshot Suite ===\n");
    printf("Target: %s %s %s (%s) | Device: %s (disksize=%" PRIu64 " B, mem_limit=%" PRIu64 " B)\n",
           uts.sysname, uts.release, uts.version, uts.machine,
           dev_path, init_st.disksize_bytes, init_st.mem_limit_bytes);

    bool ok_loopback   = verify_loopback_io_primitives(fd);
    bool ok_memlimit   = verify_mem_limit_enospc(fd, init_st.mem_limit_bytes);
    bool ok_rmw        = verify_unaligned_rmw(fd);
    bool ok_concurrent = verify_concurrent_stress(fd);

    static const struct {
        int         id;
        const char *name;
        const char *label;
    } prof_defs[NUM_PROFILES] = {
        { 0, "zero_bss",       "Zero-Initialized BSS & Shared Memory" },
        { 1, "can_telemetry",  "Automotive CAN-FD Sensor Telemetry"   },
        { 2, "qnx_slog2",      "QNX slog2 Structured System Logs"     },
        { 3, "elf_binary",     "Embedded ELF64 Code & RODATA"         },
        { 4, "random_entropy", "High-Entropy Encrypted / RNG Stream"  },
        { 5, "robot_episode",  "Physical AI 500Hz Episode"            }
    };

    profile_result_t profiles[NUM_PROFILES];
    bool ok_profiles = true;
    for (size_t i = 0; i < NUM_PROFILES; ++i) {
        if (!run_profile_benchmark(fd, prof_defs[i].id,
                                   prof_defs[i].name, prof_defs[i].label,
                                   &profiles[i])) {
            ok_profiles = false;
        }
    }

    bool snapshot_verified = false;
    bool ok_composite = populate_composite_zstd_and_verify_snapshot(
        fd, snap_path, &snapshot_verified);

    bool all_passed = ok_loopback && ok_memlimit && ok_rmw &&
                      ok_concurrent && ok_profiles && ok_composite;

    zram_stats_t final_st;
    memset(&final_st, 0, sizeof(final_st));
    (void)devctl(fd, DCMD_ZRAM_GET_STATS, &final_st, sizeof(final_st), NULL);

    zram_pagemap_req_t pmap;
    memset(&pmap, 0, sizeof(pmap));
    pmap.start_page = 0U;
    pmap.count = ZRAM_PAGEMAP_MAX_ENTRIES;
    (void)devctl(fd, DCMD_ZRAM_GET_PAGEMAP, &pmap, sizeof(pmap), NULL);

    (void)close(fd);

    double comp_ratio = 1.0;
    double ram_saved_pct = 0.0;
    if (final_st.orig_data_bytes > 0ULL) {
        if (final_st.compr_data_bytes > 0ULL) {
            comp_ratio = (double)final_st.orig_data_bytes
                       / (double)final_st.compr_data_bytes;
        } else {
            comp_ratio = (double)ZRAM_PAGE_SIZE;
        }
        if (final_st.mem_used_total < final_st.orig_data_bytes) {
            ram_saved_pct = 100.0
                * (double)(final_st.orig_data_bytes - final_st.mem_used_total)
                / (double)final_st.orig_data_bytes;
        }
    }

    printf("=== Summary: integrity=%s ratio=%.2fx ram_saved=%.2f%% "
           "(orig=%" PRIu64 " B -> compr=%" PRIu64 " B, zstd_pages=%" PRIu64
           ", snap_lat=%" PRIu64 " us) ===\n",
           all_passed ? "PASSED" : "FAILED",
           comp_ratio, ram_saved_pct,
           final_st.orig_data_bytes,
           final_st.compr_data_bytes,
           final_st.pages_zstd,
           final_st.snapshot_latency_us);

    if (json_path != NULL) {
        FILE *fp = fopen(json_path, "w");
        if (fp == NULL) {
            fprintf(stderr, "zram-bench: cannot write JSON report %s: %s\n",
                    json_path, strerror(errno));
            return EXIT_FAILURE;
        }

        fprintf(fp, "{\n");
        fprintf(fp, "  \"schema_version\": \"%s\",\n", ZRAM_PROTOCOL_VERSION);

        fprintf(fp, "  \"target\": {\n");
        fprintf(fp, "    \"sysname\": ");         json_escape_print(fp, uts.sysname); fprintf(fp, ",\n");
        fprintf(fp, "    \"release\": ");         json_escape_print(fp, uts.release); fprintf(fp, ",\n");
        fprintf(fp, "    \"version\": ");         json_escape_print(fp, uts.version); fprintf(fp, ",\n");
        fprintf(fp, "    \"machine\": ");         json_escape_print(fp, uts.machine); fprintf(fp, ",\n");
        fprintf(fp, "    \"device\": ");          json_escape_print(fp, dev_path);    fprintf(fp, ",\n");
        fprintf(fp, "    \"snapshot_device\": "); json_escape_print(fp, snap_path);   fprintf(fp, "\n");
        fprintf(fp, "  },\n");

        fprintf(fp, "  \"summary\": {\n"
                    "    \"disksize_bytes\": %" PRIu64 ",\n"
                    "    \"mem_limit_bytes\": %" PRIu64 ",\n"
                    "    \"orig_data_bytes\": %" PRIu64 ",\n"
                    "    \"compr_data_bytes\": %" PRIu64 ",\n"
                    "    \"mem_used_total\": %" PRIu64 ",\n"
                    "    \"compression_ratio\": %.2f,\n"
                    "    \"ram_saved_pct\": %.2f,\n"
                    "    \"pages_total\": %" PRIu64 ",\n"
                    "    \"pages_used\": %" PRIu64 ",\n"
                    "    \"pages_zero\": %" PRIu64 ",\n"
                    "    \"pages_compressed\": %" PRIu64 ",\n"
                    "    \"pages_zstd\": %" PRIu64 ",\n"
                    "    \"pages_raw\": %" PRIu64 ",\n"
                    "    \"read_ops\": %" PRIu64 ",\n"
                    "    \"write_ops\": %" PRIu64 ",\n"
                    "    \"rt_fastpath_writes\": %" PRIu64 ",\n"
                    "    \"std_writes\": %" PRIu64 ",\n"
                    "    \"bg_compactions\": %" PRIu64 ",\n"
                    "    \"snapshot_active\": %s,\n"
                    "    \"snapshot_latency_us\": %" PRIu64 ",\n"
                    "    \"snapshot_cow_faults\": %" PRIu64 ",\n"
                    "    \"snapshot_verified\": %s,\n"
                    "    \"integrity_checks_passed\": %s\n"
                    "  },\n",
                final_st.disksize_bytes,
                final_st.mem_limit_bytes,
                final_st.orig_data_bytes,
                final_st.compr_data_bytes,
                final_st.mem_used_total,
                comp_ratio,
                ram_saved_pct,
                final_st.pages_total,
                final_st.pages_used,
                final_st.pages_zero,
                final_st.pages_compressed,
                final_st.pages_zstd,
                final_st.pages_raw,
                final_st.read_ops,
                final_st.write_ops,
                final_st.rt_fastpath_writes,
                final_st.std_writes,
                final_st.bg_compactions,
                (final_st.snapshot_active != 0ULL) ? "true" : "false",
                final_st.snapshot_latency_us,
                final_st.snapshot_cow_faults,
                snapshot_verified ? "true" : "false",
                all_passed ? "true" : "false");

        fprintf(fp, "  \"profiles\": [\n");
        for (size_t i = 0; i < NUM_PROFILES; ++i) {
            const profile_result_t *pr = &profiles[i];
            fprintf(fp, "    {\n");
            fprintf(fp, "      \"name\": ");  json_escape_print(fp, pr->name);  fprintf(fp, ",\n");
            fprintf(fp, "      \"label\": "); json_escape_print(fp, pr->label); fprintf(fp, ",\n");
            fprintf(fp, "      \"input_bytes\": %" PRIu64 ",\n"
                        "      \"stored_bytes\": %" PRIu64 ",\n"
                        "      \"ratio\": %.2f,\n"
                        "      \"write_mbps\": %.2f,\n"
                        "      \"read_mbps\": %.2f,\n"
                        "      \"p50_write_us\": %.2f,\n"
                        "      \"p99_write_us\": %.2f,\n"
                        "      \"p50_read_us\": %.2f,\n"
                        "      \"p99_read_us\": %.2f,\n"
                        "      \"verified\": %s\n"
                        "    }%s\n",
                    pr->input_bytes,
                    pr->stored_bytes,
                    pr->ratio,
                    pr->write_mbps,
                    pr->read_mbps,
                    pr->p50_write_us,
                    pr->p99_write_us,
                    pr->p50_read_us,
                    pr->p99_read_us,
                    pr->verified ? "true" : "false",
                    (i + 1U < NUM_PROFILES) ? "," : "");
        }
        fprintf(fp, "  ],\n");

        fprintf(fp, "  \"page_map_sample\": [\n");
        for (uint32_t i = 0; i < pmap.count; ++i) {
            const zram_page_info_t *pi = &pmap.entries[i];
            fprintf(fp, "    { \"page_index\": %" PRIu32
                        ", \"state\": \"%s\", \"compressed_bytes\": %" PRIu16 " }%s\n",
                    pi->page_index,
                    zram_page_state_name(pi->state),
                    pi->compressed_bytes,
                    (i + 1U < pmap.count) ? "," : "");
        }
        fprintf(fp, "  ]\n");
        fprintf(fp, "}\n");
        (void)fclose(fp);
        printf("Wrote JSON benchmark report -> %s\n", json_path);
    }

    return all_passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
