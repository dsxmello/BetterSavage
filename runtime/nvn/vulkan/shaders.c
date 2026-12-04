// Translated NVN programs (with their cache), shader modules, descriptor layouts from the SPIR-V itself, built-in
// shaders. GLSL -> SPIR-V is in spirv.c.
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <SDL3/SDL_timer.h>

#include "../shader_archive.h"
#include "shaders.h"

// What the translated shaders depend on besides their binaries: the translator's sources (maxwell_translator_id)
// and the GLSL -> SPIR-V step's (vk_spirv_id). Caches built from translated shaders (cache/xlate, the pipeline cache,
// the pipeline list) are valid for one value of this only; both ids are hashes of those sources (Makefile), so
// builds that do not change them keep the caches.
const char *vk_shader_version(void) {
    static char v[64];
    if (!v[0]) snprintf(v, sizeof v, "%s/%s", maxwell_translator_id(), vk_spirv_id());
    return v;
}

// The shader and pipeline caches live in cache/ under the data root (the working directory), or in the folder
// SAVAGEWIND_CACHE_DIR names (tests that must not touch the player's caches).
const char *vk_cache_dir(void) {
    static const char *dir;
    if (!dir) {
        const char *e = getenv("SAVAGEWIND_CACHE_DIR");
        dir = e && *e ? e : "cache";
        mkdir(dir, 0755);
    }
    return dir;
}

void vk_cache_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", vk_cache_dir(), name);
}

#ifdef __ORBIS__
// (PS4) The package's shader cache: one file (/app0/cache/shaders.pack, ps4/pack_cache.py) of the translations and
// SPIR-V made on the PC (their ids are the same on both) - 28,000 loose files in the package cost ~14 ms an open.
// "SWPK0001", u32 count, u32 0, then count entries {u64 FNV-1a of the name, u64 offset, u32 size, u32 0} sorted by
// hash, then the files.
typedef struct { uint64_t h, off; uint32_t n, pad; } PackEnt;
static pthread_mutex_t pack_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *pack_f;
static PackEnt *pack_ent;
static uint32_t pack_n;

// Files read ahead (vk_pack_prefetch): by name hash, until vk_pack_prefetch_free
typedef struct { uint64_t h; void *buf; uint32_t n; } PackPre;
static PackPre *pack_pre;
static uint32_t pack_pre_cap;

static uint64_t pack_hash(const char *name) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *p = name; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    return h ? h : 1;  // (0 marks a free slot; the packer's hashes of real names are never 0)
}

static FILE *mem_file(const void *buf, uint32_t n) {
    FILE *m = fmemopen(NULL, n ? n : 1, "w+");  // (its own buffer, freed by fclose)
    if (m && (fwrite(buf, 1, n, m) != n || fseek(m, 0, SEEK_SET))) { fclose(m); m = NULL; }
    return m;
}

static void pack_open(void) {  // (pack_lock held)
    static bool tried;
    if (!tried) {
        tried = true;
        pack_f = fopen("/app0/cache/shaders.pack", "rb");
        char magic[8];
        uint32_t hd[2];
        if (pack_f && fread(magic, 8, 1, pack_f) == 1 && !memcmp(magic, "SWPK0001", 8) && fread(hd, 8, 1, pack_f) == 1 &&
            (pack_ent = malloc(sizeof *pack_ent * (hd[0] ? hd[0] : 1))) && fread(pack_ent, sizeof *pack_ent, hd[0], pack_f) == hd[0])
            pack_n = hd[0];
        LOG("[shader] package shader cache: %u files\n", pack_n);
    }
}

static int pack_find(uint64_t h) {  // (pack_lock held) the entry, or -1
    uint32_t a = 0, b = pack_n;
    while (a < b) { uint32_t m = (a + b) / 2; if (pack_ent[m].h < h) a = m + 1; else b = m; }
    return a < pack_n && pack_ent[a].h == h ? (int)a : -1;
}

static FILE *pack_read(const char *name) {
    uint64_t h = pack_hash(name);
    pthread_mutex_lock(&pack_lock);
    pack_open();
    if (pack_pre_cap) {
        for (uint32_t i = (uint32_t)h & (pack_pre_cap - 1); pack_pre[i].h; i = (i + 1) & (pack_pre_cap - 1))
            if (pack_pre[i].h == h) {
                FILE *m = mem_file(pack_pre[i].buf, pack_pre[i].n);
                pthread_mutex_unlock(&pack_lock);
                return m;
            }
    }
    uint32_t a = 0, b = pack_n;
    while (a < b) { uint32_t m = (a + b) / 2; if (pack_ent[m].h < h) a = m + 1; else b = m; }
    void *buf = NULL;
    uint32_t n = 0;
    if (a < pack_n && pack_ent[a].h == h && (buf = malloc(pack_ent[a].n ? pack_ent[a].n : 1))) {
        n = pack_ent[a].n;
        if (fseek(pack_f, (long)pack_ent[a].off, SEEK_SET) || fread(buf, 1, n, pack_f) != n) { free(buf); buf = NULL; }
    }
    pthread_mutex_unlock(&pack_lock);
    if (!buf) return NULL;
    FILE *m = mem_file(buf, n);
    free(buf);
    return m;
}

static int off_cmp(const void *a, const void *b) {
    uint64_t x = (*(const PackEnt *const *)a)->off, y = (*(const PackEnt *const *)b)->off;
    return x < y ? -1 : x > y;
}
#endif

// (PS4) These package cache files read now, in the order they lie in the file: the pipeline pre-warm's thousands of
// reads one by one, in hash order, were a disk seek each (29 s on the console's hard disk). Elsewhere nothing.
void vk_pack_prefetch(char (*names)[96], int n) {
#ifdef __ORBIS__
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&pack_lock);
    pack_open();
    PackEnt **want = malloc(sizeof *want * (size_t)(n ? n : 1));
    int nw = 0;
    for (int i = 0; i < n; i++) {
        char path[512];
        vk_cache_path(path, sizeof path, names[i]);
        if (!access(path, R_OK)) continue;  // (the console's own cache has it: read from there)
        int k = pack_find(pack_hash(names[i]));
        if (k >= 0) want[nw++] = &pack_ent[k];
    }
    qsort(want, (size_t)nw, sizeof *want, off_cmp);
    uint32_t cap = pack_pre_cap ? pack_pre_cap : 1024;
    while (cap < 2u * (uint32_t)nw + 2u * (pack_pre_cap / 2)) cap *= 2;
    if (cap != pack_pre_cap) {
        PackPre *t = calloc(cap, sizeof *t);
        for (uint32_t i = 0; i < pack_pre_cap; i++)
            if (pack_pre[i].h) {
                uint32_t j = (uint32_t)pack_pre[i].h & (cap - 1);
                while (t[j].h) j = (j + 1) & (cap - 1);
                t[j] = pack_pre[i];
            }
        free(pack_pre);
        pack_pre = t;
        pack_pre_cap = cap;
    }
    uint64_t bytes = 0;
    int got = 0;
    for (int i = 0; i < nw; i++) {
        uint32_t j = (uint32_t)want[i]->h & (pack_pre_cap - 1);
        while (pack_pre[j].h && pack_pre[j].h != want[i]->h) j = (j + 1) & (pack_pre_cap - 1);
        if (pack_pre[j].h) continue;  // (twice in the list)
        void *buf = malloc(want[i]->n ? want[i]->n : 1);
        if (!buf || fseek(pack_f, (long)want[i]->off, SEEK_SET) || fread(buf, 1, want[i]->n, pack_f) != want[i]->n) {
            free(buf);
            continue;
        }
        pack_pre[j] = (PackPre){want[i]->h, buf, want[i]->n};
        bytes += want[i]->n;
        got++;
    }
    pthread_mutex_unlock(&pack_lock);
    free(want);
    LOG("[shader] package cache: %d files read ahead (%.1f MB) in %.0f ms\n", got, bytes / 1048576.0, (SDL_GetTicksNS() - t0) / 1e6);
