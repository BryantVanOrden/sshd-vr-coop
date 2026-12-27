// The boss key puzzle's small copy (runtime/xr/xr_bosskey.c), the renderer's half; included by exec.c after exec_pose.inc. A draw that sits at the lock or the key
// in the main view is issued once more with its matrix (rigid: buffer 0 after the projection) or bone palette (skinned: buffer 3, rotations in 4) moved to the hand.
#include "../../xr/xr_bosskey.h"
#include "../../xr/xr_bosskey_math.h"

#define KEY_NEAR 45.0f   // a draw's matrix this near the keyhole or the key (game units, view space) is theirs
static void bosskey_after_draw(Prog *pr, CmdRec *r, bool indexed) {
    XrBossKeyMini k;
    if (!pr || pose_drawing || !in_pass || !st.rt.depth || !g_is_skyward_100 || !xr_bosskey_mini(&k)) return;
    const bool skinned = (pr->vi->cbuf_mask & LINK_CBUFS) == LINK_CBUFS;
    if (!skinned && !((pr->vi->cbuf_mask & LINK_RIGID_CBUFS) == LINK_RIGID_CBUFS && st.ds[1])) return;
    Range *bones = &st.ubuf[0][skinned ? 3 : 0];
    const uint32_t first = skinned ? 0 : 16, size = (uint32_t)bones->size;
    static uint8_t ring[8][2][1u << 16];
    static unsigned next;
    if (!bones->addr || size < (first + 12) * 4 || size > sizeof ring[0][0]) return;
    const float *src = (const float *)(uintptr_t)bones->addr;
    float dk = 0, dl = 0;
    for (int i = 0; i < 3; i++) {
        const float t = src[first + i * 4 + 3];
        dk += (t - k.key[i]) * (t - k.key[i]), dl += (t - k.from[i]) * (t - k.from[i]);
    }
    if (dk > KEY_NEAR * KEY_NEAR && dl > KEY_NEAR * KEY_NEAR) return;
    const bool is_key = dk < dl;
    const uint32_t n = skinned ? size / 48 : 1;
    if (k.log) {
        static uint32_t seen[32];
        static int nseen;
        const uint32_t tag = (uint32_t)r->x[2] << 1 | (uint32_t)skinned;
        int i = 0;
        while (i < nseen && seen[i] != tag) i++;
        if (i == nseen && nseen < 32) {
            seen[nseen++] = tag;
            LOG("[bosskey] copied draw: %u vertices, %s, %u matrices, %.0f from the key, %.0f from the hole\n", (uint32_t)r->x[2], skinned ? "skinned" : "rigid", n, (double)sqrtf(dk), (double)sqrtf(dl));
        }
    }
    uint8_t *dst = ring[next][0], *rdst = ring[next][1];
    next = (next + 1) % 8;
    memcpy(dst, src, size);
    float to[3];
    for (int i = 0; i < 3; i++) to[i] = k.to[i] + (is_key ? k.gap[i] : 0);
    for (uint32_t i = 0; i < n; i++) bk_mini(src + first + i * 12, k.rm, k.size, k.from, to, (float *)dst + first + i * 12);
    Range *rots = &st.ubuf[0][4];
    const Range saved = *bones, saved_rots = *rots;
    if (skinned && rots->addr && rots->size == size) {
        const float *rs = (const float *)(uintptr_t)rots->addr;
        const float zero[3] = {0, 0, 0};
        memcpy(rdst, rs, size);
        for (uint32_t i = 0; i < n; i++) {
            float t[12];
            bk_mini(rs + i * 12, k.rm, 1.0f, zero, zero, t);
            for (int j = 0; j < 12; j++) if (j % 4 != 3) ((float *)rdst)[i * 12 + j] = t[j];
        }
        rots->addr = (uint64_t)(uintptr_t)rdst;
    }
    bones->addr = (uint64_t)(uintptr_t)dst;
    pose_drawing = true;
    draw_(r, indexed);
    g_pose_prog = NULL;
    pose_drawing = false;
    *bones = saved, *rots = saved_rots;
}
