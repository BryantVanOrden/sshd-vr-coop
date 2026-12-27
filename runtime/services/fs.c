// fsp-srv: RomFS as a raw storage image, save data and SD card backed by host directories.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../hle.h"
#include "../rando.h"
#include "../ipc.h"
#include "../settings.h"
#include "../mods.h"
#include "../hle/prompt_text.h"
#include "../paths.h"
#include "../coop/coop_sshd.h"
#include "../coop/coop_world.h"
#include "../../sshd/stream/save_pick.h"
#include "../../sshd/coop/coop_join_save.h"
#include "../xr/xr_stream.h"
#include "../../sshd/stream/save_journal.h"
#include "../../sshd/stream/saves_backup.h"
#include "../../sshd/stream/save_sync.h"

#define FS_PATH_NOT_FOUND MAKE_RESULT(2, 1)
#define FS_PATH_EXISTS MAKE_RESULT(2, 2)
#define FS_TARGET_LOCKED MAKE_RESULT(2, 7)
#define FS_NOT_EMPTY MAKE_RESULT(2, 8)

const char *g_save_dir = "save";
static int romfs_fd = -1;

// ------------------------------------------------------------------ RomFS file index (offset -> path)
typedef struct { uint64_t start, size; char *path; int fd; const uint8_t *mem; } Overlay;
// in-image patches (copies of RomFS tables with changes): header, dir meta, file hash, file meta
typedef struct { uint64_t off, size; uint8_t *data; } Patch;
static Patch patches[16];
static int npatches;
static Overlay *ov;
static int ov_n, ov_cap;
static uint8_t *ov_meta;
static uint64_t ov_meta_off, ov_meta_size, ov_end;
// Lets the runtime see which game files are being streamed (e.g. which level is loading).
typedef struct { uint64_t off, size; char *path; uint32_t meta; } RomFile;
static RomFile *rom_files;
static int rom_nfiles;
static uint64_t rom_data_off;

bool romfs_find_file(const char *rel, int *out_fd, uint64_t *out_off, uint64_t *out_size);

// Reboot: the next seed builds its own index / overlay when the game opens the RomFS again.
RT_ON_RESET(fs_reset) {
    for (int i = 0; i < ov_n; i++) {
        if (ov[i].fd >= 0) close(ov[i].fd);
        free(ov[i].path);
    }
    for (int i = 0; i < npatches; i++) free(patches[i].data);  // (ov_meta and the extended table are among these)
    for (int i = 0; i < rom_nfiles; i++) free(rom_files[i].path);
    free(ov), free(rom_files);
    ov = NULL, ov_n = ov_cap = 0;
    ov_meta = NULL, ov_meta_off = ov_meta_size = ov_end = 0;
    npatches = 0;
    rom_files = NULL, rom_nfiles = 0, rom_data_off = 0;
    if (romfs_fd >= 0) close(romfs_fd);
    romfs_fd = -1;
    g_save_dir = "save";
}

static int rom_cmp(const void *a, const void *b) {
    const RomFile *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void rom_dir_path(const uint8_t *dmeta, uint32_t dsize, uint32_t dir, char *out, size_t cap) {
    char parts[16][256];
    int n = 0;
    while (dir != 0 && dir < dsize && n < 16) {  // root (offset 0) has an empty name
        uint32_t parent, namelen;
        memcpy(&parent, dmeta + dir, 4);
        memcpy(&namelen, dmeta + dir + 0x14, 4);
        if (namelen > 255) namelen = 255;
        memcpy(parts[n], dmeta + dir + 0x18, namelen);
        parts[n][namelen] = 0;
        n++;
        dir = parent;
    }
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) { strlcat(out, parts[i], cap); strlcat(out, "/", cap); }
}

// ---- files a seed ADDS (names the game's RomFS doesn't have: generated dungeon cells...). The game parses the
// RomFS tables itself, so they're extended: a copy of the file-meta table with the new entries appended (linked
// into their directory's file list and the name hash buckets) is placed past the end of the image, the header,
// directory table and hash table are patched to match. New files must go into existing directories.
static uint32_t romfs_hash(uint32_t parent, const char *name, uint32_t len) {
    uint32_t hash = parent ^ 123456789;
    for (uint32_t i = 0; i < len; i++) { hash = (hash >> 5) | (hash << 27); hash ^= (uint8_t)name[i]; }
    return hash;
}

static int path_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

typedef struct { char rel[1024]; char host[1200]; uint64_t size; } NewFile;

static void walk_new(const char *root, const char *rel, char **known, int nknown, NewFile **out, int *n, int *cap) {
    char dirp[1200];
    snprintf(dirp, sizeof dirp, "%s/%s", root, rel);
    DIR *d = opendir(dirp);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char r2[1024], h2[1200];
        snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(h2, sizeof h2, "%s/%s", root, r2);
        struct stat sb;
        if (stat(h2, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { walk_new(root, r2, known, nknown, out, n, cap); continue; }
        const char *key = r2;
        if (bsearch(&key, known, nknown, sizeof *known, path_cmp)) continue;  // replaces an existing file
        bool already = false;
        for (int j = 0; j < *n; j++) {
            if (!strcmp((*out)[j].rel, r2)) { already = true; break; }
        }
        if (already) continue;
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *out = realloc(*out, sizeof **out * *cap); }
        strlcpy((*out)[*n].rel, r2, sizeof (*out)[*n].rel);
        strlcpy((*out)[*n].host, h2, sizeof (*out)[*n].host);
        (*out)[*n].size = (uint64_t)sb.st_size;
        (*n)++;
    }
    closedir(d);
}

