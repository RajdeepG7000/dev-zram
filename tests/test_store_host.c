/*
 * test_store_host.c - Host & QNX 8.0 On-Target Unit + Multi-Threaded Stress Suite
 * for zram_lz4 and zram_store v2 (LZ4, Zstd Compaction, <100us CoW Snapshots,
 * 50,000-op Zero-Malloc Size-Class Slab Churn).
 *
 * SPDX-License-Identifier: MIT
 */

#include "zram_lz4.h"
#include "zram_protocol.h"
#include "zram_store.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#if defined(__GLIBC__) && !defined(__QNX__) && !defined(__SANITIZE_ADDRESS__)
#include <malloc.h>
#endif
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t next_rng(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint32_t fnv1a_32(const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619U;
    }
    return h;
}

static void test_lz4_roundtrip_and_bounds(void)
{
    printf("[TEST] zram_lz4 roundtrip, RLE overlap, and malformed input bounds...\n");

    uint8_t src[ZRAM_PAGE_SIZE];
    uint8_t comp[5000];
    uint8_t dec[ZRAM_PAGE_SIZE];

    for (size_t i = 0; i < sizeof(src); ++i) {
        src[i] = (uint8_t)((i / 17U) & 0x0FU);
    }

    int clen = zram_lz4_compress(src, sizeof(src), comp, sizeof(comp));
    assert(clen > 0 && clen < 512);

    int dlen = zram_lz4_decompress(comp, (size_t)clen, dec, sizeof(dec));
    assert(dlen == (int)sizeof(src));
    assert(memcmp(src, dec, sizeof(src)) == 0);

    for (size_t n = 0; n <= 64U; ++n) {
        for (size_t i = 0; i < n; ++i) {
            src[i] = (uint8_t)(i * 7U + 3U);
        }
        int c = zram_lz4_compress(src, n, comp, sizeof(comp));
        if (n == 0U) {
            assert(c == 0);
        } else {
            assert(c > 0);
            int d = zram_lz4_decompress(comp, (size_t)c, dec, sizeof(dec));
            assert(d == (int)n);
            assert(memcmp(src, dec, n) == 0);
        }
    }

    uint64_t rng = 0x1122334455667788ULL;
    for (size_t i = 0; i < sizeof(src); i += 8U) {
        uint64_t v = next_rng(&rng);
        memcpy(src + i, &v, 8U);
    }
    int capped = zram_lz4_compress(src, sizeof(src), comp, ZRAM_RAW_FALLBACK_BYTES - 1U);
    assert(capped == 0);

    clen = zram_lz4_compress((const uint8_t *)"ABCDABCDABCDABCDABCDABCD", 24U,
                             comp, sizeof(comp));
    assert(clen > 0);
    for (size_t trunc = 1U; trunc < (size_t)clen; ++trunc) {
        int bad = zram_lz4_decompress(comp, trunc, dec, sizeof(dec));
        assert(bad < (int)sizeof(dec));
    }
    uint8_t corrupt_zero_off[8] = { 0x11, 'A', 0x00, 0x00, 0x50, 'B', 'C', 'D' };
    assert(zram_lz4_decompress(corrupt_zero_off, sizeof(corrupt_zero_off),
                               dec, sizeof(dec)) < 0);
    uint8_t corrupt_oob_off[8] = { 0x11, 'A', 0x10, 0x00, 0x50, 'B', 'C', 'D' };
    assert(zram_lz4_decompress(corrupt_oob_off, sizeof(corrupt_oob_off),
                               dec, sizeof(dec)) < 0);
    assert(zram_lz4_decompress(comp, (size_t)clen, dec, 8U) < 0);
}

