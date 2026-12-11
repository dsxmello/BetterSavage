// Checks rust/swcore's LZ4 (sw_lz4_decompress) against runtime/lz4.h's C one on the game's NSO segments (the same
// bytes out), then the Rust one alone on damaged copies (bytes flipped, cut short): it must stop without a crash and
// never write past dst (a guard after it).
//   make build/test_lz4_rust && build/test_lz4_rust extracted/exefs [seed]
#define SW_LZ4_C
#include "lz4.h"

#include <stdio.h>
#include <stdlib.h>

size_t sw_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);

static uint64_t g_rng;
static uint32_t rnd(uint32_t n) {  // splitmix64, [0, n)
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (uint32_t)((z ^ (z >> 31)) % n);
}
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "extracted/exefs";
    g_rng = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    static const char *mods[] = {"main", "subsdk0", "sdk", "rtld"};
    int segs = 0, fails = 0;
    long fuzz = 0;
    for (int m = 0; m < 4; m++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, mods[m]);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *nso = malloc((size_t)n);
        if (fread(nso, 1, (size_t)n, f) != (size_t)n) n = 0;
        fclose(f);
        if (n < 0x100 || rd32(nso) != 0x304f534e) { free(nso); continue; }  // "NSO0"
        for (int s = 0; s < 3; s++) {
            uint32_t off = rd32(nso + 0x10 + 16 * s), size = rd32(nso + 0x18 + 16 * s), csize = rd32(nso + 0x60 + 4 * s);
            if (!(rd32(nso + 0xC) >> s & 1) || off + (uint64_t)csize > (uint64_t)n) continue;  // (not compressed)
            uint8_t *a = malloc(size), *b = malloc(size + 64);
            size_t na = lz4_decompress(nso + off, csize, a, size), nb = sw_lz4_decompress(nso + off, csize, b, size);
            segs++;
            if (na != nb || memcmp(a, b, na) || na != size) {
                fprintf(stderr, "%s segment %d: C %zu, Rust %zu of %u bytes\n", mods[m], s, na, nb, size);
                fails++;
            }
            // damaged copies (a shorter piece of the segment, so many cases run)
            uint32_t piece = csize < (256u << 10) ? csize : (256u << 10);
            uint8_t *src = malloc(piece);
            for (int i = 0; i < 300; i++, fuzz++) {
                uint32_t len = 1 + rnd(piece);
                memcpy(src, nso + off, len);
                for (int k = rnd(16); k; k--) src[rnd(len)] = rnd(3) ? (uint8_t)rnd(256) : 0xFF;
                uint32_t cap = 1 + rnd(size < (4u << 20) ? size : (4u << 20));
                memset(b + 0, 0, 0);
                uint8_t *dst = malloc(cap + 64);
                memset(dst + cap, 0xA5, 64);
                size_t got = sw_lz4_decompress(src, len, dst, cap);
                for (int g = 0; g < 64; g++) if (dst[cap + g] != 0xA5 || got > cap) { fprintf(stderr, "wrote past dst\n"); return 1; }
                free(dst);
            }
            free(src), free(a), free(b);
        }
        free(nso);
    }
    printf("%d segments the same (%d differ); %ld damaged copies, no write past dst\n", segs, fails, fuzz);
    return segs && !fails ? 0 : 1;
}
