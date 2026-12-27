#include "custom_tex.h"
#include "../settings.h"
#include "astc.h"
#include <stdatomic.h>
#include <stdint.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#define XXH_INLINE_ALL
#include "../../third_party/xxhash/xxhash.h"

// Ryujinx replacement names use XXH3-128 of the linear texture data, not MD5.
typedef struct { char hash[33], path[1200]; uint32_t w, h; } CustomTex;
static CustomTex entries[8192];
static int count;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static bool parse_name(const char *s, CustomTex *e) {
    unsigned depth; int end = 0;
    if (sscanf(s, "tex2d_%32[0-9a-fA-F]_%ux%ux%u_%n", e->hash, &e->w, &e->h, &depth, &end) != 4 ||
        !end || strlen(e->hash) != 32 || !e->w || !e->h || depth != 1) return false;
    const char *x = s + end;
    if ((strcmp(x, "0x0.png") && strcmp(x, "0x0.sastc") && strcmp(x, "0x0.sbc7")) || e->w > 16384 || e->h > 16384) return false;
    for (int i = 0; i < 32; i++) if (e->hash[i] >= 'A' && e->hash[i] <= 'F') e->hash[i] += 'a' - 'A';
    return true;
}

// `path` with its extension replaced by `ext`; false when it does not fit.
static bool sibling(const char *path, const char *ext, char *out, size_t size) {
    const char *dot = strrchr(path, '.');
    return dot && snprintf(out, size, "%.*s%s", (int)(dot - path), path, ext) < (int)size;
}
// One registry entry per texture and folder, under the first of .png / .sastc / .sbc7 that is there.
static bool registered_under_sibling(const char *path) {
    const char *dot = strrchr(path, '.');
    char other[1200]; struct stat st;
    if (!strcmp(dot, ".png")) return false;
    if (sibling(path, ".png", other, sizeof other) && !stat(other, &st)) return true;
    return !strcmp(dot, ".sbc7") && sibling(path, ".sastc", other, sizeof other) && !stat(other, &st);
}

static void scan_dir(const char *dir, int depth) {
#if defined(__ANDROID__)
    if (depth == 0 && dir[0] != '/') {  // SDL_IOFromFile reads a relative name from the APK's assets on Android: the loader needs absolute paths
        char abs[1200], cwd[900];
        if (getcwd(cwd, sizeof cwd) && snprintf(abs, sizeof abs, "%s/%s", cwd, dir) < (int)sizeof abs) { scan_dir(abs, 0); return; }
    }
#endif
    if (depth > 12) return;  // Bound traversal through user-created directory links.
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *item;
    while ((item = readdir(d))) {
        if (item->d_name[0] == '.') continue;
        char path[1200]; struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", dir, item->d_name) >= sizeof path || stat(path, &st)) continue;
        if (S_ISDIR(st.st_mode)) { scan_dir(path, depth + 1); continue; }
        CustomTex e = {0};
        if (!S_ISREG(st.st_mode) || !parse_name(item->d_name, &e) || registered_under_sibling(path)) continue;
        if (count == 8192) { fprintf(stderr, "[custom_tex] texture limit reached in %s\n", dir); break; }
        strcpy(e.path, path); entries[count++] = e;
    }
    closedir(d);
}