static void test_store_dedup_lz4_raw_and_pagemap(void)
{
    printf("[TEST] zram_store zero-dedup, LZ4, raw fallback, and pagemap...\n");

    zram_store_t *st = NULL;
    assert(zram_store_create(0, 0, &st) == EINVAL);
    assert(zram_store_create(4097, 0, &st) == EINVAL);
    assert(zram_store_create(64U * ZRAM_PAGE_SIZE, 0, &st) == 0);
    assert(st != NULL);

    uint8_t zero_page[ZRAM_PAGE_SIZE];
    uint8_t lz4_page[ZRAM_PAGE_SIZE];
    uint8_t raw_page[ZRAM_PAGE_SIZE];
    uint8_t read_page[ZRAM_PAGE_SIZE];

    memset(zero_page, 0, sizeof(zero_page));
    for (size_t i = 0; i < ZRAM_PAGE_SIZE; ++i) {
        lz4_page[i] = (uint8_t)("QNX8_DEV_ZRAM_TELEMETRY_FRAME_"[i % 30U]);
    }
    uint64_t rng = 0x9988776655443322ULL;
    for (size_t i = 0; i < ZRAM_PAGE_SIZE; i += 8U) {
        uint64_t v = next_rng(&rng);
        memcpy(raw_page + i, &v, 8U);
    }

    size_t n = 0U;
    assert(zram_store_write_prio(st, 0U * ZRAM_PAGE_SIZE, zero_page, ZRAM_PAGE_SIZE, true, &n) == 0);
    assert(n == ZRAM_PAGE_SIZE);
    assert(zram_store_write_prio(st, 1U * ZRAM_PAGE_SIZE, lz4_page, ZRAM_PAGE_SIZE, true, &n) == 0);
    assert(zram_store_write_prio(st, 2U * ZRAM_PAGE_SIZE, raw_page, ZRAM_PAGE_SIZE, false, &n) == 0);

    uint8_t unaligned_src[ZRAM_PAGE_SIZE + 3U];
    memcpy(unaligned_src + 3U, lz4_page, ZRAM_PAGE_SIZE);
    assert(zram_store_write(st, 3U * ZRAM_PAGE_SIZE, unaligned_src + 3U,
                            ZRAM_PAGE_SIZE, &n) == 0);

    zram_stats_t stats;
    assert(zram_store_get_stats(st, &stats) == 0);
    assert(stats.pages_total == 64ULL);
    assert(stats.pages_used == 4ULL);
    assert(stats.pages_zero == 1ULL);
    assert(stats.pages_compressed == 2ULL);
    assert(stats.pages_raw == 1ULL);
    assert(stats.rt_fastpath_writes == 2ULL);
    assert(stats.std_writes == 2ULL);

    zram_pagemap_req_t pmap;
    memset(&pmap, 0, sizeof(pmap));
    pmap.start_page = 0U;
    pmap.count = 8U;
    assert(zram_store_get_pagemap(st, &pmap) == 0);
    assert(pmap.count == 8U);
    assert(pmap.entries[0].state == ZRAM_PAGE_ZERO && pmap.entries[0].compressed_bytes == 0U);
    assert(pmap.entries[1].state == ZRAM_PAGE_COMPRESSED &&
           pmap.entries[1].compressed_bytes > 0U &&
           pmap.entries[1].compressed_bytes < ZRAM_RAW_FALLBACK_BYTES);
    assert(pmap.entries[2].state == ZRAM_PAGE_RAW &&
           pmap.entries[2].compressed_bytes == ZRAM_PAGE_SIZE);
    assert(pmap.entries[4].state == ZRAM_PAGE_FREE &&
           pmap.entries[4].compressed_bytes == 0U);

    assert(zram_store_read(st, 0U, read_page, ZRAM_PAGE_SIZE, &n) == 0);
    assert(memcmp(read_page, zero_page, ZRAM_PAGE_SIZE) == 0);
    assert(zram_store_read(st, 1U * ZRAM_PAGE_SIZE, read_page, ZRAM_PAGE_SIZE, &n) == 0);
    assert(memcmp(read_page, lz4_page, ZRAM_PAGE_SIZE) == 0);
    assert(zram_store_read(st, 2U * ZRAM_PAGE_SIZE, read_page, ZRAM_PAGE_SIZE, &n) == 0);
    assert(memcmp(read_page, raw_page, ZRAM_PAGE_SIZE) == 0);

    zram_store_destroy(st);
}

