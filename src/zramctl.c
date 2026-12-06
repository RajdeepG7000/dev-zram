/*
 * zramctl.c - QNX OS 8.0 Companion Control Utility for dev-zram v2.
 *
 * Commands:
 *   zramctl status [/dev/zram0] [--json]
 *   zramctl snapshot [/dev/zram0] [--json]
 *   zramctl compact [/dev/zram0]
 *   zramctl reset [/dev/zram0]
 *   zramctl discard [/dev/zram0] --offset <N> --length <N>
 *   zramctl mem-limit <N> [/dev/zram0]
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "zramctl.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include "zram_protocol.h"

#include <ctype.h>
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <share.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int parse_u64_size(const char *str, uint64_t *out)
{
    if (str == NULL || out == NULL) {
        return -1;
    }
    const char *p = str;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0' || *p == '-') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(p, &end, 0);
    if (errno != 0 || end == p) {
        return -1;
    }

    uint64_t mult = 1ULL;
    if (*end != '\0') {
        char sfx = (char)toupper((unsigned char)end[0]);
        if (sfx == 'K') {
            mult = 1024ULL;
        } else if (sfx == 'M') {
            mult = 1024ULL * 1024ULL;
        } else if (sfx == 'G') {
            mult = 1024ULL * 1024ULL * 1024ULL;
        } else {
            return -1;
        }
        if (end[1] != '\0') {
            if (toupper((unsigned char)end[1]) == 'B' && end[2] == '\0') {
                /* KB / MB / GB */
            } else if (toupper((unsigned char)end[1]) == 'I' &&
                       toupper((unsigned char)end[2]) == 'B' &&
                       end[3] == '\0') {
                /* KiB / MiB / GiB */
            } else {
                return -1;
            }
        }
    }

    if (val > UINT64_MAX / mult) {
        return -1;
    }
    *out = (uint64_t)val * mult;
    return 0;
}

static void format_human_bytes(uint64_t bytes, char *buf, size_t cap)
{
    if (bytes >= 1024ULL * 1024ULL && (bytes % (1024ULL * 1024ULL)) == 0ULL) {
        (void)snprintf(buf, cap, "%" PRIu64 " MiB (%" PRIu64 " B)",
                       (uint64_t)(bytes / (1024ULL * 1024ULL)), bytes);
    } else if (bytes >= 1024ULL * 1024ULL) {
        (void)snprintf(buf, cap, "%.2f MiB (%" PRIu64 " B)",
                       (double)bytes / (1024.0 * 1024.0), bytes);
    } else if (bytes >= 1024ULL) {
        (void)snprintf(buf, cap, "%.2f KiB (%" PRIu64 " B)",
                       (double)bytes / 1024.0, bytes);
    } else {
        (void)snprintf(buf, cap, "%" PRIu64 " B", bytes);
    }
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s status [device] [-j|--json]\n"
            "  %s snapshot [device] [-j|--json]\n"
            "  %s compact [device]\n"
            "  %s reset [device]\n"
            "  %s discard [device] -o|--offset <bytes> -l|--length <bytes>\n"
            "  %s mem-limit <bytes> [device]\n"
            "\n"
            "Options:\n"
            "  -d, --device <path>   Target device path (default: %s)\n"
            "  -j, --json            Emit machine-readable JSON output\n"
            "  -o, --offset <bytes>  Discard start byte offset (supports K/M/G)\n"
            "  -l, --length <bytes>  Discard byte length (supports K/M/G)\n"
            "  -h, --help            Show this help message\n",
            prog, prog, prog, prog, prog, prog, ZRAM_DEFAULT_DEVICE_PATH);
}