#else
    (void)names, (void)n;
#endif
}

void vk_pack_prefetch_free(void) {
#ifdef __ORBIS__
    pthread_mutex_lock(&pack_lock);
    for (uint32_t i = 0; i < pack_pre_cap; i++) free(pack_pre[i].buf);
    free(pack_pre);
    pack_pre = NULL;
    pack_pre_cap = 0;
    pthread_mutex_unlock(&pack_lock);
#endif
}

// (spirv.c's src_hash: kept out of spirv.c, whose own hash is the SPIR-V cache's id)
void vk_spirv_cache_name(const char *src, int stage, char *out, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)stage;
    for (const char *p = vk_spirv_id(); *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    for (const char *p = src; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    snprintf(out, n, "spirv/%s/%016llx.spz", vk_cache_dir_id(vk_spirv_id()), (unsigned long long)h);
}

void vk_xlate_cache_name(uint64_t id, char *out, size_t n) {
    snprintf(out, n, "xlate/%s/%016llx.xlz", vk_cache_dir_id(maxwell_translator_id()), (unsigned long long)id);
}

// A cache file to read: the cache folder's, else (PS4) the package's (pack_read)
FILE *vk_cache_read(const char *name) {
    char path[512];
    vk_cache_path(path, sizeof path, name);
    FILE *f = fopen(path, "rb");
#ifdef __ORBIS__
    if (!f) f = pack_read(name);
#endif
    return f;
}

// ---- translated shaders (Maxwell -> GLSL): 1-4 ms each in the open world, on the GPU thread while compiles are
// synchronous, and programs share their vertex and fragment shaders. Kept in memory by stage, binary and key, and on
// disk as cache/xlate/<hash>.bin, so a shader seen in an earlier session costs a file read. The hash covers the bytes
// the translator reads, the key and the translator's build (a new build of translate.c starts over).
// The hash is also the translation's id (vk_translate_id): the pipeline list (exec.c) names shaders by it.
typedef struct { char magic[4]; uint32_t info_size, msl_len, bin_size; ShaderKey key; int32_t stage; } XlateHeader;
#define XLATE_TAB 16384
static struct { uint64_t h; ShaderInfo *si; } xlate_tab[XLATE_TAB];
static struct { const ShaderInfo *si; uint64_t h; } xlate_ids[XLATE_TAB];  // the other way round
static pthread_mutex_t xlate_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t hash64(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h ^ (h >> 32);
}

// want: the header the file must have (all but msl_len), or NULL to take the one in the file (by id: the hash
// covers it) when it is sane and of that stage.
// A file: the header, the ShaderInfo, the GLSL's deflated size and the GLSL deflated (zlib: a sixth of the size). In
// cache/xlate/<id>/ (the translator's id, vk_cache_dir_id): another build's folder is removed (vk_cache_cleanup).
static void xlate_path(char *path, size_t n, uint64_t h) {
    char name[96];
    snprintf(name, sizeof name, "xlate/%s/%016llx.xlz", vk_cache_dir_id(maxwell_translator_id()), (unsigned long long)h);
    vk_cache_path(path, n, name);
}

static ShaderInfo *xlate_load(uint64_t h, const XlateHeader *want, int stage) {
    char name[96];
    vk_xlate_cache_name(h, name, sizeof name);
    FILE *f = vk_cache_read(name);
    if (!f) return NULL;
    XlateHeader hd;
    ShaderInfo *si = NULL;
    bool ok = fread(&hd, sizeof hd, 1, f) == 1 && hd.msl_len < (64u << 20);
    if (ok && want)
        ok = !memcmp(&hd, want, offsetof(XlateHeader, msl_len)) && hd.bin_size == want->bin_size &&
             !memcmp(&hd.key, &want->key, sizeof hd.key) && hd.stage == want->stage;
    else if (ok)
        ok = !memcmp(hd.magic, "SWX2", 4) && hd.info_size == sizeof(ShaderInfo) && hd.stage == stage && hd.msl_len;
    uint32_t zn = 0;
    if (ok) {
        si = malloc(sizeof *si);
        char *msl = malloc(hd.msl_len + 1);
        uint8_t *z = NULL;
        bool got = si && msl && fread(si, sizeof *si, 1, f) == 1 && fread(&zn, 4, 1, f) == 1 && zn < (64u << 20) &&
                   (z = malloc(zn ? zn : 1)) && fread(z, 1, zn, f) == zn && si->stage == hd.stage;
        uLongf len = hd.msl_len;
        if (got && uncompress((Bytef *)msl, &len, z, zn) == Z_OK && len == hd.msl_len) {
            msl[hd.msl_len] = 0;
            si->msl = msl;
        } else {
            free(si);
            free(msl);
            si = NULL;
        }
        free(z);
    }
    fclose(f);
    return si;
}

// Into the tables (xlate_lock held): the first translation stored under h wins, so that every caller gets the
// same ShaderInfo for the same id. Returns that one (si freed when another was there first).
static ShaderInfo *xlate_keep(uint64_t h, ShaderInfo *si) {
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    if (xlate_tab[slot].h == h) {
        if (xlate_tab[slot].si != si) maxwell_free(si);
        return xlate_tab[slot].si;
    }
    if (xlate_tab[slot].h) return si;  // (full: not kept)
    xlate_tab[slot].h = h;
    xlate_tab[slot].si = si;
    uint32_t r = (uint32_t)(((uintptr_t)si >> 4) * 0x9E3779B1u) & (XLATE_TAB - 1);
    for (probes = 0; xlate_ids[r].si && probes < XLATE_TAB; probes++) r = (r + 1) & (XLATE_TAB - 1);
    if (!xlate_ids[r].si) { xlate_ids[r].si = si; xlate_ids[r].h = h; }
    return si;
}

uint64_t vk_translate_id(const ShaderInfo *si) {
    uint64_t h = 0;
    pthread_mutex_lock(&xlate_lock);
    uint32_t r = (uint32_t)(((uintptr_t)si >> 4) * 0x9E3779B1u) & (XLATE_TAB - 1);
    for (uint32_t probes = 0; xlate_ids[r].si && probes < XLATE_TAB; probes++, r = (r + 1) & (XLATE_TAB - 1))
        if (xlate_ids[r].si == si) { h = xlate_ids[r].h; break; }
    pthread_mutex_unlock(&xlate_lock);
    return h;
}

ShaderInfo *vk_translate_load_id(uint64_t id, int stage) {
    if (!id) return NULL;
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)id & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != id && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == id ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    if (si) return si->stage == stage ? si : NULL;
    si = xlate_load(id, NULL, stage);
    if (!si) return NULL;
    pthread_mutex_lock(&xlate_lock);
    si = xlate_keep(id, si);
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

static void xlate_store(uint64_t h, const XlateHeader *hd, const ShaderInfo *si) {
    static int made;
    char path[512], tmp[540], name[96];
    if (!made) {
        made = 1;
        vk_cache_path(path, sizeof path, "xlate");
        mkdir(path, 0755);
        snprintf(name, sizeof name, "xlate/%s", vk_cache_dir_id(maxwell_translator_id()));
        vk_cache_path(path, sizeof path, name);
        mkdir(path, 0755);
    }
    xlate_path(path, sizeof path, h);
    snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)si);
    uLongf zn = compressBound(hd->msl_len);
    uint8_t *z = malloc(zn);
    if (!z) return;
    bool ok = compress2(z, &zn, (const Bytef *)si->msl, hd->msl_len, 1) == Z_OK;
    ShaderInfo copy = *si;
    copy.msl = NULL;
    uint32_t zn32 = (uint32_t)zn;
    FILE *f = ok ? fopen(tmp, "wb") : NULL;
    ok = f && fwrite(hd, sizeof *hd, 1, f) == 1 && fwrite(&copy, sizeof copy, 1, f) == 1 && fwrite(&zn32, 4, 1, f) == 1 &&
         fwrite(z, 1, zn, f) == zn;
    if (f && fclose(f)) ok = false;
    free(z);
    if (f && (!ok || rename(tmp, path) != 0)) remove(tmp);  // (another thread may have stored it first)
}

