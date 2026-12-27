// The compressed replacement textures: header parsing (broken files), level sizes, and the fall back to the PNG.
// Usage: test_sktx <scratch folder>
#include <assert.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_(p) _mkdir(p)
#else
#define mkdir_(p) mkdir(p, 0777)
#endif
#include "../../runtime/nvn/custom_tex.c"
Settings g_settings = {.hd_textures = true};

static size_t make(uint8_t *f, uint8_t codec, uint8_t srgb, uint8_t b, uint16_t levels, uint32_t w, uint32_t h) {
    SktxInfo i = {.codec = codec, .srgb = srgb, .bw = b, .bh = b, .levels = levels, .width = w, .height = h};
    size_t total = 0;
    for (uint32_t l = 0; l < levels && l < 32; l++) total += sktx_level_bytes(&i, l);
    memset(f, 0, SKTX_HEADER + total);
    memcpy(f, "SSTC", 4);
    f[4] = 1, f[6] = codec, f[7] = srgb, f[8] = b, f[9] = b, f[10] = levels & 255, f[11] = levels >> 8;
    for (int k = 0; k < 4; k++) f[12 + k] = w >> (8 * k), f[16 + k] = h >> (8 * k), f[20 + k] = total >> (8 * k);
    return SKTX_HEADER + total;
}
static void put(const char *path, const void *d, size_t n) {
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(d, 1, n, f) == n);
    fclose(f);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    static uint8_t f[1 << 16];
    SktxInfo i;

    // level sizes: whole blocks, never under one texel
    SktxInfo s = {.bw = 4, .bh = 4, .width = 10, .height = 6};
    assert(sktx_level_bytes(&s, 0) == 3 * 2 * 16 && sktx_level_bytes(&s, 1) == 2 * 1 * 16);
    assert(sktx_level_bytes(&s, 2) == 16 && sktx_level_bytes(&s, 3) == 16);
    s.bw = s.bh = 6, s.width = s.height = 256;
    assert(sktx_level_bytes(&s, 0) == 43 * 43 * 16);

    size_t n = make(f, SKTX_ASTC, 0, 4, 5, 16, 8);
    assert(sktx_parse(f, n, &i) && i.levels == 5 && i.width == 16 && i.height == 8 && i.bytes == n - SKTX_HEADER && !i.srgb);
    assert(sktx_parse(f, make(f, SKTX_BC7, 1, 4, 1, 3, 3), &i) && i.codec == SKTX_BC7 && i.srgb && i.bytes == 16);

    // broken files
    n = make(f, SKTX_ASTC, 0, 4, 5, 16, 8);
    for (size_t cut = 0; cut < n; cut++) assert(!sktx_parse(f, cut, &i));   // truncated anywhere
    assert(!sktx_parse(f, n + 1, &i));                                      // trailing bytes
    assert(!sktx_parse(NULL, 0, &i));
    static const struct { int at; uint8_t v; } bad[] = {{0, 'X'}, {4, 2}, {5, 1}, {6, 0}, {6, 3}, {8, 0}, {8, 7}, {9, 5}, {10, 0}, {10, 6}, {11, 200},
                                                        {12, 0}, {15, 1}, {19, 0x80}, {20, 1}, {23, 0xff}};
    for (size_t k = 0; k < sizeof bad / sizeof *bad; k++) {
        make(f, SKTX_ASTC, 0, 4, 5, 16, 8);
        f[bad[k].at] = bad[k].v;
        assert(!sktx_parse(f, n, &i));
    }
    assert(!sktx_parse(f, make(f, SKTX_BC7, 0, 5, 1, 10, 10), &i));   // BC7 has 4x4 blocks only
    assert(!sktx_parse(f, make(f, SKTX_ASTC, 0, 4, 6, 16, 8), &i));   // more levels than the size has

    // the loader: a set with PNG + both compressed files, one texture only compressed
    char dir[1200], png[1400], astc[1400], bc7[1400], only[1400];
    snprintf(dir, sizeof dir, "%s/sktx_set", argv[1]);
    mkdir_(dir);
    const char *stem = "tex2d_72950631827607e2842812cc870dcae2_2x2x1_0x0";
    snprintf(png, sizeof png, "%s/%s.png", dir, stem);
    snprintf(astc, sizeof astc, "%s/%s.sastc", dir, stem);
    snprintf(bc7, sizeof bc7, "%s/%s.sbc7", dir, stem);
    snprintf(only, sizeof only, "%s/tex2d_00000000000000000000000000000001_2x2x1_0x0.sbc7", dir);
    SDL_Surface *surf = SDL_CreateSurface(8, 8, SDL_PIXELFORMAT_RGBA32);
    assert(surf && SDL_FillSurfaceRect(surf, NULL, 0xff804020) && SDL_SavePNG(surf, png));
    SDL_DestroySurface(surf);
    put(astc, f, make(f, SKTX_ASTC, 0, 4, 4, 8, 8));
    put(bc7, f, make(f, SKTX_BC7, 0, 4, 4, 8, 8));
    put(only, f, make(f, SKTX_BC7, 0, 4, 1, 4, 4));
#ifdef _WIN32
    assert(_putenv_s("SKYRECOMP_TEXTURE_DIR", dir) == 0);
#else
    assert(setenv("SKYRECOMP_TEXTURE_DIR", dir, 1) == 0);
#endif
    assert(custom_tex_count() == 2);   // one entry per texture, not one per file

    static const FormatInfo fmt = {4, 1, 1, FMT_COLOR, "RGBA8"};
    NvnTexture t = {.width = 2, .height = 2, .target = 1, .flags = 0x10, .stride = 8, .levels = 2, .samples = 1, .format = 0x25,
                    .layout = {.width = 2, .height = 2, .depth = 1, .layers = 1, .levels = 2, .fmt = &fmt}};
    tegra_layout_init(&t.layout);
    uint8_t *data = calloc(1, tegra_total_size(&t.layout));
    for (int k = 0; k < 16; k++) data[k] = k;
    t.addr = (uintptr_t)data;
    CustomImage img;
    custom_tex_set_formats(0);   // a GPU without either: the PNG
    assert(custom_tex_load_image(&t, &img) && img.surf && !img.file && img.surf->w == 8);
    custom_image_free(&img);
    custom_tex_set_formats(1u << SKTX_ASTC | 1u << SKTX_BC7);   // ASTC preferred
    assert(custom_tex_load_image(&t, &img) && img.file && img.info.codec == SKTX_ASTC && custom_image_bytes(&img) == (4 + 1 + 1 + 1) * 16);
    custom_image_free(&img);
    custom_tex_set_formats(1u << SKTX_BC7);
    assert(custom_tex_load_image(&t, &img) && img.file && img.info.codec == SKTX_BC7);
    custom_image_free(&img);
    t.format = 0x87;   // an sRGB upload, a file whose mips were made as linear data: the PNG
    assert(custom_tex_load_image(&t, &img) && img.surf && !img.file);
    custom_image_free(&img);
    t.format = 0x25;
    put(bc7, "SSTC broken", 11);
    assert(custom_tex_load_image(&t, &img) && img.surf && !img.file);
    custom_image_free(&img);
    assert(remove(png) == 0);   // broken compressed file and no PNG: the original stays
    assert(!custom_tex_load_image(&t, &img));
    free(data);
    remove(astc), remove(bc7), remove(only);
    puts("compressed texture parsing, level sizes and fallback checks passed");
}