static int cmd_status(const char *dev_path, bool json_mode)
{
    int fd = sopen(dev_path, O_RDONLY, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    zram_stats_t st;
    memset(&st, 0, sizeof(st));
    int rc = devctl(fd, DCMD_ZRAM_GET_STATS, &st, sizeof(st), NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_GET_STATS failed on %s: %s\n",
                dev_path, strerror(rc));
        return EXIT_FAILURE;
    }

    double ratio = 1.0;
    double saved_pct = 0.0;
    if (st.orig_data_bytes > 0ULL) {
        if (st.compr_data_bytes > 0ULL) {
            ratio = (double)st.orig_data_bytes / (double)st.compr_data_bytes;
        } else {
            ratio = (double)ZRAM_PAGE_SIZE;
        }
        if (st.mem_used_total < st.orig_data_bytes) {
            saved_pct = 100.0 * (double)(st.orig_data_bytes - st.mem_used_total)
                      / (double)st.orig_data_bytes;
        }
    }

    uint64_t pages_free = (st.pages_total >= st.pages_used)
                        ? (st.pages_total - st.pages_used) : 0ULL;

    if (json_mode) {
        printf("{\n"
               "  \"schema_version\": \"%s\",\n"
               "  \"device\": \"%s\",\n"
               "  \"disksize_bytes\": %" PRIu64 ",\n"
               "  \"mem_limit_bytes\": %" PRIu64 ",\n"
               "  \"orig_data_bytes\": %" PRIu64 ",\n"
               "  \"compr_data_bytes\": %" PRIu64 ",\n"
               "  \"mem_used_total\": %" PRIu64 ",\n"
               "  \"mem_used_max\": %" PRIu64 ",\n"
               "  \"compression_ratio\": %.2f,\n"
               "  \"ram_saved_pct\": %.2f,\n"
               "  \"pages_total\": %" PRIu64 ",\n"
               "  \"pages_used\": %" PRIu64 ",\n"
               "  \"pages_free\": %" PRIu64 ",\n"
               "  \"pages_zero\": %" PRIu64 ",\n"
               "  \"pages_compressed\": %" PRIu64 ",\n"
               "  \"pages_zstd\": %" PRIu64 ",\n"
               "  \"pages_raw\": %" PRIu64 ",\n"
               "  \"read_ops\": %" PRIu64 ",\n"
               "  \"write_ops\": %" PRIu64 ",\n"
               "  \"rt_fastpath_writes\": %" PRIu64 ",\n"
               "  \"std_writes\": %" PRIu64 ",\n"
               "  \"bg_compactions\": %" PRIu64 ",\n"
               "  \"discard_ops\": %" PRIu64 ",\n"
               "  \"snapshot_active\": %" PRIu64 ",\n"
               "  \"snapshot_latency_us\": %" PRIu64 ",\n"
               "  \"snapshot_cow_faults\": %" PRIu64 ",\n"
               "  \"slab_arena_bytes\": %" PRIu64 ",\n"
               "  \"slab_used_bytes\": %" PRIu64 ",\n"
               "  \"runtime_malloc_calls\": %" PRIu64 ",\n"
               "  \"failed_reads\": %" PRIu64 ",\n"
               "  \"failed_writes\": %" PRIu64 "\n"
               "}\n",
               ZRAM_PROTOCOL_VERSION,
               dev_path,
               st.disksize_bytes,
               st.mem_limit_bytes,
               st.orig_data_bytes,
               st.compr_data_bytes,
               st.mem_used_total,
               st.mem_used_max,
               ratio,
               saved_pct,
               st.pages_total,
               st.pages_used,
               pages_free,
               st.pages_zero,
               st.pages_compressed,
               st.pages_zstd,
               st.pages_raw,
               st.read_ops,
               st.write_ops,
               st.rt_fastpath_writes,
               st.std_writes,
               st.bg_compactions,
               st.discard_ops,
               st.snapshot_active,
               st.snapshot_latency_us,
               st.snapshot_cow_faults,
               st.slab_arena_bytes,
               st.slab_used_bytes,
               st.runtime_malloc_calls,
               st.failed_reads,
               st.failed_writes);
        return EXIT_SUCCESS;
    }

    char disk_str[64], lim_str[64], orig_str[64], compr_str[64], used_str[64], max_str[64];
    char arena_str[64], slab_used_str[64];
    format_human_bytes(st.disksize_bytes, disk_str, sizeof(disk_str));
    if (st.mem_limit_bytes == 0ULL) {
        (void)snprintf(lim_str, sizeof(lim_str), "unlimited (0 B)");
    } else {
        format_human_bytes(st.mem_limit_bytes, lim_str, sizeof(lim_str));
    }
    format_human_bytes(st.orig_data_bytes, orig_str, sizeof(orig_str));
    format_human_bytes(st.compr_data_bytes, compr_str, sizeof(compr_str));
    format_human_bytes(st.mem_used_total, used_str, sizeof(used_str));
    format_human_bytes(st.mem_used_max, max_str, sizeof(max_str));
    format_human_bytes(st.slab_arena_bytes, arena_str, sizeof(arena_str));
    format_human_bytes(st.slab_used_bytes, slab_used_str, sizeof(slab_used_str));

    printf("Device:             %s\n"
           "Logical Disk Size:  %s\n"
           "Physical Mem Limit: %s\n"
           "Original Data:      %s\n"
           "Compressed Data:    %s\n"
           "Total RAM Used:     %s (peak: %s)\n"
           "Slab Arena (mmap):  %s used / %s (runtime_malloc_calls=%" PRIu64 ")\n"
           "Compression Ratio:  %.2fx (RAM saved: %.2f%%)\n"
           "Pages (4 KiB):      %" PRIu64 " used / %" PRIu64 " total (free=%" PRIu64
           ", zero=%" PRIu64 ", lz4=%" PRIu64 ", zstd=%" PRIu64 ", raw=%" PRIu64 ")\n"
           "Priority Writes:    rt_fastpath=%" PRIu64 " std=%" PRIu64
           " bg_zstd_compactions=%" PRIu64 "\n"
           "CoW Snapshot:       %s (latency=%" PRIu64 " us, cow_faults=%" PRIu64 ")\n"
           "Operations:         read=%" PRIu64 " write=%" PRIu64 " discard=%" PRIu64
           " (failed_reads=%" PRIu64 ", failed_writes=%" PRIu64 ")\n",
           dev_path,
           disk_str,
           lim_str,
           orig_str,
           compr_str,
           used_str,
           max_str,
           slab_used_str,
           arena_str,
           st.runtime_malloc_calls,
           ratio,
           saved_pct,
           st.pages_used,
           st.pages_total,
           pages_free,
           st.pages_zero,
           st.pages_compressed,
           st.pages_zstd,
           st.pages_raw,
           st.rt_fastpath_writes,
           st.std_writes,
           st.bg_compactions,
           st.snapshot_active ? "active" : "inactive",
           st.snapshot_latency_us,
           st.snapshot_cow_faults,
           st.read_ops,
           st.write_ops,
           st.discard_ops,
           st.failed_reads,
           st.failed_writes);

    return EXIT_SUCCESS;
}