// A cache folder's name for an id (TRANSLATOR_ID / SPIRV_ID are 16 hex digits; built without the Makefile, a date)
const char *vk_cache_dir_id(const char *id) {
    static __thread char out[2][20];
    static __thread int k;
    char *o = out[k++ & 1];
    bool hex = strlen(id) == 16;
    for (const char *p = id; *p && hex; p++) hex = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f');
    if (hex) snprintf(o, 20, "%s", id);
    else snprintf(o, 20, "%016llx", (unsigned long long)hash64(0xcbf29ce484222325ull, id, strlen(id)));
    return o;
}

// The translations and SPIR-V of other builds (other ids) and of the versions before the folders by id: removed, so
// that updates do not pile them up (the whole game's precompiled shaders are ~0.4 GB). Runs on a thread of its own.
static void *cleanup_thread(void *arg) {
    (void)arg;
    const char *keep[2] = {vk_cache_dir_id(maxwell_translator_id()), vk_cache_dir_id(vk_spirv_id())};
    static const char *const sub[2] = {"xlate", "spirv"};
    int removed = 0;
    for (int i = 0; i < 2; i++) {
        char dir[512];
        vk_cache_path(dir, sizeof dir, sub[i]);
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, keep[i])) continue;
            char path[800];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            struct stat st;
            if (stat(path, &st)) continue;
            if (S_ISDIR(st.st_mode) ? plat_remove_tree(path) : !remove(path)) removed++;
        }
        closedir(d);
    }
    if (removed) LOG("[shader] removed %d shader cache entries of other builds\n", removed);
    return NULL;
}

void vk_cache_cleanup(void) {
    if (getenv("SAVAGEWIND_CACHE_KEEP")) return;  // (a cache folder shared by builds of different translators)
    pthread_t t;
    if (!pthread_create(&t, NULL, cleanup_thread, NULL)) pthread_detach(t);
}

// ---- shader keys. A translation depends on its key only through what the shader uses: the vertex attributes a vertex
// shader reads (their kinds: float, int, uint), the inputs a fragment shader reads (which of them the vertex shader
// provides), the color targets it writes (float, int, uint). vk_key_normalize clears the rest, from the Shader
// Program Header, so that one translation serves draws that differ in state the shader ignores, and so that the key
// a shader gets can be told ahead of time (precompile.c).
uint32_t vk_sph_inputs(const uint8_t *code, int stage) {
    const uint8_t *sph = code + 0x30;
    uint32_t m = 0;
    for (int i = 0; i < 32; i++) {
        // ImapGenericVector at 0x18: 4 bits (x, y, z, w) per attribute in vertex shaders, 2 bits per component in
        // fragment shaders
        bool used = stage == STAGE_VERTEX ? (sph[0x18 + i / 2] >> ((i & 1) * 4)) & 0xF : sph[0x18 + i] != 0;
        if (used) m |= 1u << i;
    }
    return m;
}

void vk_key_normalize(const uint8_t *code, int stage, ShaderKey *k) {
    if (stage == STAGE_VERTEX) {
        uint32_t in = vk_sph_inputs(code, stage);
        for (int i = 0; i < 32; i++)
            if (!((in >> i) & 1)) k->attr_kind[i] = 0;
        memset(k->rt_kind, 0, sizeof k->rt_kind);
        k->vs_out_mask = 0;
        k->shared_size = 0;
    } else if (stage == STAGE_FRAGMENT) {
        uint32_t omap;
        memcpy(&omap, code + 0x30 + 0x48, 4);  // (4 bits per color target)
        for (int rt = 0; rt < 8; rt++)
            if (!((omap >> (rt * 4)) & 0xF)) k->rt_kind[rt] = 0;
        k->vs_out_mask &= vk_sph_inputs(code, stage);
        memset(k->attr_kind, 0, sizeof k->attr_kind);
        k->flip_y = k->depth_minus_one = false;
        k->shared_size = 0;
    } else {
        uint32_t shared = k->shared_size;
        bool glsl = k->glsl;
        memset(k, 0, sizeof *k);
        k->shared_size = shared;
        k->glsl = glsl;
    }
}

// ---- shader key log: cache/vk_shader_keys.list, every (shader binary, key) translated, the binary by
// shader_code_hash (runtime/nvn/shader_archive.c). It does not depend on the translator: the precompilation
// (precompile.c) reads it to know which keys this player's game uses, also after a translator update. One record per
// pair (dropped repeats and damaged records are rewritten away when it is read); new ones are appended by
// vk_keylog_flush (device.c's saver thread, exit).
typedef struct { char magic[8]; uint32_t version, rec_size, key_size, reserved; } KeyLogHeader;
typedef struct { uint64_t code; uint32_t stage, bin_size; ShaderKey key; uint32_t check, reserved; } KeyLogRec;
static pthread_mutex_t keylog_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *keylog_known;
static size_t keylog_cap, keylog_n;
static KeyLogRec *keylog_all, *keylog_pend;
static int keylog_nall, keylog_capall, keylog_npend, keylog_cappend;
static bool keylog_loaded;

