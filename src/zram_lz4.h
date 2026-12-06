/*
 * zram_lz4.h - Zero-runtime-malloc wrapper over system/SDK liblz4.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef ZRAM_LZ4_H
#define ZRAM_LZ4_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int zram_lz4_compress(const uint8_t *src, size_t src_len,
                      uint8_t *dst, size_t dst_cap);

int zram_lz4_decompress(const uint8_t *src, size_t src_len,
                        uint8_t *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZRAM_LZ4_H */