// directory entry offset for "a/b/c" (NULL-terminated walk from the root, offset 0), -1 if missing
static int64_t dir_lookup(const uint8_t *dm, uint64_t dsz, const char *path) {
    uint32_t cur = 0;
    char buf[1024];
    strlcpy(buf, path, sizeof buf);
    for (char *tok = strtok(buf, "/"); tok; tok = strtok(NULL, "/")) {
        uint32_t child;
        memcpy(&child, dm + cur + 8, 4);
        while (child != 0xFFFFFFFFu && child + 0x18 <= dsz) {
            uint32_t nl;
            memcpy(&nl, dm + child + 0x14, 4);
            if (nl == strlen(tok) && !memcmp(dm + child + 0x18, tok, nl)) break;
            memcpy(&child, dm + child + 4, 4);
        }
        if (child == 0xFFFFFFFFu || child + 0x18 > dsz) return -1;
        cur = child;
    }
    return cur;
}

static void add_new_files(int fd, const uint64_t *h, const uint8_t *dmeta, uint64_t dsz, uint64_t fsz) {
    char **known = malloc(sizeof *known * rom_nfiles);
    for (int i = 0; i < rom_nfiles; i++) known[i] = rom_files[i].path;
    qsort(known, rom_nfiles, sizeof *known, path_cmp);
    NewFile *nf = NULL;
    int n = 0, cap = 0;

    // Scan active mods in priority order
    char mod_dirs[MAX_MODS][1100];
    int nmod_dirs = mods_get_active_romfs_dirs(mod_dirs, MAX_MODS);
    for (int m = 0; m < nmod_dirs; m++) {
        walk_new(mod_dirs[m], "", known, rom_nfiles, &nf, &n, &cap);
    }

    // Scan rando seed if present
    const char *seed = rando_seed_dir();
    if (seed) {
        char root[1100];
        snprintf(root, sizeof root, "%s/romfs", seed);
        walk_new(root, "", known, rom_nfiles, &nf, &n, &cap);
    }
    free(known);
    if (!n) return;
    rom_files = realloc(rom_files, sizeof(RomFile) * (rom_nfiles + n));
    uint64_t hoff = h[5], hsz = h[6];
    uint8_t *dcopy = malloc(dsz), *hcopy = malloc(hsz), *head = malloc(0x50);
    memcpy(dcopy, dmeta, dsz);
    if (pread(fd, hcopy, hsz, (off_t)hoff) != (ssize_t)hsz || pread(fd, head, 0x50, 0) != 0x50) return;
    // the file-meta table to extend: the override-patched copy if there is one
    const uint8_t *base_meta = ov_meta;
    uint8_t *tmp = NULL;
    if (!base_meta) { tmp = malloc(fsz); pread(fd, tmp, fsz, (off_t)h[7]); base_meta = tmp; }
    uint64_t extra = 0;
    for (int i = 0; i < n; i++) {
        const char *name = strrchr(nf[i].rel, '/');
        name = name ? name + 1 : nf[i].rel;
        extra += 0x20 + ((strlen(name) + 3) & ~3u);
    }
    uint64_t nsz = fsz + extra;
    uint8_t *meta = calloc(1, nsz);
    memcpy(meta, base_meta, fsz);
    free(tmp);
    if (!ov_end) {
        struct stat rs;
        fstat(fd, &rs);
        ov_end = (rs.st_size + 0xF) & ~0xFull;
    }
    uint64_t meta_at = ov_end;  // the new table first, then the new files' data
    uint64_t data_at = (meta_at + nsz + 0xF) & ~0xFull;
    uint32_t nb = (uint32_t)(hsz / 4);
    uint64_t o = fsz;
    int added = 0;
    for (int i = 0; i < n; i++) {
        char dirp[1024];
        strlcpy(dirp, nf[i].rel, sizeof dirp);
        char *slash = strrchr(dirp, '/');
        const char *name = slash ? slash + 1 : nf[i].rel;
        if (slash) *slash = 0; else dirp[0] = 0;
        int64_t dir = dir_lookup(dcopy, dsz, dirp);
        if (dir < 0) { LOG("[fs] seed file %s: directory not in the game's RomFS, skipped\n", nf[i].rel); continue; }
        uint32_t nl = (uint32_t)strlen(name), d32 = (uint32_t)dir, entry = (uint32_t)o, child;
        memcpy(&child, dcopy + dir + 0xC, 4);  // dir's first file -> becomes our sibling
        uint64_t rel = data_at - rom_data_off, size = nf[i].size;
        uint32_t bucket = romfs_hash(d32, name, nl) % nb, prev;
        memcpy(&prev, hcopy + 4 * bucket, 4);
        memcpy(meta + o, &d32, 4);
        memcpy(meta + o + 4, &child, 4);
        memcpy(meta + o + 8, &rel, 8);
        memcpy(meta + o + 0x10, &size, 8);
        memcpy(meta + o + 0x18, &prev, 4);
        memcpy(meta + o + 0x1C, &nl, 4);
        memcpy(meta + o + 0x20, name, nl);
        memcpy(dcopy + dir + 0xC, &entry, 4);
        memcpy(hcopy + 4 * bucket, &entry, 4);
        o += 0x20 + ((nl + 3) & ~3u);
        if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
        ov[ov_n++] = (Overlay){data_at, size, strdup(nf[i].host), -1, NULL};
        rom_files[rom_nfiles++] = (RomFile){data_at, size, strdup(nf[i].rel), entry};
        data_at = (data_at + size + 0xF) & ~0xFull;
        added++;
    }
    // the new table goes before the new data (keep the overlay list sorted by start)
    if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
    memmove(ov + (ov_n - added) + 1, ov + (ov_n - added), sizeof *ov * added);
    ov[ov_n - added] = (Overlay){meta_at, nsz, NULL, -1, meta};
    ov_n++;
    ov_end = data_at;
    uint64_t fmeta_off = meta_at, fmeta_size = o;
    memcpy(head + 7 * 8, &fmeta_off, 8);
    memcpy(head + 8 * 8, &fmeta_size, 8);
    patches[npatches++] = (Patch){0, 0x50, head};
    patches[npatches++] = (Patch){h[3], dsz, dcopy};
    patches[npatches++] = (Patch){hoff, hsz, hcopy};
    LOG("[fs] randomizer: %d new romfs files\n", added);
}