static void init(void) {
    // SKYRECOMP_TEXTURE_DIR may list several directories separated by ';' - the first one that has a texture wins
    // (e.g. a hand-made pack first, generated upscales for the rest).
    const char *dir = getenv("SKYRECOMP_TEXTURE_DIR");
    if (!dir || !*dir) {
        scan_dir("mods/textures", 0);
#if !defined(__ANDROID__)
        // PC default pack (docs/texture-packs.md "Defaults"): the folders listed in packs/hd_pack.txt (one path or a ';' list per line, relative paths
        // from the data folder; the texture-pack helper can repoint it), else packs/hd_pc (the 4K style-matched set), packs/hd, packs/texfix_merged_new
        {
            FILE *pf = fopen("packs/hd_pack.txt", "r");
            char line[1100];
            while (pf && fgets(line, sizeof line, pf)) {
                line[strcspn(line, "\r\n")] = 0;
                if (!*line || *line == '#') continue;
                for (char *p = line, *next; p; p = next) { next = strchr(p, ';'); if (next) *next++ = 0; if (*p) scan_dir(p, 0); }
            }
            if (pf) fclose(pf);
            if (!count) scan_dir("packs/hd_pc", 0);   // (packs2: the style-matched 4K PC set, a junction folder refreshed by hd_refresh.sh)
            if (!count) scan_dir("packs/hd", 0);
            if (!count) scan_dir("packs/texfix_merged_new", 0);
        }
#endif
#if defined(__ANDROID__)
        // packs pushed by sshd/tools/push_android_textures.sh into <data>/packs/ (docs/texture-packs.md): the hand-made 1080p
        // set first, the generated 2k set for the rest; the Settings > Video toggle (default off on Android) decides if they are used
        // the Quest-sized set (sshd/tools/texgen/quest_set.py, 512 px cap by default; packs/quest, or the older name quest1k) replaces both when it was pushed
#if defined(SKY_XR)
        scan_dir("packs/quest", 0);   // Quest flavor: the 512 px Quest set (hd_phone is 2K: too big for the headset)
#else
        scan_dir("packs/hd_phone", 0);   // phone: packs2's 2K set, else the Quest-sized one
        if (!count) scan_dir("packs/quest", 0);
#endif
        if (!count) scan_dir("packs/quest1k", 0);
        if (!count) {
            scan_dir("packs/henriko1080", 0);
            scan_dir("packs/generated2k", 0);
        }
#endif
    } else {
        char list[4096]; snprintf(list, sizeof list, "%s", dir);
        for (char *p = list, *next; p; p = next) {
            next = strchr(p, ';');
            if (next) *next++ = 0;
            if (*p) scan_dir(p, 0);
        }
    }
    fprintf(stderr, "[custom_tex] registered %d replacement textures\n", count);
}
void custom_tex_init(void) { pthread_once(&once, init); }
int custom_tex_count(void) { custom_tex_init(); return count; }

static const CustomTex *find(const NvnTexture *t, const void *data, size_t size) {
    XXH128_hash_t h = XXH3_128bits(data, size);
    char hex[33];
    snprintf(hex, sizeof hex, "%016llx%016llx", (unsigned long long)h.high64, (unsigned long long)h.low64);
    for (int i = 0; i < count; i++)
        if (entries[i].w == t->width && entries[i].h == t->height && !strcmp(hex, entries[i].hash)) return &entries[i];
    return NULL;
}

static SDL_Surface *load(const CustomTex *e, const char *png) {
    // Check dimensions before the decoder can allocate an unexpectedly large image.
    unsigned char header[24]; FILE *f = fopen(png, "rb");
    if (!f) return NULL;
    size_t n = fread(header, 1, sizeof header, f); fclose(f);
    if (n != sizeof header || memcmp(header, "\x89PNG\r\n\x1a\n", 8) || memcmp(header + 12, "IHDR", 4)) return NULL;
    uint32_t w = (uint32_t)header[16] << 24 | header[17] << 16 | header[18] << 8 | header[19];
    uint32_t h = (uint32_t)header[20] << 24 | header[21] << 16 | header[22] << 8 | header[23];
    if (!w || !h || w > 16384 || h > 16384 || (uint64_t)w * h > (64ull << 20)) return NULL;
    SDL_Surface *s = SDL_LoadPNG(png);  // (SDL 3.4 reads PNG itself, also in the Android build: checked)
    if (!s) { fprintf(stderr, "[custom_tex] cannot load %s: %s\n", png, SDL_GetError()); return NULL; }
    SDL_Surface *rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(s);
    if (rgba) fprintf(stderr, "[custom_tex] replaced %ux%u -> %dx%d: %s\n", e->w, e->h, rgba->w, rgba->h, png);
    return rgba;
}

