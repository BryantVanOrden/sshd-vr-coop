// sshd-quest VR: Link's forearms in first person.
//
// His upper body is one rigid-skinned mesh (one matrix id per vertex in attribute 0; 3162 vertices in the pilot uniform, 1662 for the
// sleeves of other outfits). Its palette (vertex constant buffer 3, 3x4 row-major, already times the view) holds his model's 370
// matrices: ids 0..18 are bones (2 armL1, 3 armL2 = left forearm, 4 armR1, 5 armR2; their vertices are stored bone-local), ids above
// are weighted blends (their vertices are in bind space: T pose, +Y up, arms along +-X, shoulder 17.7, elbow 46.7, hand 73.2).
// The draw gets a copy of the palette in which
//   * the forearm's ids move rigidly by (new forearm) * (his forearm)^-1: the wrist at the controller hand's wrist, the elbow 26.5
//     units back toward a two-bone solve from a shoulder under the head, the twist following the thumb. Never scaled, never stretched;
//   * the upper arm's ids move the same way from the elbow back toward the shoulder (xr_arm_pose.h), so the sleeve runs back to the body and out of the view instead of ending
//     at the elbow (seen: a grey faceted cut with the arm stretched forward);
//   * every other id is a single point, so the rest of the mesh has no area: RIM_OUT behind the middle of the sleeve's last ring of vertices as posed. An upper arm that would
//     pass through the face is left folded: the sleeve then ends nearly flat at the elbow (SLEEVE_CAP units behind it when the ring is not found).
// A forearm that would pass close to the eye, or whose hand has no tracked controller, is collapsed too (nothing of it shows). LARECOMP_SSHD_FP_UPPERARMS=0: forearms only.
// Off: LARECOMP_SSHD_FP_FOREARMS=0. LARECOMP_SSHD_FP_ARMS_LOG=1 logs the mesh's ids and the pose.
#include "xr_arms.h"
#include "xr_arm_pose.h"
#include "xr_sleeve.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../rt.h"
#include "../coop/zelda_skin.h"
#include "xr_firstperson.h"

extern uint64_t renderer_present_count(void);

#define NID 512
#define FORE_LEN XR_FORE_LEN
#define SLEEVE_CAP XR_SLEEVE_CAP
#define RIM_MAX 48
#define RIM_OUT 1.0f   // how far the closing point stands behind the middle of the sleeve's last ring

typedef struct {
    uint64_t key;
    uint32_t sig;
    bool valid;
    int8_t side[NID];    // -1: not used by this mesh; 0 left, 1 right
    uint8_t fore[NID];   // 1: moves with the forearm
    int nfore[2];
    // the kept vertices that share a triangle with a folded one: the sleeve's last ring, where it is closed
    int nrim[2];
    uint16_t rim_id[2][RIM_MAX];
    float rim[2][RIM_MAX][3];
    // the same with the upper arm shown too: its ids (they go with the upper arm's bone) and the ring where the sleeve then ends
    uint8_t up[NID];
    int nrimu[2];
    uint16_t rimu_id[2][RIM_MAX];
    float rimu[2][RIM_MAX][3];
    float cover[2];      // how far from the elbow the upper sleeve goes all round, along the bone (xr_sleeve_cover)
} Mesh;

static float len3(const float a[3]) { return sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); }
static bool norm3(float a[3]) { float l = len3(a); if (l < 1e-4f) return false; a[0] /= l, a[1] /= l, a[2] /= l; return true; }
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static void mul34(const float a[12], const float b[12], float o[12]) {
    float r[12];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j];
        r[i * 4 + 3] += a[i * 4 + 3];
    }
    memcpy(o, r, sizeof r);
}
static void inv34(const float m[12], float o[12]) {   // rigid
    float r[12];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) r[i * 4 + j] = m[j * 4 + i];
        r[i * 4 + 3] = -(m[i] * m[3] + m[4 + i] * m[7] + m[8 + i] * m[11]);
    }
    memcpy(o, r, sizeof r);
}

static int log_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_ARMS_LOG"); on = e && atoi(e) != 0; }
    return on;
}