static void keylog_header(KeyLogHeader *h) {
    memset(h, 0, sizeof *h);
    memcpy(h->magic, "SWKEYS01", 8);
    h->version = 1;
    h->rec_size = sizeof(KeyLogRec);
    h->key_size = sizeof(ShaderKey);
}

static uint64_t keylog_hash(const KeyLogRec *r) {
    uint64_t h = hash64(0x9E3779B97F4A7C15ull, &r->code, 16);
    h = hash64(h, &r->key, sizeof r->key);
    return h ? h : 1;
}

static bool keylog_add_known(uint64_t h) {  // (keylog_lock held) false: there already
    if ((keylog_n + 1) * 2 > keylog_cap) {
        size_t cap = keylog_cap ? keylog_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < keylog_cap; i++) {
            if (!keylog_known[i]) continue;
            size_t j = keylog_known[i] & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = keylog_known[i];
        }
        free(keylog_known);
        keylog_known = t;
        keylog_cap = cap;
    }
    size_t j = h & (keylog_cap - 1);
    for (; keylog_known[j]; j = (j + 1) & (keylog_cap - 1))
        if (keylog_known[j] == h) return false;
    keylog_known[j] = h;
    keylog_n++;
    return true;
}

static void keylog_push(KeyLogRec **a, int *n, int *cap, const KeyLogRec *r) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        *a = realloc(*a, sizeof **a * (size_t)*cap);
    }
    (*a)[(*n)++] = *r;
}

static void keylog_load(void) {  // (keylog_lock held)
    keylog_loaded = true;
    KeyLogHeader want, h;
    keylog_header(&want);
    char path[512];
    vk_cache_path(path, sizeof path, "vk_shader_keys.list");
    FILE *f = fopen(path, "rb");
    if (!f) return;
    int bad = 0, dup = 0;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(&h, &want, sizeof h);
    KeyLogRec r;
    while (ok && fread(&r, sizeof r, 1, f) == 1) {
        uint64_t rh = keylog_hash(&r);
        if (r.check != (uint32_t)rh) bad++;
        else if (!keylog_add_known(rh)) dup++;
        else keylog_push(&keylog_all, &keylog_nall, &keylog_capall, &r);
    }
    fclose(f);
    if (ok && !bad && !dup) return;
    char tmp[540];  // (another format, damaged or repeated records: written again, the good records only)
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    FILE *o = fopen(tmp, "wb");
    bool w = o && fwrite(&want, sizeof want, 1, o) == 1 &&
             fwrite(keylog_all, sizeof *keylog_all, (size_t)keylog_nall, o) == (size_t)keylog_nall;
    if (o && fclose(o)) w = false;
    if (!w || !vk_replace_file(tmp, path)) remove(tmp);
    LOG("[shader] key log: %d records%s (%d damaged, %d repeated dropped)\n", keylog_nall, ok ? "" : ", older format: started over",
        bad, dup);
}

static void keylog_add(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    KeyLogRec r;
    memset(&r, 0, sizeof r);
    r.code = shader_code_hash(code, max_size, stage, &r.bin_size);
    r.stage = (uint32_t)stage;
    r.key = *key;
    uint64_t h = keylog_hash(&r);
    r.check = (uint32_t)h;
    pthread_mutex_lock(&keylog_lock);
    if (!keylog_loaded) keylog_load();
    if (keylog_add_known(h)) {
        keylog_push(&keylog_all, &keylog_nall, &keylog_capall, &r);
        keylog_push(&keylog_pend, &keylog_npend, &keylog_cappend, &r);
    }
    pthread_mutex_unlock(&keylog_lock);
}

void vk_keylog_flush(void) {
    pthread_mutex_lock(&keylog_lock);
    if (keylog_npend) {
        char path[512];
        vk_cache_path(path, sizeof path, "vk_shader_keys.list");
        FILE *f = fopen(path, "ab");
        if (f) {
            fseek(f, 0, SEEK_END);
            bool ok = true;
            if (ftell(f) == 0) {
                KeyLogHeader h;
                keylog_header(&h);
                ok = fwrite(&h, sizeof h, 1, f) == 1;
            }
            ok = ok && fwrite(keylog_pend, sizeof *keylog_pend, (size_t)keylog_npend, f) == (size_t)keylog_npend;
            if (fclose(f)) ok = false;
            if (ok) keylog_npend = 0;
        }
    }
    pthread_mutex_unlock(&keylog_lock);
}

int vk_keylog_read(VkKeyLogEntry **out) {
    pthread_mutex_lock(&keylog_lock);
    if (!keylog_loaded) keylog_load();
    int n = keylog_nall;
    *out = malloc(sizeof **out * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++)
        (*out)[i] = (VkKeyLogEntry){keylog_all[i].code, keylog_all[i].stage, keylog_all[i].bin_size, keylog_all[i].key};
    pthread_mutex_unlock(&keylog_lock);
    return n;
}

// The translation's id (its cache/xlate name) and the header its file has
static uint64_t xlate_id(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key, XlateHeader *hd) {
    memset(hd, 0, sizeof *hd);
    memcpy(hd->magic, "SWX2", 4);
    hd->info_size = sizeof(ShaderInfo);
    hd->bin_size = (uint32_t)maxwell_binary_size(code, max_size, stage);
    hd->key = *key;
    hd->stage = stage;
    const char *id = maxwell_translator_id();
    uint64_t h = hash64(0xcbf29ce484222325ull, id, strlen(id));
    h = hash64(h, hd, sizeof *hd);
    h = hash64(h, code, hd->bin_size);
    return h ? h : 1;
}

// A translation from cache/xlate only, not kept in memory (maxwell_free it): NULL when it isn't there.
ShaderInfo *vk_xlate_read(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    return xlate_load(h, &hd, stage);
}

// Shader precompilation (precompile.c): the translation and SPIR-V of a shader binary with a key, into the caches
// only (nothing kept in memory). 1 made (translated or compiled), 0 both were cached, -1 failed.
int vk_precompile_one(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key, char *why, size_t nwhy) {
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    keylog_add(code, max_size, stage, key);
    ShaderInfo *si = xlate_load(h, &hd, stage);
    bool made = false;
    if (!si) {
        si = maxwell_translate(code, max_size, stage, key);
        if (!si->msl) {
            snprintf(why, nwhy, "translation failed: %s", si->error);
            maxwell_free(si);
            return -1;
        }
        hd.msl_len = (uint32_t)strlen(si->msl);
        xlate_store(h, &hd, si);
        made = true;
    }
    int r = vk_spirv_ensure(si->msl, stage);
    maxwell_free(si);
    if (r < 0) snprintf(why, nwhy, "GLSL to SPIR-V failed");
    return r < 0 ? -1 : made || r > 0;
}

