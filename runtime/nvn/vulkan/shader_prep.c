// Shader / pipeline prewarm support: cache folder, key log, index of the game's shader code, frame statistics.
// See shader_prep.h (credits: SkywardRecomp's shader_prep.c, MIT).
#include <SDL3/SDL_timer.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "shader_prep.h"
#include "vk.h"

// ------------------------------------------------------------------ cache folder
const char *shader_cache_dir(void) {
    static const char *dir;
    if (!dir) {
        const char *e = getenv("LARECOMP_SHADER_CACHE_DIR");
        dir = e && *e ? e : "cache";
    }
    return dir;
}

void shader_cache_path(char *out, size_t n, const char *name) {
    static int made;
    if (!made) {
        made = 1;
        char d[512];
        mkdir(shader_cache_dir(), 0755);  // (a nested LARECOMP_SHADER_CACHE_DIR needs its parent to exist)
        snprintf(d, sizeof d, "%s/spirv", shader_cache_dir());
        mkdir(d, 0755);
    }
    snprintf(out, n, "%s/%s", shader_cache_dir(), name);
}

uint64_t shader_code_hash(const uint8_t *code, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h;
}

// ------------------------------------------------------------------ inflate (RFC 1951; own small decoder, no zlib in this tree)
typedef struct {
    const uint8_t *in; size_t inlen, incnt;
    uint32_t bitbuf; int bitcnt;
    uint8_t *out; size_t outlen, outcnt;
    int err;
} Inf;
typedef struct { uint16_t count[16]; uint16_t symbol[320]; } Huff;

static uint32_t inf_bits(Inf *s, int need) {
    uint32_t v = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt >= s->inlen) { s->err = 1; return 0; }
        v |= (uint32_t)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> need;
    s->bitcnt -= need;
    return v & ((1u << need) - 1);
}

