// Checks rust/swcore's shader archive parsers against runtime/nvn/shader_archive.c's (built into this test twice: the
// C one with its names prefixed ref_, and with -DSW_RUST): the same RomFS scanned both ways must give the same shaders
// (code, hash, sizes), programs and sources. Then the Rust parsers alone on damaged copies of the archives (bytes
// flipped, cut short): they must come back without a crash.
//   make build/test_shader_archive_rust && build/test_shader_archive_rust extracted/romfs [seed]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/shader_archive.h"

size_t maxwell_binary_size(const uint8_t *blob, size_t max_size, int stage) { (void)blob, (void)stage; return max_size; }

bool ref_shader_archive_scan(const char *, SaSet *, void (*)(float, void *), void *, char *, size_t);
void ref_shader_archive_free(SaSet *);

typedef struct {
    void *set;
    int (*add_shader)(void *, int, const uint8_t *, size_t, const uint8_t *, size_t, int);
    void (*add_program)(void *, int, int, int, int);
    int (*add_source)(void *, const char *);
} SaHooks;
void sw_shader_archive_scan(const SaHooks *h, const char *path, const uint8_t *d, size_t n, int depth);

static uint64_t g_rng;
static uint32_t rnd(uint32_t n) {  // splitmix64, [0, n)
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (uint32_t)((z ^ (z >> 31)) % n);
}

// (fuzz) the hooks only count, and check what they get lies inside the buffer
static const uint8_t *g_lo, *g_hi;
static long g_calls, g_bad;
static int f_shader(void *s, int st, const uint8_t *c, size_t n, const uint8_t *ctl, size_t cn, int src) {
    (void)s, (void)st, (void)src;
    g_calls++;
    if (c < g_lo || c + n > g_hi || ctl < g_lo || ctl + cn > g_hi) g_bad++;
    return (int)(g_calls & 7) - 1;
}
static void f_program(void *s, int a, int b, int c, int src) { (void)s, (void)a, (void)b, (void)c, (void)src; }
static int f_source(void *s, const char *p) { (void)s; return (int)strlen(p) & 3; }

int main(int argc, char **argv) {
    const char *romfs = argc > 1 ? argv[1] : "extracted/romfs";
    g_rng = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    SaSet a, b;
    char why[512];
    if (!ref_shader_archive_scan(romfs, &a, NULL, NULL, why, sizeof why)) { fprintf(stderr, "C: %s\n", why); return 1; }
    if (!shader_archive_scan(romfs, &b, NULL, NULL, why, sizeof why)) { fprintf(stderr, "Rust: %s\n", why); return 1; }
    printf("C: %d shaders, %d programs, %d sources; Rust: %d, %d, %d\n", a.nshaders, a.nprograms, a.nsources, b.nshaders,
           b.nprograms, b.nsources);
    if (a.nshaders != b.nshaders || a.nprograms != b.nprograms || a.nsources != b.nsources || a.files != b.files ||
        a.bytes != b.bytes) { fprintf(stderr, "counts differ\n"); return 1; }
    for (int i = 0; i < a.nshaders; i++) {
        const SaShader *x = &a.shaders[i], *y = &b.shaders[i];
        if (x->stage != y->stage || x->size != y->size || x->max_size != y->max_size || x->hash != y->hash ||
            x->source != y->source || x->shared != y->shared || memcmp(x->local, y->local, sizeof x->local) ||
            memcmp(x->code, y->code, x->size)) { fprintf(stderr, "shader %d differs\n", i); return 1; }
    }
    for (int i = 0; i < a.nprograms; i++)
        if (memcmp(&a.programs[i], &b.programs[i], sizeof a.programs[i])) { fprintf(stderr, "program %d differs\n", i); return 1; }
    for (int i = 0; i < a.nsources; i++)
        if (strcmp(a.sources[i], b.sources[i])) { fprintf(stderr, "source %d differs: %s / %s\n", i, a.sources[i], b.sources[i]); return 1; }
    printf("same shaders, programs and sources\n");

    // damaged copies of real archives (argv[3..]: files; the default, a few of BOTW's): bytes flipped, words set to
    // offsets and to huge values, cut short
    static const char *def[] = {"Pack/Bootup.pack", "Effect/Enemy_SiteBoss_Sword.sesetlist", "Effect/AncientBall.sesetlist",
                                "Layout/BootUp.sblarc"};
    long cases = 0;
    int nf = argc > 3 ? argc - 3 : 4;
    for (int fi = 0; fi < nf; fi++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", romfs, argc > 3 ? argv[3 + fi] : def[fi]);
        FILE *f = fopen(path, "rb");
        if (!f) { printf("fuzz: no %s\n", path); continue; }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > (64 << 20)) size = 64 << 20;
        uint8_t *orig = malloc((size_t)size), *buf = malloc((size_t)size);
        if (fread(orig, 1, (size_t)size, f) != (size_t)size) size = 0;
        fclose(f);
        long before = g_calls;
        for (int i = 0; i < (size > (4 << 20) ? 40 : 400); i++) {
            size_t n = rnd(4) ? (size_t)size : 16 + rnd((uint32_t)size);
            memcpy(buf, orig, n);
            int damage = i ? 1 + rnd(32) : 0;  // (the first: as it is)
            for (int k = 0; k < damage; k++) {
                size_t at = rnd((uint32_t)(n > 8 ? n - 8 : 1));
                uint32_t v = rnd(3) == 0 ? rnd(256) : rnd(2) ? rnd((uint32_t)n) : ~0u - rnd(256);
                if (rnd(2)) buf[at] = (uint8_t)v; else memcpy(buf + at, &v, 4);
            }
            bool decoded = !memcmp(buf, "Yaz0", 4) || !memcmp(buf, "SARC", 4);  // (may hand out code from a decoded copy)
            g_lo = decoded ? NULL : buf, g_hi = decoded ? (const uint8_t *)UINTPTR_MAX : buf + n;
            SaHooks h = {NULL, f_shader, f_program, f_source};
            sw_shader_archive_scan(&h, "fuzz", buf, n, 0);
            cases++;
        }
        printf("fuzz %s: %ld shaders handed out\n", argc > 3 ? argv[3 + fi] : def[fi], g_calls - before);
        free(orig), free(buf);
    }
    printf("fuzz: %ld damaged files, %ld shaders handed out, %ld outside the buffer\n", cases, g_calls, g_bad);
    ref_shader_archive_free(&a);
    shader_archive_free(&b);
    return g_bad ? 1 : 0;
}