static atomic_uint g_codecs;
void custom_tex_set_formats(unsigned codecs) {
    const char *e = getenv("LARECOMP_HD_COMPRESSED");
    atomic_store(&g_codecs, e && !atoi(e) ? 0 : codecs);
}
size_t custom_image_bytes(const CustomImage *i) {
    return i->file ? i->info.bytes : i->surf ? (size_t)i->surf->w * i->surf->h * 4 : 0;
}
void custom_image_free(CustomImage *i) {
    free(i->file);
    if (i->surf) SDL_DestroySurface(i->surf);
    *i = (CustomImage){0};
}
// The uploads that are sRGB (vulkan/textures.c): a file whose mips were filtered the other way is not used.
bool custom_tex_srgb(uint32_t f) { return (f >= 0x87 && f <= 0x94) || (f >= 0x45 && f <= 0x48) || f == 0x4e || f == 0x9b; }

static bool load_compressed(const char *path, uint32_t format, CustomImage *out) {
    struct stat st;
    if (stat(path, &st) || st.st_size < SKTX_HEADER || st.st_size > (96 << 20)) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t *d = malloc((size_t)st.st_size);
    size_t n = d ? fread(d, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    SktxInfo info;
    if (n != (size_t)st.st_size || !sktx_parse(d, n, &info) || info.srgb != custom_tex_srgb(format) ||
        !(atomic_load(&g_codecs) & 1u << info.codec)) {
        static atomic_int said;
        if (atomic_fetch_add(&said, 1) < 10) fprintf(stderr, "[custom_tex] not used (bad or wrong kind): %s\n", path);
        free(d);
        return false;
    }
    out->file = d; out->info = info;
    return true;
}

static bool load_entry(const CustomTex *e, uint32_t format, CustomImage *out) {
    static const struct { unsigned codec; const char *ext; } kind[] = {{SKTX_ASTC, ".sastc"}, {SKTX_BC7, ".sbc7"}};
    *out = (CustomImage){0};
    char path[1200]; struct stat st;
    for (int i = 0; i < 2; i++)
        if (atomic_load(&g_codecs) & 1u << kind[i].codec && sibling(e->path, kind[i].ext, path, sizeof path) && !stat(path, &st) &&
            load_compressed(path, format, out)) return true;
    if (!sibling(e->path, ".png", path, sizeof path) || stat(path, &st)) return false;
    out->surf = load(e, path);
    return out->surf != NULL;
}

// Level chain of a 2D texture as uploaded, deswizzled to linear block rows. NULL for anything the loader cannot read.
static uint8_t *gather_linear(const NvnTexture *t, size_t *total_out, size_t *first_out) {
    if (!t || !t->addr || t->target != 1 || t->samples > 1 || (t->flags & 8)) return NULL;
    if (!t->layout.fmt || t->layout.layers > 1 || t->layout.depth > 1) return NULL;
    const FormatInfo *fi = t->layout.fmt;
    size_t total = 0, first = 0;
    for (uint32_t lv = 0; lv < t->layout.levels; lv++) {
        LevelLayout l = tegra_level(&t->layout, lv);
        size_t size = (size_t)l.wb * l.hb * fi->bpb;
        if (!lv) first = size;
        if (size > (64u << 20) || total > (64u << 20) - size) return NULL;
        total += size;
    }
    if (!total) return NULL;
    if (t->pool && t->pool_offset + total > t->pool->size) return NULL;
    uint8_t *linear = malloc(total);
    if (!linear) return NULL;
    size_t offset = 0;
    for (uint32_t lv = 0; lv < t->layout.levels; lv++) {
        LevelLayout l = tegra_level(&t->layout, lv);
        const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + l.offset;
        uint32_t row = l.wb * fi->bpb;
        if (t->flags & 0x10) {
            for (uint32_t y = 0; y < l.hb; y++) memcpy(linear + offset + (size_t)y * row, src + (size_t)y * t->stride, row);
        } else tegra_deswizzle(src, linear + offset, l.wb, l.hb, 1, fi->bpb, l.block_height_log2, l.block_depth_log2);
        offset += (size_t)row * l.hb;
    }
    *total_out = total; *first_out = first;
    return linear;
}

// ---- SKYRECOMP_TEXTURE_DUMP=<dir>: write every 2D game texture once, decoded to RGBA PNG, named as the matcher above
// expects (tex2d_<XXH3-128 of the linear level chain>_<w>x<h>x1_0x0.png), skipping tiny ones and ones the active pack
// already replaces. <dir>/manifest.tsv gets one line per texture seen: name, NVN format, format name, levels, status.
static void bc_565(uint16_t c, uint8_t *o) {
    o[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31); o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63); o[2] = (uint8_t)((c & 31) * 255 / 31);
}
static void bc1_block(const uint8_t *b, uint8_t px[16][4], bool four_only) {
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t col[4][4];
    bc_565(c0, col[0]); bc_565(c1, col[1]); col[0][3] = col[1][3] = col[2][3] = col[3][3] = 255;
    for (int i = 0; i < 3; i++) {
        if (c0 > c1 || four_only) {
            col[2][i] = (uint8_t)((2 * col[0][i] + col[1][i]) / 3); col[3][i] = (uint8_t)((col[0][i] + 2 * col[1][i]) / 3);
        } else { col[2][i] = (uint8_t)((col[0][i] + col[1][i]) / 2); col[3][i] = 0; }
    }
    if (c0 <= c1 && !four_only) col[3][3] = 0;
    uint32_t bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; i++) memcpy(px[i], col[(bits >> (2 * i)) & 3], 4);
}
static void bc4_block(const uint8_t *b, uint8_t out[16]) {
    uint8_t a[8] = {b[0], b[1]};
    if (a[0] > a[1]) for (int i = 1; i < 7; i++) a[i + 1] = (uint8_t)(((7 - i) * a[0] + i * a[1]) / 7);
    else { for (int i = 1; i < 5; i++) a[i + 1] = (uint8_t)(((5 - i) * a[0] + i * a[1]) / 5); a[6] = 0; a[7] = 255; }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = a[(bits >> (3 * i)) & 7];
}
// Returns RGBA8 (w*h*4) or NULL for formats not decoded here (BC6H / BC7, floats, integer formats, depth).
static uint8_t *decode_rgba(const NvnTexture *t, const uint8_t *lin) {
    uint32_t w = t->width, h = t->height, f = t->format;
    uint8_t *o = malloc((size_t)w * h * 4);
    if (!o) return NULL;
    const FormatInfo *fi = t->layout.fmt;
    uint32_t bw = fi->bw ? fi->bw : 1, bh = fi->bh ? fi->bh : 1;
    uint32_t wb = (w + bw - 1) / bw, hb = (h + bh - 1) / bh;
    if (f >= 0x79 && f <= 0x94) {  // ASTC 4x4 .. 12x12, UNORM / sRGB
        astc_decode_ldr(lin, w, h, bw, bh, f >= 0x87, o);
        return o;
    }
    if ((f >= 0x41 && f <= 0x48) || f == 0x49 || f == 0x4b) {  // BC1 / BC2 / BC3 / BC4 / BC5
        bool one = f == 0x41 || f == 0x42 || f == 0x45 || f == 0x46;
        uint32_t bs = one || f == 0x49 ? 8 : 16;
        for (uint32_t by = 0; by < hb; by++) for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *b = lin + ((size_t)by * wb + bx) * bs;
            uint8_t px[16][4];
            if (f == 0x49 || f == 0x4b) {
                uint8_t r[16], g[16]; bc4_block(b, r);
                if (f == 0x4b) bc4_block(b + 8, g); else memcpy(g, r, 16);
                for (int i = 0; i < 16; i++) { px[i][0] = r[i]; px[i][1] = g[i]; px[i][2] = f == 0x49 ? r[i] : 0; px[i][3] = 255; }
            } else {
                bc1_block(b + (one ? 0 : 8), px, !one);
                if (f == 0x43 || f == 0x47) for (int i = 0; i < 16; i++) px[i][3] = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                else if (!one) { uint8_t a[16]; bc4_block(b, a); for (int i = 0; i < 16; i++) px[i][3] = a[i]; }
            }
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) memcpy(o + ((size_t)y * w + x) * 4, px[i], 4);
            }
        }
        return o;
    }
    if (f == 0x25 || f == 0x38 || f == 0x37 || f == 0x6D) {  // RGBA8 (X = opaque)
        bool opaque = f == 0x37 || f == 0x6D;
        for (size_t i = 0; i < (size_t)w * h; i++) { memcpy(o + i * 4, lin + i * 4, 4); if (opaque) o[i * 4 + 3] = 255; }
        return o;
    }
    if (f == 0x19) { for (size_t i = 0; i < (size_t)w * h; i++) { memcpy(o + i * 4, lin + i * 3, 3); o[i * 4 + 3] = 255; } return o; }
    if (f == 0x01) { for (size_t i = 0; i < (size_t)w * h; i++) { o[i * 4] = o[i * 4 + 1] = o[i * 4 + 2] = lin[i]; o[i * 4 + 3] = 255; } return o; }
    if (f == 0x0D) { for (size_t i = 0; i < (size_t)w * h; i++) { o[i * 4] = lin[i * 2]; o[i * 4 + 1] = lin[i * 2 + 1]; o[i * 4 + 2] = 0; o[i * 4 + 3] = 255; } return o; }
    free(o);
    return NULL;
}