static int inf_decode(Inf *s, const Huff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= (int)inf_bits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int huff_build(Huff *h, const uint8_t *length, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[length[i]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return left; }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (int i = 0; i < n; i++) if (length[i]) h->symbol[offs[length[i]]++] = (uint16_t)i;
    return left;
}

static const uint16_t LBASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint16_t LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t DBASE[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint16_t DEXT[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void inf_codes(Inf *s, const Huff *lc, const Huff *dc) {
    for (;;) {
        int sym = inf_decode(s, lc);
        if (sym < 0 || s->err) { s->err = 1; return; }
        if (sym < 256) {
            if (s->outcnt >= s->outlen) { s->err = 1; return; }
            s->out[s->outcnt++] = (uint8_t)sym;
        } else if (sym == 256) {
            return;
        } else {
            sym -= 257;
            if (sym >= 29) { s->err = 1; return; }
            int len = LBASE[sym] + (int)inf_bits(s, LEXT[sym]);
            int ds = inf_decode(s, dc);
            if (ds < 0 || ds >= 30 || s->err) { s->err = 1; return; }
            size_t dist = DBASE[ds] + inf_bits(s, DEXT[ds]);
            if (s->err || dist > s->outcnt || s->outcnt + (size_t)len > s->outlen) { s->err = 1; return; }
            for (int i = 0; i < len; i++, s->outcnt++) s->out[s->outcnt] = s->out[s->outcnt - dist];
        }
    }
}

static bool inflate_raw(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen) {
    Inf s = {.in = in, .inlen = inlen, .out = out, .outlen = outlen};
    Huff lc, dc;
    int last;
    do {
        last = (int)inf_bits(&s, 1);
        int type = (int)inf_bits(&s, 2);
        if (s.err) return false;
        if (type == 0) {
            s.bitbuf = 0, s.bitcnt = 0;
            if (s.incnt + 4 > s.inlen) return false;
            uint32_t len = s.in[s.incnt] | s.in[s.incnt + 1] << 8;
            s.incnt += 4;
            if (s.incnt + len > s.inlen || s.outcnt + len > s.outlen) return false;
            memcpy(s.out + s.outcnt, s.in + s.incnt, len);
            s.incnt += len, s.outcnt += len;
        } else if (type == 1) {
            uint8_t l[288];
            int i = 0;
            for (; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            huff_build(&lc, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            huff_build(&dc, l, 30);
            inf_codes(&s, &lc, &dc);
        } else if (type == 2) {
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            uint8_t l[320];
            int nlen = (int)inf_bits(&s, 5) + 257, ndist = (int)inf_bits(&s, 5) + 1, ncode = (int)inf_bits(&s, 4) + 4;
            if (s.err || nlen > 286 || ndist > 30) return false;
            int i;
            for (i = 0; i < ncode; i++) l[order[i]] = (uint8_t)inf_bits(&s, 3);
            for (; i < 19; i++) l[order[i]] = 0;
            if (huff_build(&lc, l, 19) != 0) return false;
            i = 0;
            while (i < nlen + ndist) {
                int sym = inf_decode(&s, &lc);
                if (sym < 0 || s.err) return false;
                if (sym < 16) l[i++] = (uint8_t)sym;
                else {
                    int len = 0, rep;
                    if (sym == 16) { if (i == 0) return false; len = l[i - 1]; rep = 3 + (int)inf_bits(&s, 2); }
                    else if (sym == 17) rep = 3 + (int)inf_bits(&s, 3);
                    else rep = 11 + (int)inf_bits(&s, 7);
                    if (i + rep > nlen + ndist) return false;
                    while (rep--) l[i++] = (uint8_t)len;
                }
            }
            if (huff_build(&lc, l, nlen) < 0) return false;
            if (huff_build(&dc, l + nlen, ndist) < 0) return false;
            inf_codes(&s, &lc, &dc);
        } else return false;
        if (s.err) return false;
    } while (!last);
    return s.outcnt == outlen;
}

static uint32_t rd_le32(const uint8_t *d) { uint32_t v; memcpy(&v, d, 4); return v; }
static uint32_t rd_be32(const uint8_t *d) { return (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3]; }

// gzip (one member) -> malloc'd bytes
static uint8_t *gunzip(const uint8_t *z, size_t zn, size_t *outn) {
    if (zn < 18 || z[0] != 0x1f || z[1] != 0x8b || z[2] != 8) return NULL;
    size_t p = 10;
    uint8_t flg = z[3];
    if (flg & 4) { if (p + 2 > zn) return NULL; p += 2 + (z[p] | z[p + 1] << 8); }
    if (flg & 8) { while (p < zn && z[p]) p++; p++; }
    if (flg & 16) { while (p < zn && z[p]) p++; p++; }
    if (flg & 2) p += 2;
    if (p >= zn - 8) return NULL;
    size_t an = rd_le32(z + zn - 4);
    if (!an || an > (512u << 20)) return NULL;
    uint8_t *a = malloc(an);
    if (!a || !inflate_raw(z + p, zn - 8 - p, a, an)) { free(a); return NULL; }
    *outn = an;
    return a;
}

// ------------------------------------------------------------------ index of the game's shader code
// Shaders.arc.gz: a gzip'd Wii U U8 archive (big-endian node table) of GLSLC program files (magic 91 68 86 19). Per stage,
// at 0x90 + 0x90 * i of the file: block offset (+4), code size (+0x38, = the code's const_offset) and the code's offset in
// the block (+0x3c). The code is what the game hands NVN (its 0x30-byte header included). (SkywardRecomp b27e251.)
typedef struct { uint64_t hash; const uint8_t *code; uint32_t size; } ArcEnt;
static ArcEnt *arc_tab;
static uint32_t arc_cap, arc_n;
static uint8_t *arc_data;
static _Atomic int arc_ready;  // set when the index is complete (the render thread looks up while it loads)

static void arc_add(uint64_t h, const uint8_t *code, uint32_t size) {
    if (!h) h = 1;
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (arc_cap - 1);
    while (arc_tab[i].hash && arc_tab[i].hash != h) i = (i + 1) & (arc_cap - 1);
    if (!arc_tab[i].hash) arc_n++;
    arc_tab[i] = (ArcEnt){h, code, size};
}

bool shader_arc_load(const char *romfs) {
    if (arc_ready) return true;
    if (arc_tab) return false;
    char p[1100];
    snprintf(p, sizeof p, "%s/Shaders/Shaders.arc.gz", romfs);
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *gz = len > 18 && len < (256 << 20) ? malloc((size_t)len) : NULL;
    if (gz && fread(gz, 1, (size_t)len, f) != (size_t)len) { free(gz); gz = NULL; }
    fclose(f);
    if (!gz) return false;
    size_t n = 0;
    uint8_t *a = gunzip(gz, (size_t)len, &n);
    free(gz);
    if (!a) return false;
    if (n < 0x20 || memcmp(a, "\x55\xaa\x38\x2d", 4)) { free(a); return false; }
    arc_cap = 1u << 14;
    arc_tab = calloc(arc_cap, sizeof *arc_tab);
    uint32_t root = rd_be32(a + 4);
    uint32_t nodes = root <= n - 12 ? rd_be32(a + root + 8) : 0;
    if (nodes > (n - root) / 12) nodes = 0;
    for (uint32_t i = 0; i < nodes; i++) {
        const uint8_t *e = a + root + 12 * (size_t)i;
        uint32_t off = rd_be32(e + 4), sz = rd_be32(e + 8);
        if (e[0] != 0 || off > n || sz > n - off || sz < 0x50) continue;
        const uint8_t *fl = a + off;
        if (memcmp(fl, "\x91\x68\x86\x19", 4)) continue;
        uint32_t ns = rd_le32(fl + 0x4c);
        for (uint32_t s = 0; s < ns && s < 6; s++) {
            uint32_t q = 0x90 + 0x90 * s;
            if (q + 0x40 > sz) break;
            uint32_t boff = rd_le32(fl + q + 4), csz = rd_le32(fl + q + 0x38), coff = rd_le32(fl + q + 0x3c);
            if (csz <= 0x30 || boff > sz || coff > sz - boff || csz > sz - boff - coff) continue;
            if (arc_n * 2 >= arc_cap) break;
            arc_add(shader_code_hash(fl + boff + coff, csz), fl + boff + coff, csz);
        }
    }
    arc_data = a;  // (kept: the index points into it)
    atomic_store(&arc_ready, arc_n > 0);
    return arc_n > 0;
}

const uint8_t *shader_arc_find(uint64_t h, uint32_t *size) {
    if (!atomic_load(&arc_ready) || !h) return NULL;
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (arc_cap - 1);
    while (arc_tab[i].hash) {
        if (arc_tab[i].hash == h) { if (size) *size = arc_tab[i].size; return arc_tab[i].code; }
        i = (i + 1) & (arc_cap - 1);
    }
    return NULL;
}

int shader_arc_count(void) { return (int)arc_n; }

// ------------------------------------------------------------------ key log
// "#shaderkeys 1 sk=<sizeof ShaderKey> pk=<sizeof PipeKey>" then
// "P vs=<hex> fs=<hex> vk=<enc> fk=<enc> pk=<enc>"; enc: two hex digits per byte, zero runs of 4+ as "z<count>."
static pthread_mutex_t kl_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *kl_file;
static ShaderKeyRec *kl_recs;
static int kl_n;
static uint64_t *kl_seen;  // line hashes (open addressing)
static uint32_t kl_seen_cap = 1u << 16;
static uint32_t kl_seen_n;
static bool kl_on;
static size_t kl_sk, kl_pk;

static bool kl_seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (kl_seen_n * 2 >= kl_seen_cap) {
        uint32_t nc = kl_seen_cap * 2;
        uint64_t *t = calloc(nc, sizeof *t);
        for (uint32_t i = 0; i < kl_seen_cap; i++)
            if (kl_seen[i]) { uint32_t j = (uint32_t)(kl_seen[i] ^ (kl_seen[i] >> 29)) & (nc - 1); while (t[j]) j = (j + 1) & (nc - 1); t[j] = kl_seen[i]; }
        free(kl_seen);
        kl_seen = t, kl_seen_cap = nc;
    }
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (kl_seen_cap - 1);
    while (kl_seen[i]) { if (kl_seen[i] == h) return false; i = (i + 1) & (kl_seen_cap - 1); }
    kl_seen[i] = h;
    kl_seen_n++;
    return true;
}

static size_t enc_bytes(const uint8_t *b, size_t n, char *o) {  // o: at least 2n + 1
    static const char hx[] = "0123456789abcdef";
    size_t w = 0;
    for (size_t i = 0; i < n;) {
        size_t z = 0;
        while (i + z < n && b[i + z] == 0) z++;
        if (z >= 4) { w += (size_t)sprintf(o + w, "z%zu.", z); i += z; continue; }
        o[w++] = hx[b[i] >> 4];
        o[w++] = hx[b[i] & 15];
        i++;
    }
    o[w] = 0;
    return w;
}

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

static uint8_t *dec_bytes(const char *s, const char **end, size_t *n) {
    size_t cap = 1024, w = 0;
    uint8_t *o = malloc(cap);
    while (*s && *s != ' ' && *s != '\n' && *s != '\r') {
        size_t run = 1;
        int v = 0;
        if (*s == 'z') {
            char *e;
            run = strtoul(s + 1, &e, 10);
            if (*e != '.' || run > 65536) { free(o); return NULL; }
            s = e + 1;
        } else {
            int a = hexv(s[0]), b = a >= 0 ? hexv(s[1]) : -1;
            if (b < 0) { free(o); return NULL; }
            v = a << 4 | b;
            s += 2;
        }
        while (w + run > cap) o = realloc(o, cap *= 2);
        memset(o + w, v, run);
        w += run;
    }
    *end = s;
    *n = w;
    return o;
}

static bool kl_parse(const char *line, ShaderKeyRec *r) {
    memset(r, 0, sizeof *r);
    if (line[0] != 'P' || line[1] != ' ') return false;
    const char *p = strstr(line, "vs=");
    if (!p) return false;
    r->vs = strtoull(p + 3, NULL, 16);
    if (!(p = strstr(line, " fs="))) return false;
    r->fs = strtoull(p + 4, NULL, 16);
    const char *e;
    if (!(p = strstr(line, " vk=")) || !(r->vk = dec_bytes(p + 4, &e, &r->nvk))) return false;
    if (!(p = strstr(line, " fk=")) || !(r->fk = dec_bytes(p + 4, &e, &r->nfk))) return false;
    if (!(p = strstr(line, " pk=")) || !(r->pk = dec_bytes(p + 4, &e, &r->npk))) return false;
    return r->vs && r->fs && r->nvk == kl_sk && r->nfk == kl_sk && r->npk == kl_pk;
}

void shader_keys_init(size_t sk_size, size_t pk_size) {
    pthread_mutex_lock(&kl_lock);
    if (kl_on) { pthread_mutex_unlock(&kl_lock); return; }
    kl_on = true;
    kl_sk = sk_size, kl_pk = pk_size;
    kl_seen = calloc(kl_seen_cap, sizeof *kl_seen);
    char path[600], hdr[128];
    shader_cache_path(path, sizeof path, "shader_keys.txt");
    snprintf(hdr, sizeof hdr, "#shaderkeys 1 sk=%zu pk=%zu", sk_size, pk_size);
    FILE *f = fopen(path, "rb");
    bool ok = false;
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *txt = n > 0 && n < (256l << 20) ? malloc((size_t)n + 1) : NULL;
        if (txt && fread(txt, 1, (size_t)n, f) == (size_t)n) {
            txt[n] = 0;
            ok = !strncmp(txt, hdr, strlen(hdr));
            int cap = 0;
            for (char *line = ok ? strchr(txt, '\n') : NULL; line; ) {
                line++;
                char *nl = strchr(line, '\n');
                if (nl) *nl = 0;
                ShaderKeyRec r;
                if (*line && kl_parse(line, &r)) {
                    uint64_t h = shader_code_hash((const uint8_t *)line, strlen(line));
                    if (kl_seen_add(h)) {
                        if (kl_n == cap) { cap = cap ? cap * 2 : 1024; kl_recs = realloc(kl_recs, (size_t)cap * sizeof *kl_recs); }
                        kl_recs[kl_n++] = r;
                    } else { free(r.vk); free(r.fk); free(r.pk); }
                }
                line = nl;
            }
        }
        free(txt);
        fclose(f);
        if (!ok) {  // another layout: keep it aside, start a new file
            char old[620];
            snprintf(old, sizeof old, "%s.old", path);
            remove(old);
            rename(path, old);
        }
    }
    kl_file = fopen(path, ok ? "ab" : "wb");
    if (kl_file && !ok) { fprintf(kl_file, "%s\n", hdr); fflush(kl_file); }
    pthread_mutex_unlock(&kl_lock);
}

int shader_keys_count(void) { return kl_n; }

bool shader_keys_get(int i, ShaderKeyRec *r) {
    if (i < 0 || i >= kl_n) return false;
    *r = kl_recs[i];
    return true;
}

void shader_keys_note(uint64_t vs, uint64_t fs, const void *vk, size_t nvk, const void *fk, size_t nfk, const void *pk, size_t npk) {
    if (!kl_on || !kl_file) return;
    size_t cap = 2 * (nvk + nfk + npk) + 128;
    char *line = malloc(cap);
    size_t o = (size_t)snprintf(line, cap, "P vs=%016" PRIx64 " fs=%016" PRIx64 " vk=", vs, fs);
    o += enc_bytes(vk, nvk, line + o);
    o += (size_t)sprintf(line + o, " fk=");
    o += enc_bytes(fk, nfk, line + o);
    o += (size_t)sprintf(line + o, " pk=");
    o += enc_bytes(pk, npk, line + o);
    pthread_mutex_lock(&kl_lock);
    if (kl_seen_add(shader_code_hash((const uint8_t *)line, o))) { fprintf(kl_file, "%s\n", line); fflush(kl_file); }
    pthread_mutex_unlock(&kl_lock);
    free(line);
}

// ------------------------------------------------------------------ prewarm progress
static _Atomic int pp_active, pp_done, pp_total, pp_skip;
bool shader_prep_active(void) { return atomic_load(&pp_active); }
void shader_prep_progress(int *d, int *t) { *d = atomic_load(&pp_done); *t = atomic_load(&pp_total); }
void shader_prep_skip(void) { atomic_store(&pp_skip, 1); }
bool shader_prep_skipped(void) { return atomic_load(&pp_skip) != 0; }
void shader_prep_set(bool active, int done, int total) { atomic_store(&pp_done, done); atomic_store(&pp_total, total); atomic_store(&pp_active, active); }

// ------------------------------------------------------------------ frame statistics
static _Atomic uint64_t sps[SPS_COUNT];
void shader_prep_stat_add(int which, uint64_t v) { atomic_fetch_add(&sps[which], v); }

static struct {
    uint64_t n, first_ns, last_ns, worst_ns, over50, over100, over150, win150, last_win, next_log_ns, first_ms;
    uint64_t worst_at;
} fs_;

void shader_prep_summary(const char *why) {
    double secs = fs_.n > 1 ? (double)(fs_.last_ns - fs_.first_ns) / 1e9 : 0;
    LOG("[frames] %s: %llu frames in %.1f s, mean %.1f fps, worst %.0f ms (present %llu), over 50 ms: %llu, over 100 ms: %llu, "
        "over 150 ms: %llu (in %llu two-second windows), first present at %llu ms\n",
        why, (unsigned long long)fs_.n, secs, secs > 0 ? (double)(fs_.n - 1) / secs : 0.0, (double)fs_.worst_ns / 1e6,
        (unsigned long long)fs_.worst_at, (unsigned long long)fs_.over50, (unsigned long long)fs_.over100,
        (unsigned long long)fs_.over150, (unsigned long long)fs_.win150, (unsigned long long)fs_.first_ms);
    vk_memory_line();
    LOG("[shaderprep] stats: prepared programs used %llu, prepared pipelines used %llu, pipelines built by the game itself %llu "
        "(programs %llu), waited for builds %llu times / %.0f ms, waits cut by the budget %llu / %.0f ms, pipelines prepared %llu\n",
        (unsigned long long)atomic_load(&sps[SPS_PROG_HIT]), (unsigned long long)atomic_load(&sps[SPS_PIPE_HIT]),
        (unsigned long long)atomic_load(&sps[SPS_PIPE_NEW]), (unsigned long long)atomic_load(&sps[SPS_PROG_NEW]),
        (unsigned long long)atomic_load(&sps[SPS_WAITS]), (double)atomic_load(&sps[SPS_WAIT_NS]) / 1e6,
        (unsigned long long)atomic_load(&sps[SPS_CUTS]), (double)atomic_load(&sps[SPS_CUT_NS]) / 1e6,
        (unsigned long long)atomic_load(&sps[SPS_PREP_PIPES]));
}

// LARECOMP_FRAME_LOG=<file>: one line per presented frame ("present ms dt_ms frame_since_autoload_T0|-1"), for 1 % lows
// and the worst frame of a chosen window on devices. Off unless set.
static void frame_log(uint64_t now, uint64_t prev) {
    static FILE *f;
    static int init;
    static uint64_t next_flush;
    if (!init) { init = 1; const char *p = getenv("LARECOMP_FRAME_LOG"); if (p && *p) f = fopen(p, "w");
#ifndef _WIN32
        if (f) fchmod(fileno(f), 0666);  // (a device: adb must be able to read it, like the game log)
#endif
    }
    if (!f) return;
    extern bool autoload_script_frame(uint64_t *frame);
    extern uint64_t renderer_present_count(void);
    uint64_t rel = renderer_present_count();
    if (!autoload_script_frame(&rel)) rel = ~0ull;
    fprintf(f, "%llu %.3f %.3f %lld\n", (unsigned long long)fs_.n, (double)now / 1e6, (double)(now - prev) / 1e6, (long long)rel);
    if (now >= next_flush) { fflush(f); next_flush = now + 2000000000ull; }
}

void shader_prep_frame(void) {
    uint64_t now = SDL_GetTicksNS();
    if (fs_.n) frame_log(now, fs_.last_ns);
    if (!fs_.n) { fs_.first_ns = now; fs_.first_ms = SDL_GetTicks(); fs_.next_log_ns = now + 10000000000ull; }
    else {
        uint64_t dt = now - fs_.last_ns;
        if (dt > fs_.worst_ns) fs_.worst_ns = dt, fs_.worst_at = fs_.n;
        if (dt > 50000000ull) fs_.over50++;
        if (dt > 100000000ull) {
            fs_.over100++;
            LOG("[frames] hitch %.0f ms at present %llu, t = %.1f s\n", (double)dt / 1e6, (unsigned long long)fs_.n, (double)(now - fs_.first_ns) / 1e9);
        }
        if (dt > 150000000ull) {
            fs_.over150++;
            uint64_t w = (now - fs_.first_ns) / 2000000000ull + 1;
            if (w != fs_.last_win) fs_.win150++, fs_.last_win = w;
        }
    }
    fs_.n++;
    fs_.last_ns = now;
    if (now >= fs_.next_log_ns) { fs_.next_log_ns = now + 10000000000ull; shader_prep_summary("running"); }
}