static void rom_index(int fd) {
    uint64_t h[10];
    if (pread(fd, h, sizeof h, 0) != (ssize_t)sizeof h) return;
    // header: size, dir hash (off,size), dir meta (off,size), file hash (off,size), file meta (off,size), data off
    uint64_t doff = h[3], dsz = h[4], foff = h[7], fsz = h[8];
    rom_data_off = h[9];
    uint8_t *dmeta = malloc(dsz), *fmeta = malloc(fsz);
    if (pread(fd, dmeta, dsz, (off_t)doff) != (ssize_t)dsz || pread(fd, fmeta, fsz, (off_t)foff) != (ssize_t)fsz) return;
    int cap = 4096;
    rom_files = malloc(sizeof(RomFile) * cap);
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        uint32_t parent, namelen;
        uint64_t data, size;
        memcpy(&parent, fmeta + o, 4);
        memcpy(&data, fmeta + o + 8, 8);
        memcpy(&size, fmeta + o + 0x10, 8);
        memcpy(&namelen, fmeta + o + 0x1C, 4);
        char dir[1024], name[256];
        rom_dir_path(dmeta, (uint32_t)dsz, parent, dir, sizeof dir);
        uint32_t nl = namelen > 255 ? 255 : namelen;
        memcpy(name, fmeta + o + 0x20, nl);
        name[nl] = 0;
        if (rom_nfiles == cap) { cap *= 2; rom_files = realloc(rom_files, sizeof(RomFile) * cap); }
        char *path = malloc(strlen(dir) + nl + 1);
        strcpy(path, dir);
        strcat(path, name);
        rom_files[rom_nfiles++] = (RomFile){rom_data_off + data, size, path, (uint32_t)o};
        o += 0x20 + ((namelen + 3) & ~3u);
    }
    mods_init();
    // Mod & Randomizer seed: replacement files are served from mod folders or seed folder.
    // The file-meta table is patched (in a copy) to point them at data appended past the end of the image;
    // reads there go to host files.
    for (int i = 0; i < rom_nfiles; i++) {
        char host[1200];
        extern bool dash_gauge_override(int fd, uint64_t off, uint64_t size, const char *path, char *out, size_t cap);
        if (!mods_romfs_override(rom_files[i].path, host, sizeof host) &&
            !rando_romfs_override(rom_files[i].path, host, sizeof host) &&
            !dash_gauge_override(fd, rom_files[i].off, rom_files[i].size, rom_files[i].path, host, sizeof host)) continue;
        struct stat sb;
        if (stat(host, &sb)) continue;
        if (!ov_meta) {
            ov_meta = malloc(fsz);
            memcpy(ov_meta, fmeta, fsz);
            ov_meta_off = foff;
            ov_meta_size = fsz;
            struct stat rs;
            fstat(fd, &rs);
            ov_end = (rs.st_size + 0xF) & ~0xFull;
        }
        uint64_t rel = ov_end - rom_data_off, size = (uint64_t)sb.st_size;
        memcpy(ov_meta + rom_files[i].meta + 8, &rel, 8);
        memcpy(ov_meta + rom_files[i].meta + 0x10, &size, 8);
        if (ov_n == ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 256; ov = realloc(ov, sizeof *ov * ov_cap); }
        ov[ov_n].start = ov_end;
        ov[ov_n].size = size;
        ov[ov_n].path = strdup(host);
        ov[ov_n].fd = -1;
        ov[ov_n].mem = NULL;
        ov_n++;
        ov_end = (ov_end + size + 0xF) & ~0xFull;
    }
    if (ov_n) LOG("[fs] layeredfs: %d romfs files replaced\n", ov_n);
    if (ov_meta) { patches[npatches++] = (Patch){ov_meta_off, ov_meta_size, ov_meta}; }
    add_new_files(fd, h, dmeta, dsz, fsz);
    qsort(rom_files, rom_nfiles, sizeof *rom_files, rom_cmp);
    free(dmeta);
    free(fmeta);
    LOG("[fs] romfs index: %d files\n", rom_nfiles);
}