static int cmd_snapshot(const char *dev_path, bool json_mode)
{
    int fd = sopen(dev_path, O_RDONLY, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    zram_snap_info_t sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    int rc = devctl(fd, DCMD_ZRAM_SNAPSHOT, &sinfo, sizeof(sinfo), NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_SNAPSHOT failed on %s: %s\n",
                dev_path, strerror(rc));
        return EXIT_FAILURE;
    }

    if (json_mode) {
        printf("{\n"
               "  \"device\": \"%s\",\n"
               "  \"snapshot_device\": \"%s.snap\",\n"
               "  \"disksize_bytes\": %" PRIu64 ",\n"
               "  \"pages_total\": %" PRIu64 ",\n"
               "  \"pages_referenced\": %" PRIu64 ",\n"
               "  \"snapshot_latency_us\": %" PRIu64 ",\n"
               "  \"snapshot_generation\": %" PRIu64 "\n"
               "}\n",
               dev_path, dev_path,
               sinfo.disksize_bytes,
               sinfo.pages_total,
               sinfo.pages_referenced,
               sinfo.snapshot_latency_us,
               sinfo.snapshot_generation);
    } else {
        printf("zramctl: CoW snapshot #%-" PRIu64 " ready at %s.snap "
               "(referenced_pages=%" PRIu64 ", latency=%" PRIu64 " us)\n",
               sinfo.snapshot_generation, dev_path,
               sinfo.pages_referenced, sinfo.snapshot_latency_us);
    }
    return EXIT_SUCCESS;
}

static int cmd_compact(const char *dev_path)
{
    int fd = sopen(dev_path, O_RDONLY, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    uint32_t compacted = 0U;
    int rc = devctl(fd, DCMD_ZRAM_COMPACT, &compacted, sizeof(compacted), NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_COMPACT failed on %s: %s\n",
                dev_path, strerror(rc));
        return EXIT_FAILURE;
    }

    printf("zramctl: Zstd compacted %" PRIu32 " pages on %s\n",
           compacted, dev_path);
    return EXIT_SUCCESS;
}

static int cmd_reset(const char *dev_path)
{
    int fd = sopen(dev_path, O_RDWR, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    int rc = devctl(fd, DCMD_ZRAM_RESET, NULL, 0, NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_RESET failed on %s: %s\n",
                dev_path, strerror(rc));
        return EXIT_FAILURE;
    }

    printf("zramctl: reset %s complete\n", dev_path);
    return EXIT_SUCCESS;
}