static bool xlate_off(void) {
    static int off = -1;  // SAVAGEWIND_NO_XLATE_CACHE=1: translate every time
    if (off < 0) off = getenv("SAVAGEWIND_NO_XLATE_CACHE") != NULL;
    return off || maxwell_translation_uncacheable();
}

ShaderInfo *vk_translate_peek(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    if (xlate_off()) return NULL;
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == h ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

ShaderInfo *vk_translate_cached(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    if (xlate_off()) return maxwell_translate(code, max_size, stage, key);
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == h ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    if (si) return si;
    keylog_add(code, max_size, stage, key);
    si = xlate_load(h, &hd, stage);
    if (si && getenv("SAVAGEWIND_XLATE_VERIFY")) {  // (debugging) the cached translation is the one the translator gives
        ShaderInfo *f = maxwell_translate(code, max_size, stage, key);
        ShaderInfo a = *si, b = *f;
        a.msl = b.msl = NULL;
        bool same = f->msl && !strcmp(f->msl, si->msl) && !memcmp(&a, &b, sizeof a);
        static int nlog;
        if (!same && nlog++ < 20) {
            size_t i = 0;
            while (f->msl && si->msl[i] && si->msl[i] == f->msl[i]) i++;
            LOG("[xlate] cached translation differs (stage %d, %zu / %zu bytes, first at %zu, struct %s)\n", stage, strlen(si->msl),
                f->msl ? strlen(f->msl) : 0, i, memcmp(&a, &b, sizeof a) ? "differs" : "same");
        }
        maxwell_free(f);
    }
    if (!si) {
        si = maxwell_translate(code, max_size, stage, key);
        if (!si->msl) return si;
        hd.msl_len = (uint32_t)strlen(si->msl);
        xlate_store(h, &hd, si);
    }
    pthread_mutex_lock(&xlate_lock);
    si = xlate_keep(h, si);
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

// (testing) SAVAGEWIND_VK_SPIRV_SALT=<n>: every module's SPIR-V generator word made n: the same shaders, binaries the
// driver has never seen - its own shader cache misses them all, as on a first start or in a place never visited.
VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    static long salt = -1;
    if (salt < 0) salt = getenv("SAVAGEWIND_VK_SPIRV_SALT") ? atol(getenv("SAVAGEWIND_VK_SPIRV_SALT")) : 0;
    uint32_t *copy = NULL;
    if (salt && nwords > 5 && (copy = malloc(nwords * 4))) {
        memcpy(copy, spv, nwords * 4);
        copy[2] = (uint32_t)salt;
        spv = copy;
    }
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4, .pCode = spv};
    VkShaderModule m;
    bool ok = vkCreateShaderModule(g_vk.dev, &ci, NULL, &m) == VK_SUCCESS;
    free(copy);
    return ok ? m : VK_NULL_HANDLE;
}

VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name) {
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// ================================================================== reflection
// Just enough SPIR-V parsing to list the descriptor bindings a module declares (set, binding, type).
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, OP_TYPE_ARRAY = 28, OP_TYPE_RUNTIME_ARRAY = 29,
       OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71 };
enum { DEC_BLOCK = 2, DEC_BUFFER_BLOCK = 3, DEC_BINDING = 33, DEC_SET = 34 };
enum { SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12 };

int vk_reflect(const uint32_t *spv, size_t n, VkBindingInfo *out, int max) {
    if (n < 5 || spv[0] != 0x07230203) return 0;
    uint32_t bound = spv[3];
    int32_t *binding = malloc(bound * sizeof *binding), *set = malloc(bound * sizeof *set);
    uint8_t *flags = calloc(bound, 1);    // 1 Block, 2 BufferBlock
    uint32_t *op = calloc(bound, sizeof *op), *ref = calloc(bound, sizeof *ref), *sc = calloc(bound, sizeof *sc);
    for (uint32_t i = 0; i < bound; i++) binding[i] = set[i] = -1;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, o = spv[i] & 0xFFFF;
        if (!wc) break;
        const uint32_t *w = spv + i;
        if (o == OP_DECORATE && wc >= 3 && w[1] < bound) {
            if (w[2] == DEC_BINDING && wc >= 4) binding[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_SET && wc >= 4) set[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_BLOCK) flags[w[1]] |= 1;
            else if (w[2] == DEC_BUFFER_BLOCK) flags[w[1]] |= 2;
        } else if ((o == OP_TYPE_IMAGE || o == OP_TYPE_SAMPLER || o == OP_TYPE_SAMPLED_IMAGE || o == OP_TYPE_STRUCT) && wc >= 2 && w[1] < bound) {
            op[w[1]] = o;
        } else if ((o == OP_TYPE_ARRAY || o == OP_TYPE_RUNTIME_ARRAY) && wc >= 3 && w[1] < bound) {
            op[w[1]] = o;
            ref[w[1]] = w[2];
        } else if (o == OP_TYPE_POINTER && wc >= 4 && w[1] < bound) {
            op[w[1]] = o;
            sc[w[1]] = w[2];
            ref[w[1]] = w[3];
        } else if (o == OP_VARIABLE && wc >= 4 && w[2] < bound && w[1] < bound) {
            op[w[2]] = o;
            ref[w[2]] = w[1];  // pointer type
            sc[w[2]] = w[3];
        }
        i += wc;
    }
    int cnt = 0;
    for (uint32_t id = 0; id < bound && cnt < max; id++) {
        if (op[id] != OP_VARIABLE || binding[id] < 0) continue;
        uint32_t t = ref[ref[id]];  // pointee
        while (t < bound && (op[t] == OP_TYPE_ARRAY || op[t] == OP_TYPE_RUNTIME_ARRAY)) t = ref[t];
        VkDescriptorType dt;
        if (t >= bound) continue;
        if (op[t] == OP_TYPE_SAMPLED_IMAGE) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == OP_TYPE_IMAGE) dt = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == OP_TYPE_SAMPLER) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op[t] == OP_TYPE_STRUCT && (sc[id] == SC_STORAGE_BUFFER || (flags[t] & 2))) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (op[t] == OP_TYPE_STRUCT && sc[id] == SC_UNIFORM) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else continue;
        out[cnt++] = (VkBindingInfo){(uint32_t)(set[id] < 0 ? 0 : set[id]), (uint32_t)binding[id], dt};
    }
    free(binding); free(set); free(flags); free(op); free(ref); free(sc);
    return cnt;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// ================================================================== built-in shaders