static pthread_mutex_t dump_lock = PTHREAD_MUTEX_INITIALIZER;
static void dump_texture(const char *dir, const NvnTexture *t) {
    static struct { const NvnTexture *t; uint8_t n; } seen[16384];
    static char (*names)[33]; static int nnames;
    pthread_mutex_lock(&dump_lock);
    int slot = (int)(((uintptr_t)t >> 4) % 16384), tries = 0;
    while (seen[slot].t && seen[slot].t != t && tries++ < 16384) slot = (slot + 1) % 16384;
    bool known = seen[slot].t == t;
    if (!known) seen[slot].t = t;
    if (seen[slot].n >= 3) { pthread_mutex_unlock(&dump_lock); return; }  // (re-uploaded buffers: look at a few versions only)
    seen[slot].n++;
    pthread_mutex_unlock(&dump_lock);
    size_t total, first;
    uint8_t *lin = gather_linear(t, &total, &first);
    if (!lin) return;
    XXH128_hash_t h = XXH3_128bits(lin, total);
    char name[160], hex[33];
    snprintf(hex, sizeof hex, "%016llx%016llx", (unsigned long long)h.high64, (unsigned long long)h.low64);
    snprintf(name, sizeof name, "tex2d_%s_%ux%ux1_0x0.png", hex, t->width, t->height);
    const char *status = "dumped";
    custom_tex_init();
    pthread_mutex_lock(&dump_lock);
    bool dup = false;
    if (!names) names = calloc(65536, 33);
    for (int i = 0; names && i < nnames; i++) if (!strcmp(names[i], hex)) { dup = true; break; }
    if (!dup && names && nnames < 65536) strcpy(names[nnames++], hex);
    pthread_mutex_unlock(&dump_lock);
    if (dup) { free(lin); return; }
    if (t->width < 64 && t->height < 64) status = "tiny";
    else if (find(t, lin, total) || (first != total && find(t, lin, first))) status = "covered";
    uint8_t *rgba = NULL;
    if (!strcmp(status, "dumped")) {
        rgba = decode_rgba(t, lin);
        if (!rgba) status = "undecoded";
    }
    free(lin);
    if (rgba) {
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", dir, name);
        SDL_Surface *s = SDL_CreateSurfaceFrom((int)t->width, (int)t->height, SDL_PIXELFORMAT_RGBA32, rgba, (int)t->width * 4);
        if (!s || !SDL_SavePNG(s, path)) status = "savefail";
        if (s) SDL_DestroySurface(s);
        free(rgba);
    }
    char mp[1300];
    snprintf(mp, sizeof mp, "%s/manifest.tsv", dir);
    pthread_mutex_lock(&dump_lock);
    FILE *m = fopen(mp, "ab");
    if (m) {
        fprintf(m, "%s\t%#x\t%s\t%u\t%s\n", name, t->format, t->layout.fmt->name ? t->layout.fmt->name : "?", t->layout.levels, status);
        fclose(m);
    }
    pthread_mutex_unlock(&dump_lock);
}

