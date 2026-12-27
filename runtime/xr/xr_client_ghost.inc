// sshd-quest: ported from the sister Breath of the Wild project's runtime/xr/xr_client_ghost.inc (the ghost measure); env names LARECOMP_SSHD_STREAM_GHOST (no ini settings here); on automatically when a fake head (LARECOMP_SSHD_XR_FAKEHEAD / _FAKE_YAW_RATE) runs.
// The ghost measure: a number, with nobody in the headset, for "does the depth warp predict the next picture?".
// Included by xr_client.c (before warp_pick); uses C, WC, WN, the q_* helpers and the picture staging buffers (the luma plane is the first sc_w x sc_h bytes, tightly packed).
//
// On each NEW picture B that carries a depth strip, with the previous such picture A (the one before it that went to the warp): a grid of GN x GN points per eye in A is predicted into B three ways,
//   depth  the mesh's own math (warp.vert.glsl): A's strip depth at the grid vertex (the same texel and decode as the shader), unprojected with A's RENDER eye pose and fov, projected with
//          B's render eye pose and fov;
//   rot    the same with the depth at infinity (rotation only: what the compositor's timewarp would do without depth);
//   none   the same pixel.
// and B's luma (bilinear) at the predicted place is compared with A's luma at the point. Only points that land inside B's eye picture with BOTH depth and rot count (one common set).
// "ghost %" = the share of points with an error above 20 luma levels, among the points where A's local luma gradient (|dx| + |dy|, central differences over 2 px) is above 8, so flat
// sky does not dilute it. "occl" = the share of points whose predicted depth in B differs from B's own strip depth there by more than 25% (disocclusion / depth disagreement; info only).
// Also logged: the mean pose change between A and B, and the "warp distance": how far, per display frame, the mesh has to move a picture (its render eye pose against the display-time pose).
// LARECOMP_SSHD_STREAM_GHOST=1 turns it on, =0 off; unset: on only while a fake head (LARECOMP_SSHD_XR_FAKEHEAD / _FAKE_YAW_RATE) moves the head (the headset lies still on a table).
#define GN 96
typedef struct { float u, v, z, l; uint8_t grad, dark; } GSamp;
#define GNP 8
// predictors 3..7: the rotation-only prediction with the relative rotation's ANGLE scaled by GK[k] (a diagnosis of the stamped poses against the pixels: the smallest error is at the
// factor by which the pictures really turned; 1.0 = the stamps are right)
static const float GK[5] = {-1.0f, 0.5f, 0.75f, 1.25f, 1.5f};
static const char *const G_PRED[GNP] = {"depth", "rot", "none", "rotx-1", "rotx.5", "rotx.75", "rotx1.25", "rotx1.5"};
static void q_scale(const float q[4], float k, float o[4]) {   // the rotation q turned k times as far (about the same axis)
    float w = q[3] < 0 ? -1.0f : 1.0f, qq[4] = {q[0] * w, q[1] * w, q[2] * w, q[3] * w};
    float s = sqrtf(qq[0] * qq[0] + qq[1] * qq[1] + qq[2] * qq[2]);
    if (s < 1e-7f) { o[0] = o[1] = o[2] = 0, o[3] = 1; return; }
    float ang = 2.0f * atan2f(s, qq[3]) * k, sn = sinf(ang * 0.5f) / s;
    o[0] = qq[0] * sn, o[1] = qq[1] * sn, o[2] = qq[2] * sn, o[3] = cosf(ang * 0.5f);
}
static struct {
    bool init, on;
    bool have;
    uint32_t id;
    StreamVideoMeta m;
    float ep[2][3], eq[2][4];          // A's render eye poses
    GSamp *s[2];                       // A's samples (GN x GN per eye)
    uint64_t pairs, pts, occl, grad_pts;
    double motion_cm, motion_deg, cost_ms, cost_max;
    struct { double sum; uint64_t ghost; uint32_t hist[256]; } pr[GNP];
    double wd_cm, wd_deg;
    uint64_t wd_n;
} GH;

