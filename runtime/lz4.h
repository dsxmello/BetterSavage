// LZ4 block decompression (NSO segments: loader.c, nvn/shader_archive.c).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Bytes written to dst; less than dstlen when src is short or damaged.
#if defined(SW_RUST) && !defined(SW_LZ4_C)
// SW_RUST: rust/swcore/src/lz4.rs (every read checked; the C one below reads past src on damaged data)
size_t sw_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
#define lz4_decompress sw_lz4_decompress
#else
static inline size_t lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { b = *s++; lit += b; } while (b == 255); }
        if (d + lit > de || s + lit > se) break;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        uint8_t *m = d - off;
        if (m < dst || d + ml > de) break;
        while (ml--) *d++ = *m++;
    }
    return d - dst;
}
#endif