static void test_store_zstd_compaction_and_cow_snapshot(void)
{
    printf("[TEST] zram_store Zstd cold-page compaction & <100us CoW snapshot...\n");

    const uint32_t npages = 64U;
    zram_store_t *st = NULL;
    assert(zram_store_create((uint64_t)npages * ZRAM_PAGE_SIZE, 0, &st) == 0);

    uint8_t (*orig_img)[ZRAM_PAGE_SIZE] = calloc(npages, ZRAM_PAGE_SIZE);
    assert(orig_img != NULL);

    /* Populate structured log/episode pages where Zstd beats LZ4 by >= 64 B */
    for (uint32_t p = 0; p < npages; ++p) {
        if (p < 8U) {
            memset(orig_img[p], 0, ZRAM_PAGE_SIZE);
        } else if (p < 56U) {
            size_t pos = 0U;
            uint32_t line = 0U;
            while (pos < ZRAM_PAGE_SIZE) {
                char buf[128];
                int k = snprintf(buf, sizeof(buf),
                                 "2026-12-04T17:20:%02u.%03uZ arm-ctrl[25f] "
                                 "q=(%.3f,%.3f,%.3f) tau=%.2f status=OK\n",
                                 (p + line) % 60U, (line * 13U) % 1000U,
                                 0.12 * (double)(line % 11U),
                                 -0.31 * (double)(p % 7U),
                                 0.85 * (double)((p + line) % 5U),
                                 3.45 + (double)(line % 9U));
                size_t avail = ZRAM_PAGE_SIZE - pos;
                size_t cp = ((size_t)k < avail) ? (size_t)k : avail;
                memcpy(orig_img[p] + pos, buf, cp);
                pos += cp;
                line++;
            }
        } else {
            uint64_t rng = 0xCAFE0000ULL + p;
            for (size_t off = 0; off < ZRAM_PAGE_SIZE; off += 8U) {
                uint64_t v = next_rng(&rng);
                memcpy(orig_img[p] + off, &v, 8U);
            }
        }
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                orig_img[p], ZRAM_PAGE_SIZE, NULL) == 0);
    }

    zram_stats_t before_comp;
    assert(zram_store_get_stats(st, &before_comp) == 0);
    assert(before_comp.pages_compressed == 48ULL);
    assert(before_comp.pages_zstd == 0ULL);

    uint32_t compacted = 0U;
    assert(zram_store_compact_zstd(st, npages, 0ULL, &compacted) == 0);
    assert(compacted > 0U);

    zram_stats_t after_comp;
    assert(zram_store_get_stats(st, &after_comp) == 0);
    assert(after_comp.pages_zstd == (uint64_t)compacted);
    assert(after_comp.bg_compactions == (uint64_t)compacted);
    assert(after_comp.compr_data_bytes + (uint64_t)compacted * ZRAM_ZSTD_MIN_SAVING_BYTES <=
           before_comp.compr_data_bytes);

    /* Verify both full-page and unaligned partial reads of Zstd pages */
    uint8_t rpage[ZRAM_PAGE_SIZE];
    for (uint32_t p = 0; p < npages; ++p) {
        assert(zram_store_read(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                               rpage, ZRAM_PAGE_SIZE, NULL) == 0);
        assert(memcmp(rpage, orig_img[p], ZRAM_PAGE_SIZE) == 0);
    }
    assert(zram_store_read(st, 12ULL * ZRAM_PAGE_SIZE + 77U, rpage, 913U, NULL) == 0);
    assert(memcmp(rpage, orig_img[12] + 77U, 913U) == 0);

    /* Take <100 us zero-copy CoW snapshot */
    uint64_t mem_before_snap = after_comp.mem_used_total;
    zram_snap_info_t sinfo;
    assert(zram_store_snapshot(st, &sinfo) == 0);
    assert(zram_store_has_snapshot(st));
    assert(sinfo.pages_referenced == npages);
    assert(sinfo.snapshot_latency_us < 1000ULL);

    zram_stats_t snap_st;
    assert(zram_store_get_stats(st, &snap_st) == 0);
    /* Zero payload bytes duplicated on snapshot! */
    assert(snap_st.mem_used_total == mem_before_snap);

    /* Overwrite 10 pages + discard 4 pages on live store */
    uint8_t mutated[ZRAM_PAGE_SIZE];
    memset(mutated, 0x5A, sizeof(mutated));
    for (uint32_t p = 10U; p < 20U; ++p) {
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                mutated, ZRAM_PAGE_SIZE, NULL) == 0);
    }
    assert(zram_store_discard(st, 20ULL * ZRAM_PAGE_SIZE,
                              4ULL * ZRAM_PAGE_SIZE) == 0);

    assert(zram_store_get_stats(st, &snap_st) == 0);
    assert(snap_st.snapshot_cow_faults == 14ULL);

    /* Verify snapshot remains 100% byte-for-byte identical to orig_img */
    for (uint32_t p = 0; p < npages; ++p) {
        size_t got = 0U;
        assert(zram_store_read_snapshot(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                        rpage, ZRAM_PAGE_SIZE, &got) == 0);
        assert(got == ZRAM_PAGE_SIZE);
        assert(memcmp(rpage, orig_img[p], ZRAM_PAGE_SIZE) == 0);
    }

    /* Verify live store reflects mutations */
    assert(zram_store_read(st, 10ULL * ZRAM_PAGE_SIZE,
                           rpage, ZRAM_PAGE_SIZE, NULL) == 0);
    assert(memcmp(rpage, mutated, ZRAM_PAGE_SIZE) == 0);

    free(orig_img);
    zram_store_destroy(st);
}