// which of the mesh's matrix ids are a forearm, from the vertex positions (cached per vertex buffer)
static const Mesh *mesh_of(const XrBodyDraw *d) {
    static Mesh cache[4];
    static int next;
    int ai = -1, ap = -1;
    for (int i = 0; i < d->n; i++) { if (d->a[i].loc == 0) ai = i; if (d->a[i].loc == 1) ap = i; }
    if (ai < 0 || ap < 0) return NULL;
    uint64_t stride = d->a[ai].stride, first = d->first, count = d->count;
    if (!stride || d->a[ap].stride == 0 || (first + count) * stride > d->a[ai].size || (first + count) * d->a[ap].stride > d->a[ap].size) return NULL;
    const uint8_t *ib = (const uint8_t *)(uintptr_t)(d->a[ai].base + d->a[ai].off), *pb = (const uint8_t *)(uintptr_t)(d->a[ap].base + d->a[ap].off);
    uint64_t key = d->a[ai].base ^ (count << 40) ^ first;
    uint32_t sig = 0;
    for (uint64_t v = 0; v < count; v += count / 16 + 1) sig = sig * 31u + *(const uint32_t *)(ib + (first + v) * stride);
    for (int i = 0; i < 4; i++) if (cache[i].valid && cache[i].key == key && cache[i].sig == sig) return &cache[i];
    static float sum[NID][3];
    static int num[NID];
    memset(sum, 0, sizeof sum), memset(num, 0, sizeof num);
    for (uint64_t v = 0; v < count; v++) {
        uint32_t id = *(const uint32_t *)(ib + (first + v) * stride);
        if (id >= NID) return NULL;
        const float *p = (const float *)(pb + (first + v) * d->a[ap].stride);
        for (int k = 0; k < 3; k++) sum[id][k] += p[k];
        num[id]++;
    }
    Mesh *m = &cache[next++ & 3];
    memset(m, 0, sizeof *m);
    memset(m->side, -1, sizeof m->side);
    m->key = key, m->sig = sig;
    for (int id = 0; id < NID; id++) {
        if (!num[id]) continue;
        float x = sum[id][0] / (float)num[id], y = sum[id][1] / (float)num[id];
        int side = x < 0, fore = 0;
        if (id >= 2 && id <= 5) side = id >= 4, fore = id == 3 || id == 5;   // a bone's own vertices
        else if (id >= 19) fore = fabsf(x) > 40.0f && y > 115.0f && y < 165.0f;   // a blend, in bind space: from just short of the elbow outward
        int up = id == 2 || id == 4 || (id >= 19 && fabsf(x) > 20.0f && fabsf(x) <= 44.0f && y > 115.0f && y < 165.0f);   // (his upper arm: shoulder 17.7 to elbow 46.7)
        m->side[id] = (int8_t)side, m->fore[id] = (uint8_t)fore, m->up[id] = (uint8_t)up;
        if (fore) m->nfore[side]++;
        if (log_on()) LOG("[arms] mesh %u: id %d, %d vertices, mean %.1f %.1f %.1f -> %s%s\n", (unsigned)count, id, num[id], x, y, sum[id][2] / (float)num[id], side ? "right" : "left", fore ? " forearm" : "");
    }
    for (int with_up = 0; with_up < 2; with_up++)
    for (uint64_t v = 0; v + 2 < count; v += 3) {   // (a triangle list)
        uint32_t id[3];
        for (int c = 0; c < 3; c++) id[c] = *(const uint32_t *)(ib + (first + v + c) * stride);
        for (int sd = 0; sd < 2; sd++) {
            bool in[3];
            for (int c = 0; c < 3; c++) in[c] = m->side[id[c]] == sd && (m->fore[id[c]] || (with_up && m->up[id[c]]));
            int kept = in[0] + in[1] + in[2];
            if (!kept || kept == 3) continue;
            int *num_r = with_up ? &m->nrimu[sd] : &m->nrim[sd];
            uint16_t *ids = with_up ? m->rimu_id[sd] : m->rim_id[sd];
            float (*pts)[3] = with_up ? m->rimu[sd] : m->rim[sd];
            for (int c = 0; c < 3; c++) {
                if (!in[c]) continue;
                const float *p = (const float *)(pb + (first + v + c) * d->a[ap].stride);
                int i = 0;
                while (i < *num_r && !(ids[i] == id[c] && !memcmp(pts[i], p, 12))) i++;
                if (i == *num_r && i < RIM_MAX) ids[i] = (uint16_t)id[c], memcpy(pts[i], p, 12), (*num_r)++;
            }
        }
    }
    for (int sd = 0; sd < 2; sd++) {   // the bone's own vertices lie in the bone's space: x from the shoulder (0) to the elbow (29)
        static float tri[XR_SLEEVE_TRI * 9];
        const uint32_t own = sd ? 4 : 2;
        int nt = 0;
        for (uint64_t v = 0; v + 2 < count && nt < XR_SLEEVE_TRI; v += 3) {
            bool all = true;
            for (int c = 0; c < 3; c++) all &= *(const uint32_t *)(ib + (first + v + c) * stride) == own;
            if (!all) continue;
            for (int c = 0; c < 3; c++) memcpy(&tri[nt * 9 + c * 3], pb + (first + v + c) * d->a[ap].stride, 12);
            nt++;
        }
        float lo, hi;
        const bool ok = xr_sleeve_rim(tri, nt, &lo, &hi);
        m->cover[sd] = ok ? fminf(fmaxf(XR_UPPER_LEN - hi, 11.0f), XR_UPPER_LEN) : XR_UPPER_LEN;
        LOG("[arms] %s upper sleeve: %d triangles, its open edge %.1f to %.1f from the shoulder%s -> covers %.1f of %.1f\n", sd ? "right" : "left", nt, ok ? (double)lo : 0, ok ? (double)hi : 0, ok ? "" : " (none found)",
            (double)m->cover[sd], (double)XR_UPPER_LEN);
    }
    m->valid = true;
    LOG("[arms] upper-body mesh of %u vertices: %d left and %d right forearm matrices (position format %#x)\n", (unsigned)count, m->nfore[0], m->nfore[1], d->a[ap].fmt);
    return m;
}

