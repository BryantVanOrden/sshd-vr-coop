// Test aid for first person at things that need a facing (pushable logs and blocks, doors, ladders ...). Off unless set:
//   LARECOMP_SSHD_PUSH_CMD=<file>: a command file, read again every 5 presents. Lines "<n> <command>"; a line runs once, when n is new and higher
//   than the last one run. goto <x> <y> <z> <view deg> <his yaw deg> | head <yaw deg> <pitch deg> | shot <name> (build/<name>.png) | actors <profile hex> (place, angle of every such actor)
//   | face old|new | move <profile hex> <x y z of the actor now> <new x y z> <yaw deg> (put a pushed thing back).
//   With it set, a "[push]" line says what the game does: his action (+0x468), action flags, yaw, place, the interaction candidate, on every change and each 10th present.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "xr_firstperson.h"
#include "xr_head.h"
#include "xr_solid.h"
extern bool sshd_shield_raised(void);   // (runtime/hle/sword_probe.c)

extern uint64_t renderer_present_count(void);

#define OFF_PLAYER 0x1826ad0ull
#define S16DEG(a) ((double)(int16_t)(a) * 180.0 / 32768.0)
static inline bool gp(uint64_t v) { return v >= GUEST_LO && v < GUEST_HI && !(v & 7); }
#define R8(a) (*(volatile uint8_t *)(uintptr_t)(a))
#define R16(a) (*(volatile uint16_t *)(uintptr_t)(a))
#define R32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define R64(a) (*(volatile uint64_t *)(uintptr_t)(a))
#define RF(a) (*(volatile float *)(uintptr_t)(a))

// every actor of one profile
static int actors(uint64_t link, unsigned profile, uint64_t *out, int max) {
    uint64_t node = link + 0x40;
    int n = 0;
    for (int i = 0; i < 8192; i++) { uint64_t prev = R64(node + 8); if (!gp(prev)) break; node = prev; }
    for (int i = 0; i < 8192 && gp(node) && n < max; i++, node = R64(node)) {
        uint64_t a = R64(node + 16);
        if (gp(a) && R8(a + 0x12) == 1 && R16(a + 0x10) == profile) out[n++] = a;
    }
    return n;
}