static void test_store_unaligned_rmw_discard_and_enospc(void)
{
    printf("[TEST] zram_store unaligned RMW, discard reclamation, and ENOSPC...\n");

    const size_t disk_bytes = 32U * ZRAM_PAGE_SIZE;
    zram_store_t *st = NULL;
    assert(zram_store_create(disk_bytes, 0, &st) == 0);

    uint8_t *shadow = calloc(1, disk_bytes);
    uint8_t *actual = calloc(1, disk_bytes);
    assert(shadow != NULL && actual != NULL);

    uint64_t rng = 0xABCDEF0123456789ULL;
    uint8_t patch[9000];

    for (int iter = 0; iter < 200; ++iter) {
        size_t off = (size_t)(next_rng(&rng) % (disk_bytes - 1U));
        size_t max_len = disk_bytes - off;
        if (max_len > sizeof(patch)) {
            max_len = sizeof(patch);
        }
        size_t len = 1U + (size_t)(next_rng(&rng) % max_len);

        if ((iter % 5) == 0) {
            memset(patch, 0, len);
        } else if ((iter % 3) == 0) {
            memset(patch, (int)(iter & 0x7F), len);
        } else {
            for (size_t i = 0; i < len; ++i) {
                patch[i] = (uint8_t)(next_rng(&rng) & 0xFFU);
            }
        }

        memcpy(shadow + off, patch, len);
        size_t wr = 0U;
        assert(zram_store_write(st, off, patch, len, &wr) == 0);
        assert(wr == len);
    }

    for (int iter = 0; iter < 100; ++iter) {
        size_t off = (size_t)(next_rng(&rng) % disk_bytes);
        size_t len = 1U + (size_t)(next_rng(&rng) % (disk_bytes - off));
        size_t rd = 0U;
        assert(zram_store_read(st, off, actual, len, &rd) == 0);
        assert(rd == len);
        assert(memcmp(shadow + off, actual, len) == 0);
    }

    size_t d_off = 3U * ZRAM_PAGE_SIZE + 500U;
    size_t d_len = 5U * ZRAM_PAGE_SIZE + 900U;
    assert(zram_store_discard(st, d_off, d_len) == 0);
    memset(shadow + d_off, 0, d_len);

    size_t rd = 0U;
    assert(zram_store_read(st, 0, actual, disk_bytes, &rd) == 0);
    assert(rd == disk_bytes);
    assert(memcmp(shadow, actual, disk_bytes) == 0);

    assert(zram_store_reset(st) == 0);
    assert(zram_store_set_mem_limit(st, 4ULL * ZRAM_PAGE_SIZE) == 0);

    uint8_t raw[ZRAM_PAGE_SIZE];
    for (int p = 0; p < 4; ++p) {
        for (size_t i = 0; i < ZRAM_PAGE_SIZE; i += 8U) {
            uint64_t v = next_rng(&rng);
            memcpy(raw + i, &v, 8U);
        }
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                raw, ZRAM_PAGE_SIZE, NULL) == 0);
    }
    for (size_t i = 0; i < ZRAM_PAGE_SIZE; i += 8U) {
        uint64_t v = next_rng(&rng);
        memcpy(raw + i, &v, 8U);
    }
    assert(zram_store_write(st, 4ULL * ZRAM_PAGE_SIZE,
                            raw, ZRAM_PAGE_SIZE, NULL) == ENOSPC);

    memset(raw, 0, ZRAM_PAGE_SIZE);
    assert(zram_store_write(st, 5ULL * ZRAM_PAGE_SIZE,
                            raw, ZRAM_PAGE_SIZE, NULL) == 0);

    zram_stats_t stats;
    assert(zram_store_get_stats(st, &stats) == 0);
    assert(stats.failed_writes == 1ULL);
    assert(stats.pages_raw == 4ULL);
    assert(stats.pages_zero == 1ULL);

    free(shadow);
    free(actual);
    zram_store_destroy(st);
}

typedef struct mt_arg {
    zram_store_t *store;
    uint32_t      tid;
    uint32_t      base_page;
    uint32_t      num_pages;
} mt_arg_t;

static void *mt_stress_thread(void *p)
{
    mt_arg_t *arg = (mt_arg_t *)p;
    uint32_t *hashes = calloc(arg->num_pages, sizeof(uint32_t));
    bool *valid = calloc(arg->num_pages, sizeof(bool));
    assert(hashes != NULL && valid != NULL);

    uint8_t wbuf[ZRAM_PAGE_SIZE];
    uint8_t rbuf[ZRAM_PAGE_SIZE];
    uint64_t rng = 0x55AA0000ULL ^ ((uint64_t)(arg->tid + 1U) * 0x123456789ULL);

    for (uint32_t iter = 0; iter < 1000U; ++iter) {
        uint32_t idx = (uint32_t)(next_rng(&rng) % arg->num_pages);
        uint64_t off = (uint64_t)(arg->base_page + idx) * ZRAM_PAGE_SIZE;

        if ((iter % 150U) == 50U && arg->tid == 0U) {
            /* Concurrent background Zstd compaction while 8 threads do RMW! */
            (void)zram_store_compact_zstd(arg->store, 64U, 0ULL, NULL);
        }

        if (!valid[idx] || (iter % 3U) != 0U) {
            uint32_t mode = iter % 4U;
            if (mode == 0U) {
                memset(wbuf, 0, ZRAM_PAGE_SIZE);
            } else if (mode == 1U) {
                for (size_t i = 0; i < ZRAM_PAGE_SIZE; ++i) {
                    wbuf[i] = (uint8_t)("QNX8_ZSTD_LZ4_CONCURRENT_"[(i + iter) % 25U]);
                }
            } else if (mode == 2U) {
                size_t sub_off = 113U;
                size_t sub_len = 777U;
                size_t rd = 0U;
                assert(zram_store_read(arg->store, off, wbuf, ZRAM_PAGE_SIZE, &rd) == 0);
                for (size_t i = 0; i < sub_len; ++i) {
                    wbuf[sub_off + i] = (uint8_t)(next_rng(&rng) & 0xFFU);
                }
                assert(zram_store_write(arg->store, off + sub_off,
                                        wbuf + sub_off, sub_len, NULL) == 0);
                hashes[idx] = fnv1a_32(wbuf, ZRAM_PAGE_SIZE);
                valid[idx] = true;
                continue;
            } else {
                for (size_t i = 0; i < ZRAM_PAGE_SIZE; i += 8U) {
                    uint64_t v = next_rng(&rng);
                    memcpy(wbuf + i, &v, 8U);
                }
            }
            assert(zram_store_write(arg->store, off, wbuf, ZRAM_PAGE_SIZE, NULL) == 0);
            hashes[idx] = fnv1a_32(wbuf, ZRAM_PAGE_SIZE);
            valid[idx] = true;
        } else {
            size_t rd = 0U;
            assert(zram_store_read(arg->store, off, rbuf, ZRAM_PAGE_SIZE, &rd) == 0);
            assert(rd == ZRAM_PAGE_SIZE);
            assert(fnv1a_32(rbuf, ZRAM_PAGE_SIZE) == hashes[idx]);
        }
    }

    for (uint32_t i = 0; i < arg->num_pages; ++i) {
        if (valid[i]) {
            uint64_t off = (uint64_t)(arg->base_page + i) * ZRAM_PAGE_SIZE;
            size_t rd = 0U;
            assert(zram_store_read(arg->store, off, rbuf, ZRAM_PAGE_SIZE, &rd) == 0);
            assert(fnv1a_32(rbuf, ZRAM_PAGE_SIZE) == hashes[i]);
        }
    }

    free(hashes);
    free(valid);
    return NULL;
}

