// Offline texture namer/decoder for sshd/tools/texgen/romfs_scan.py: reads XTX texture records on stdin, computes the same
// name the runtime matches (custom_tex.c: XXH3-128 over the deswizzled level chain), decodes to RGBA PNG like
// SKYRECOMP_TEXTURE_DUMP does and answers one line per record: <name>\t<status>.
//   clang -I runtime -I runtime/nvn sshd/tools/texgen/texoffline.c runtime/nvn/tegra.c runtime/nvn/astc.c runtime/nvn/formats.c
//         -lSDL3 -o texoffline.exe        (the runtime's own code is #included, not copied)
//   texoffline <out dir> [pack dirs ';'-separated via SKYRECOMP_TEXTURE_DIR]
// Record (little endian u32 x6): format (NVN), width, height, levels, block_height_log2, byte size; then the swizzled chain.
// status: dumped | exists (PNG already in <out dir>) | covered (a pack replaces it) | tiny | undecoded | bad
#include "../../../runtime/nvn/custom_tex.c"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
Settings g_settings = {.hd_textures = true};

int main(int argc, char **argv) {
    if (argc < 2) return 2;
#ifdef _WIN32
    _setmode(0, _O_BINARY); _setmode(1, _O_BINARY);
#endif
    custom_tex_init();
    uint32_t h[6];
    while (fread(h, 4, 6, stdin) == 6) {
        uint32_t fmt = h[0], w = h[1], ht = h[2], lv = h[3], bh = h[4], size = h[5];
        uint8_t *data = malloc(size ? size : 1);
        if (!data || fread(data, 1, size, stdin) != size) return 3;
        NvnTexture *t = calloc(1, sizeof *t);
        t->format = fmt; t->width = w; t->height = ht; t->target = 1; t->samples = 1; t->levels = lv;
        t->addr = (uintptr_t)data;
        t->layout = (TexLayout){.width = w, .height = ht, .depth = 1, .layers = 1, .levels = lv, .fmt = nvn_format_info(fmt)};
        const char *status = "bad"; char name[200] = "-";
        size_t total, first;
        if (t->layout.fmt && t->layout.fmt->bpb) {
            tegra_layout_init(&t->layout);
            if (bh <= 5) t->layout.block_height_log2 = bh;
            uint64_t need = tegra_total_size(&t->layout);
            uint8_t *lin = need <= size ? gather_linear(t, &total, &first) : NULL;
            if (lin) {
                XXH128_hash_t x = XXH3_128bits(lin, total);
                snprintf(name, sizeof name, "tex2d_%016llx%016llx_%ux%ux1_0x0.png", (unsigned long long)x.high64, (unsigned long long)x.low64, w, ht);
                char path[1400]; snprintf(path, sizeof path, "%s/%s", argv[1], name);
                FILE *e = fopen(path, "rb");
                if (e) { fclose(e); status = "exists"; }
                else if (w < 64 && ht < 64) status = "tiny";
                else if (find(t, lin, total) || (first != total && find(t, lin, first))) status = "covered";
                else {
                    uint8_t *rgba = decode_rgba(t, lin);
                    if (!rgba) status = "undecoded";
                    else {
                        SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)ht, SDL_PIXELFORMAT_RGBA32, rgba, (int)w * 4);
                        status = s && SDL_SavePNG(s, path) ? "dumped" : "bad";
                        if (s) SDL_DestroySurface(s);
                        free(rgba);
                    }
                }
                free(lin);
            }
        }
        free(data); free(t);
        printf("%s\t%s\n", name, status); fflush(stdout);
    }
    return 0;
}
