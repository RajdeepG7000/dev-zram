/*
 * zram_lz4.h - Dependency-free, bounds-checked LZ4 fast block codec in C11.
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

size_t zram_lz4_compress_bound(size_t input_size);

int zram_lz4_compress(const uint8_t *src, size_t src_len,
                      uint8_t *dst, size_t dst_cap);

int zram_lz4_decompress(const uint8_t *src, size_t src_len,
                        uint8_t *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZRAM_LZ4_H */
