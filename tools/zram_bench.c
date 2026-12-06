/*
 * tools/zram_bench.c - QNX OS 8.0 Target Benchmark & Byte-Exact Integrity Suite v2
 * for dev-zram (/dev/zram0 + /dev/zram0.snap + /dev/zram0.stats).
 *
 * Modes:
 *  1. Default Synthetic Unit & Stress Mode:
 *     zram-bench --device /dev/zram0 --json /tmp/zram_bench_report.json
 *     Exercises 512B/128KiB loopback I/O, ENOSPC mem_limit, unaligned RMW,
 *     4-thread concurrent stress, 6 synthetic profiles, Zstd compaction, and
 *     <100 us CoW snapshots.
 *
 *  2. Real-Data Corpus Benchmark Mode (--files <dir>):
 *     zram-bench --device /dev/zram0 --files /tmp/real_bench_data \
 *                --json /tmp/real_data_report.json
 *     Reads <dir>/manifest.tsv (or scans <dir>), writes each real file into
 *     /dev/zram0 in 4 KiB blocks, verifies IEEE CRC32 on both LZ4 and Zstd
 *     tiers, and emits exact ratios both WITH and WITHOUT zero pages per file,
 *     per category, and overall.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "tools/zram_bench.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include "zram_protocol.h"

#include <ctype.h>
#include <devctl.h>
#include <dirent.h>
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
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define PROFILE_PAGES        256U
#define PROFILE_BYTES        ((size_t)PROFILE_PAGES * ZRAM_PAGE_SIZE)
#define NUM_PROFILES         6U
#define CONCURRENT_THREADS   4U
#define PAGES_PER_THREAD     128U
#define OPS_PER_THREAD       512U
#define MAX_BENCH_FILES      128U
#define MAX_CATEGORIES       32U
#define ENV_LABEL_QNX_QEMU   "Measured on QNX 8.0 QEMU + KVM"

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

typedef struct real_file_entry {
    char     relpath[256];
    char     name[128];
    char     category[64];
    char     data_source[128];
    char     license[96];
    char     description[256];
    uint64_t orig_bytes;
    uint64_t non_zero_bytes;
    uint64_t pages_total;
    uint64_t zero_pages;
    uint64_t non_zero_pages;
    uint64_t pages_compressed;
    uint64_t pages_zstd;
    uint64_t pages_raw;
    uint64_t lz4_stored_bytes;
    uint64_t zstd_stored_bytes;
    double   lz4_ratio_with_zeros;
    double   lz4_ratio_without_zeros;
    double   zstd_ratio_with_zeros;
    double   zstd_ratio_without_zeros;
    double   write_mbps;
    double   read_mbps;
    double   p50_write_us;
    double   p99_write_us;
    double   p50_read_us;
    double   p99_read_us;
    uint32_t crc32;
    bool     verified;
} real_file_entry_t;

typedef struct category_agg {
    char     category[64];
    uint32_t files_count;
    uint64_t orig_bytes;
    uint64_t non_zero_bytes;
    uint64_t zero_pages;
    uint64_t non_zero_pages;
    uint64_t lz4_stored_bytes;
    uint64_t zstd_stored_bytes;
} category_agg_t;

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
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cps > 0ULL) {
        uint64_t cyc = ClockCycles();
        return (uint64_t)(((__uint128_t)cyc * 1000000000ULL) / (__uint128_t)cps);
    }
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

static double safe_ratio_with_zeros(uint64_t orig_bytes, uint64_t stored_bytes)
{
    if (orig_bytes == 0ULL) {
        return 1.0;
    }
    if (stored_bytes == 0ULL) {
        return (double)ZRAM_PAGE_SIZE;
    }
    return (double)orig_bytes / (double)stored_bytes;
}

static double safe_ratio_without_zeros(uint64_t non_zero_bytes, uint64_t stored_bytes)
{
    if (non_zero_bytes == 0ULL) {
        return 1.0;
    }
    if (stored_bytes == 0ULL) {
        return (double)ZRAM_PAGE_SIZE;
    }
    return (double)non_zero_bytes / (double)stored_bytes;
}

static bool chunk_is_all_zero(const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (p[i] != 0U) {
            return false;
        }
    }
    return true;
}

/* Generate deterministic synthetic 4 KiB page for unit & stress testing */
static void generate_profile_page(int profile_id, uint32_t page_idx,
                                  uint8_t out[ZRAM_PAGE_SIZE])
{
    switch (profile_id) {
    case 0:
        memset(out, 0, ZRAM_PAGE_SIZE);
        break;

    case 1: {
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

    case 2: {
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

    case 3: {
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

    case 5: {
        memset(out, 0, ZRAM_PAGE_SIZE);
        for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += 256U) {
            uint8_t *rec = out + off;
            uint32_t step = page_idx * 16U + (uint32_t)(off / 256U);
            uint32_t magic = 0x514E5841U;
            uint64_t t_us = (uint64_t)step * 2000ULL;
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

    default: {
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

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (cap == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    (void)snprintf(dst, cap, "%s", src);
}

static void trim_crlf(char *s)
{
    size_t n = strlen(s);
    while (n > 0U && (s[n - 1U] == '\n' || s[n - 1U] == '\r')) {
        s[--n] = '\0';
    }
}

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return (slash != NULL) ? (slash + 1) : path;
}

static void infer_category_from_name(const char *fname, char *cat, size_t cap)
{
    if (strstr(fname, "slog") != NULL || strstr(fname, "log") != NULL) {
        copy_str(cat, cap, "qnx_system_logs");
    } else if (strstr(fname, ".kev") != NULL || strstr(fname, "trace") != NULL) {
        copy_str(cat, cap, "qnx_kernel_traces");
    } else if (strstr(fname, "core") != NULL || strstr(fname, "elf") != NULL ||
               strstr(fname, "bin") != NULL) {
        copy_str(cat, cap, "qnx_binaries_coredumps");
    } else if (strstr(fname, "can") != NULL || strstr(fname, "comma") != NULL) {
        copy_str(cat, cap, "automotive_can");
    } else if (strstr(fname, "lerobot") != NULL) {
        copy_str(cat, cap, "robotics_lerobot");
    } else if (strstr(fname, "sim") != NULL || strstr(fname, "episode") != NULL) {
        copy_str(cat, cap, "simulated_episode");
    } else if (strstr(fname, ".png") != NULL || strstr(fname, ".jpg") != NULL ||
               strstr(fname, "media") != NULL) {
        copy_str(cat, cap, "control_media");
    } else {
        copy_str(cat, cap, "other_real_data");
    }
}

static size_t load_corpus_entries(const char *dir_path,
                                  real_file_entry_t *entries,
                                  size_t max_entries)
{
    char manifest_path[512];
    (void)snprintf(manifest_path, sizeof(manifest_path),
                   "%s/manifest.tsv", dir_path);

    size_t count = 0U;
    FILE *mfp = fopen(manifest_path, "r");
    if (mfp != NULL) {
        char line[1024];
        while (count < max_entries && fgets(line, sizeof(line), mfp) != NULL) {
            trim_crlf(line);
            char *p = line;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p == '\0' || *p == '#') {
                continue;
            }

            char *cols[5] = { NULL, NULL, NULL, NULL, NULL };
            int ncol = 0;
            char *tok = p;
            while (ncol < 5 && tok != NULL) {
                char *tab = strchr(tok, '\t');
                if (tab != NULL) {
                    *tab = '\0';
                    cols[ncol++] = tok;
                    tok = tab + 1;
                } else {
                    cols[ncol++] = tok;
                    tok = NULL;
                }
            }

            if (ncol >= 1 &&
                (strcmp(cols[0], "relpath") == 0 ||
                 strcmp(cols[0], "file") == 0 ||
                 strcmp(cols[0], "path") == 0)) {
                continue;
            }

            real_file_entry_t *e = &entries[count];
            memset(e, 0, sizeof(*e));
            copy_str(e->relpath, sizeof(e->relpath), cols[0]);
            copy_str(e->name, sizeof(e->name), basename_of(cols[0]));
            if (ncol >= 2 && cols[1][0] != '\0') {
                copy_str(e->category, sizeof(e->category), cols[1]);
            } else {
                infer_category_from_name(e->name, e->category, sizeof(e->category));
            }
            copy_str(e->data_source, sizeof(e->data_source),
                     (ncol >= 3 && cols[2][0] != '\0') ? cols[2] : "real_capture");
            copy_str(e->license, sizeof(e->license),
                     (ncol >= 4 && cols[3][0] != '\0') ? cols[3] : "See dataset_attributions.json");
            copy_str(e->description, sizeof(e->description),
                     (ncol >= 5 && cols[4][0] != '\0') ? cols[4] : e->name);
            count++;
        }
        (void)fclose(mfp);
        return count;
    }

    DIR *dp = opendir(dir_path);
    if (dp == NULL) {
        return 0U;
    }
    struct dirent *de = NULL;
    while (count < max_entries && (de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.' || strcmp(de->d_name, "manifest.tsv") == 0) {
            continue;
        }
        char full[512];
        (void)snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            continue;
        }
        real_file_entry_t *e = &entries[count];
        memset(e, 0, sizeof(*e));
        copy_str(e->relpath, sizeof(e->relpath), de->d_name);
        copy_str(e->name, sizeof(e->name), de->d_name);
        infer_category_from_name(e->name, e->category, sizeof(e->category));
        copy_str(e->data_source, sizeof(e->data_source), "directory_scan");
        copy_str(e->license, sizeof(e->license), "Local QNX / Verified Dataset");
        copy_str(e->description, sizeof(e->description), e->name);
        count++;
    }
    (void)closedir(dp);
    return count;
}

static bool bench_single_real_file(int zram_fd, uint64_t disksize_bytes,
                                   const char *dir_path, real_file_entry_t *e)
{
    char full_path[640];
    if (e->relpath[0] == '/') {
        copy_str(full_path, sizeof(full_path), e->relpath);
    } else {
        (void)snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, e->relpath);
    }

    int ffd = open(full_path, O_RDONLY);
    if (ffd < 0) {
        fprintf(stderr, "zram-bench: cannot open corpus file %s: %s\n",
                full_path, strerror(errno));
        return false;
    }

    struct stat fst;
    if (fstat(ffd, &fst) != 0 || fst.st_size <= 0) {
        fprintf(stderr, "zram-bench: empty or invalid file %s\n", full_path);
        (void)close(ffd);
        return false;
    }

    size_t orig_len = (size_t)fst.st_size;
    if ((uint64_t)orig_len > disksize_bytes) {
        orig_len = (size_t)disksize_bytes;
    }

    uint8_t *file_buf = malloc(orig_len);
    uint8_t *read_buf = malloc(orig_len);
    size_t num_chunks = (orig_len + ZRAM_PAGE_SIZE - 1U) / ZRAM_PAGE_SIZE;
    double *w_lat = calloc(num_chunks, sizeof(double));
    double *r_lat = calloc(num_chunks, sizeof(double));

    if (file_buf == NULL || read_buf == NULL || w_lat == NULL || r_lat == NULL) {
        (void)close(ffd);
        free(file_buf);
        free(read_buf);
        free(w_lat);
        free(r_lat);
        return false;
    }

    size_t got_total = 0U;
    while (got_total < orig_len) {
        ssize_t r = read(ffd, file_buf + got_total, orig_len - got_total);
        if (r <= 0) {
            break;
        }
        got_total += (size_t)r;
    }
    (void)close(ffd);

    if (got_total == 0U) {
        free(file_buf);
        free(read_buf);
        free(w_lat);
        free(r_lat);
        return false;
    }
    orig_len = got_total;
    num_chunks = (orig_len + ZRAM_PAGE_SIZE - 1U) / ZRAM_PAGE_SIZE;

    e->orig_bytes = (uint64_t)orig_len;
    e->pages_total = (uint64_t)num_chunks;
    e->crc32 = crc32_compute(file_buf, orig_len);

    uint64_t zero_pages = 0ULL;
    uint64_t zero_bytes = 0ULL;
    for (size_t c = 0U; c < num_chunks; ++c) {
        size_t off = c * ZRAM_PAGE_SIZE;
        size_t clen = (orig_len - off < ZRAM_PAGE_SIZE)
                    ? (orig_len - off) : ZRAM_PAGE_SIZE;
        if (chunk_is_all_zero(file_buf + off, clen)) {
            zero_pages++;
            zero_bytes += (uint64_t)clen;
        }
    }
    e->zero_pages = zero_pages;
    e->non_zero_pages = (uint64_t)num_chunks - zero_pages;
    e->non_zero_bytes = (uint64_t)orig_len - zero_bytes;

    if (devctl(zram_fd, DCMD_ZRAM_RESET, NULL, 0, NULL) != EOK) {
        free(file_buf);
        free(read_buf);
        free(w_lat);
        free(r_lat);
        return false;
    }

    /* 1. Write file in 4 KiB blocks -> measure pure LZ4 tier */
    uint64_t w_start = monotonic_ns();
    for (size_t c = 0U; c < num_chunks; ++c) {
        size_t off = c * ZRAM_PAGE_SIZE;
        size_t clen = (orig_len - off < ZRAM_PAGE_SIZE)
                    ? (orig_len - off) : ZRAM_PAGE_SIZE;
        uint64_t t0 = monotonic_ns();
        ssize_t wr = pwrite(zram_fd, file_buf + off, clen, (off_t)off);
        uint64_t t1 = monotonic_ns();
        if (wr != (ssize_t)clen) {
            fprintf(stderr, "zram-bench: pwrite failed on %s at off=%zu: %s\n",
                    e->relpath, off, strerror(errno));
            free(file_buf);
            free(read_buf);
            free(w_lat);
            free(r_lat);
            return false;
        }
        w_lat[c] = (double)(t1 - t0) / 1000.0;
    }
    uint64_t w_total_ns = monotonic_ns() - w_start;

    zram_stats_t lz4_st;
    memset(&lz4_st, 0, sizeof(lz4_st));
    if (devctl(zram_fd, DCMD_ZRAM_GET_STATS, &lz4_st, sizeof(lz4_st), NULL) != EOK) {
        free(file_buf);
        free(read_buf);
        free(w_lat);
        free(r_lat);
        return false;
    }

    e->lz4_stored_bytes = lz4_st.compr_data_bytes;
    e->pages_compressed = lz4_st.pages_compressed;
    e->pages_raw        = lz4_st.pages_raw;

    /* 2. Read back full file in 4 KiB blocks & verify IEEE CRC32 */
    uint64_t r_start = monotonic_ns();
    for (size_t c = 0U; c < num_chunks; ++c) {
        size_t off = c * ZRAM_PAGE_SIZE;
        size_t clen = (orig_len - off < ZRAM_PAGE_SIZE)
                    ? (orig_len - off) : ZRAM_PAGE_SIZE;
        uint64_t t0 = monotonic_ns();
        ssize_t rd = pread(zram_fd, read_buf + off, clen, (off_t)off);
        uint64_t t1 = monotonic_ns();
        if (rd != (ssize_t)clen) {
            free(file_buf);
            free(read_buf);
            free(w_lat);
            free(r_lat);
            return false;
        }
        r_lat[c] = (double)(t1 - t0) / 1000.0;
    }
    uint64_t r_total_ns = monotonic_ns() - r_start;

    bool lz4_ok = (crc32_compute(read_buf, orig_len) == e->crc32) &&
                  (memcmp(file_buf, read_buf, orig_len) == 0);

    /* 3. Compact eligible LZ4 pages to Zstd tier & verify CRC32 again */
    uint32_t compacted = 0U;
    (void)devctl(zram_fd, DCMD_ZRAM_COMPACT, &compacted, sizeof(compacted), NULL);

    zram_stats_t zstd_st;
    memset(&zstd_st, 0, sizeof(zstd_st));
    (void)devctl(zram_fd, DCMD_ZRAM_GET_STATS, &zstd_st, sizeof(zstd_st), NULL);
    e->zstd_stored_bytes = zstd_st.compr_data_bytes;
    e->pages_zstd        = zstd_st.pages_zstd;

    memset(read_buf, 0, orig_len);
    bool zstd_ok = true;
    for (size_t c = 0U; c < num_chunks; ++c) {
        size_t off = c * ZRAM_PAGE_SIZE;
        size_t clen = (orig_len - off < ZRAM_PAGE_SIZE)
                    ? (orig_len - off) : ZRAM_PAGE_SIZE;
        if (pread(zram_fd, read_buf + off, clen, (off_t)off) != (ssize_t)clen) {
            zstd_ok = false;
            break;
        }
    }
    zstd_ok = zstd_ok && (crc32_compute(read_buf, orig_len) == e->crc32);
    e->verified = lz4_ok && zstd_ok;

    e->lz4_ratio_with_zeros     = safe_ratio_with_zeros(e->orig_bytes, e->lz4_stored_bytes);
    e->lz4_ratio_without_zeros  = safe_ratio_without_zeros(e->non_zero_bytes, e->lz4_stored_bytes);
    e->zstd_ratio_with_zeros    = safe_ratio_with_zeros(e->orig_bytes, e->zstd_stored_bytes);
    e->zstd_ratio_without_zeros = safe_ratio_without_zeros(e->non_zero_bytes, e->zstd_stored_bytes);

    qsort(w_lat, num_chunks, sizeof(double), cmp_double);
    qsort(r_lat, num_chunks, sizeof(double), cmp_double);

    double mb = (double)orig_len / (1024.0 * 1024.0);
    e->write_mbps   = (w_total_ns > 0ULL) ? (mb / ((double)w_total_ns / 1e9)) : 0.0;
    e->read_mbps    = (r_total_ns > 0ULL) ? (mb / ((double)r_total_ns / 1e9)) : 0.0;
    e->p50_write_us = percentile_sorted(w_lat, num_chunks, 50.0);
    e->p99_write_us = percentile_sorted(w_lat, num_chunks, 99.0);
    e->p50_read_us  = percentile_sorted(r_lat, num_chunks, 50.0);
    e->p99_read_us  = percentile_sorted(r_lat, num_chunks, 99.0);

    printf("[%-4s] %-28s cat=%-22s orig=%8" PRIu64 "B zero_pg=%4" PRIu64
           " lz4=%.2fx (no0=%.2fx) zstd=%.2fx (no0=%.2fx)\n",
           e->verified ? "PASS" : "FAIL",
           e->name, e->category, e->orig_bytes, e->zero_pages,
           e->lz4_ratio_with_zeros, e->lz4_ratio_without_zeros,
           e->zstd_ratio_with_zeros, e->zstd_ratio_without_zeros);

    free(file_buf);
    free(read_buf);
    free(w_lat);
    free(r_lat);
    return e->verified;
}

static int run_real_files_mode(int fd, const char *dev_path,
                               const struct utsname *uts,
                               uint64_t disksize_bytes,
                               const char *files_dir,
                               const char *json_path)
{
    real_file_entry_t *entries = calloc(MAX_BENCH_FILES, sizeof(*entries));
    if (entries == NULL) {
        return EXIT_FAILURE;
    }

    size_t nfiles = load_corpus_entries(files_dir, entries, MAX_BENCH_FILES);
    if (nfiles == 0U) {
        fprintf(stderr, "zram-bench: no corpus files found in %s\n", files_dir);
        free(entries);
        return EXIT_FAILURE;
    }

    printf("=== dev-zram Real-Data Corpus Benchmark (%s) ===\n", ENV_LABEL_QNX_QEMU);
    printf("Target: %s %s %s (%s) | Device: %s | Files: %zu\n",
           uts->sysname, uts->release, uts->version, uts->machine,
           dev_path, nfiles);

    bool all_ok = true;
    uint64_t total_orig = 0ULL;
    uint64_t total_non_zero_bytes = 0ULL;
    uint64_t total_zero_pages = 0ULL;
    uint64_t total_non_zero_pages = 0ULL;
    uint64_t total_lz4 = 0ULL;
    uint64_t total_zstd = 0ULL;

    category_agg_t cats[MAX_CATEGORIES];
    size_t ncats = 0U;
    memset(cats, 0, sizeof(cats));

    for (size_t i = 0U; i < nfiles; ++i) {
        if (!bench_single_real_file(fd, disksize_bytes, files_dir, &entries[i])) {
            all_ok = false;
        }
        total_orig           += entries[i].orig_bytes;
        total_non_zero_bytes += entries[i].non_zero_bytes;
        total_zero_pages     += entries[i].zero_pages;
        total_non_zero_pages += entries[i].non_zero_pages;
        total_lz4            += entries[i].lz4_stored_bytes;
        total_zstd           += entries[i].zstd_stored_bytes;

        size_t ci = 0U;
        while (ci < ncats && strcmp(cats[ci].category, entries[i].category) != 0) {
            ci++;
        }
        if (ci == ncats && ncats < MAX_CATEGORIES) {
            copy_str(cats[ncats].category, sizeof(cats[ncats].category),
                     entries[i].category);
            ncats++;
        }
        if (ci < ncats) {
            cats[ci].files_count++;
            cats[ci].orig_bytes       += entries[i].orig_bytes;
            cats[ci].non_zero_bytes   += entries[i].non_zero_bytes;
            cats[ci].zero_pages       += entries[i].zero_pages;
            cats[ci].non_zero_pages   += entries[i].non_zero_pages;
            cats[ci].lz4_stored_bytes += entries[i].lz4_stored_bytes;
            cats[ci].zstd_stored_bytes += entries[i].zstd_stored_bytes;
        }
    }

    double ov_lz4_with0  = safe_ratio_with_zeros(total_orig, total_lz4);
    double ov_lz4_no0    = safe_ratio_without_zeros(total_non_zero_bytes, total_lz4);
    double ov_zstd_with0 = safe_ratio_with_zeros(total_orig, total_zstd);
    double ov_zstd_no0   = safe_ratio_without_zeros(total_non_zero_bytes, total_zstd);

    zram_stats_t ov_st;
    memset(&ov_st, 0, sizeof(ov_st));
    (void)devctl(fd, DCMD_ZRAM_GET_STATS, &ov_st, sizeof(ov_st), NULL);
    all_ok = all_ok && (ov_st.runtime_malloc_calls == 0ULL) &&
             (ov_st.slab_used_bytes <= ov_st.slab_arena_bytes);

    printf("=== Overall (%zu files, %" PRIu64 " B): LZ4=%.2fx (without_zeros=%.2fx) "
           "| Zstd=%.2fx (without_zeros=%.2fx) | CRC32=%s ===\n",
           nfiles, total_orig, ov_lz4_with0, ov_lz4_no0,
           ov_zstd_with0, ov_zstd_no0, all_ok ? "PASSED" : "FAILED");

    if (json_path != NULL) {
        FILE *fp = fopen(json_path, "w");
        if (fp == NULL) {
            fprintf(stderr, "zram-bench: cannot write %s: %s\n",
                    json_path, strerror(errno));
            free(entries);
            return EXIT_FAILURE;
        }

        fprintf(fp, "{\n");
        fprintf(fp, "  \"schema_version\": \"%s\",\n", ZRAM_PROTOCOL_VERSION);
        fprintf(fp, "  \"environment_label\": \"%s\",\n", ENV_LABEL_QNX_QEMU);

        fprintf(fp, "  \"target\": {\n");
        fprintf(fp, "    \"sysname\": "); json_escape_print(fp, uts->sysname); fprintf(fp, ",\n");
        fprintf(fp, "    \"release\": "); json_escape_print(fp, uts->release); fprintf(fp, ",\n");
        fprintf(fp, "    \"version\": "); json_escape_print(fp, uts->version); fprintf(fp, ",\n");
        fprintf(fp, "    \"machine\": "); json_escape_print(fp, uts->machine); fprintf(fp, ",\n");
        fprintf(fp, "    \"device\": ");  json_escape_print(fp, dev_path);     fprintf(fp, "\n");
        fprintf(fp, "  },\n");

        fprintf(fp, "  \"overall\": {\n"
                    "    \"files_count\": %zu,\n"
                    "    \"total_orig_bytes\": %" PRIu64 ",\n"
                    "    \"total_non_zero_bytes\": %" PRIu64 ",\n"
                    "    \"total_zero_pages\": %" PRIu64 ",\n"
                    "    \"total_non_zero_pages\": %" PRIu64 ",\n"
                    "    \"total_lz4_bytes\": %" PRIu64 ",\n"
                    "    \"total_zstd_bytes\": %" PRIu64 ",\n"
                    "    \"lz4_ratio_with_zeros\": %.2f,\n"
                    "    \"lz4_ratio_without_zeros\": %.2f,\n"
                    "    \"zstd_ratio_with_zeros\": %.2f,\n"
                    "    \"zstd_ratio_without_zeros\": %.2f,\n"
                    "    \"slab_arena_bytes\": %" PRIu64 ",\n"
                    "    \"slab_used_bytes\": %" PRIu64 ",\n"
                    "    \"runtime_malloc_calls\": %" PRIu64 ",\n"
                    "    \"all_crc32_verified\": %s\n"
                    "  },\n",
                nfiles,
                total_orig,
                total_non_zero_bytes,
                total_zero_pages,
                total_non_zero_pages,
                total_lz4,
                total_zstd,
                ov_lz4_with0,
                ov_lz4_no0,
                ov_zstd_with0,
                ov_zstd_no0,
                ov_st.slab_arena_bytes,
                ov_st.slab_used_bytes,
                ov_st.runtime_malloc_calls,
                all_ok ? "true" : "false");

        fprintf(fp, "  \"categories\": [\n");
        for (size_t c = 0U; c < ncats; ++c) {
            const category_agg_t *ca = &cats[c];
            fprintf(fp, "    {\n");
            fprintf(fp, "      \"category\": "); json_escape_print(fp, ca->category); fprintf(fp, ",\n");
            fprintf(fp, "      \"files_count\": %" PRIu32 ",\n"
                        "      \"orig_bytes\": %" PRIu64 ",\n"
                        "      \"non_zero_bytes\": %" PRIu64 ",\n"
                        "      \"zero_pages\": %" PRIu64 ",\n"
                        "      \"non_zero_pages\": %" PRIu64 ",\n"
                        "      \"lz4_stored_bytes\": %" PRIu64 ",\n"
                        "      \"zstd_stored_bytes\": %" PRIu64 ",\n"
                        "      \"lz4_ratio_with_zeros\": %.2f,\n"
                        "      \"lz4_ratio_without_zeros\": %.2f,\n"
                        "      \"zstd_ratio_with_zeros\": %.2f,\n"
                        "      \"zstd_ratio_without_zeros\": %.2f\n"
                        "    }%s\n",
                    ca->files_count,
                    ca->orig_bytes,
                    ca->non_zero_bytes,
                    ca->zero_pages,
                    ca->non_zero_pages,
                    ca->lz4_stored_bytes,
                    ca->zstd_stored_bytes,
                    safe_ratio_with_zeros(ca->orig_bytes, ca->lz4_stored_bytes),
                    safe_ratio_without_zeros(ca->non_zero_bytes, ca->lz4_stored_bytes),
                    safe_ratio_with_zeros(ca->orig_bytes, ca->zstd_stored_bytes),
                    safe_ratio_without_zeros(ca->non_zero_bytes, ca->zstd_stored_bytes),
                    (c + 1U < ncats) ? "," : "");
        }
        fprintf(fp, "  ],\n");

        fprintf(fp, "  \"files\": [\n");
        for (size_t i = 0U; i < nfiles; ++i) {
            const real_file_entry_t *e = &entries[i];
            char crc_hex[16];
            (void)snprintf(crc_hex, sizeof(crc_hex), "0x%08" PRIx32, e->crc32);

            fprintf(fp, "    {\n");
            fprintf(fp, "      \"name\": ");        json_escape_print(fp, e->name);        fprintf(fp, ",\n");
            fprintf(fp, "      \"relpath\": ");     json_escape_print(fp, e->relpath);     fprintf(fp, ",\n");
            fprintf(fp, "      \"category\": ");    json_escape_print(fp, e->category);    fprintf(fp, ",\n");
            fprintf(fp, "      \"data_source\": "); json_escape_print(fp, e->data_source); fprintf(fp, ",\n");
            fprintf(fp, "      \"license\": ");     json_escape_print(fp, e->license);     fprintf(fp, ",\n");
            fprintf(fp, "      \"description\": "); json_escape_print(fp, e->description); fprintf(fp, ",\n");
            fprintf(fp, "      \"orig_bytes\": %" PRIu64 ",\n"
                        "      \"non_zero_bytes\": %" PRIu64 ",\n"
                        "      \"pages_total\": %" PRIu64 ",\n"
                        "      \"zero_pages\": %" PRIu64 ",\n"
                        "      \"non_zero_pages\": %" PRIu64 ",\n"
                        "      \"pages_compressed\": %" PRIu64 ",\n"
                        "      \"pages_zstd\": %" PRIu64 ",\n"
                        "      \"pages_raw\": %" PRIu64 ",\n"
                        "      \"lz4_stored_bytes\": %" PRIu64 ",\n"
                        "      \"zstd_stored_bytes\": %" PRIu64 ",\n"
                        "      \"ratio_with_zeros\": %.2f,\n"
                        "      \"ratio_without_zeros\": %.2f,\n"
                        "      \"lz4_ratio_with_zeros\": %.2f,\n"
                        "      \"lz4_ratio_without_zeros\": %.2f,\n"
                        "      \"zstd_ratio_with_zeros\": %.2f,\n"
                        "      \"zstd_ratio_without_zeros\": %.2f,\n"
                        "      \"lz4_cli_4k_ratio\": null,\n"
                        "      \"write_mbps\": %.2f,\n"
                        "      \"read_mbps\": %.2f,\n"
                        "      \"p50_write_us\": %.2f,\n"
                        "      \"p99_write_us\": %.2f,\n"
                        "      \"p50_read_us\": %.2f,\n"
                        "      \"p99_read_us\": %.2f,\n"
                        "      \"crc32\": \"%s\",\n"
                        "      \"verified\": %s\n"
                        "    }%s\n",
                    e->orig_bytes,
                    e->non_zero_bytes,
                    e->pages_total,
                    e->zero_pages,
                    e->non_zero_pages,
                    e->pages_compressed,
                    e->pages_zstd,
                    e->pages_raw,
                    e->lz4_stored_bytes,
                    e->zstd_stored_bytes,
                    e->lz4_ratio_with_zeros,
                    e->lz4_ratio_without_zeros,
                    e->lz4_ratio_with_zeros,
                    e->lz4_ratio_without_zeros,
                    e->zstd_ratio_with_zeros,
                    e->zstd_ratio_without_zeros,
                    e->write_mbps,
                    e->read_mbps,
                    e->p50_write_us,
                    e->p99_write_us,
                    e->p50_read_us,
                    e->p99_read_us,
                    crc_hex,
                    e->verified ? "true" : "false",
                    (i + 1U < nfiles) ? "," : "");
        }
        fprintf(fp, "  ]\n");
        fprintf(fp, "}\n");
        (void)fclose(fp);
        printf("Wrote real-data JSON report -> %s\n", json_path);
    }

    free(entries);
    return all_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* Synthetic Unit & Stress Suite Phases */
static bool verify_loopback_io_primitives(int fd)
{
    const size_t large_len = 128U * 1024U;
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
    out->ratio = safe_ratio_with_zeros(out->input_bytes, out->stored_bytes);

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

    printf("[%-4s] synthetic %-15s stored=%7" PRIu64 " B ratio=%7.2fx "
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

static bool populate_composite_zstd_and_verify_snapshot(int fd,
                                                        const char *snap_path,
                                                        bool *out_snap_verified)
{
    *out_snap_verified = false;
    const uint32_t total_pages = 1280U;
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

    for (uint32_t p = 0; p < total_pages; ++p) {
        int prof = 1;
        if (p < 40U)        prof = 0;
        else if (p < 88U)   prof = 1;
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

    zram_stats_t zst;
    memset(&zst, 0, sizeof(zst));
    for (int wait_step = 0; wait_step < 14; ++wait_step) {
        sleep_ms(30U);
        (void)devctl(fd, DCMD_ZRAM_GET_STATS, &zst, sizeof(zst), NULL);
        if (zst.pages_zstd >= 800ULL) {
            break;
        }
    }
    if (zst.pages_zstd < 800ULL) {
        uint32_t manual_comp = 0U;
        (void)devctl(fd, DCMD_ZRAM_COMPACT, &manual_comp, sizeof(manual_comp), NULL);
    }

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

    zram_snap_info_t sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    if (devctl(fd, DCMD_ZRAM_SNAPSHOT, &sinfo, sizeof(sinfo), NULL) != EOK) {
        free(snap_expected);
        free(live_expected);
        return false;
    }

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

static void fill_raw_bench_page(const uint8_t *src_buf, size_t src_len,
                                uint32_t page_idx, bool unique_pages,
                                uint8_t out[ZRAM_PAGE_SIZE])
{
    if (src_buf != NULL && src_len > 0U) {
        size_t cursor = ((size_t)page_idx * ZRAM_PAGE_SIZE) % src_len;
        size_t filled = 0U;
        while (filled < ZRAM_PAGE_SIZE) {
            size_t avail = src_len - cursor;
            size_t take = (ZRAM_PAGE_SIZE - filled < avail)
                        ? (ZRAM_PAGE_SIZE - filled) : avail;
            memcpy(out + filled, src_buf + cursor, take);
            filled += take;
            cursor = (cursor + take) % src_len;
        }
    } else {
        generate_profile_page(2, page_idx, out);
    }

    if (unique_pages) {
        uint32_t tail = 0U;
        memcpy(&tail, out + (ZRAM_PAGE_SIZE - 4U), 4U);
        tail ^= (page_idx * 0x9E3779B9U);
        memcpy(out + (ZRAM_PAGE_SIZE - 4U), &tail, 4U);
    }
}

static uint8_t *load_source_file_bytes(const char *path, size_t *out_len)
{
    *out_len = 0U;
    if (path == NULL) {
        return NULL;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "zram-bench: cannot open --file %s: %s\n",
                path, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        fprintf(stderr, "zram-bench: invalid or empty --file %s\n", path);
        (void)close(fd);
        return NULL;
    }
    size_t cap = (size_t)st.st_size;
    if (cap > 64U * 1024U * 1024U) {
        cap = 64U * 1024U * 1024U;
    }
    uint8_t *buf = malloc(cap);
    if (buf == NULL) {
        (void)close(fd);
        return NULL;
    }
    size_t total = 0U;
    while (total < cap) {
        ssize_t r = read(fd, buf + total, cap - total);
        if (r <= 0) {
            break;
        }
        total += (size_t)r;
    }
    (void)close(fd);
    if (total == 0U) {
        free(buf);
        return NULL;
    }
    *out_len = total;
    return buf;
}

static void write_raw_throughput_json(FILE *fp,
                                      const char *target_path,
                                      const char *source_label,
                                      bool unique_pages,
                                      uint32_t limit_mb,
                                      size_t max_pages,
                                      uint64_t total_bytes,
                                      double w_mbs,
                                      double r_mbs,
                                      double p50_w,
                                      double p99_w,
                                      double p50_r,
                                      double p99_r,
                                      bool crc_ok)
{
    fprintf(fp,
            "{\n"
            "  \"schema_version\": \"%s\",\n"
            "  \"environment_label\": \"%s\",\n"
            "  \"target_path\": ",
            ZRAM_PROTOCOL_VERSION, ENV_LABEL_QNX_QEMU);
    json_escape_print(fp, target_path);
    fprintf(fp, ",\n  \"source_file\": ");
    json_escape_print(fp, source_label);
    fprintf(fp,
            ",\n"
            "  \"mode\": \"throughput\",\n"
            "  \"unique_pages\": %s,\n"
            "  \"size_mb\": %" PRIu32 ",\n"
            "  \"pages_written\": %zu,\n"
            "  \"bytes_written\": %" PRIu64 ",\n"
            "  \"bytes_read\": %" PRIu64 ",\n"
            "  \"write_mb_s\": %.2f,\n"
            "  \"read_mb_s\": %.2f,\n"
            "  \"p50_write_us\": %.2f,\n"
            "  \"p99_write_us\": %.2f,\n"
            "  \"p50_read_us\": %.2f,\n"
            "  \"p99_read_us\": %.2f,\n"
            "  \"crc32_ok\": %s\n"
            "}\n",
            unique_pages ? "true" : "false",
            limit_mb,
            max_pages,
            total_bytes,
            total_bytes,
            w_mbs,
            r_mbs,
            p50_w,
            p99_w,
            p50_r,
            p99_r,
            crc_ok ? "true" : "false");
    (void)fflush(fp);
}

static void write_raw_fill_json(FILE *fp,
                                const char *target_path,
                                const char *source_label,
                                bool unique_pages,
                                uint32_t limit_mb,
                                size_t pages_ok,
                                uint64_t logical_bytes_stored,
                                double mib_stored,
                                bool enospc_hit,
                                int stop_errno,
                                const char *stop_reason,
                                double w_mbs,
                                double p50_w,
                                double p99_w,
                                bool spot_crc_ok)
{
    fprintf(fp,
            "{\n"
            "  \"schema_version\": \"%s\",\n"
            "  \"environment_label\": \"%s\",\n"
            "  \"target_path\": ",
            ZRAM_PROTOCOL_VERSION, ENV_LABEL_QNX_QEMU);
    json_escape_print(fp, target_path);
    fprintf(fp, ",\n  \"source_file\": ");
    json_escape_print(fp, source_label);
    fprintf(fp,
            ",\n"
            "  \"mode\": \"fill_enospc\",\n"
            "  \"unique_pages\": %s,\n"
            "  \"max_mb\": %" PRIu32 ",\n"
            "  \"pages_stored\": %zu,\n"
            "  \"logical_bytes_stored\": %" PRIu64 ",\n"
            "  \"logical_mib_stored\": %.4f,\n"
            "  \"enospc_hit\": %s,\n"
            "  \"stop_errno\": %d,\n"
            "  \"stop_reason\": ",
            unique_pages ? "true" : "false",
            limit_mb,
            pages_ok,
            logical_bytes_stored,
            mib_stored,
            enospc_hit ? "true" : "false",
            stop_errno);
    json_escape_print(fp, stop_reason);
    fprintf(fp,
            ",\n"
            "  \"write_mb_s\": %.2f,\n"
            "  \"p50_write_us\": %.2f,\n"
            "  \"p99_write_us\": %.2f,\n"
            "  \"spot_crc32_ok\": %s\n"
            "}\n",
            w_mbs,
            p50_w,
            p99_w,
            spot_crc_ok ? "true" : "false");
    (void)fflush(fp);
}

/*
 * Device-agnostic POSIX block/file baseline benchmark (--raw-bench <path>).
 * Makes ZERO zram-specific devctl() calls so plain devb-ram (/dev/hd*, /mnt/ram)
 * and compressed dev-zram (/dev/zram0, /mnt/zram) are measured identically.
 */
static int run_raw_bench_mode(const char *target_path,
                              const char *source_file,
                              bool fill_enospc,
                              uint32_t size_mb,
                              uint32_t max_mb,
                              bool unique_pages,
                              const char *out_json_path)
{
    size_t src_len = 0U;
    uint8_t *src_buf = NULL;
    if (source_file != NULL) {
        src_buf = load_source_file_bytes(source_file, &src_len);
        if (src_buf == NULL) {
            return EXIT_FAILURE;
        }
    }

    int fd = sopen(target_path, O_RDWR, SH_DENYNO);
    if (fd < 0 && errno == ENOENT) {
        fd = sopen(target_path, O_RDWR | O_CREAT, SH_DENYNO, 0660);
    }
    if (fd < 0) {
        fprintf(stderr, "zram-bench: cannot open target %s: %s\n",
                target_path, strerror(errno));
        free(src_buf);
        return EXIT_FAILURE;
    }

    uint32_t limit_mb = fill_enospc ? max_mb : size_mb;
    if (limit_mb == 0U) {
        limit_mb = fill_enospc ? 128U : 8U;
    }
    size_t max_pages = (size_t)limit_mb * (1024U * 1024U / ZRAM_PAGE_SIZE);

    double *w_lat = calloc(max_pages, sizeof(double));
    uint32_t *crcs = fill_enospc ? NULL : calloc(max_pages, sizeof(uint32_t));
    double *r_lat  = fill_enospc ? NULL : calloc(max_pages, sizeof(double));

    if (w_lat == NULL || (!fill_enospc && (crcs == NULL || r_lat == NULL))) {
        fprintf(stderr, "zram-bench: out of host memory for benchmark arrays\n");
        free(w_lat);
        free(crcs);
        free(r_lat);
        free(src_buf);
        (void)close(fd);
        return EXIT_FAILURE;
    }

    uint8_t wpage[ZRAM_PAGE_SIZE];
    uint8_t rpage[ZRAM_PAGE_SIZE];

    if (!fill_enospc) {
        uint64_t w_io_ns = 0ULL;
        for (size_t p = 0U; p < max_pages; ++p) {
            fill_raw_bench_page(src_buf, src_len, (uint32_t)p, unique_pages, wpage);
            crcs[p] = crc32_compute(wpage, ZRAM_PAGE_SIZE);

            off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;
            uint64_t t0 = monotonic_ns();
            ssize_t wr = pwrite(fd, wpage, ZRAM_PAGE_SIZE, off);
            uint64_t t1 = monotonic_ns();
            if (wr != (ssize_t)ZRAM_PAGE_SIZE) {
                fprintf(stderr,
                        "zram-bench: throughput pwrite failed at page=%zu on %s: %s\n",
                        p, target_path, (wr < 0) ? strerror(errno) : "short write");
                free(w_lat);
                free(crcs);
                free(r_lat);
                free(src_buf);
                (void)close(fd);
                return EXIT_FAILURE;
            }
            uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
            w_io_ns += dt;
            w_lat[p] = (double)dt / 1000.0;
        }

        uint64_t r_io_ns = 0ULL;
        bool crc_ok = true;
        for (size_t p = 0U; p < max_pages; ++p) {
            off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;
            uint64_t t0 = monotonic_ns();
            ssize_t rd = pread(fd, rpage, ZRAM_PAGE_SIZE, off);
            uint64_t t1 = monotonic_ns();
            if (rd != (ssize_t)ZRAM_PAGE_SIZE) {
                fprintf(stderr,
                        "zram-bench: throughput pread failed at page=%zu on %s: %s\n",
                        p, target_path, (rd < 0) ? strerror(errno) : "short read");
                crc_ok = false;
                break;
            }
            uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
            r_io_ns += dt;
            r_lat[p] = (double)dt / 1000.0;
            if (crc32_compute(rpage, ZRAM_PAGE_SIZE) != crcs[p]) {
                crc_ok = false;
                break;
            }
        }
        (void)close(fd);

        qsort(w_lat, max_pages, sizeof(double), cmp_double);
        qsort(r_lat, max_pages, sizeof(double), cmp_double);

        uint64_t total_bytes = (uint64_t)max_pages * ZRAM_PAGE_SIZE;
        double mb = (double)total_bytes / (1024.0 * 1024.0);
        double w_mbs = (w_io_ns > 0ULL) ? (mb / ((double)w_io_ns / 1e9)) : 0.0;
        double r_mbs = (r_io_ns > 0ULL) ? (mb / ((double)r_io_ns / 1e9)) : 0.0;
        double p50_w = percentile_sorted(w_lat, max_pages, 50.0);
        double p99_w = percentile_sorted(w_lat, max_pages, 99.0);
        double p50_r = percentile_sorted(r_lat, max_pages, 50.0);
        double p99_r = percentile_sorted(r_lat, max_pages, 99.0);

        FILE *ofp = NULL;
        if (out_json_path != NULL) {
            ofp = fopen(out_json_path, "w");
            if (ofp == NULL) {
                fprintf(stderr, "zram-bench: cannot write %s: %s\n",
                        out_json_path, strerror(errno));
                free(w_lat);
                free(crcs);
                free(r_lat);
                free(src_buf);
                return EXIT_FAILURE;
            }
        }

        const char *src_lbl = (source_file != NULL)
                            ? source_file : "synthetic_qnx_slog2";
        write_raw_throughput_json(stdout, target_path, src_lbl, unique_pages,
                                  limit_mb, max_pages, total_bytes,
                                  w_mbs, r_mbs, p50_w, p99_w, p50_r, p99_r, crc_ok);
        if (ofp != NULL) {
            write_raw_throughput_json(ofp, target_path, src_lbl, unique_pages,
                                      limit_mb, max_pages, total_bytes,
                                      w_mbs, r_mbs, p50_w, p99_w, p50_r, p99_r, crc_ok);
            (void)fclose(ofp);
        }

        free(w_lat);
        free(crcs);
        free(r_lat);
        free(src_buf);
        return crc_ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /* --fill-enospc mode */
    uint64_t w_io_ns = 0ULL;
    uint64_t logical_bytes_stored = 0ULL;
    size_t pages_ok = 0U;
    bool enospc_hit = false;
    int stop_errno = 0;
    const char *stop_reason = "MAX_MB_REACHED";

    for (size_t p = 0U; p < max_pages; ++p) {
        fill_raw_bench_page(src_buf, src_len, (uint32_t)p, unique_pages, wpage);
        off_t off = (off_t)p * (off_t)ZRAM_PAGE_SIZE;

        errno = 0;
        uint64_t t0 = monotonic_ns();
        ssize_t wr = pwrite(fd, wpage, ZRAM_PAGE_SIZE, off);
        uint64_t t1 = monotonic_ns();

        if (wr == (ssize_t)ZRAM_PAGE_SIZE) {
            uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
            w_io_ns += dt;
            w_lat[pages_ok++] = (double)dt / 1000.0;
            logical_bytes_stored += ZRAM_PAGE_SIZE;
        } else if (wr > 0) {
            uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
            w_io_ns += dt;
            w_lat[pages_ok++] = (double)dt / 1000.0;
            logical_bytes_stored += (uint64_t)wr;
            stop_errno = 0;
            stop_reason = "SHORT_WRITE_EOF";
            break;
        } else if (wr == 0) {
            stop_errno = 0;
            stop_reason = "DEVICE_EOF";
            break;
        } else {
            stop_errno = errno;
            enospc_hit = (stop_errno == ENOSPC);
            stop_reason = (stop_errno == ENOSPC) ? "ENOSPC" : strerror(stop_errno);
            break;
        }
    }

    /* Spot-check first, middle, and last full stored 4 KiB pages via IEEE CRC32 */
    bool spot_crc_ok = (pages_ok > 0U);
    if (pages_ok > 0U) {
        size_t full_pages = (size_t)(logical_bytes_stored / ZRAM_PAGE_SIZE);
        if (full_pages > 0U) {
            size_t probes[3] = { 0U, full_pages / 2U, full_pages - 1U };
            for (int k = 0; k < 3; ++k) {
                size_t idx = probes[k];
                fill_raw_bench_page(src_buf, src_len, (uint32_t)idx,
                                    unique_pages, wpage);
                off_t off = (off_t)idx * (off_t)ZRAM_PAGE_SIZE;
                if (pread(fd, rpage, ZRAM_PAGE_SIZE, off) != (ssize_t)ZRAM_PAGE_SIZE ||
                    crc32_compute(rpage, ZRAM_PAGE_SIZE) !=
                    crc32_compute(wpage, ZRAM_PAGE_SIZE)) {
                    spot_crc_ok = false;
                    break;
                }
            }
        }
    }
    (void)close(fd);

    if (pages_ok > 0U) {
        qsort(w_lat, pages_ok, sizeof(double), cmp_double);
    }

    double mib_stored = (double)logical_bytes_stored / (1024.0 * 1024.0);
    double w_mbs = (w_io_ns > 0ULL) ? (mib_stored / ((double)w_io_ns / 1e9)) : 0.0;
    double p50_w = percentile_sorted(w_lat, pages_ok, 50.0);
    double p99_w = percentile_sorted(w_lat, pages_ok, 99.0);

    FILE *ofp = NULL;
    if (out_json_path != NULL) {
        ofp = fopen(out_json_path, "w");
        if (ofp == NULL) {
            fprintf(stderr, "zram-bench: cannot write %s: %s\n",
                    out_json_path, strerror(errno));
            free(w_lat);
            free(src_buf);
            return EXIT_FAILURE;
        }
    }

    const char *src_lbl = (source_file != NULL)
                        ? source_file : "synthetic_qnx_slog2";
    write_raw_fill_json(stdout, target_path, src_lbl, unique_pages,
                        limit_mb, pages_ok, logical_bytes_stored, mib_stored,
                        enospc_hit, stop_errno, stop_reason,
                        w_mbs, p50_w, p99_w, spot_crc_ok);
    if (ofp != NULL) {
        write_raw_fill_json(ofp, target_path, src_lbl, unique_pages,
                            limit_mb, pages_ok, logical_bytes_stored, mib_stored,
                            enospc_hit, stop_errno, stop_reason,
                            w_mbs, p50_w, p99_w, spot_crc_ok);
        (void)fclose(ofp);
    }

    free(w_lat);
    free(src_buf);
    return (logical_bytes_stored > 0ULL && spot_crc_ok)
         ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s [-d|--device /dev/zram0] [-j|--json /tmp/zram_bench_report.json]\n"
            "  %s [-d|--device /dev/zram0] -f|--files <dir> [-j|--json /tmp/real_data_report.json]\n"
            "  %s --raw-bench <path> [--file <src>] [--size-mb <N>] [--unique-pages] [-o|--output <json>]\n"
            "  %s --raw-bench <path> [--file <src>] --fill-enospc [--max-mb <M>] [-o|--output <json>]\n",
            prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    const char *dev_path = ZRAM_DEFAULT_DEVICE_PATH;
    bool dev_set = false;
    const char *files_dir = NULL;
    const char *json_path = NULL;
    const char *raw_bench_target = NULL;
    const char *raw_source_file = NULL;
    const char *output_path = NULL;
    uint32_t raw_size_mb = 8U;
    uint32_t raw_max_mb = 128U;
    bool fill_enospc = false;
    bool unique_pages = false;

    static const struct option long_opts[] = {
        { "device",       required_argument, NULL, 'd' },
        { "files",        required_argument, NULL, 'f' },
        { "json",         required_argument, NULL, 'j' },
        { "output",       required_argument, NULL, 'o' },
        { "raw-bench",    required_argument, NULL, 1000 },
        { "file",         required_argument, NULL, 1001 },
        { "size-mb",      required_argument, NULL, 1002 },
        { "fill-enospc",  no_argument,       NULL, 1003 },
        { "max-mb",       required_argument, NULL, 1004 },
        { "unique-pages", no_argument,       NULL, 1005 },
        { "help",         no_argument,       NULL, 'h' },
        { NULL,           0,                 NULL,  0  }
    };

    int opt = 0;
    while ((opt = getopt_long(argc, argv, "d:f:j:o:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'd':
            dev_path = optarg;
            dev_set = true;
            break;
        case 'f':
            files_dir = optarg;
            break;
        case 'j':
            json_path = optarg;
            break;
        case 'o':
            output_path = optarg;
            break;
        case 1000:
            raw_bench_target = optarg;
            break;
        case 1001:
            raw_source_file = optarg;
            break;
        case 1002: {
            const char *p = optarg;
            while (isspace((unsigned char)*p)) {
                p++;
            }
            char *end = NULL;
            errno = 0;
            unsigned long v = (*p != '-' && *p != '\0') ? strtoul(p, &end, 10) : 0UL;
            if (errno != 0 || end == p || *end != '\0' || v == 0UL || v > 4096UL) {
                fprintf(stderr, "zram-bench: invalid --size-mb '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            raw_size_mb = (uint32_t)v;
            break;
        }
        case 1003:
            fill_enospc = true;
            break;
        case 1004: {
            const char *p = optarg;
            while (isspace((unsigned char)*p)) {
                p++;
            }
            char *end = NULL;
            errno = 0;
            unsigned long v = (*p != '-' && *p != '\0') ? strtoul(p, &end, 10) : 0UL;
            if (errno != 0 || end == p || *end != '\0' || v == 0UL || v > 4096UL) {
                fprintf(stderr, "zram-bench: invalid --max-mb '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            raw_max_mb = (uint32_t)v;
            break;
        }
        case 1005:
            unique_pages = true;
            break;
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (raw_bench_target == NULL && !dev_set && optind < argc) {
        dev_path = argv[optind++];
    }
    if (optind < argc) {
        fprintf(stderr, "zram-bench: unexpected argument '%s'\n", argv[optind]);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    crc32_init();

    if (raw_bench_target != NULL) {
        const char *out_p = (output_path != NULL) ? output_path : json_path;
        return run_raw_bench_mode(raw_bench_target, raw_source_file,
                                  fill_enospc, raw_size_mb, raw_max_mb,
                                  unique_pages, out_p);
    }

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

    if (files_dir != NULL) {
        int rc = run_real_files_mode(fd, dev_path, &uts,
                                     init_st.disksize_bytes,
                                     files_dir, json_path);
        (void)close(fd);
        return rc;
    }

    printf("=== dev-zram Synthetic Unit & Stress Test Suite (%s) ===\n",
           ENV_LABEL_QNX_QEMU);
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
        { 0, "zero_bss",       "Synthetic Zero-Initialized BSS"       },
        { 1, "can_telemetry",  "Synthetic CAN-FD Sensor Frames"       },
        { 2, "qnx_slog2",      "Synthetic slog2 Log Template"         },
        { 3, "elf_binary",     "Synthetic ELF64 Code & RODATA"        },
        { 4, "random_entropy", "Synthetic High-Entropy RNG Stream"    },
        { 5, "robot_episode",  "Synthetic 500Hz Episode Stress"       }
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
    all_passed = all_passed &&
                 (final_st.runtime_malloc_calls == 0ULL) &&
                 (final_st.slab_arena_bytes > 0ULL) &&
                 (final_st.slab_used_bytes <= final_st.slab_arena_bytes);

    zram_pagemap_req_t pmap;
    memset(&pmap, 0, sizeof(pmap));
    pmap.start_page = 0U;
    pmap.count = ZRAM_PAGEMAP_MAX_ENTRIES;
    (void)devctl(fd, DCMD_ZRAM_GET_PAGEMAP, &pmap, sizeof(pmap), NULL);

    (void)close(fd);

    double comp_ratio = safe_ratio_with_zeros(final_st.orig_data_bytes,
                                              final_st.compr_data_bytes);
    double ram_saved_pct = 0.0;
    if (final_st.orig_data_bytes > 0ULL &&
        final_st.mem_used_total < final_st.orig_data_bytes) {
        ram_saved_pct = 100.0
            * (double)(final_st.orig_data_bytes - final_st.mem_used_total)
            / (double)final_st.orig_data_bytes;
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
        fprintf(fp, "  \"environment_label\": \"%s\",\n", ENV_LABEL_QNX_QEMU);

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
                    "    \"slab_arena_bytes\": %" PRIu64 ",\n"
                    "    \"slab_used_bytes\": %" PRIu64 ",\n"
                    "    \"runtime_malloc_calls\": %" PRIu64 ",\n"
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
                final_st.slab_arena_bytes,
                final_st.slab_used_bytes,
                final_st.runtime_malloc_calls,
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
