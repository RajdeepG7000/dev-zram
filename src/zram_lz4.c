/*
 * zram_lz4.c - Zero-runtime-malloc wrapper over canonical system/SDK liblz4
 * using stack-allocated LZ4_stream_t + LZ4_compress_fast_extState() and
 * LZ4_decompress_safe().
 *
 * SPDX-License-Identifier: MIT
 */

#include "zram_lz4.h"

#ifdef __QNX__
#include <lz4/lz4.h>
#else
#include <lz4.h>
#endif

#include <limits.h>

size_t zram_lz4_compress_bound(size_t input_size)
{
    if (input_size > (size_t)LZ4_MAX_INPUT_SIZE) {
        return 0U;
    }
    int bound = LZ4_compressBound((int)input_size);
    return (bound > 0) ? (size_t)bound : 0U;
}

int zram_lz4_compress(const uint8_t *src, size_t src_len,
                      uint8_t *dst, size_t dst_cap)
{
    if ((src_len > 0U && src == NULL) || (dst_cap > 0U && dst == NULL)) {
        return -1;
    }
    if (src_len == 0U || dst_cap == 0U) {
        return 0;
    }
    if (src_len > (size_t)LZ4_MAX_INPUT_SIZE) {
        return 0;
    }
    int cap = (dst_cap > (size_t)INT_MAX) ? INT_MAX : (int)dst_cap;

    /* Stack-allocated LZ4_stream_t (~16 KiB) guarantees zero runtime malloc()
     * inside liblz4 across all target builds. */
    LZ4_stream_t stream_state;
    return LZ4_compress_fast_extState(&stream_state,
                                      (const char *)src, (char *)dst,
                                      (int)src_len, cap, 1);
}

int zram_lz4_decompress(const uint8_t *src, size_t src_len,
                        uint8_t *dst, size_t dst_cap)
{
    if ((src_len > 0U && src == NULL) || (dst_cap > 0U && dst == NULL)) {
        return -1;
    }
    if (src_len > (size_t)INT_MAX || dst_cap > (size_t)INT_MAX) {
        return -1;
    }
    if (src_len == 0U) {
        return 0;
    }
    return LZ4_decompress_safe((const char *)src, (char *)dst,
                               (int)src_len, (int)dst_cap);
}
