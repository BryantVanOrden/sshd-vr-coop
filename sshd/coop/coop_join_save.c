/* coop_join_save.c - see coop_join_save.h */
#include "coop_join_save.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sshd_flags.h"
#include "../stream/sshd_save.h"

static int slot_data_off(int slot) { return (int)(SSHD_SAVE_HDR + (unsigned)slot * SSHD_SAVE_SLOT_STRIDE); }

int sshd_coop_join_world(uint8_t *guest, const uint8_t *host, int changed[4]) {
    SshdSave g, h;
    if (sshd_save_parse(guest, SSHD_SAVE_SIZE, &g) || sshd_save_parse(host, SSHD_SAVE_SIZE, &h)) return -1;
    int n = 0;
    for (int s = 0; s < SSHD_SAVE_SLOTS; s++) {
        if (changed) changed[s] = 0;
        if (!h.slot[s].used) continue;
        if (g.slot[s].used) sshd_save_overlay_world(guest + slot_data_off(s), host + slot_data_off(s)), sshd_save_fix_crc(guest, s);
        else sshd_save_copy_slot(guest, host, s);
        if (changed) changed[s] = g.slot[s].used ? 1 : 2;   /* 1: world laid over my file, 2: no file of mine, taken whole */
        n++;
    }
    return n;
}

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > (4 << 20)) { fclose(f); return NULL; }
    uint8_t *b = malloc((size_t)len);
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)len;
    return b;
}
static int spit(const char *path, const uint8_t *b, size_t n) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = fwrite(b, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return -1; }
    remove(path);
    return rename(tmp, path) == 0 ? 0 : -1;
}

int sshd_coop_join_save(const char *host_sav, const char *guest_sav, char *msg, size_t cap) {
    size_t hn = 0, gn = 0;
    uint8_t *h = slurp(host_sav, &hn), *g = slurp(guest_sav, &gn);
    int rc = -1;
    if (!h) { snprintf(msg, cap, "host save %s not readable", host_sav); goto out; }
    if (!g) {  /* no save of mine yet: the host's file is my starting point (the game makes my own item / chest state from it as I play) */
        if (hn != SSHD_SAVE_SIZE || spit(guest_sav, h, hn)) { snprintf(msg, cap, "cannot create %s", guest_sav); goto out; }
        snprintf(msg, cap, "no save of mine: took the host's whole file");
        rc = 0;
        goto out;
    }
    int ch[4];
    int n = gn == SSHD_SAVE_SIZE && hn == SSHD_SAVE_SIZE ? sshd_coop_join_world(g, h, ch) : -1;
    if (n < 0) { snprintf(msg, cap, "not a wiiking2.sav (host %zu bytes, mine %zu)", hn, gn); goto out; }
    if (n == 0) { snprintf(msg, cap, "the host has no used game file: nothing to copy"); rc = 1; goto out; }
    char bak[1024];
    snprintf(bak, sizeof bak, "%s.before-join", guest_sav);
    uint8_t *old = slurp(guest_sav, &gn);
    if (old) { spit(bak, old, gn); free(old); }
    if (spit(guest_sav, g, gn)) { snprintf(msg, cap, "cannot write %s", guest_sav); goto out; }
    snprintf(msg, cap, "world copied from the host into %d game file(s) (files: %s%s%s%s), personal parts kept; my old file is %s", n,
             ch[0] ? "1 " : "", ch[1] ? "2 " : "", ch[2] ? "3 " : "", ch[3] ? "autosave" : "", bak);
    rc = 0;
out:
    free(h), free(g);
    return rc;
}
