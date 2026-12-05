/*
 * zram_lz4.c - Clean, dependency-free, bounds-checked LZ4 fast block
 * compressor and decompressor in standard C11.
 *
 * SPDX-License-Identifier: MIT
 */

#include "zram_lz4.h"

#include <limits.h>
#include <string.h>

#define LZ4_HASH_LOG       12U
#define LZ4_HASH_TABLESIZE (1U << LZ4_HASH_LOG)
#define LZ4_MIN_MATCH      4U
#define LZ4_LAST_LITERALS  5U
#define LZ4_MFLIMIT        12U
#define LZ4_MAX_DISTANCE   65535U
#define LZ4_SKIP_TRIGGER   6U

static inline uint32_t lz4_read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint32_t lz4_hash_u32(uint32_t sequence)
{
    return (sequence * 2654435761U) >> (32U - LZ4_HASH_LOG);
}

size_t zram_lz4_compress_bound(size_t input_size)
{
    if (input_size > (size_t)INT_MAX - (input_size / 255U) - 16U) {
        return 0;
    }
    return input_size + (input_size / 255U) + 16U;
}

static size_t lz4_ext_len_bytes(size_t len)
{
    return (len < 15U) ? 0U : (((len - 15U) / 255U) + 1U);
}

int zram_lz4_compress(const uint8_t *src, size_t src_len,
                      uint8_t *dst, size_t dst_cap)
{
    if ((src_len > 0U && src == NULL) || (dst_cap > 0U && dst == NULL)) {
        return -1;
    }
    if (src_len == 0U || src_len > (size_t)INT_MAX || dst_cap == 0U) {
        return 0;
    }

    uint32_t htab[LZ4_HASH_TABLESIZE];
    memset(htab, 0, sizeof(htab));

    const uint8_t *const src_end = src + src_len;
    uint8_t *const dst_end = dst + dst_cap;
    const uint8_t *anchor = src;
    const uint8_t *ip = src;
    uint8_t *op = dst;

    if (src_len >= LZ4_MFLIMIT + 1U) {
        const uint8_t *const mflimit = src_end - LZ4_MFLIMIT;
        const uint8_t *const match_limit = src_end - LZ4_LAST_LITERALS;

        htab[lz4_hash_u32(lz4_read_u32_le(ip))] = 0U;
        ip++;

        uint32_t step_counter = (1U << LZ4_SKIP_TRIGGER);

        while (ip <= mflimit) {
            uint32_t h = lz4_hash_u32(lz4_read_u32_le(ip));
            uint32_t ref_idx = htab[h];
            uint32_t cur_idx = (uint32_t)(ip - src);
            htab[h] = cur_idx;

            const uint8_t *ref = src + ref_idx;
            if (cur_idx > ref_idx &&
                (cur_idx - ref_idx) <= LZ4_MAX_DISTANCE &&
                lz4_read_u32_le(ref) == lz4_read_u32_le(ip)) {
                while (ip > anchor && ref > src && ip[-1] == ref[-1]) {
                    ip--;
                    ref--;
                }

                const size_t lit_len = (size_t)(ip - anchor);
                const uint16_t offset = (uint16_t)(ip - ref);
                const uint8_t *match_start = ip;
                ip += LZ4_MIN_MATCH;
                ref += LZ4_MIN_MATCH;

                while (ip < match_limit && *ip == *ref) {
                    ip++;
                    ref++;
                }

                const size_t match_len = (size_t)(ip - match_start);
                const size_t match_extra = match_len - LZ4_MIN_MATCH;

                const size_t seq_bytes = 1U
                    + lz4_ext_len_bytes(lit_len)
                    + lit_len
                    + 2U
                    + lz4_ext_len_bytes(match_extra);

                if (seq_bytes > (size_t)(dst_end - op)) {
                    return 0;
                }

                uint8_t token = (lit_len >= 15U) ? (uint8_t)(15U << 4)
                                                 : (uint8_t)(lit_len << 4);
                token |= (match_extra >= 15U) ? 15U : (uint8_t)match_extra;
                *op++ = token;

                if (lit_len >= 15U) {
                    size_t rem = lit_len - 15U;
                    while (rem >= 255U) {
                        *op++ = 255U;
                        rem -= 255U;
                    }
                    *op++ = (uint8_t)rem;
                }

                if (lit_len > 0U) {
                    memcpy(op, anchor, lit_len);
                    op += lit_len;
                }

                op[0] = (uint8_t)(offset & 0xFFU);
                op[1] = (uint8_t)((offset >> 8) & 0xFFU);
                op += 2;

                if (match_extra >= 15U) {
                    size_t rem = match_extra - 15U;
                    while (rem >= 255U) {
                        *op++ = 255U;
                        rem -= 255U;
                    }
                    *op++ = (uint8_t)rem;
                }

                anchor = ip;
                step_counter = (1U << LZ4_SKIP_TRIGGER);

                if (ip > mflimit) {
                    break;
                }
                htab[lz4_hash_u32(lz4_read_u32_le(ip - 2))] =
                    (uint32_t)((ip - 2) - src);
                continue;
            }

            uint32_t step = step_counter >> LZ4_SKIP_TRIGGER;
            step_counter++;
            ip += step;
        }
    }

    const size_t last_lits = (size_t)(src_end - anchor);
    const size_t tail_bytes = 1U + lz4_ext_len_bytes(last_lits) + last_lits;
    if (tail_bytes > (size_t)(dst_end - op)) {
        return 0;
    }

    if (last_lits >= 15U) {
        *op++ = (uint8_t)(15U << 4);
        size_t rem = last_lits - 15U;
        while (rem >= 255U) {
            *op++ = 255U;
            rem -= 255U;
        }
        *op++ = (uint8_t)rem;
    } else {
        *op++ = (uint8_t)(last_lits << 4);
    }

    if (last_lits > 0U) {
        memcpy(op, anchor, last_lits);
        op += last_lits;
    }

    return (int)(op - dst);
}