static void gh_cfg(void) {
    if (GH.init) return;
    GH.init = true;
    const char *e = getenv("LARECOMP_SSHD_STREAM_GHOST");
    GH.on = e && *e ? atoi(e) != 0 : false;   // (off unless asked: it costs 20+ ms of CPU a picture and drags the pair rate down)
    if (GH.on) {
        GH.s[0] = calloc(GN * GN, sizeof(GSamp)), GH.s[1] = calloc(GN * GN, sizeof(GSamp));
        if (!GH.s[0] || !GH.s[1]) GH.on = false;
    }
    clog("ghost: measure %s (LARECOMP_SSHD_STREAM_GHOST; on with a fake head): %d x %d points per eye, predictors depth / rot / none", GH.on ? "on" : "off", GN, GN);
}
static float gh_bil(const uint8_t *y, int w, int x0, int ew, int eh, float fx, float fy) {   // (fx, fy: texel-centre index space inside the eye picture, 0 .. ew-1 / eh-1)
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    if (fx > (float)(ew - 1)) fx = (float)(ew - 1);
    if (fy > (float)(eh - 1)) fy = (float)(eh - 1);
    int ix = (int)fx, iy = (int)fy;
    if (ix > ew - 2) ix = ew - 2;
    if (iy > eh - 2) iy = eh - 2;
    float ax = fx - (float)ix, ay = fy - (float)iy;
    const uint8_t *r0 = y + (size_t)iy * (size_t)w + (size_t)(x0 + ix), *r1 = r0 + w;
    return ((float)r0[0] * (1.0f - ax) + (float)r0[1] * ax) * (1.0f - ay) + ((float)r1[0] * (1.0f - ax) + (float)r1[1] * ax) * ay;
}
// a point with unrendered black (the world is drawn into a 16:9 band of the eye picture, the rest is black), in A or at the same place in B, is left out: the band's edges and the
// head-locked HUD stay where they are in the picture, so any predictor that moves the world (rot, depth) is judged "wrong" there although the warp has nothing to do with them.
static bool gh_dark(const uint8_t *y, int w, int x0, int ew, int eh, float fx, float fy) {
    static const float o[5][2] = {{0, 0}, {10, 0}, {-10, 0}, {0, 10}, {0, -10}};
    for (int k = 0; k < 5; k++) if (gh_bil(y, w, x0, ew, eh, fx + o[k][0], fy + o[k][1]) <= 18.0f) return true;
    return false;
}
static float gh_depth(const uint8_t *y, int w, const StreamVideoMeta *m, int eye, int gx, int gy) {   // warp.vert.glsl depthAt(): the nearest strip texel to grid vertex (gx, gy), decoded
    int dw = m->depth_w, dh = m->depth_h;
    int tx = eye * dw + (gx * (dw - 1) + WN / 2) / WN, ty = m->height + (gy * (dh - 1) + WN / 2) / WN;
    float v = (float)y[(size_t)ty * (size_t)w + (size_t)tx], g = WC.full ? v / 255.0f : fminf(fmaxf((v - 16.0f) / 219.0f, 0.0f), 1.0f);
    return m->near_m / fmaxf(g * g, 1e-4f);
}
static void gh_eye(const StreamVideoMeta *m, int i, float p[3], float q[4]) {   // the render eye pose of picture m (as warp_record builds it)
    float r[3];
    q_rot(m->pose.q, C.off_p[i], r);
    q_mul(m->pose.q, C.off_q[i], q);
    p[0] = m->pose.p[0] + r[0], p[1] = m->pose.p[1] + r[1], p[2] = m->pose.p[2] + r[2];
}
// (the frame thread, a new depth picture B is in staging buffer b) judge B against A, then keep B's samples as the next A
static void gh_picture(int b, uint32_t id) {
    gh_cfg();
    const StreamVideoMeta *m = &C.vmeta[b];
    if (!GH.on || !C.off_ok) return;
    uint64_t t0 = mono_ns();
    const uint8_t *y = C.vmap[b];
    int w = C.sc_w, ew = m->width / 2, eh = m->height;
    if (ew < 8 || eh < 8) return;
    if (GH.have && (id <= GH.id || id - GH.id > 12 || GH.m.width != m->width || GH.m.height != m->height || GH.m.depth_w != m->depth_w || GH.m.depth_h != m->depth_h)) GH.have = false;
    if (GH.have) {
        const StreamVideoMeta *a = &GH.m;
        GH.pairs++;
        GH.motion_cm += 100.0 * sqrt(pow((double)m->pose.p[0] - a->pose.p[0], 2) + pow((double)m->pose.p[1] - a->pose.p[1], 2) + pow((double)m->pose.p[2] - a->pose.p[2], 2));
        GH.motion_deg += (double)q_angle_deg(a->pose.q, m->pose.q);
        for (int i = 0; i < 2; i++) {
            float pb[3], qb[4], qbc[4], qrel[4], d[3], t[3];
            gh_eye(m, i, pb, qb);
            q_conj(qb, qbc);
            q_mul(qbc, GH.eq[i], qrel);
            d[0] = GH.ep[i][0] - pb[0], d[1] = GH.ep[i][1] - pb[1], d[2] = GH.ep[i][2] - pb[2];
            q_rot(qbc, d, t);
            float al = tanf(a->fov[i].left), ar = tanf(a->fov[i].right), au = tanf(a->fov[i].up), ad = tanf(a->fov[i].down);
            float bl = tanf(m->fov[i].left), br = tanf(m->fov[i].right), bu = tanf(m->fov[i].up), bd = tanf(m->fov[i].down);
            int x0 = i * ew;
            for (int k = 0; k < GN * GN; k++) {
                const GSamp *s = &GH.s[i][k];
                float dir[3] = {al + (ar - al) * s->u, au + (ad - au) * s->v, -1.0f}, dr[3];
                q_rot(qrel, dir, dr);   // the ray in B's eye space
                float pu[2], pv[2], zb = 0;
                bool ok = true;
                for (int pm = 0; pm < 2 && ok; pm++) {   // 0 depth, 1 rot
                    float c[3] = {dr[0], dr[1], dr[2]};
                    if (pm == 0) c[0] = dr[0] * s->z + t[0], c[1] = dr[1] * s->z + t[1], c[2] = dr[2] * s->z + t[2];
                    float wv = -c[2];
                    if (wv <= 0.01f) { ok = false; break; }
                    pu[pm] = (c[0] / wv - bl) / (br - bl), pv[pm] = (c[1] / wv - bu) / (bd - bu);
                    if (pu[pm] < 0 || pu[pm] > 1 || pv[pm] < 0 || pv[pm] > 1) ok = false;
                    if (pm == 0) zb = wv;
                }
                if (!ok || s->dark) continue;
                float ax = s->u * (float)(ew - 1), ay = s->v * (float)(eh - 1);
                if (gh_dark(y, w, x0, ew, eh, ax, ay)) continue;
                float err[GNP];
                for (int kk = 0; kk < 5; kk++) {   // (rotation only, the angle scaled)
                    float qs[4], ds[3];
                    q_scale(qrel, GK[kk], qs);
                    q_rot(qs, dir, ds);
                    float wv2 = -ds[2], uu = 0.0f, vv = 0.0f;
                    bool in = wv2 > 0.01f;
                    if (in) uu = (ds[0] / wv2 - bl) / (br - bl), vv = (ds[1] / wv2 - bu) / (bd - bu);
                    err[3 + kk] = in ? fabsf(s->l - gh_bil(y, w, x0, ew, eh, uu * (float)(ew - 1), vv * (float)(eh - 1))) : 255.0f;   // (clamped to the picture's edge outside)
                }
                err[0] = fabsf(s->l - gh_bil(y, w, x0, ew, eh, pu[0] * (float)(ew - 1), pv[0] * (float)(eh - 1)));
                err[1] = fabsf(s->l - gh_bil(y, w, x0, ew, eh, pu[1] * (float)(ew - 1), pv[1] * (float)(eh - 1)));
                err[2] = fabsf(s->l - gh_bil(y, w, x0, ew, eh, ax, ay));
                float zbs = gh_depth(y, w, m, i, (int)(pu[0] * (float)WN + 0.5f), (int)(pv[0] * (float)WN + 0.5f));
                GH.pts++;
                if (zb > zbs * 1.25f || zb * 1.25f < zbs) GH.occl++;
                if (s->grad) GH.grad_pts++;
                for (int k2 = 0; k2 < GNP; k2++) {
                    GH.pr[k2].sum += (double)err[k2];
                    int bin = (int)(err[k2] + 0.5f);
                    GH.pr[k2].hist[bin > 255 ? 255 : bin]++;
                    if (s->grad && err[k2] > 20.0f) GH.pr[k2].ghost++;
                }
            }
        }
    }
    // B becomes A: its samples (the strip's depth at the grid vertices, the luma at the point, whether there is an edge there)
    GH.m = *m, GH.id = id, GH.have = true;
    for (int i = 0; i < 2; i++) {
        gh_eye(m, i, GH.ep[i], GH.eq[i]);
        int x0 = i * ew;
        for (int jy = 0; jy < GN; jy++) {
            int gy = ((2 * jy + 1) * WN + GN) / (2 * GN);
            if (gy > WN) gy = WN;
            for (int jx = 0; jx < GN; jx++) {
                int gx = ((2 * jx + 1) * WN + GN) / (2 * GN);
                if (gx > WN) gx = WN;
                GSamp *s = &GH.s[i][jy * GN + jx];
                s->u = (float)gx / (float)WN, s->v = (float)gy / (float)WN;
                s->z = gh_depth(y, w, m, i, gx, gy);
                float fx = s->u * (float)(ew - 1), fy = s->v * (float)(eh - 1);
                s->l = gh_bil(y, w, x0, ew, eh, fx, fy);
                float gxv = gh_bil(y, w, x0, ew, eh, fx + 1.0f, fy) - gh_bil(y, w, x0, ew, eh, fx - 1.0f, fy);
                float gyv = gh_bil(y, w, x0, ew, eh, fx, fy + 1.0f) - gh_bil(y, w, x0, ew, eh, fx, fy - 1.0f);
                s->grad = fabsf(gxv) + fabsf(gyv) > 8.0f;
                s->dark = gh_dark(y, w, x0, ew, eh, fx, fy);
            }
        }
    }
    double ms = (double)(mono_ns() - t0) / 1e6;
    GH.cost_ms += ms;
    if (ms > GH.cost_max) GH.cost_max = ms;
}
static void gh_displayed(const float rp[2][3], const float rq[2][4]) {   // (a display frame drawn from the picture whose render eyes are rp / rq) how far the mesh has to move it
    if (!GH.on || !C.cur_ok) return;
    double cm = 0, dg = 0;
    for (int i = 0; i < 2; i++) {
        cm += 100.0 * sqrt(pow((double)C.cur_p[i][0] - rp[i][0], 2) + pow((double)C.cur_p[i][1] - rp[i][1], 2) + pow((double)C.cur_p[i][2] - rp[i][2], 2)) * 0.5;
        dg += (double)q_angle_deg(C.cur_q[i], rq[i]) * 0.5;
    }
    GH.wd_cm += cm, GH.wd_deg += dg, GH.wd_n++;
}
static int gh_p90(const uint32_t *h) {
    uint64_t n = 0, c = 0;
    for (int i = 0; i < 256; i++) n += h[i];
    if (!n) return 0;
    for (int i = 0; i < 256; i++) { c += h[i]; if ((double)c >= 0.9 * (double)n) return i; }
    return 255;
}
static void gh_log(void) {   // (once a second, the frame thread)
    if (!GH.on) return;
    char s[GNP][96];
    double wdc = GH.wd_n ? GH.wd_cm / (double)GH.wd_n : 0, wdd = GH.wd_n ? GH.wd_deg / (double)GH.wd_n : 0;
    if (!GH.pts) {
        clog("ghost: pairs %llu, no points judged%s; warp distance %.1fcm %.1fdeg", (unsigned long long)GH.pairs, GH.have ? "" : " (waiting for a depth picture)", wdc, wdd);
    } else {
        double n = (double)GH.pts;
        for (int k = 0; k < 3; k++)
            snprintf(s[k], sizeof s[k], "%s err %.1f p90 %d ghost %.1f%%", G_PRED[k], GH.pr[k].sum / n, gh_p90(GH.pr[k].hist), GH.grad_pts ? 100.0 * (double)GH.pr[k].ghost / (double)GH.grad_pts : 0.0);
        clog("ghost: rotation angle scaled (mean luma error): %s %.1f; %s %.1f; %s %.1f; %s %.1f; %s %.1f", G_PRED[3], GH.pr[3].sum / n, G_PRED[4], GH.pr[4].sum / n, G_PRED[5], GH.pr[5].sum / n,
             G_PRED[6], GH.pr[6].sum / n, G_PRED[7], GH.pr[7].sum / n);
        clog("ghost: pairs %llu, motion %.1fcm %.1fdeg; %s; %s; %s; warp distance %.1fcm %.1fdeg; occl %.0f%%, edge points %.0f%% of %llu; cost %.2f ms/picture (max %.2f)", (unsigned long long)GH.pairs,
             GH.motion_cm / (double)GH.pairs, GH.motion_deg / (double)GH.pairs, s[0], s[1], s[2], wdc, wdd, 100.0 * (double)GH.occl / n, 100.0 * (double)GH.grad_pts / n, (unsigned long long)GH.pts,
             GH.cost_ms / (double)(GH.pairs + 1), GH.cost_max);
    }
    GH.pairs = GH.pts = GH.occl = GH.grad_pts = 0, GH.motion_cm = GH.motion_deg = GH.cost_ms = GH.cost_max = 0, GH.wd_cm = GH.wd_deg = 0, GH.wd_n = 0;
    memset(GH.pr, 0, sizeof GH.pr);
}