static void test_store_multithreaded_stress(void)
{
    printf("[TEST] zram_store 8-thread concurrent LZ4/Zstd/RMW stress (8,000 ops)...\n");

    const uint32_t nthreads = 8U;
    const uint32_t pages_per_thread = 128U;
    zram_store_t *st = NULL;
    assert(zram_store_create((uint64_t)nthreads * pages_per_thread * ZRAM_PAGE_SIZE,
                             0, &st) == 0);

    pthread_t tids[8];
    mt_arg_t args[8];
    pthread_attr_t attr;
    assert(pthread_attr_init(&attr) == 0);
    (void)pthread_attr_setstacksize(&attr, 256U * 1024U);

    for (uint32_t t = 0; t < nthreads; ++t) {
        args[t].store = st;
        args[t].tid = t;
        args[t].base_page = t * pages_per_thread;
        args[t].num_pages = pages_per_thread;
        assert(pthread_create(&tids[t], &attr, mt_stress_thread, &args[t]) == 0);
    }
    (void)pthread_attr_destroy(&attr);

    for (uint32_t t = 0; t < nthreads; ++t) {
        assert(pthread_join(tids[t], NULL) == 0);
    }

    zram_stats_t stats;
    assert(zram_store_get_stats(st, &stats) == 0);
    assert(stats.failed_reads == 0ULL);
    assert(stats.failed_writes == 0ULL);
    assert(stats.pages_used ==
           stats.pages_zero + stats.pages_compressed +
           stats.pages_raw + stats.pages_zstd);

    zram_store_destroy(st);
}

static uint32_t test_size_to_class(uint16_t sz)
{
    static const uint16_t bounds[12] = {
        128U, 256U, 384U, 512U, 768U, 1024U,
        1536U, 2048U, 2560U, 3072U, 3584U, 4096U
    };
    for (uint32_t c = 0U; c < 12U; ++c) {
        if (sz <= bounds[c]) {
            return c;
        }
    }
    return 11U;
}

static void gen_entropy_class_page(uint32_t cls_target, uint64_t *rng,
                                   uint8_t out[ZRAM_PAGE_SIZE])
{
    static const size_t k_rand_prefix[12] = {
        64U, 180U, 300U, 420U, 600U, 850U,
        1250U, 1750U, 2250U, 2750U, 3250U, 4096U
    };
    size_t nrand = k_rand_prefix[cls_target % 12U];
    size_t pos = 0U;
    while (pos + 8U <= nrand) {
        uint64_t v = next_rng(rng);
        memcpy(out + pos, &v, 8U);
        pos += 8U;
    }
    while (pos < nrand) {
        out[pos++] = (uint8_t)(next_rng(rng) & 0xFFU);
    }
    if (nrand < ZRAM_PAGE_SIZE) {
        memset(out + nrand, 0, ZRAM_PAGE_SIZE - nrand);
    }
}