// ---- asynchronous replacement (custom_tex.h)
enum { JOB_QUEUED, JOB_RUNNING, JOB_READY, JOB_NONE };
typedef struct HdJob {
    uint8_t *linear; size_t total, first;
    uint32_t w, h, format;
    int state; bool abandoned;
    CustomImage img;
    struct HdJob *next;
} HdJob;
static pthread_mutex_t hd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hd_cv = PTHREAD_COND_INITIALIZER;
static HdJob *hd_head, *hd_tail;
static size_t hd_queued_bytes, hd_ready_bytes;
static pthread_t hd_thread;
static bool hd_thread_on;

bool custom_tex_async(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("LARECOMP_HD_SYNC");
        v = e ? atoi(e) == 0 : 1;   // async everywhere by default; LARECOMP_HD_SYNC=1 (or LARECOMP_HD_LEGACY=1) = the old synchronous path
        if (getenv("LARECOMP_HD_LEGACY") && !e) v = 0;
    }
    return v;
}
static void hd_free(HdJob *j) { free(j->linear); custom_image_free(&j->img); free(j); }
static void *hd_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&hd_mu);
        while (!hd_head || hd_ready_bytes > (96u << 20)) pthread_cond_wait(&hd_cv, &hd_mu);
        HdJob *j = hd_head;
        hd_head = j->next;
        if (!hd_head) hd_tail = NULL;
        hd_queued_bytes -= j->total;
        if (j->abandoned) { pthread_mutex_unlock(&hd_mu); hd_free(j); continue; }
        j->state = JOB_RUNNING;
        pthread_mutex_unlock(&hd_mu);
        NvnTexture t = {0};
        t.width = j->w, t.height = j->h;
        const CustomTex *e = find(&t, j->linear, j->total);
        if (!e && j->first != j->total) e = find(&t, j->linear, j->first);
        CustomImage img = {0};
        bool ok = e && load_entry(e, j->format, &img);
        free(j->linear); j->linear = NULL;
        pthread_mutex_lock(&hd_mu);
        if (j->abandoned) { pthread_mutex_unlock(&hd_mu); custom_image_free(&img); hd_free(j); continue; }
        j->img = img;
        j->state = ok ? JOB_READY : JOB_NONE;
        if (ok) hd_ready_bytes += custom_image_bytes(&img);
        pthread_mutex_unlock(&hd_mu);
    }
    return NULL;
}
void *custom_tex_request(const NvnTexture *t) {
    custom_tex_init();
    if (!count || !t || !t->addr || t->target != 1 || t->samples > 1 || (t->flags & 8)) return NULL;
    bool candidate = false;
    for (int i = 0; i < count; i++) if (entries[i].w == t->width && entries[i].h == t->height) { candidate = true; break; }
    if (!candidate) return NULL;
    pthread_mutex_lock(&hd_mu);
    bool full = hd_queued_bytes > (48u << 20);
    pthread_mutex_unlock(&hd_mu);
    if (full) return CUSTOM_TEX_BUSY;
    size_t total, first;
    uint8_t *linear = gather_linear(t, &total, &first);
    if (!linear) return NULL;
    HdJob *j = calloc(1, sizeof *j);
    if (!j) { free(linear); return NULL; }
    j->linear = linear, j->total = total, j->first = first, j->w = t->width, j->h = t->height, j->format = t->format;
    pthread_mutex_lock(&hd_mu);
    if (!hd_thread_on) {
        hd_thread_on = pthread_create(&hd_thread, NULL, hd_worker, NULL) == 0;
        if (hd_thread_on) pthread_detach(hd_thread);
    }
    if (!hd_thread_on) { pthread_mutex_unlock(&hd_mu); hd_free(j); return NULL; }
    if (hd_tail) hd_tail->next = j; else hd_head = j;
    hd_tail = j;
    hd_queued_bytes += total;
    pthread_cond_signal(&hd_cv);
    pthread_mutex_unlock(&hd_mu);
    return j;
}
int custom_tex_poll(void *job, CustomImage *out, size_t max_bytes) {
    HdJob *j = job;
    int r = 0;
    pthread_mutex_lock(&hd_mu);
    if (j->state == JOB_READY) {
        size_t sz = custom_image_bytes(&j->img);
        if (sz <= max_bytes) {
            *out = j->img; j->img = (CustomImage){0};
            hd_ready_bytes -= sz;
            pthread_cond_signal(&hd_cv);
            r = 1;
        }
    } else if (j->state == JOB_NONE) r = -1;
    pthread_mutex_unlock(&hd_mu);
    if (r) free(j);
    return r;
}
void custom_tex_cancel(void *job) {
    HdJob *j = job;
    if (!j || j == CUSTOM_TEX_BUSY) return;
    pthread_mutex_lock(&hd_mu);
    if (j->state == JOB_READY) { hd_ready_bytes -= custom_image_bytes(&j->img); pthread_cond_signal(&hd_cv); }
    if (j->state == JOB_READY || j->state == JOB_NONE) { pthread_mutex_unlock(&hd_mu); hd_free(j); return; }
    j->abandoned = true;   // queued or running: the worker frees it
    pthread_mutex_unlock(&hd_mu);
}