// Virtual RomFS image read: original bytes, with the patched file table and appended replacement files.
static ssize_t romfs_read(int fd, uint8_t *dst, uint64_t size, uint64_t off) {
    if (!ov_n && !npatches) return pread(fd, dst, size, (off_t)off);
    uint64_t done = 0;
    while (done < size) {
        uint64_t o = off + done, n = size - done;
        if (ov_n && o >= ov[0].start) {  // appended region
            int i = 0;
            while (i < ov_n && !(o >= ov[i].start && o < ov[i].start + ((ov[i].size + 0xF) & ~0xFull))) i++;
            if (i == ov_n) { memset(dst + done, 0, n); done += n; break; }
            uint64_t in = o - ov[i].start, avail = ((ov[i].size + 0xF) & ~0xFull) - in;
            if (n > avail) n = avail;
            ssize_t r;
            if (ov[i].mem) {  // in-memory blob (the extended file table)
                r = in < ov[i].size ? (ssize_t)(n < ov[i].size - in ? n : ov[i].size - in) : 0;
                memcpy(dst + done, ov[i].mem + in, (size_t)r);
            } else {
                if (ov[i].fd < 0) ov[i].fd = open(ov[i].path, O_RDONLY);
                r = in < ov[i].size ? pread(ov[i].fd, dst + done, n < ov[i].size - in ? n : ov[i].size - in, (off_t)in) : 0;
            }
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
        } else {
            if (ov_n && o + n > ov[0].start) n = ov[0].start - o;
            ssize_t r = pread(fd, dst + done, n, (off_t)o);
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
            // overlay the patched tables (file meta, and with added files: header, dir meta, file hash)
            for (int k = 0; k < npatches; k++) {
                uint64_t a = o > patches[k].off ? o : patches[k].off;
                uint64_t b = o + n < patches[k].off + patches[k].size ? o + n : patches[k].off + patches[k].size;
                if (a < b) memcpy(dst + done + (a - o), patches[k].data + (a - patches[k].off), b - a);
            }
        }
        done += n;
    }
    return (ssize_t)done;
}

// Path of the RomFS file containing image offset `off` (NULL if none).
const char *romfs_file_at(uint64_t off) {
    int lo = 0, hi = rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < rom_files[mid].off) hi = mid - 1;
        else if (off >= rom_files[mid].off + rom_files[mid].size) lo = mid + 1;
        else return rom_files[mid].path;
    }
    return NULL;
}

bool romfs_find_file(const char *rel, int *out_fd, uint64_t *out_off, uint64_t *out_size) {
    if (!rel || romfs_fd < 0) return false;
    while (*rel == '/') rel++;
    for (int i = 0; i < rom_nfiles; i++) {
        if (!strcasecmp(rom_files[i].path, rel)) {
            if (out_fd) *out_fd = romfs_fd;
            if (out_off) *out_off = rom_files[i].off;
            if (out_size) *out_size = rom_files[i].size;
            return true;
        }
    }
    return false;
}

// Calls fn for each RomFS file whose path starts with `prefix` (runtime/nvn/texpatch.c: every layout archive)
void romfs_each(const char *prefix, void (*fn)(const char *path)) {
    size_t n = strlen(prefix);
    for (int i = 0; i < rom_nfiles; i++)
        if (!strncasecmp(rom_files[i].path, prefix, n)) fn(rom_files[i].path);
}

void romfs_file_read_hook(const char *path);

// ------------------------------------------------------------------ IStorage (raw RomFS image)
typedef struct { int fd; uint64_t size; } Storage;

static void storage(Service *s, IpcReq *req, IpcResp *resp) {
    Storage *st = s->state;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        plat_guest_write_begin(b->addr, size);  // (the OS writes guest memory: platform.h)
        ssize_t n = romfs_read(st->fd, (uint8_t *)(uintptr_t)b->addr, size, off);
        if (n > 0) prompt_text_read(off, (uint8_t *)(uintptr_t)b->addr, (uint64_t)n);   // (message files in the words of the controls in use)
        plat_guest_write_end(b->addr, size);
        if (n < 0) LOG("[fs] storage read failed at %llx: %s\n", off, strerror(errno));
        {
            const char *path = romfs_file_at(off);
            static const char *last;
            if (path && path != last) {
                last = path;
                if (getenv("LARECOMP_LOG_FILES")) LOG("[fs] read %s\n", path);
                romfs_file_read_hook(path);
            }
        }
        static uint64_t reads, bytes;
        reads++;
        bytes += size;
        if ((reads & (reads - 1)) == 0) LOG("[fs] romfs reads: %llu (%llu KB)\n", reads, bytes >> 10);
        break;
    }
    case 4: OUT(uint64_t, 0) = ov_n ? ov_end : st->size; resp_size(resp, 8); break;  // GetSize
    default: LOG("[fs] IStorage cmd %u (ok)\n", req->cmd);
    }
}