static int cmd_discard(const char *dev_path, uint64_t offset, uint64_t length)
{
    int fd = sopen(dev_path, O_RDWR, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    zram_range_t rng = { .offset = offset, .length = length };
    int rc = devctl(fd, DCMD_ZRAM_DISCARD, &rng, sizeof(rng), NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_DISCARD failed on %s: %s\n",
                dev_path, strerror(rc));
        return EXIT_FAILURE;
    }

    printf("zramctl: discarded offset=%" PRIu64 " length=%" PRIu64 " on %s\n",
           offset, length, dev_path);
    return EXIT_SUCCESS;
}

static int cmd_mem_limit(const char *dev_path, uint64_t limit_bytes)
{
    int fd = sopen(dev_path, O_RDWR, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "zramctl: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    int rc = devctl(fd, DCMD_ZRAM_SET_MEMLIMIT,
                    &limit_bytes, sizeof(limit_bytes), NULL);
    (void)close(fd);
    if (rc != EOK) {
        fprintf(stderr, "zramctl: DCMD_ZRAM_SET_MEMLIMIT failed on %s: %s%s\n",
                dev_path, strerror(rc),
                (rc == EINVAL)
                    ? " (cannot exceed startup --mem-limit / slab_arena_bytes)"
                    : "");
        return EXIT_FAILURE;
    }

    printf("zramctl: set mem_limit=%" PRIu64 " bytes on %s\n",
           limit_bytes, dev_path);
    return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    const char *subcmd = NULL;
    const char *dev_path = ZRAM_DEFAULT_DEVICE_PATH;
    bool dev_set = false;
    bool json_mode = false;
    bool have_offset = false;
    bool have_length = false;
    bool have_limit = false;
    uint64_t offset_val = 0ULL;
    uint64_t length_val = 0ULL;
    uint64_t limit_val = 0ULL;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if (strcmp(arg, "--json") == 0 || strcmp(arg, "-j") == 0) {
            json_mode = true;
            continue;
        }
        if (strcmp(arg, "--device") == 0 || strcmp(arg, "-d") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "zramctl: %s requires a path\n", arg);
                return EXIT_FAILURE;
            }
            dev_path = argv[++i];
            dev_set = true;
            continue;
        }
        if (strcmp(arg, "--offset") == 0 || strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc || parse_u64_size(argv[++i], &offset_val) != 0) {
                fprintf(stderr, "zramctl: invalid --offset value\n");
                return EXIT_FAILURE;
            }
            have_offset = true;
            continue;
        }
        if (strcmp(arg, "--length") == 0 || strcmp(arg, "-l") == 0) {
            if (i + 1 >= argc || parse_u64_size(argv[++i], &length_val) != 0) {
                fprintf(stderr, "zramctl: invalid --length value\n");
                return EXIT_FAILURE;
            }
            have_length = true;
            continue;
        }

        if (subcmd == NULL) {
            subcmd = arg;
            continue;
        }

        if (strcmp(subcmd, "mem-limit") == 0 && !have_limit &&
            arg[0] != '/' && parse_u64_size(arg, &limit_val) == 0) {
            have_limit = true;
            continue;
        }

        if (!dev_set && arg[0] != '-') {
            dev_path = arg;
            dev_set = true;
            continue;
        }

        fprintf(stderr, "zramctl: unexpected argument '%s'\n", arg);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (subcmd == NULL) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (strcmp(subcmd, "status") == 0) {
        return cmd_status(dev_path, json_mode);
    }
    if (strcmp(subcmd, "snapshot") == 0) {
        return cmd_snapshot(dev_path, json_mode);
    }
    if (strcmp(subcmd, "compact") == 0) {
        return cmd_compact(dev_path);
    }
    if (strcmp(subcmd, "reset") == 0) {
        return cmd_reset(dev_path);
    }
    if (strcmp(subcmd, "discard") == 0) {
        if (!have_offset || !have_length) {
            fprintf(stderr, "zramctl discard requires --offset <N> and --length <N>\n");
            return EXIT_FAILURE;
        }
        return cmd_discard(dev_path, offset_val, length_val);
    }
    if (strcmp(subcmd, "mem-limit") == 0) {
        if (!have_limit) {
            fprintf(stderr, "zramctl mem-limit requires <bytes>\n");
            return EXIT_FAILURE;
        }
        return cmd_mem_limit(dev_path, limit_val);
    }

    fprintf(stderr, "zramctl: unknown subcommand '%s'\n", subcmd);
    print_usage(argv[0]);
    return EXIT_FAILURE;
}