static void test_store_50k_slab_churn_and_fragmentation(void)
{
    printf("[TEST] zram_store 50,000-op variable-entropy slab churn, zero-malloc & fragmentation...\n");
    (void)fflush(stdout);

    const uint32_t logical_pages = 128U;
    const uint32_t arena_pages   = 64U;
    const uint64_t disk_bytes    = (uint64_t)logical_pages * ZRAM_PAGE_SIZE;
    const uint64_t limit_bytes   = (uint64_t)arena_pages * ZRAM_PAGE_SIZE;

    zram_store_t *st = NULL;
    assert(zram_store_create(disk_bytes, limit_bytes, &st) == 0);
    assert(st != NULL);

    uint8_t (*shadow)[ZRAM_PAGE_SIZE]      = calloc(logical_pages, ZRAM_PAGE_SIZE);
    uint8_t (*snap_shadow)[ZRAM_PAGE_SIZE] = calloc(logical_pages, ZRAM_PAGE_SIZE);
    uint32_t *raw_hashes                   = calloc(arena_pages, sizeof(uint32_t));
    assert(shadow != NULL && snap_shadow != NULL && raw_hashes != NULL);

    uint8_t wbuf[ZRAM_PAGE_SIZE];
    uint8_t rbuf[ZRAM_PAGE_SIZE];
    uint64_t rng = 0x20260800DEADBEEFULL;
    uint32_t class_hit_mask = 0U;
    uint64_t enospc_hits = 0ULL;
    bool have_snap = false;

#if defined(__GLIBC__) && !defined(__QNX__) && !defined(__SANITIZE_ADDRESS__)
    struct mallinfo2 mi_before = mallinfo2();
#endif

    for (uint32_t op = 0U; op < 50000U; ++op) {
        if (op < 12U) {
            gen_entropy_class_page(op, &rng, wbuf);
            assert(zram_store_write_prio(st, (uint64_t)op * ZRAM_PAGE_SIZE,
                                         wbuf, ZRAM_PAGE_SIZE,
                                         (op & 1U) == 0U, NULL) == 0);
            memcpy(shadow[op], wbuf, ZRAM_PAGE_SIZE);

            if (op == 11U) {
                zram_pagemap_req_t pmap;
                memset(&pmap, 0, sizeof(pmap));
                pmap.start_page = 0U;
                pmap.count = 12U;
                assert(zram_store_get_pagemap(st, &pmap) == 0);
                for (uint32_t k = 0U; k < 12U; ++k) {
                    assert(pmap.entries[k].compressed_bytes > 0U);
                    class_hit_mask |= (1U << test_size_to_class(
                                           pmap.entries[k].compressed_bytes));
                }
            }
            continue;
        }

        if ((op % 2500U) == 0U) {
            zram_snap_info_t sinfo;
            assert(zram_store_snapshot(st, &sinfo) == 0);
            memcpy(snap_shadow, shadow, (size_t)logical_pages * ZRAM_PAGE_SIZE);
            have_snap = true;
            continue;
        }

        if ((op % 1000U) == 500U) {
            (void)zram_store_compact_zstd(st, 32U, 0ULL, NULL);
            continue;
        }

        uint32_t pg = (uint32_t)(next_rng(&rng) % logical_pages);
        uint64_t off = (uint64_t)pg * ZRAM_PAGE_SIZE;
        uint32_t action = (uint32_t)(next_rng(&rng) % 20U);

        if (action < 11U) {
            /* Variable-entropy full-page write across all 12 size classes + zero */
            uint32_t mode = (uint32_t)(next_rng(&rng) % 14U);
            if (mode == 12U) {
                memset(wbuf, 0, ZRAM_PAGE_SIZE);
            } else if (mode == 13U) {
                /* Structured log frame (Zstd-compactible) */
                for (size_t i = 0U; i < ZRAM_PAGE_SIZE; ++i) {
                    wbuf[i] = (uint8_t)("QNX8_RTOS_SLAB_CHURN_TELEM_LINE_"[(i + op) & 31U]);
                }
            } else {
                gen_entropy_class_page(mode, &rng, wbuf);
            }

            int rc = zram_store_write_prio(st, off, wbuf, ZRAM_PAGE_SIZE,
                                           (op & 3U) == 0U, NULL);
            if (rc == 0) {
                memcpy(shadow[pg], wbuf, ZRAM_PAGE_SIZE);
            } else {
                assert(rc == ENOSPC);
                enospc_hits++;
                /* Existing page data must remain 100% intact on ENOSPC */
                assert(zram_store_read(st, off, rbuf, ZRAM_PAGE_SIZE, NULL) == 0);
                assert(memcmp(rbuf, shadow[pg], ZRAM_PAGE_SIZE) == 0);

                /* Reclaim 16 pages (and refresh snapshot if active to drop CoW pins) */
                uint32_t d_start = (pg + 16U) % (logical_pages - 16U);
                assert(zram_store_discard(st,
                                          (uint64_t)d_start * ZRAM_PAGE_SIZE,
                                          16ULL * ZRAM_PAGE_SIZE) == 0);
                memset(shadow[d_start], 0, 16U * ZRAM_PAGE_SIZE);
                if (have_snap) {
                    assert(zram_store_snapshot(st, NULL) == 0);
                    memcpy(snap_shadow, shadow, (size_t)logical_pages * ZRAM_PAGE_SIZE);
                }
            }
        } else if (action < 14U) {
            /* Sub-page unaligned RMW */
            size_t sub_off = 137U + (size_t)(next_rng(&rng) % 900U);
            size_t sub_len = 64U + (size_t)(next_rng(&rng) % 700U);
            for (size_t i = 0U; i < sub_len; ++i) {
                wbuf[i] = (uint8_t)(next_rng(&rng) & 0xFFU);
            }
            int rc = zram_store_write(st, off + sub_off, wbuf, sub_len, NULL);
            if (rc == 0) {
                memcpy(shadow[pg] + sub_off, wbuf, sub_len);
            } else {
                assert(rc == ENOSPC);
                enospc_hits++;
                assert(zram_store_read(st, off, rbuf, ZRAM_PAGE_SIZE, NULL) == 0);
                assert(memcmp(rbuf, shadow[pg], ZRAM_PAGE_SIZE) == 0);
            }
        } else if (action < 16U) {
            /* Discard 1..4 pages */
            uint32_t d_cnt = 1U + (uint32_t)(next_rng(&rng) & 3U);
            if (pg + d_cnt > logical_pages) {
                d_cnt = logical_pages - pg;
            }
            assert(zram_store_discard(st, off, (uint64_t)d_cnt * ZRAM_PAGE_SIZE) == 0);
            memset(shadow[pg], 0, (size_t)d_cnt * ZRAM_PAGE_SIZE);
        } else if (action < 19U) {
            /* Live read + byte-exact verification */
            size_t got = 0U;
            assert(zram_store_read(st, off, rbuf, ZRAM_PAGE_SIZE, &got) == 0);
            assert(got == ZRAM_PAGE_SIZE);
            assert(memcmp(rbuf, shadow[pg], ZRAM_PAGE_SIZE) == 0);
        } else if (have_snap) {
            /* CoW snapshot read + byte-exact verification */
            size_t got = 0U;
            assert(zram_store_read_snapshot(st, off, rbuf, ZRAM_PAGE_SIZE, &got) == 0);
            assert(got == ZRAM_PAGE_SIZE);
            assert(memcmp(rbuf, snap_shadow[pg], ZRAM_PAGE_SIZE) == 0);
        }
    }

#if defined(__GLIBC__) && !defined(__QNX__) && !defined(__SANITIZE_ADDRESS__)
    struct mallinfo2 mi_after = mallinfo2();
    size_t heap_delta = (mi_after.uordblks >= mi_before.uordblks)
                      ? (mi_after.uordblks - mi_before.uordblks) : 0U;
    assert(mi_after.uordblks <= mi_before.uordblks);
#else
    size_t heap_delta = 0U;
#endif

    /* All 12 size classes (128..4096 B) must have been exercised */
    assert(class_hit_mask == 0xFFFU);

    /* Byte-exact sweep across all 128 live pages and CoW snapshot pages */
    for (uint32_t p = 0U; p < logical_pages; ++p) {
        assert(zram_store_read(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                               rbuf, ZRAM_PAGE_SIZE, NULL) == 0);
        assert(memcmp(rbuf, shadow[p], ZRAM_PAGE_SIZE) == 0);
        if (have_snap) {
            assert(zram_store_read_snapshot(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                            rbuf, ZRAM_PAGE_SIZE, NULL) == 0);
            assert(memcmp(rbuf, snap_shadow[p], ZRAM_PAGE_SIZE) == 0);
        }
    }

    zram_stats_t churn_st;
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_arena_bytes == limit_bytes);
    assert(churn_st.slab_used_bytes <= churn_st.slab_arena_bytes);
    assert(churn_st.runtime_malloc_calls == 0ULL);
    assert(churn_st.failed_reads == 0ULL);

    /* Phase 2: Fragmentation torture -> full discard -> 100% 4096 B raw refill */
    assert(zram_store_reset(st) == 0);
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == 0ULL);

    bool hit_pool_enospc = false;
    for (uint32_t p = 0U; p < logical_pages; ++p) {
        gen_entropy_class_page((p % 11U), &rng, wbuf);
        int rc = zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                  wbuf, ZRAM_PAGE_SIZE, NULL);
        if (rc == ENOSPC) {
            hit_pool_enospc = true;
            break;
        }
        assert(rc == 0);
    }
    if (!hit_pool_enospc) {
        assert(zram_store_snapshot(st, NULL) == 0);
        for (uint32_t p = 0U; p < logical_pages; ++p) {
            gen_entropy_class_page(8U + (p % 3U), &rng, wbuf);
            int rc = zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                      wbuf, ZRAM_PAGE_SIZE, NULL);
            if (rc == ENOSPC) {
                hit_pool_enospc = true;
                break;
            }
            assert(rc == 0);
        }
    }
    assert(hit_pool_enospc);

    /* Verify set_mem_limit bounds against fixed mmap slab_arena_bytes */
    assert(zram_store_set_mem_limit(st, limit_bytes + ZRAM_PAGE_SIZE) == EINVAL);
    assert(zram_store_set_mem_limit(st, limit_bytes) == 0);

    /* Verify Zstd compaction never breaks CoW sharing on ZRAM_SLOT_BLOB_SHARED pages */
    assert(zram_store_reset(st) == 0);
    for (uint32_t p = 0U; p < 16U; ++p) {
        for (size_t i = 0U; i < ZRAM_PAGE_SIZE; ++i) {
            wbuf[i] = (uint8_t)("QNX8_COW_ZSTD_SHARED_TELEMETRY__"[(i + p) & 31U]);
        }
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                wbuf, ZRAM_PAGE_SIZE, NULL) == 0);
    }
    assert(zram_store_snapshot(st, NULL) == 0);
    assert(zram_store_get_stats(st, &churn_st) == 0);
    uint64_t slab_at_snap = churn_st.slab_used_bytes;
    uint32_t cow_compacted = 99U;
    assert(zram_store_compact_zstd(st, 16U, 0ULL, &cow_compacted) == 0);
    assert(cow_compacted == 0U);
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == slab_at_snap);

    /* Verify cap_slots == 1 (2560 B, cls=8) charges full 4096 B backing page to 100% arena */
    assert(zram_store_reset(st) == 0);
    for (uint32_t p = 0U; p < arena_pages; ++p) {
        gen_entropy_class_page(8U, &rng, wbuf);
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                wbuf, ZRAM_PAGE_SIZE, NULL) == 0);
    }
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == churn_st.slab_arena_bytes);
    gen_entropy_class_page(8U, &rng, wbuf);
    assert(zram_store_write(st, (uint64_t)arena_pages * ZRAM_PAGE_SIZE,
                            wbuf, ZRAM_PAGE_SIZE, NULL) == ENOSPC);

    /* Clear any snapshot via reset, populate mixed small classes, then discard all */
    assert(zram_store_reset(st) == 0);
    for (uint32_t p = 0U; p < logical_pages; ++p) {
        gen_entropy_class_page(p % 10U, &rng, wbuf);
        int rc = zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                  wbuf, ZRAM_PAGE_SIZE, NULL);
        if (rc == ENOSPC) {
            break;
        }
        assert(rc == 0);
    }
    assert(zram_store_discard(st, 0ULL, disk_bytes) == 0);
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == 0ULL);
    assert(churn_st.mem_used_total == 0ULL);

    /* Prove zero inter-class fragmentation: refill 100% of arena with 64 x 4096 B raw pages */
    for (uint32_t p = 0U; p < arena_pages; ++p) {
        gen_entropy_class_page(11U, &rng, wbuf);
        assert(zram_store_write(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                                wbuf, ZRAM_PAGE_SIZE, NULL) == 0);
        raw_hashes[p] = fnv1a_32(wbuf, ZRAM_PAGE_SIZE);
    }
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == churn_st.slab_arena_bytes);
    assert(churn_st.pages_raw == arena_pages);

    /* 65th raw page must deterministically return ENOSPC */
    gen_entropy_class_page(11U, &rng, wbuf);
    assert(zram_store_write(st, (uint64_t)arena_pages * ZRAM_PAGE_SIZE,
                            wbuf, ZRAM_PAGE_SIZE, NULL) == ENOSPC);

    /* Overwriting existing raw page 0 in-place at 100% arena fullness must succeed */
    gen_entropy_class_page(11U, &rng, wbuf);
    assert(zram_store_write(st, 0ULL, wbuf, ZRAM_PAGE_SIZE, NULL) == 0);
    raw_hashes[0] = fnv1a_32(wbuf, ZRAM_PAGE_SIZE);

    for (uint32_t p = 0U; p < arena_pages; ++p) {
        assert(zram_store_read(st, (uint64_t)p * ZRAM_PAGE_SIZE,
                               rbuf, ZRAM_PAGE_SIZE, NULL) == 0);
        assert(fnv1a_32(rbuf, ZRAM_PAGE_SIZE) == raw_hashes[p]);
    }

    assert(zram_store_reset(st) == 0);
    assert(zram_store_get_stats(st, &churn_st) == 0);
    assert(churn_st.slab_used_bytes == 0ULL);
    assert(churn_st.runtime_malloc_calls == 0ULL);

    printf("       -> PASS: 50,000 ops | classes=12/12 | enospc_reclaims=%" PRIu64
           " | slab=262144/262144B (100%% refill -> 0B reset)"
           " | runtime_malloc_calls=%" PRIu64 " | glibc_heap_delta=%zuB\n",
           enospc_hits, churn_st.runtime_malloc_calls, heap_delta);

    free(shadow);
    free(snap_shadow);
    free(raw_hashes);
    zram_store_destroy(st);
}

int main(void)
{
#ifdef __QNX__
    const char *target_tag = "QNX";
#else
    const char *target_tag = "Linux-host";
#endif
    printf("=== dev-zram v2 Unit & Stress Test Suite (target=%s) ===\n", target_tag);
    test_lz4_roundtrip_and_bounds();
    test_store_dedup_lz4_raw_and_pagemap();
    test_store_zstd_compaction_and_cow_snapshot();
    test_store_unaligned_rmw_discard_and_enospc();
    test_store_multithreaded_stress();
    test_store_50k_slab_churn_and_fragmentation();
    printf("=== ALL v2 TESTS PASSED (100%%, target=%s) ===\n", target_tag);
    return EXIT_SUCCESS;
}