static const CustomTex *lookup(const NvnTexture *t) {
    static const char *dump_dir = (const char *)-1;
    if (dump_dir == (const char *)-1) {
        dump_dir = getenv("SKYRECOMP_TEXTURE_DUMP");
        if (dump_dir && !*dump_dir) dump_dir = NULL;
        if (dump_dir) { fprintf(stderr, "[custom_tex] dumping textures to %s\n", dump_dir); }
    }
    if (dump_dir && t) dump_texture(dump_dir, t);
    if (!g_settings.hd_textures) return NULL;
    custom_tex_init();
    if (!count || !t || !t->addr || t->target != 1 || t->samples > 1 || (t->flags & 8)) return NULL;
    bool candidate = false;
    for (int i = 0; i < count; i++) if (entries[i].w == t->width && entries[i].h == t->height) { candidate = true; break; }
    if (!candidate) return NULL;
    size_t total, first;
    uint8_t *linear = gather_linear(t, &total, &first);
    if (!linear) return NULL;
    const CustomTex *e = find(t, linear, total);
    if (!e && first != total) e = find(t, linear, first);
    free(linear);
    return e;
}
bool custom_tex_load_image(const NvnTexture *t, CustomImage *out) {
    const CustomTex *e = lookup(t);
    *out = (CustomImage){0};
    return e && load_entry(e, t->format, out);
}
SDL_Surface *custom_tex_load(const NvnTexture *t) {
    const CustomTex *e = lookup(t);
    char path[1200];
    return e && sibling(e->path, ".png", path, sizeof path) ? load(e, path) : NULL;
}
