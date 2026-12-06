/*
 * hello_cow_snap.c - Minimal QNX OS 8.0 Copy-on-Write Snapshot Codelab Client.
 *
 * Demonstrates atomic sub-50 us DCMD_ZRAM_SNAPSHOT telemetry and byte-exact
 * immutability of /dev/zram0.snap while foreground writes overwrite /dev/zram0.
 *
 * Compile (QNX SDP 8.0):
 *   qcc -Vgcc_ntox86_64 -O2 -Wall -Wextra -Werror -std=gnu11 \
 *       -Iinclude examples/hello_cow_snap.c -o build/x86_64/hello-cow-snap
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef __QNX__
#error "hello_cow_snap.c targets QNX OS 8.0 (__QNX__ required)."
#endif

#include "zram_protocol.h"

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <share.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void print_usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [-h|--help] [device_path]\n"
                    "Default device: %s\n",
            prog, ZRAM_DEFAULT_DEVICE_PATH);
}

int main(int argc, char **argv)
{
    if (argc > 1 &&
        (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(argv[0]);
        return EXIT_SUCCESS;
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    const char *dev_path = (argc == 2) ? argv[1] : ZRAM_DEFAULT_DEVICE_PATH;
    char snap_path[280];
    (void)snprintf(snap_path, sizeof(snap_path), "%s.snap", dev_path);

    int fd = sopen(dev_path, O_RDWR, SH_DENYNO);
    if (fd < 0) {
        fprintf(stderr, "hello-cow-snap: cannot open %s: %s\n",
                dev_path, strerror(errno));
        return EXIT_FAILURE;
    }

    uint8_t before_page[ZRAM_PAGE_SIZE];
    uint8_t after_page[ZRAM_PAGE_SIZE];
    uint8_t live_read[ZRAM_PAGE_SIZE];
    uint8_t snap_read[ZRAM_PAGE_SIZE];

    memset(before_page, 0, sizeof(before_page));
    memset(after_page, 0, sizeof(after_page));
    memcpy(before_page, "BEFORE_COLLISION_FRAME_001", 26U);
    memcpy(after_page,  "AFTER_OVERWRITE_LIVE_SLOT",  25U);

    if (pwrite(fd, before_page, sizeof(before_page), 0) != (ssize_t)sizeof(before_page)) {
        perror("hello-cow-snap: pwrite(before)");
        (void)close(fd);
        return EXIT_FAILURE;
    }

    zram_snap_info_t snap;
    memset(&snap, 0, sizeof(snap));
    int rc = devctl(fd, DCMD_ZRAM_SNAPSHOT, &snap, sizeof(snap), NULL);
    if (rc != EOK) {
        fprintf(stderr, "hello-cow-snap: DCMD_ZRAM_SNAPSHOT failed: %s\n", strerror(rc));
        (void)close(fd);
        return EXIT_FAILURE;
    }

    if (pwrite(fd, after_page, sizeof(after_page), 0) != (ssize_t)sizeof(after_page)) {
        perror("hello-cow-snap: pwrite(after)");
        (void)close(fd);
        return EXIT_FAILURE;
    }

    int sfd = sopen(snap_path, O_RDONLY, SH_DENYNO);
    if (sfd < 0) {
        fprintf(stderr, "hello-cow-snap: cannot open %s: %s\n",
                snap_path, strerror(errno));
        (void)close(fd);
        return EXIT_FAILURE;
    }

    ssize_t nl = pread(fd, live_read, sizeof(live_read), 0);
    ssize_t ns = pread(sfd, snap_read, sizeof(snap_read), 0);
    (void)close(sfd);
    (void)close(fd);

    if (nl != (ssize_t)sizeof(live_read) || ns != (ssize_t)sizeof(snap_read) ||
        memcmp(live_read, after_page, sizeof(after_page)) != 0 ||
        memcmp(snap_read, before_page, sizeof(before_page)) != 0) {
        fprintf(stderr, "hello-cow-snap: CoW immutability verification FAILED\n");
        return EXIT_FAILURE;
    }

    printf("[PASS] CoW snapshot gen=%" PRIu64 " pages_ref=%" PRIu64
           " snapshot_latency_us=%" PRIu64 " | live=\"%s\" | snap=\"%s\"\n",
           snap.snapshot_generation,
           snap.pages_referenced,
           snap.snapshot_latency_us,
           (const char *)live_read,
           (const char *)snap_read);
    return EXIT_SUCCESS;
}