static Service *open_romfs_storage(void) {
    if (romfs_fd < 0) {
        char path[1024];
        snprintf(path, sizeof path, "%s.bin", g_romfs_dir);  // extracted/romfs.bin
        romfs_fd = open(path, O_RDONLY);
#if defined(__ANDROID__)
        if (romfs_fd < 0) {
            romfs_fd = open("romfs.bin", O_RDONLY);
        }
        if (romfs_fd < 0) {
            char alt[1024];
            snprintf(alt, sizeof alt, "%s/romfs.bin", rt_data_root());
            romfs_fd = open(alt, O_RDONLY);
        }
#endif
        if (romfs_fd < 0) FATAL("cannot open %s (set up the game files on the start screen)\n", path);
        rom_index(romfs_fd);
    }
    Storage *st = calloc(1, sizeof *st);
    st->fd = romfs_fd;
    struct stat sb;
    fstat(romfs_fd, &sb);
    st->size = sb.st_size;
    return service_new("IStorage(romfs)", storage, st);
}

// ------------------------------------------------------------------ host-directory filesystem
// sj: a save's recovery journal (sshd/stream/save_journal.h): before the game changes something for the first time since the last Commit, what is needed
// to put it back is kept; Commit syncs the files and drops it; the next mount finishes an unfinished one (a crash / kill / power loss in the middle of a
// save leaves the last committed save, never a half written one). save: a save data's (not the SD card's).
typedef struct { char root[1024]; bool save; SaveJournal *sj; bool stream; } HostFs;  // stream: a headset's working copy (every Commit goes back to that headset)
typedef struct { int fd; char path[1100]; bool save; SaveJournal *sj; uint32_t jepoch; } HostFile;

// Every change of a save and its Commit happen under save_mutex; the automatic backups (and a co-op session reading the save) take it too, so they
// never copy a save in the middle of a write. fs_save_lock fails (false) while the game has written a save that is not committed yet.
static pthread_mutex_t save_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t save_dirty_ns;   // (__atomic_*) when the game last changed a save, 0 after its Commit
static void save_dirty(bool save) { if (save) __atomic_store_n(&save_dirty_ns, plat_now_ns() | 1, __ATOMIC_RELAXED); }
bool fs_save_pending(void) {   // a save changed and not committed within the last 20 s (a save not committed by then does not hold anyone up longer)
    uint64_t t = __atomic_load_n(&save_dirty_ns, __ATOMIC_RELAXED);
    return t && plat_now_ns() - t < 20000000000ull;
}
// The app is being closed (the system removed it: Home on a headset): a save the game is in the middle of gets its Commit first, 5 s at most.
void save_finish(void) {
    for (int i = 0; i < 250 && fs_save_pending(); i++) {
        if (!i) LOG("[fs] closing: waiting for the save being written\n");
        nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
        if (!fs_save_pending()) LOG("[fs] closing: the save is committed after %d ms\n", (i + 1) * 20);
    }
}
bool fs_save_lock(void) {
    pthread_mutex_lock(&save_mutex);
    if (!fs_save_pending()) return true;
    pthread_mutex_unlock(&save_mutex);
    return false;
}
void fs_save_unlock(void) { pthread_mutex_unlock(&save_mutex); }
void fs_save_hold(void) { pthread_mutex_lock(&save_mutex); }   // (waits for the change in progress only; unlike fs_save_lock it does not ask for a committed save)
// (under save_mutex) a file's first change in a commit window: its content goes into the journal
static void save_journal_file(HostFile *f) {
    if (!f->sj || f->jepoch == sj_epoch(f->sj)) return;
    sj_before_write(f->sj, f->path);
    f->jepoch = sj_epoch(f->sj);
}
typedef struct { DIR *d; char path[1024]; int mode; } HostDir;

static const char *in_path(IpcReq *req, int i) {
    if (i < req->nx) return (const char *)(uintptr_t)req->x[i].addr;
    if (i < req->na) return (const char *)(uintptr_t)req->a[i].addr;
    return "";
}

static void host_path(HostFs *fs, const char *p, char *out, size_t n) {
    snprintf(out, n, "%s%s%s", fs->root, p[0] == '/' ? "" : "/", p);
}

static uint32_t errno_result(void) {
    if (errno == ENOENT || errno == ENOTDIR) return FS_PATH_NOT_FOUND;
    if (errno == EEXIST) return FS_PATH_EXISTS;
    if (errno == ENOTEMPTY) return FS_NOT_EMPTY;
    return MAKE_RESULT(2, 4000);
}

