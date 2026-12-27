// SKYRECOMP_TEXTURE_DUMP check: a 64x64 BC1 texture and a 64x64 RGBA8 texture are written once as RGBA PNGs named by
// the XXH3-128 of their linear data, tiny / covered textures are skipped, and manifest.tsv records every one.
//   clang -I runtime -I runtime/nvn tools/test_texture_dump.c runtime/nvn/tegra.c runtime/nvn/astc.c -lSDL3 -o t && t <empty dir>
#include <assert.h>
#include "../runtime/nvn/custom_tex.c"
Settings g_settings = {.hd_textures = true};

static NvnTexture make(const FormatInfo *fmt, uint32_t w, uint32_t h, uint8_t *data) {
    NvnTexture t = {.width = w, .height = h, .target = 1, .flags = 0x10, .samples = 1, .levels = 1,
                   .layout = {.width = w, .height = h, .depth = 1, .layers = 1, .levels = 1, .fmt = fmt}};
    t.stride = (w + fmt->bw - 1) / fmt->bw * fmt->bpb;
    tegra_layout_init(&t.layout);
    t.addr = (uintptr_t)data;
    return t;
}

int main(int argc, char **argv) {
    assert(argc == 2);
#ifdef _WIN32
    assert(_putenv_s("SKYRECOMP_TEXTURE_DIR", argv[1]) == 0);
#else
    assert(setenv("SKYRECOMP_TEXTURE_DIR", argv[1], 1) == 0);
#endif
    char dump[1300]; snprintf(dump, sizeof dump, "%s/dump", argv[1]);
#ifdef _WIN32
    _mkdir(dump);
    assert(_putenv_s("SKYRECOMP_TEXTURE_DUMP", dump) == 0);
#else
    mkdir(dump, 0755);
    assert(setenv("SKYRECOMP_TEXTURE_DUMP", dump, 1) == 0);
#endif
    static const FormatInfo rgba8 = {4, 1, 1, FMT_COLOR, "RGBA8"}, bc1 = {8, 4, 4, FMT_COMPRESSED, "BC1"};
    uint8_t *px = malloc(64 * 64 * 4);
    for (int i = 0; i < 64 * 64; i++) { px[i * 4] = (uint8_t)i; px[i * 4 + 1] = (uint8_t)(i >> 3); px[i * 4 + 2] = 7; px[i * 4 + 3] = 200; }
    NvnTexture t = make(&rgba8, 64, 64, px);
    t.format = 0x25;
    assert(!custom_tex_load(&t));  // (nothing to replace; the dump is a side effect)
    XXH128_hash_t h = XXH3_128bits(px, 64 * 64 * 4);
    char name[1400];
    snprintf(name, sizeof name, "%s/tex2d_%016llx%016llx_64x64x1_0x0.png", dump, (unsigned long long)h.high64, (unsigned long long)h.low64);
    SDL_Surface *s = SDL_LoadPNG(name);
    assert(s);
    SDL_Surface *c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    assert(c && c->w == 64 && !memcmp(c->pixels, px, 64 * 64 * 4));
    SDL_DestroySurface(s); SDL_DestroySurface(c);

    uint8_t bc[16 * 16 * 8];  // 64x64 BC1: every block red (c0 = 0xF800 > c1 = 0), all indices 0
    for (int i = 0; i < 16 * 16; i++) memcpy(bc + i * 8, (uint8_t[]){0x00, 0xF8, 0, 0, 0, 0, 0, 0}, 8);
    NvnTexture b = make(&bc1, 64, 64, bc);
    b.format = 0x41;
    custom_tex_load(&b);
    custom_tex_load(&b);  // the same data twice is still one file
    h = XXH3_128bits(bc, sizeof bc);
    snprintf(name, sizeof name, "%s/tex2d_%016llx%016llx_64x64x1_0x0.png", dump, (unsigned long long)h.high64, (unsigned long long)h.low64);
    s = SDL_LoadPNG(name);
    assert(s);
    c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    assert(c && !memcmp(c->pixels, (uint8_t[]){255, 0, 0, 255}, 4));
    SDL_DestroySurface(s); SDL_DestroySurface(c);

    uint8_t tiny[8 * 8 * 4] = {0};
    NvnTexture k = make(&rgba8, 8, 8, tiny);
    k.format = 0x25;
    custom_tex_load(&k);
    snprintf(name, sizeof name, "%s/manifest.tsv", dump);
    FILE *m = fopen(name, "r");
    assert(m);
    char line[400]; int lines = 0, tinies = 0, dumped = 0;
    while (fgets(line, sizeof line, m)) { lines++; tinies += strstr(line, "\ttiny") != NULL; dumped += strstr(line, "\tdumped") != NULL; }
    fclose(m);
    assert(lines == 3 && tinies == 1 && dumped == 2);
    free(px);
    puts("texture dump naming, decode and manifest checks passed");
}