#define RING 48
#define PAL_MAX (NID * 48)
// his forearm -> ours (view space) of the last present it was shown in, for what is strapped to his forearm (the Beetle: xr_body.c held_any)
static float g_fore_D[2][12];
static uint64_t g_fore_D_frame[2];
bool xr_arms_forearm_delta(int side, uint64_t nowp, float D[12]) {
    if (side < 0 || side > 1 || !g_fore_D_frame[side] || g_fore_D_frame[side] + 2 < nowp) return false;
    memcpy(D, g_fore_D[side], 48);
    return true;
}
static uint8_t g_ring[RING][PAL_MAX] __attribute__((aligned(16)));
static int g_next;

bool xr_arms_draw(uint64_t *slots, const XrBodyDraw *d) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SSHD_FP_FOREARMS");
        on = !(e && atoi(e) == 0);
    }
    if (zskin_self_wanted(NULL)) return false;   // the player appears as Zelda: her own forearms are at the controllers (coop/zelda_skin.c)
    if (!on || d->indexed || !slots[6]) return false;
    uint64_t psz = slots[7];
    uint32_t nb = (uint32_t)(psz / 48);
    if (nb < 19 || psz > PAL_MAX) return false;
    const float *P = (const float *)(uintptr_t)slots[6];
    if (log_on() && d->n && d->a[0].fmt == 0x0b) {   // which skinned meshes have their bones around the eye (the palette is in view space: the eye is the origin)
        static uint64_t seen[64];
        static int ns;
        uint64_t key = (uint64_t)d->count << 24 ^ psz ^ (uint64_t)d->n << 56;
        float l1 = sqrtf(P[12 + 3] * P[12 + 3] + P[12 + 7] * P[12 + 7] + P[12 + 11] * P[12 + 11]), MV[12] = {0};
        bool have = false;
        for (int i = 0; i < ns; i++) have |= seen[i] == key;
        if (!have && ns < 64 && l1 < 400.0f && xr_fp_hand_view(0, MV)) {
            seen[ns++] = key;
            LOG("[arms] skinned draw %u verts %u matrices %d attrs: head bone %.0f %.0f %.0f, armL2 %.0f %.0f %.0f, armR2 %.0f %.0f %.0f | my left hand %.0f %.0f %.0f\n", d->count, nb, d->n,
                P[15], P[19], P[23], P[39], P[43], P[47], P[63], P[67], P[71], MV[3], MV[7], MV[11]);
        }
    }
    if ((d->count != 3162 && d->count != 1662) || !d->n || d->a[0].fmt != 0x0b) return false;   // (skinned: then slot 3 is its own palette)
    for (int sd = 0; sd < 2; sd++) {   // his forearm bones must be around the eye (player 1's Link, not another character)
        const float *w = P + (sd ? 5 : 3) * 12;
        if (!(w[3] * w[3] + w[7] * w[7] + w[11] * w[11] < 150.0f * 150.0f)) return false;
    }
    const Mesh *m = mesh_of(d);
    if (!m || !(m->nfore[0] + m->nfore[1])) return false;
    float eye[3], heading;
    if (!xr_fp_eye_world(eye) || !xr_fp_view_heading(&heading)) return false;
    float D[2][12], Du[2][12], point[2][3];
    bool show[2], upper[2] = {false, false};
    static int up_on = -1;
    if (up_on < 0) { const char *e = getenv("LARECOMP_SSHD_FP_UPPERARMS"); up_on = e ? atoi(e) : 1; }
    const bool up_now = up_on == 2 ? (renderer_present_count() / 60) & 1 : up_on != 0;   // (2, test aid: off and on by turns every 60 presents, before / after pictures of one boot)
    for (int s = 0; s < 2; s++) {
        float F[12], W[12], U[12], Uv[12];
        show[s] = xr_fp_hand_world(s, W) && xr_arm_forearm(s, W, eye, heading, F);
        if (show[s]) {
            float Fv[12], oi[12];
            if (!xr_fp_to_view(F, Fv)) return false;
            inv34(P + (s ? 5 : 3) * 12, oi);
            mul34(Fv, oi, D[s]);   // his forearm -> ours, in view space
            for (int k = 0; k < 3; k++) point[s][k] = Fv[k * 4 + 3] - Fv[k * 4] * SLEEVE_CAP;
            memcpy(g_fore_D[s], D[s], 48), g_fore_D_frame[s] = renderer_present_count();
            inv34(P + (s ? 4 : 2) * 12, oi);
            if (up_now && xr_arm_upper_cover(s, F, eye, heading, m->cover[s], U) && xr_fp_to_view(U, Uv)) {
                mul34(Uv, oi, Du[s]);
                upper[s] = true;
                for (int k = 0; k < 3; k++) point[s][k] = Uv[k * 4 + 3];
            }
            // the sleeve closes flat on its last ring as it lies in this pose (the ring's blends follow the game's own elbow bend, so a fixed distance
            // behind the elbow left a long point standing out of the sleeve, seen from above)
            float sum[3] = {0, 0, 0};
            int got = 0, nr = upper[s] ? m->nrimu[s] : m->nrim[s];
            const uint16_t *ids = upper[s] ? m->rimu_id[s] : m->rim_id[s];
            const float (*pts)[3] = upper[s] ? m->rimu[s] : m->rim[s];
            for (int i = 0; i < nr; i++) {
                if (ids[i] >= nb) continue;
                float M[12];
                mul34(upper[s] && m->up[ids[i]] ? Du[s] : D[s], P + ids[i] * 12, M);
                for (int k = 0; k < 3; k++) sum[k] += M[k * 4] * pts[i][0] + M[k * 4 + 1] * pts[i][1] + M[k * 4 + 2] * pts[i][2] + M[k * 4 + 3];
                got++;
            }
            const float *ax = upper[s] ? Uv : Fv;
            if (got >= 3) for (int k = 0; k < 3; k++) point[s][k] = sum[k] / (float)got - ax[k * 4] * RIM_OUT;
        } else
            g_fore_D_frame[s] = 0, point[s][0] = point[s][1] = 0, point[s][2] = 100.0f;   // (behind the eye)
        if (log_on()) {
            static int said;
            if (said < 60 && renderer_present_count() % 120 == 0) { said++; LOG("[arms] side %d: %s, sleeve end view %.0f %.0f %.0f\n", s, show[s] ? upper[s] ? "whole arm" : "forearm" : "hidden", point[s][0], point[s][1], point[s][2]); }
        }
    }
    uint8_t *dst = g_ring[g_next++ % RING];
    memcpy(dst, P, psz);
    float *Q = (float *)dst;
    for (uint32_t id = 0; id < nb; id++) {
        int s = m->side[id];
        if (s < 0) continue;
        float *q = Q + id * 12;
        if (show[s] && upper[s] && m->up[id]) mul34(Du[s], q, q);
        else if (show[s] && m->fore[id]) mul34(D[s], q, q);
        else {
            memset(q, 0, 48);
            q[3] = point[s][0], q[7] = point[s][1], q[11] = point[s][2];
        }
    }
    xr_body_swap_slot(&slots[6], (uint64_t)(uintptr_t)dst);
    return true;
}