// The game closed its handle: the file is closed here too (an open one cannot be replaced on Windows: the stream host writes a headset's save over it)
static void file_closed(Service *s) {
    HostFile *f = s->state;
    close(f->fd);
    free(f);
    s->state = NULL;
}
static void dir_closed(Service *s) {
    HostDir *d = s->state;
    closedir(d->d);
    free(d);
    s->state = NULL;
}
static void file(Service *s, IpcReq *req, IpcResp *resp) {
    HostFile *f = s->state;
    switch (req->cmd) {
    case 0: {  // Read(option, offset, size) -> B
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *b = out_buf(req, 0);
        if ((uint64_t)size > b->size) size = (int64_t)b->size;
        plat_guest_write_begin(b->addr, (uint64_t)size);  // (the OS writes guest memory: platform.h)
        ssize_t n = pread(f->fd, (void *)(uintptr_t)b->addr, (size_t)size, off);
        plat_guest_write_end(b->addr, (uint64_t)size);
        if (strstr(f->path, "savedata")) {
            LOG("[save] read %s off %lld size %lld -> guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)b->addr);
            extern void save_editor_file_read(const char *path, uint64_t addr, int64_t off, int64_t size);
            save_editor_file_read(f->path, b->addr, off, n);
            extern void flags_ext_save_read(const char *path, uint64_t addr, int64_t off, int64_t size);
            flags_ext_save_read(f->path, b->addr, off, n);
        }
        OUT(int64_t, 0) = n < 0 ? 0 : n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // Write(option, offset, size) <- A
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *a = in_buf(req, 0);
        if (strstr(f->path, "savedata"))
            LOG("[save] write %s off %lld size %lld <- guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)a->addr);
        if (f->save) pthread_mutex_lock(&save_mutex);
        save_dirty(f->save);
        save_journal_file(f);
        ssize_t wr = pwrite(f->fd, (void *)(uintptr_t)a->addr, (size_t)size, off);
        if (f->save) pthread_mutex_unlock(&save_mutex);
        if (wr < 0) resp->result = errno_result();
        else if (strstr(f->path, "savedata")) {
            extern void flags_ext_save_written(const char *path, uint64_t addr, int64_t off, int64_t size);
            flags_ext_save_written(f->path, a->addr, off, size);
        }
        if (strstr(f->path, "wiiking2.sav")) coop_world_save_written();  // co-op: tell the partner / upload my record once the file is quiet (runtime/coop/coop_world.c)
        break;
    }
    case 2: fsync(f->fd); break;
    case 3:
        if (f->save) pthread_mutex_lock(&save_mutex);
        save_dirty(f->save);
        save_journal_file(f);
        if (ftruncate(f->fd, IN(int64_t, 0))) resp->result = errno_result();
        if (f->save) pthread_mutex_unlock(&save_mutex);
        break;
    case 4: {
        struct stat sb;
        fstat(f->fd, &sb);
        OUT(int64_t, 0) = sb.st_size;
        resp_size(resp, 8);
        break;
    }
    default: LOG("[fs] IFile cmd %u (ok)\n", req->cmd);
    }
}

static void directory(Service *s, IpcReq *req, IpcResp *resp) {
    HostDir *d = s->state;
    switch (req->cmd) {
    case 0: {  // Read -> B buffer of 0x310-byte entries
        IpcBuf *b = out_buf(req, 0);
        uint8_t *out = (uint8_t *)(uintptr_t)b->addr;
        int64_t max = (int64_t)(b->size / 0x310), n = 0;
        struct dirent *e;
        while (n < max && (e = readdir(d->d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#ifdef _WIN32  // no d_type
            char full[2048];
            struct stat es;
            snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
            bool isdir = !stat(full, &es) && S_ISDIR(es.st_mode);
#else
            bool isdir = e->d_type == DT_DIR;
#endif
            if ((isdir && !(d->mode & 1)) || (!isdir && !(d->mode & 2))) continue;
            uint8_t *ent = out + n * 0x310;
            memset(ent, 0, 0x310);
            strncpy((char *)ent, e->d_name, 0x300);
            ent[0x304] = isdir ? 0 : 1;
            if (!isdir) {
                char p[2048];
                struct stat sb;
                snprintf(p, sizeof p, "%s/%s", d->path, e->d_name);
                if (!stat(p, &sb)) *(int64_t *)(ent + 0x308) = sb.st_size;
            }
            n++;
        }
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // GetEntryCount
        long pos = telldir(d->d);
        rewinddir(d->d);
        int64_t n = 0;
        struct dirent *e;
        while ((e = readdir(d->d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
        seekdir(d->d, pos);
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    }
}

static int rm_rf(const char *p, bool keep_root) {
    DIR *d = opendir(p);
    if (!d) return unlink(p);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[2048];
        snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        rm_rf(c, false);
    }
    closedir(d);
    return keep_root ? 0 : rmdir(p);
}

static char stream_save0[1100];
static HostFs *save0_fs;
static _Atomic bool save0_read;

static void filesystem(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = s->state;
    char p[2048], p2[2048];
    host_path(fs, in_path(req, 0), p, sizeof p);
    bool changes = fs->save && (req->cmd <= 6 || req->cmd == 13);  // (create, delete, rename, clean: the save changes)
    bool locked = changes || (fs->save && req->cmd == 10);
    const char *stream_commit = NULL;
    if (locked) pthread_mutex_lock(&save_mutex);
    save_dirty(changes);
    if (changes && fs->sj) {  // (before it happens: what is there now is kept)
        host_path(fs, in_path(req, 1), p2, sizeof p2);
        switch (req->cmd) {
        case 0: case 2: sj_before_create(fs->sj, p); break;
        case 1: case 3: case 4: case 13: sj_before_remove(fs->sj, p); break;
        case 5: case 6: sj_before_rename(fs->sj, p, p2); break;
        }
    }
    switch (req->cmd) {
    case 0: {  // CreateFile(option, size)
        int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (fd < 0) { resp->result = errno_result(); break; }
        if (ftruncate(fd, IN(int64_t, 8))) resp->result = errno_result();
        close(fd);
        break;
    }
    case 1: if (unlink(p)) resp->result = errno_result(); break;
    case 2: if (mkdir(p, 0755)) resp->result = errno_result(); break;
    case 3: if (rmdir(p)) resp->result = errno_result(); break;
    case 4: if (rm_rf(p, false)) resp->result = errno_result(); break;
    case 5: case 6:
        host_path(fs, in_path(req, 1), p2, sizeof p2);
        if (rename(p, p2)) resp->result = errno_result();
        break;
    case 7: {  // GetEntryType
        struct stat sb;
        if (stat(p, &sb)) { resp->result = FS_PATH_NOT_FOUND; break; }
        OUT(uint32_t, 0) = S_ISDIR(sb.st_mode) ? 0 : 1;
        resp_size(resp, 4);
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode = IN(uint32_t, 0);
        int fd = open(p, (mode & 2) ? O_RDWR : O_RDONLY);
        if (fd < 0) { resp->result = errno_result(); break; }
        if (fs == save0_fs && strstr(p, ".sav")) save0_read = true;
        HostFile *f = calloc(1, sizeof *f);
        f->fd = fd;
        f->save = fs->save;
        f->sj = fs->sj;
        strlcpy(f->path, p, sizeof f->path);
        Service *fsvc = service_new("IFile", file, f);
        fsvc->on_close = file_closed;
        ipc_return_object(resp, fsvc);
        break;
    }
    case 9: {  // OpenDirectory(mode)
        DIR *d = opendir(p);
        if (!d) { resp->result = errno_result(); break; }
        HostDir *hd = calloc(1, sizeof *hd);
        hd->d = d;
        hd->mode = (int)IN(uint32_t, 0);
        snprintf(hd->path, sizeof hd->path, "%s", p);
        Service *dsvc = service_new("IDirectory", directory, hd);
        dsvc->on_close = dir_closed;
        ipc_return_object(resp, dsvc);
        break;
    }
    case 10:  // Commit: the files the window touched are synced and the journal is dropped; the last good save is now this one
        if (!fs->save) break;
        {   // TEST: LARECOMP_SSHD_TEST_COMMIT_MS keeps a save's Commit waiting, so a test can close the app in the middle of one
            const char *e = getenv("LARECOMP_SSHD_TEST_COMMIT_MS");
            if (e && fs_save_pending()) { int ms = atoi(e); LOG("[save] test: commit held %d ms\n", ms); nanosleep(&(struct timespec){.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L}, NULL); LOG("[save] test: commit goes on\n"); }
        }
        if (fs->sj && !sj_commit(fs->sj)) LOG("[save] Commit: the journal couldn't be dropped (the save itself is written)\n");
        if (fs->stream && __atomic_load_n(&save_dirty_ns, __ATOMIC_RELAXED)) stream_commit = fs->root;
        __atomic_store_n(&save_dirty_ns, 0, __ATOMIC_RELAXED);
        break;
    case 11: case 12: OUT(int64_t, 0) = 0x40000000; resp_size(resp, 8); break;
    case 13: rm_rf(p, true); break;
    case 14: memset(resp->data, 0, 0x20); resp_size(resp, 0x20); break;
    default: LOG("[fs] IFileSystem cmd %u (ok)\n", req->cmd);
    }
    if (locked) pthread_mutex_unlock(&save_mutex);
    if (stream_commit) xr_stream_save_changed(stream_commit);   // (outside the save lock: the stream host takes its own lock first)
}

// ------------------------------------------------------------------ compute streaming (host): the game plays the headset's save
// While a headset is served, save_0 is that headset's working copy (sshd/stream/compute_host.h: <stream dir>/work/<id>/save_0), not this device's own folder,
// and every Commit is sent back to it. The game reads its save file once, at the title: a save mounted and not read yet is simply redirected; otherwise the
// app has to start again with it (never an in-place reboot under the running stream: that crashed in the GPU driver). The stream host decides when
// (runtime/xr/xr_stream_win.c: not under someone's unsaved game without asking). (stream_save0: "" = this device's own save)
bool fs_stream_play(const char *workdir, bool changed) {
    char root[1100];
    snprintf(root, sizeof root, "%s/save_0", workdir);
    mkdir(root, 0755);
    pthread_mutex_lock(&save_mutex);
    bool restart = false;
    if (save0_fs && save0_read) restart = strcmp(save0_fs->root, root) != 0 || changed;
    if (!restart) {
        snprintf(stream_save0, sizeof stream_save0, "%s", root);
        if (save0_fs && strcmp(save0_fs->root, root)) {
            snprintf(save0_fs->root, sizeof save0_fs->root, "%s", root);
            save0_fs->stream = true;
            save0_fs->sj = sj_open(save0_fs->root);
            sj_recover(save0_fs->sj);
            LOG("[savesync] game: the save is the headset's working copy %s\n", root);
        }
    } else LOG("[savesync] game: it has read %s; it must start again to play %s\n", save0_fs->root, root);
    pthread_mutex_unlock(&save_mutex);
    return restart;
}
RT_ON_RESET(save0_reset) { save0_fs = NULL, save0_read = false; }

static Service *open_host_fs(const char *sub) {
    HostFs *fs = calloc(1, sizeof *fs);
    if (getenv("LARECOMP_SAVE_DIR")) g_save_dir = getenv("LARECOMP_SAVE_DIR");  // test runs use a scratch copy
    else if (rando_seed_dir()) {  // each randomizer seed has its own save slots
        static char seed_save[600];
        snprintf(seed_save, sizeof seed_save, "%s/save", rando_seed_dir());
        g_save_dir = seed_save;
    } else g_save_dir = save_pick_dir(g_settings.save_dir);   // the start screen's answer about save_play (sshd/stream/save_pick.h)
    snprintf(fs->root, sizeof fs->root, "%s/%s", g_save_dir, sub);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "%s", fs->root);
    for (char *q = cmd + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(cmd, 0755); *q = '/'; }
    mkdir(cmd, 0755);
    {   // LARECOMP_SAVE_ACCESS_CHECK=1 (test): can the app read, write and replace all of the save folder (files the save sync stored included)?
        static int checked;
        if (!checked && !strcmp(sub, "save_0") && getenv("LARECOMP_SAVE_ACCESS_CHECK")) { checked = 1; char r[900]; savefs_check_access(g_save_dir, r, sizeof r); LOG("[savesync] %s\n", r); }
    }
    {   // co-op guest launched without the start screen (LARECOMP_COOP_FETCH=1): fetch the host's world + my record into this folder first (runtime/coop/coop_world.c)
        static int fetched;
        if (!fetched && !strcmp(sub, "save_0")) { fetched = 1; coop_world_fetch_if_requested(g_save_dir); }
    }
    {   // co-op: one backup of the saves before the session's first mount (before a guest's world is laid over its save): "session-enter"
        static int entered;
        const char *ce = getenv("LARECOMP_COOP");
        if (!entered && !strcmp(sub, "save_0") && ((ce && *ce) || g_settings.coop_enable)) {
            entered = 1;
            saves_backup_config(".", fs_save_lock, fs_save_unlock);
            saves_backup_make("session-enter", true);   // (a failed one does not stop the session)
        }
    }
    {   // co-op guest: lay the host's world over my save once, before the game reads it ("copy world, keep personal", sshd/coop/coop_join_save.h)
        static int joined;
        char world[600], mine[700], msg[400];
        if (!joined && !strcmp(sub, "save_0") && coop_sshd_world_copy_source(world, sizeof world)) {
            joined = 1;
            snprintf(mine, sizeof mine, "%s/wiiking2.sav", fs->root);
            int rc = sshd_coop_join_save(world, mine, msg, sizeof msg);
            LOG("[coop] join: save overlay from %s: %s (rc %d)\n", world, msg, rc);
        }
    }
    fs->save = strcmp(sub, "sdcard") != 0;
    if (!strcmp(sub, "save_0")) {
        pthread_mutex_lock(&save_mutex);
        const char *again = getenv("LARECOMP_SSHD_STREAM_PLAY");   // (the app started again for this headset's copy: from the first mount on)
        if (!stream_save0[0] && again && *again) snprintf(stream_save0, sizeof stream_save0, "%s/save_0", again), mkdir(stream_save0, 0755);
        if (stream_save0[0]) {
            snprintf(fs->root, sizeof fs->root, "%s", stream_save0);
            fs->stream = true;
            LOG("[savesync] game: the save is the headset's working copy %s\n", fs->root);
        }
        save0_fs = fs, save0_read = false;
        pthread_mutex_unlock(&save_mutex);
    }
    if (fs->save) {   // a save the game left in the middle of a change (killed, power lost before its Commit) is put back first
        fs->sj = sj_open(fs->root);
        pthread_mutex_lock(&save_mutex);
        sj_recover(fs->sj);
        pthread_mutex_unlock(&save_mutex);
    }
    LOG("[fs] mounted host directory %s\n", fs->root);
    return service_new("IFileSystem", filesystem, fs);
}

// ------------------------------------------------------------------ fsp-srv
SERVICE("fsp-srv", fsp_srv) {
    (void)s;
    switch (req->cmd) {
    case 1: break;  // SetCurrentProcess
    case 18: ipc_return_object(resp, open_host_fs("sdcard")); break;
    case 22: break;  // CreateSaveDataFileSystem
    case 51: case 53: {  // OpenSaveDataFileSystem(space, attribute)
        uint8_t type = IN(uint8_t, 0x8 + 0x18);  // attribute.type
        char sub[64];
        snprintf(sub, sizeof sub, "save_%u", type);
        ipc_return_object(resp, open_host_fs(sub));
        break;
    }
    case 200: ipc_return_object(resp, open_romfs_storage()); break;  // OpenDataStorageByCurrentProcess
    case 202:  // OpenDataStorageByDataId (system data archives)
        LOG("[fs] OpenDataStorageByDataId %llx (not available)\n", IN(uint64_t, 8));
        resp->result = MAKE_RESULT(2, 1001);
        break;
    case 1005: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetGlobalAccessLogMode
    case 1003: case 1004: case 1006: break;
    case 1011: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;
    default: LOG("[fs] fsp-srv cmd %u (ok)\n", req->cmd);
    }
}