static const char *builtin_src(const char *name, int *stage) {
    if (!strcmp(name, "present.vert")) {
        *stage = STAGE_VERTEX;
        // pv[0].x: flip (lower-left origin), pv[1]: uv crop (origin, size). Fullscreen triangle; Vulkan NDC y points down.
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);\n"
               "  uv = pc.crop.xy + u * pc.crop.zw;\n"
               "}\n";
    }
    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = vec4(texture(t, uv).rgb, 1.0); }\n";
    }
    // ---- post passes before the present (Video tab "Anti-aliasing" / "Upscaler"): exec.c vk_present_draw.
    // Each draws a fullscreen triangle into an image the size of its output; push constants: two vec4.
    if (!strcmp(name, "post.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "}\n";
    }
    // SMAA 1x (third_party/smaa, runtime/nvn/smaa_data.c): the reference SMAA.hlsl in its GLSL mode, High preset,
    // with an entry point per pass. a = SMAA_RT_METRICS (1 / size, size). The vertex-stage offset helpers run per
    // pixel here. Luma edges (t0 = colour) -> blending weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood
    // blending (t0 = colour, t1 = weights). Vulkan's texture origin is top-left, as SMAA expects (no flips).
    if (!strncmp(name, "smaa_", 5)) {
        *stage = STAGE_FRAGMENT;
        static char *src[3];
        int k = !strcmp(name, "smaa_edge.frag") ? 0 : !strcmp(name, "smaa_weight.frag") ? 1 : !strcmp(name, "smaa_blend.frag") ? 2 : -1;
        if (k < 0) return NULL;
        if (!src[k]) {
            extern const char smaa_hlsl_src[];
            static const char *head =
                "#version 450\n"
                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                "#define SMAA_RT_METRICS pc.a\n"
                "#define SMAA_GLSL_4\n"
                "#define SMAA_PRESET_HIGH\n";
            static const char *mains[3] = {
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off[3];\n"
                "  SMAAEdgeDetectionVS(uv, off);\n"
                "  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;\n"
                "  vec4 off[3];\n"
                "  SMAABlendingWeightCalculationVS(uv, pix, off);\n"
                "  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off;\n"
                "  SMAANeighborhoodBlendingVS(uv, off);\n"
                "  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);\n"
                "}\n"};
            size_t n = strlen(head) + strlen(smaa_hlsl_src) + strlen(mains[k]) + 1;
            src[k] = malloc(n);
            snprintf(src[k], n, "%s%s%s", head, smaa_hlsl_src, mains[k]);
        }
        return src[k];
    }
    // AMD FidelityFX Super Resolution 1 (MIT), EASU: edge-adaptive upscale. a = (in / out scale xy, offset zw),
    // b.xy = input size (alpha: bilinear, for the 3D scene's composite, exec.c scene_upscale). 12 taps around the source pixel, direction / edge length from luma, Lanczos-2-like
    // weights stretched along the edge, clamped to the nearest 4 (no ringing).
    if (!strcmp(name, "easu.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void setf(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
               "  float dx = lD - lB, dy = lE - lA;\n"
               "  float lx = clamp(abs(dx) / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  float ly = clamp(abs(dy) / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  dir += vec2(dx, dy) * w;\n"
               "  len += (lx * lx + ly * ly) * w;\n"
               "}\n"
               "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
               "  vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
               "  float d2 = min(dot(v, v), clp);\n"
               "  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
               "  wb *= wb; wa *= wa;\n"
               "  float w = (1.5625 * wb - 0.5625) * wa;\n"
               "  ac += c * w; aw += w;\n"
               "}\n"
               "void main() {\n"
               "  vec2 pp = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw;\n"
               "  float alpha = texture(t, (pp + 0.5) / pc.b.xy).a;\n"
               "  vec2 fpf = floor(pp); pp -= fpf;\n"
               "  ivec2 fp = ivec2(fpf);\n"
               "  //    b c\n"
               "  //  e f g h\n"
               "  //  i j k l\n"
               "  //    n o\n"
               "  vec3 bC = tap(fp + ivec2(0, -1)), cC = tap(fp + ivec2(1, -1));\n"
               "  vec3 eC = tap(fp + ivec2(-1, 0)), fC = tap(fp), gC = tap(fp + ivec2(1, 0)), hC = tap(fp + ivec2(2, 0));\n"
               "  vec3 iC = tap(fp + ivec2(-1, 1)), jC = tap(fp + ivec2(0, 1)), kC = tap(fp + ivec2(1, 1)), lC = tap(fp + ivec2(2, 1));\n"
               "  vec3 nC = tap(fp + ivec2(0, 2)), oC = tap(fp + ivec2(1, 2));\n"
               "  float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);\n"
               "  float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);\n"
               "  vec2 dir = vec2(0.0);\n"
               "  float len = 0.0;\n"
               "  setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
               "  setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
               "  setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
               "  setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
               "  float dr = dot(dir, dir);\n"
               "  bool zro = dr < 1.0 / 32768.0;\n"
               "  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
               "  len = len * 0.5; len *= len;\n"
               "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
               "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
               "  float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
               "  vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));\n"
               "  vec3 ac = vec3(0.0);\n"
               "  float aw = 0.0;\n"
               "  tapf(ac, aw, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);\n"
               "  tapf(ac, aw, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);\n"
               "  tapf(ac, aw, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);\n"
               "  tapf(ac, aw, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);\n"
               "  tapf(ac, aw, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);\n"
               "  tapf(ac, aw, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);\n"
               "  tapf(ac, aw, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);\n"
               "  tapf(ac, aw, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);\n"
               "  tapf(ac, aw, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);\n"
               "  tapf(ac, aw, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);\n"
               "  tapf(ac, aw, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);\n"
               "  tapf(ac, aw, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);\n"
               "  o = vec4(min(mx, max(mn, ac / aw)), alpha);\n"
               "}\n";
    }
    // FSR 1 RCAS: contrast-adaptive sharpening of the EASU output (same size). a.x = sharpness (exp2(-stops)),
    // b.xy = image size. The lobe is limited so the result stays inside the neighbours' range; noise is damped.
    if (!strcmp(name, "rcas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //    b\n"
               "  //  d e f\n"
               "  //    h\n"
               "  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip), f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  nz = 1.0 - 0.5 * clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
               "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
               "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));\n"
               "  vec3 lobeRGB = max(-hitMin, hitMax);\n"
               "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.a.x * nz;\n"
               "  o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), texelFetch(t, ip, 0).a);\n"
               "}\n";
    }
    // ---- frame generation (exec.c vk_fg_generate): luma at 1/4 and 1/8 of the game image, block motion between the
    // previous game image and this one (coarse at 1/8, refined at 1/4), then the frame halfway between the two.
    // A motion vector mv (in its level's pixels) says where a block of this image was in the previous one:
    // cur(x) ~ prev(x + mv); halfway, prev(y + mv/2) ~ cur(y - mv/2).
    // fg_luma: a.xy = 1 / source size; the 4x4 texels under each output texel, averaged by 4 bilinear taps.
    if (!strcmp(name, "fg_luma.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  vec2 q = floor(gl_FragCoord.xy) * 4.0;\n"
               "  vec3 c = texture(t, (q + vec2(1, 1)) * pc.a.xy).rgb + texture(t, (q + vec2(3, 1)) * pc.a.xy).rgb +\n"
               "           texture(t, (q + vec2(1, 3)) * pc.a.xy).rgb + texture(t, (q + vec2(3, 3)) * pc.a.xy).rgb;\n"
               "  o = vec4(dot(c * 0.25, vec3(0.299, 0.587, 0.114)));\n"
               "}\n";
    }
    // fg_half: a.xy = 1 / source size; the 2x2 texels under each output texel (one bilinear tap)
    if (!strcmp(name, "fg_half.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = vec4(texture(t, (floor(gl_FragCoord.xy) * 2.0 + 1.0) * pc.a.xy).r); }\n";
    }
    // fg_flow: one output texel per 8x8 block of the level's luma (binding 0 this image's, 1 the previous one's):
    // the motion vector with the least difference over 16 samples of the block (every other texel), plus a small
    // cost per texel of motion (flat areas stay still). Binding 2: the predictor field, its vectors x a.w (the coarse
    // level: last frame's coarse field, x1; the fine level: this frame's coarse field, x2). a.xy = the level's size,
    // a.z = search radius around 0 (coarse) or around the best predictor (fine), b.x = 1 on the fine level (then
    // no search around 0, and a sub-texel fit). Out: mv.xy, the cost, 1.
    if (!strcmp(name, "fg_flow.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D cur;\n"
               "layout(set = 0, binding = 1) uniform sampler2D prev;\n"
               "layout(set = 0, binding = 2) uniform sampler2D pred;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float c[16];\n"
               "ivec2 org, lim;\n"
               "float cost(ivec2 mv) {\n"
               "  float s = 0.0;\n"
               "  for (int i = 0; i < 16; i++) {\n"
               "    ivec2 q = clamp(org + ivec2(i & 3, i >> 2) * 2 + mv, ivec2(0), lim);\n"
               "    s += abs(texelFetch(prev, q, 0).r - c[i]);\n"
               "  }\n"
               "  return s + 0.004 * float(abs(mv.x) + abs(mv.y));\n"
               "}\n"
               "void main() {\n"
               "  ivec2 blk = ivec2(gl_FragCoord.xy);\n"
               "  org = blk * 8 + 1;\n"
               "  lim = ivec2(pc.a.xy) - 1;\n"
               "  for (int i = 0; i < 16; i++) c[i] = texelFetch(cur, clamp(org + ivec2(i & 3, i >> 2) * 2, ivec2(0), lim), 0).r;\n"
               "  int r = int(pc.a.z);\n"
               "  ivec2 psz = textureSize(pred, 0);\n"
               "  bool fine = pc.b.x > 0.5;\n"
               "  ivec2 pb = fine ? blk / 2 : blk;\n"
               "  ivec2 best = ivec2(0);\n"
               "  float bc = fine ? 1e9 : cost(ivec2(0));\n"
               "  // predictors: the field's vector here and at the four neighbours\n"
               "  const ivec2 nb[5] = ivec2[5](ivec2(0, 0), ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));\n"
               "  for (int k = 0; k < 5; k++) {\n"
               "    ivec2 mv = ivec2(round(texelFetch(pred, clamp(pb + nb[k], ivec2(0), psz - 1), 0).xy * pc.a.w));\n"
               "    float cc = cost(mv);\n"
               "    if (cc < bc) { bc = cc; best = mv; }\n"
               "  }\n"
               "  ivec2 center = fine ? best : ivec2(0);\n"
               "  for (int y = -r; y <= r; y++)\n"
               "    for (int x = -r; x <= r; x++) {\n"
               "      ivec2 mv = center + ivec2(x, y);\n"
               "      float cc = cost(mv);\n"
               "      if (cc < bc) { bc = cc; best = mv; }\n"
               "    }\n"
               "  vec2 f = vec2(best);\n"
               "  if (fine) {  // a parabola through the costs either side: the sub-texel position\n"
               "    float l = cost(best - ivec2(1, 0)), rr = cost(best + ivec2(1, 0));\n"
               "    float u = cost(best - ivec2(0, 1)), d = cost(best + ivec2(0, 1));\n"
               "    float dx = l - 2.0 * bc + rr, dy = u - 2.0 * bc + d;\n"
               "    if (dx > 1e-4) f.x += clamp(0.5 * (l - rr) / dx, -0.5, 0.5);\n"
               "    if (dy > 1e-4) f.y += clamp(0.5 * (u - d) / dy, -0.5, 0.5);\n"
               "  }\n"
               "  o = vec4(f, bc, 1.0);\n"
               "}\n";
    }
    // fg_rows: the coarse search spread out: one output texel per block and per row of candidates (x = block x *
    // (2r+1) + row), the best of its row (and, on row r, of zero and the predictors too); fg_pick keeps each block's
    // best row. (One texel per block left ~500 threads of ~10,000 serial fetches each: ~6 ms of the PS4's GPU.)
    // a.xy = the level's size, a.z = r, a.w = the predictors' scale (0: none).
    if (!strcmp(name, "fg_rows.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D cur;\n"
               "layout(set = 0, binding = 1) uniform sampler2D prev;\n"
               "layout(set = 0, binding = 2) uniform sampler2D pred;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float c[16];\n"
               "ivec2 org, lim;\n"
               "float cost(ivec2 mv) {\n"
               "  float s = 0.0;\n"
               "  for (int i = 0; i < 16; i++) {\n"
               "    ivec2 q = clamp(org + ivec2(i & 3, i >> 2) * 2 + mv, ivec2(0), lim);\n"
               "    s += abs(texelFetch(prev, q, 0).r - c[i]);\n"
               "  }\n"
               "  return s + 0.004 * float(abs(mv.x) + abs(mv.y));\n"
               "}\n"
               "void main() {\n"
               "  int r = int(pc.a.z), n = 2 * r + 1;\n"
               "  ivec2 t = ivec2(gl_FragCoord.xy);\n"
               "  ivec2 blk = ivec2(t.x / n, t.y);\n"
               "  int dy = t.x - blk.x * n - r;\n"
               "  org = blk * 8 + 1;\n"
               "  lim = ivec2(pc.a.xy) - 1;\n"
               "  for (int i = 0; i < 16; i++) c[i] = texelFetch(cur, clamp(org + ivec2(i & 3, i >> 2) * 2, ivec2(0), lim), 0).r;\n"
               "  ivec2 best = ivec2(0, dy);\n"
               "  float bc = cost(best);\n"
               "  for (int x = -r; x <= r; x++) {\n"
               "    float cc = cost(ivec2(x, dy));\n"
               "    if (cc < bc) { bc = cc; best = ivec2(x, dy); }\n"
               "  }\n"
               "  if (dy == 0 && pc.a.w > 0.0) {\n"
               "    ivec2 psz = textureSize(pred, 0);\n"
               "    const ivec2 nb[5] = ivec2[5](ivec2(0, 0), ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));\n"
               "    for (int k = 0; k < 5; k++) {\n"
               "      ivec2 mv = ivec2(round(texelFetch(pred, clamp(blk + nb[k], ivec2(0), psz - 1), 0).xy * pc.a.w));\n"
               "      float cc = cost(mv);\n"
               "      if (cc < bc) { bc = cc; best = mv; }\n"
               "    }\n"
               "  }\n"
               "  o = vec4(vec2(best), bc, 1.0);\n"
               "}\n";
    }
    // fg_pick: each block's best of its 2r+1 rows (a.x = 2r+1)
    if (!strcmp(name, "fg_pick.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D rows;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  int n = int(pc.a.x);\n"
               "  ivec2 b = ivec2(gl_FragCoord.xy);\n"
               "  vec4 best = texelFetch(rows, ivec2(b.x * n, b.y), 0);\n"
               "  for (int i = 1; i < n; i++) {\n"
               "    vec4 v = texelFetch(rows, ivec2(b.x * n + i, b.y), 0);\n"
               "    if (v.z < best.z) best = v;\n"
               "  }\n"
               "  o = best;\n"
               "}\n";
    }
    // fg_warp: the frame halfway. Binding 0 the previous game image, 1 this one, 2 the fine field (vectors in 1/4
    // texels). a.xy = 1 / image size, a.z = field texels -> image texels (4; 8: the coarse field), a.w = 1: this image's side only (Sharp), b.xy =
    // 1 / (block x the field's size), b.z = 1 / block: a field texel covers 32x32 image texels (64x64 coarse). Of the vectors of the four nearest blocks and none, the one whose two
    // ends agree best; where none agrees (something uncovered or hidden), this image's side.
    if (!strcmp(name, "fg_warp.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D prev;\n"
               "layout(set = 0, binding = 1) uniform sampler2D cur;\n"
               "layout(set = 0, binding = 2) uniform sampler2D field;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
               "void main() {\n"
               "  vec2 p = gl_FragCoord.xy;\n"
               "  vec2 fp = p * pc.b.z - 0.5;\n"
               "  ivec2 f0 = ivec2(floor(fp)), fs = textureSize(field, 0);\n"
               "  vec2 cand[5];\n"
               "  cand[0] = vec2(0.0);\n"
               "  for (int k = 0; k < 4; k++)\n"
               "    cand[k + 1] = texelFetch(field, clamp(f0 + ivec2(k & 1, k >> 1), ivec2(0), fs - 1), 0).xy * pc.a.z;\n"
               "  vec2 smooth_mv = texture(field, p * pc.b.xy).xy * pc.a.z;\n"
               "  vec3 bp = vec3(0.0), bc = vec3(0.0);\n"
               "  float be = 1e9;\n"
               "  for (int k = 0; k < 6; k++) {\n"
               "    vec2 mv = k == 5 ? smooth_mv : cand[k];\n"
               "    vec3 cp = texture(prev, (p + 0.5 * mv) * pc.a.xy).rgb;\n"
               "    vec3 cc = texture(cur, (p - 0.5 * mv) * pc.a.xy).rgb;\n"
               "    float e = abs(lum(cp) - lum(cc)) + (k == 5 ? 0.0 : 0.01);\n"
               "    if (e < be) { be = e; bp = cp; bc = cc; }\n"
               "  }\n"
               "  float w = pc.a.w > 0.5 ? 1.0 : smoothstep(0.04, 0.2, be);\n"
               "  o = vec4(mix(0.5 * (bp + bc), bc, w), 1.0);\n"
               "}\n";
    }
    // fg_copy: the image as it is (the previous game image kept for the next generated frame)
    if (!strcmp(name, "fg_copy.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n";
    }
    // AMD FidelityFX CAS (MIT), contrast-adaptive sharpening without scaling (ffx_cas.h CasFilter, its green-weight
    // path): a 3x3 neighbourhood's soft minimum and maximum set how far each pixel may be pushed away from its cross
    // neighbours, so edges sharpen without halos and flat or noisy areas stay. a.x = sharpness 0..1 (peak -1/8 ..
    // -1/5), b.xy = image size. Alpha passes through (exec.c scene_post).
    if (!strcmp(name, "cas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //  a b c\n"
               "  //  d e f\n"
               "  //  g h i\n"
               "  vec3 a = tap(ip + ivec2(-1, -1)), b = tap(ip + ivec2(0, -1)), c = tap(ip + ivec2(1, -1));\n"
               "  vec3 d = tap(ip + ivec2(-1, 0)), f = tap(ip + ivec2(1, 0));\n"
               "  vec3 g = tap(ip + ivec2(-1, 1)), h = tap(ip + ivec2(0, 1)), i = tap(ip + ivec2(1, 1));\n"
               "  vec4 e4 = texelFetch(t, ip, 0);\n"
               "  vec3 e = e4.rgb;\n"
               "  vec3 mn = min(min(min(d, e), min(f, b)), h);\n"
               "  vec3 mn2 = min(min(min(mn, a), min(c, g)), i);\n"
               "  mn += mn2;\n"
               "  vec3 mx = max(max(max(d, e), max(f, b)), h);\n"
               "  vec3 mx2 = max(max(max(mx, a), max(c, g)), i);\n"
               "  mx += mx2;\n"
               "  vec3 amp = clamp(min(mn, 2.0 - mx) / max(mx, vec3(1.0 / 65536.0)), 0.0, 1.0);\n"
               "  amp = sqrt(amp);\n"
               "  float peak = -1.0 / mix(8.0, 5.0, clamp(pc.a.x, 0.0, 1.0));\n"
               "  float w = amp.g * peak;\n"
               "  vec3 r = (b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w);\n"
               "  o = vec4(clamp(r, 0.0, 1.0), e4.a);\n"
               "}\n";
    }
    if (!strcmp(name, "clear.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);\n"
               "}\n";
    }
    // clear.frag.<f|i|u><index>: writes the push-constant colour to colour target <index>
    if (!strncmp(name, "clear.frag.", 11)) {
        *stage = STAGE_FRAGMENT;
        static __thread char buf[512];
        char k = name[11];
        int idx = atoi(name + 12);
        const char *ty = k == 'i' ? "ivec4" : k == 'u' ? "uvec4" : "vec4";
        const char *cv = k == 'i' ? "floatBitsToInt(pc.c)" : k == 'u' ? "floatBitsToUint(pc.c)" : "pc.c";
        snprintf(buf, sizeof buf,
                 "#version 450\n"
                 "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
                 "layout(location = %d) out %s o;\n"
                 "void main() { o = %s; }\n", idx, ty, cv);
        return buf;
    }
    if (!strcmp(name, "clear.frag.none")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\nvoid main() {}\n";
    }
    return NULL;
}

VkShaderModule vk_builtin_shader(const char *name) {
    static struct { char name[32]; VkShaderModule m; } cache[64];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].name, name)) return cache[i].m;
    int stage = 0;
    const char *src = builtin_src(name, &stage);
    if (!src) FATAL("no built-in shader %s\n", name);
    VkShaderModule m = vk_compile_glsl(src, stage, name);
    if (!m) FATAL("built-in shader %s failed to compile\n", name);
    if (n < 64) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].m = m; }
    return m;
}