void xr_fp_probe_tick(void) {
    static int on = -1;
    static const char *path;
    static uint64_t last_frame;
    static long done;
    if (on < 0) { path = getenv("LARECOMP_SSHD_PUSH_CMD"); on = path != NULL; }
    if (!on) return;
    uint64_t now = renderer_present_count();
    if (now == last_frame) return;
    last_frame = now;
    uint64_t link = R64(MAIN_BASE + OFF_PLAYER);
    if (!gp(link) || R64(link) != MAIN_BASE + 0x1637D28ull) return;
    if (now % 5 == 0) {
        FILE *f = fopen(path, "rb");
        char line[256];
        while (f && fgets(line, sizeof line, f)) {
            long n;
            char cmd[16];
            float v[8] = {0};
            unsigned pr = 0;
            int off = 0;
            if (sscanf(line, "%ld %15s %n", &n, cmd, &off) < 2 || n <= done) continue;
            done = n;
            const char *arg = line + off;
            if (!strcmp(cmd, "goto") && sscanf(arg, "%f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5) xr_solid_goto(link, v, v[3], v[4]);
            else if (!strcmp(cmd, "face")) xr_fp_set_face_old(!strncmp(arg, "old", 3));
            else if (!strcmp(cmd, "head") && sscanf(arg, "%f %f", &v[0], &v[1]) == 2) xr_head_hold(v[0] * 3.14159265f / 180, v[1] * 3.14159265f / 180);
            else if (!strcmp(cmd, "dump")) {   // (Link and the attention manager as they are now, to <name>.link / <name>.attn)
                char nm[200], path2[260];
                uint64_t am = R64(MAIN_BASE + 0x1827368ull);
                if (sscanf(arg, "%199s", nm) == 1) {
                    snprintf(path2, sizeof path2, "%s.link", nm);
                    FILE *d = fopen(path2, "wb");
                    if (d) fwrite((const void *)(uintptr_t)link, 1, 0x7000, d), fclose(d);
                    snprintf(path2, sizeof path2, "%s.attn", nm);
                    if (gp(am) && (d = fopen(path2, "wb"))) fwrite((const void *)(uintptr_t)am, 1, 0x1400, d), fclose(d);
                }
            }
            else if (!strcmp(cmd, "actors") && sscanf(arg, "%x", &pr) == 1) {
                uint64_t a[32];
                int k = actors(link, pr, a, 32);
                for (int i = 0; i < k; i++) LOG("[push] actor %03x #%d at %.1f %.1f %.1f yaw %.1f params %08x\n", pr, i, (double)RF(a[i] + 0x144), (double)RF(a[i] + 0x148), (double)RF(a[i] + 0x14c), S16DEG(R16(a[i] + 0x13e)), R32(a[i] + 0xc));
            } else if (!strcmp(cmd, "shot")) { extern char g_window_shot_request[256]; char nm[64] = "x"; sscanf(arg, "%63s", nm); snprintf(g_window_shot_request, 256, "build/%s.png", nm); }
            else if (!strcmp(cmd, "move") && sscanf(arg, "%x %f %f %f %f %f %f %f", &pr, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 8) {
                uint64_t a[32];
                int k = actors(link, pr, a, 32), best = -1;
                float bd = 1e9f;
                for (int i = 0; i < k; i++) { float d = fabsf(RF(a[i] + 0x144) - v[0]) + fabsf(RF(a[i] + 0x14c) - v[2]); if (d < bd) bd = d, best = i; }
                if (best >= 0) { for (int i = 0; i < 3; i++) RF(a[best] + 0x144 + 4 * i) = v[3 + i]; R16(a[best] + 0x13e) = (uint16_t)(int16_t)lroundf(remainderf(v[6], 360.0f) * 32768.0f / 180.0f); }
            }
            LOG("[push] f%llu cmd %ld %s", (unsigned long long)now, n, line + off - (int)strlen(cmd) - 1);
        }
        if (f) fclose(f);
    }
    static uint32_t la, lt, lan;
    uint32_t anim = R16(link + 0x1a3c);
    uint32_t act = R32(link + 0x468), tgt = R8(link + 0x638e);
    static uint64_t lat;
    uint64_t at = R64(link + 0x6a18);   // (the actor his attention is on)
    if (act != la || tgt != lt || at != lat || anim != lan || now % 20 == 0 || act == 0x6d) {
        if (at != lat && gp(at)) LOG("[push] f%llu attention %03x at %.0f %.0f %.0f tgt %02x\n", (unsigned long long)now, R16(at + 0x10), (double)RF(at + 0x144), (double)RF(at + 0x148), (double)RF(at + 0x14c), tgt);
        lat = at;   // (every present of a sword swing)
        LOG("[push] f%llu act %02x was %02x flags %08x yaw %.1f pos %.1f %.1f %.1f tgt %02x ref %x/%x f44c %08x stick %.2f %.1f wall %.1f at %03x sh %d anim %x\n",
            (unsigned long long)now, act, R32(link + 0x5f90), R32(link + 0x460), S16DEG(R16(link + 0x13e)), (double)RF(link + 0x144), (double)RF(link + 0x148), (double)RF(link + 0x14c),
            tgt, R32(link + 0x5358), R32(link + 0x535c), R32(link + 0x44c), (double)RF(link + 0x64e4), S16DEG(R16(link + 0x645e)), S16DEG(R16(link + 0x6480)), gp(at) ? R16(at + 0x10) : 0, sshd_shield_raised(), anim);
        la = act, lt = tgt, lan = anim;
    }
}
