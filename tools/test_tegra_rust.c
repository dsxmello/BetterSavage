// Checks rust/swcore's Tegra block-linear layout against runtime/nvn/tegra.c (built into this test with its names
// prefixed ref_): random formats and sizes, every layout value and every swizzled / deswizzled byte must match.
//   make build/test_tegra_rust && build/test_tegra_rust [seed]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/tegra.h"

#define REF(f) ref_##f
uint32_t REF(tegra_default_block_height_log2)(uint32_t);
void REF(tegra_layout_init)(TexLayout *);
LevelLayout REF(tegra_level)(const TexLayout *, uint32_t);
uint64_t REF(tegra_layer_size)(const TexLayout *);
uint64_t REF(tegra_total_size)(const TexLayout *);
void REF(tegra_deswizzle)(const uint8_t *, uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
void REF(tegra_swizzle)(const uint8_t *, uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

static uint64_t g_rng;
static uint32_t rnd(uint32_t n) {  // splitmix64, [0, n)
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (uint32_t)((z ^ (z >> 31)) % n);
}

#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "mismatch case %d: ", i); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return 1; } } while (0)

int main(int argc, char **argv) {
    g_rng = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
    static const FormatInfo fmts[] = {{1, 1, 1, 0, "r8"},   {2, 1, 1, 0, "rg8"},     {4, 1, 1, 0, "rgba8"},
                                      {8, 1, 1, 0, "rgba16"}, {16, 1, 1, 0, "rgba32"}, {8, 4, 4, 4, "bc1"},
                                      {16, 4, 4, 4, "bc3"},  {16, 8, 8, 4, "astc8"},  {16, 12, 10, 4, "astc12x10"}};
    uint64_t bytes = 0;
    for (int i = 0; i < 1000; i++) {
        // the game's own formats (runtime/nvn/formats.c) half the time, the made-up ones the rest
        const FormatInfo *f = rnd(2) ? nvn_format_info(rnd(0x110)) : &fmts[rnd(sizeof fmts / sizeof *fmts)];
        uint32_t big = rnd(10) ? 0 : 16384;
        TexLayout a = {.width = 1 + rnd(big ? big : i % 3 ? 300 : 2100), .height = 1 + rnd(big ? big : i % 3 ? 300 : 2100),
                       .depth = rnd(4) ? 1 : 1 + rnd(40), .layers = rnd(3) ? 1 : rnd(8), .levels = 1 + rnd(16), .fmt = f};
        TexLayout b = a;
        REF(tegra_layout_init)(&a);
        tegra_layout_init(&b);
        CHECK(a.block_height_log2 == b.block_height_log2 && a.block_depth_log2 == b.block_depth_log2, "layout_init");
        // packaged textures (BNTX) set their own block height, up to 5 (objects.c builder_layout)
        if (!rnd(3)) a.block_height_log2 = b.block_height_log2 = rnd(6);
        CHECK(REF(tegra_default_block_height_log2)(a.height) == tegra_default_block_height_log2(a.height), "default bh");
        CHECK(REF(tegra_layer_size)(&a) == tegra_layer_size(&a), "layer_size");
        CHECK(REF(tegra_total_size)(&a) == tegra_total_size(&a), "total_size");
        for (uint32_t l = 0; l < a.levels; l++) {
            LevelLayout x = REF(tegra_level)(&a, l), y = tegra_level(&a, l);
            CHECK(x.offset == y.offset && x.w == y.w && x.h == y.h && x.d == y.d && x.wb == y.wb && x.hb == y.hb &&
                      x.block_height_log2 == y.block_height_log2 && x.block_depth_log2 == y.block_depth_log2,
                  "level %u", l);  // (field by field: the struct's tail padding isn't a value)
            if (l != 0 && rnd(3)) continue;
            // one level's surface both ways, from random bytes
            uint64_t sw = REF(tegra_layer_size)(&a), lin = (uint64_t)x.wb * f->bpb * x.hb * x.d;
            if (sw > (64u << 20) || lin > (64u << 20)) continue;
            uint8_t *src = malloc(sw + lin), *o1 = calloc(1, sw + lin), *o2 = calloc(1, sw + lin);
            for (uint64_t k = 0; k < sw + lin; k++) src[k] = (uint8_t)rnd(256);
            REF(tegra_deswizzle)(src, o1, x.wb, x.hb, x.d, f->bpb, x.block_height_log2, x.block_depth_log2);
            tegra_deswizzle(src, o2, x.wb, x.hb, x.d, f->bpb, x.block_height_log2, x.block_depth_log2);
            CHECK(!memcmp(o1, o2, lin), "deswizzle level %u", l);
            memset(o1, 0, sw + lin), memset(o2, 0, sw + lin);
            REF(tegra_swizzle)(src, o1, x.wb, x.hb, x.d, f->bpb, x.block_height_log2, x.block_depth_log2);
            tegra_swizzle(src, o2, x.wb, x.hb, x.d, f->bpb, x.block_height_log2, x.block_depth_log2);
            CHECK(!memcmp(o1, o2, sw + lin), "swizzle level %u", l);
            bytes += lin;
            free(src), free(o1), free(o2);
        }
    }
    printf("ok: 1000 layouts, %llu MB copied both ways\n", (unsigned long long)(bytes >> 20));
    return 0;
}