int zram_lz4_decompress(const uint8_t *src, size_t src_len,
                        uint8_t *dst, size_t dst_cap)
{
    if ((src_len > 0U && src == NULL) || (dst_cap > 0U && dst == NULL)) {
        return -1;
    }
    if (dst_cap > (size_t)INT_MAX) {
        return -1;
    }
    if (src_len == 0U) {
        return 0;
    }

    const uint8_t *ip = src;
    const uint8_t *const src_end = src + src_len;
    uint8_t *op = dst;
    uint8_t *const dst_end = dst + dst_cap;

    while (ip < src_end) {
        const uint8_t token = *ip++;
        size_t lit_len = (size_t)(token >> 4);

        if (lit_len == 15U) {
            uint8_t s = 0;
            do {
                if (ip >= src_end) {
                    return -1;
                }
                s = *ip++;
                if (lit_len > (size_t)(dst_end - op) ||
                    (size_t)s > (size_t)(dst_end - op) - lit_len) {
                    return -1;
                }
                lit_len += (size_t)s;
            } while (s == 255U);
        }

        if (lit_len > (size_t)(src_end - ip) ||
            lit_len > (size_t)(dst_end - op)) {
            return -1;
        }

        if (lit_len > 0U) {
            memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }

        if (ip == src_end) {
            break;
        }

        if ((size_t)(src_end - ip) < 2U) {
            return -1;
        }
        const size_t offset = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;

        if (offset == 0U || offset > (size_t)(op - dst)) {
            return -1;
        }

        size_t match_len = (size_t)(token & 0x0FU) + LZ4_MIN_MATCH;
        if ((token & 0x0FU) == 15U) {
            uint8_t s = 0;
            do {
                if (ip >= src_end) {
                    return -1;
                }
                s = *ip++;
                if (match_len > (size_t)(dst_end - op) ||
                    (size_t)s > (size_t)(dst_end - op) - match_len) {
                    return -1;
                }
                match_len += (size_t)s;
            } while (s == 255U);
        }

        if (match_len > (size_t)(dst_end - op)) {
            return -1;
        }

        const uint8_t *ref = op - offset;
        if (offset >= match_len) {
            memcpy(op, ref, match_len);
            op += match_len;
        } else {
            for (size_t i = 0; i < match_len; ++i) {
                op[i] = ref[i];
            }
            op += match_len;
        }
    }

    return (int)(op - dst);
}
