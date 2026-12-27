// See coop_arms.h.
#include "coop_arms.h"
#include <math.h>
#include <string.h>

#include "coop_pose.h"

#define PI_F 3.14159265f

// ---------------------------------------------------------------------------------------------------------------- vectors, frames, quaternions
static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static float len3(const float a[3]) { return sqrtf(dot3(a, a)); }
static bool norm3(float a[3]) {
    const float l = len3(a);
    if (!(l > 1e-4f) || !isfinite(l)) return false;
    a[0] /= l, a[1] /= l, a[2] /= l;
    return true;
}
static void cross3(float o[3], const float a[3], const float b[3]) {
    const float r[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    memcpy(o, r, sizeof r);
}
static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
static float smooth(float v, float a, float b) {
    const float t = clampf((v - a) / (b - a), 0, 1);
    return t * t * (3 - 2 * t);
}
static bool finite12(const float m[12]) {
    for (int i = 0; i < 12; i++) if (!isfinite(m[i]) || fabsf(m[i]) > 1e6f) return false;
    return true;
}
// v turned by `a` radians about the unit axis k
static void rotate_about(float v[3], const float k[3], float a) {
    const float c = cosf(a), s = sinf(a), d = dot3(k, v) * (1 - c);
    float x[3];
    cross3(x, k, v);
    for (int i = 0; i < 3; i++) v[i] = v[i] * c + x[i] * s + k[i] * d;
}
// v turned by the shortest arc that takes the unit vector a to b
static void arc_rotate(float v[3], const float a[3], const float b[3]) {
    float k[3];
    cross3(k, a, b);
    const float s = len3(k), c = dot3(a, b);
    if (s < 1e-5f) return;   // (parallel; opposite is not reachable by the arms: the callers' references are chosen so)
    k[0] /= s, k[1] /= s, k[2] /= s;
    rotate_about(v, k, atan2f(s, c));
}
static void frame34(float M[12], const float x[3], const float y_in[3], const float origin[3]) {
    float y[3], z[3];
    const float d = dot3(y_in, x);
    for (int i = 0; i < 3; i++) y[i] = y_in[i] - x[i] * d;
    if (!norm3(y)) { const float a[3] = {0, fabsf(x[1]) < 0.9f ? 1.0f : 0.0f, fabsf(x[1]) < 0.9f ? 0.0f : 1.0f}; const float e = dot3(a, x); for (int i = 0; i < 3; i++) y[i] = a[i] - x[i] * e; norm3(y); }
    cross3(z, x, y);
    for (int i = 0; i < 3; i++) M[i * 4] = x[i], M[i * 4 + 1] = y[i], M[i * 4 + 2] = z[i], M[i * 4 + 3] = origin[i];
}
static void mul34(const float a[12], const float b[12], float o[12]) {
    float r[12];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j];
        r[i * 4 + 3] += a[i * 4 + 3];
    }
    memcpy(o, r, sizeof r);
}
// the rotation part of a 3x4 as a quaternion (w x y z), columns normalised first (a bone may carry a scale)
static void quat_of(const float m[12], float q[4]) {
    float r[9];
    for (int c = 0; c < 3; c++) {
        float v[3] = {m[c], m[4 + c], m[8 + c]};
        if (!norm3(v)) v[0] = c == 0, v[1] = c == 1, v[2] = c == 2;
        r[c] = v[0], r[3 + c] = v[1], r[6 + c] = v[2];
    }
    const float tr = r[0] + r[4] + r[8];
    if (tr > 0) { const float s = sqrtf(tr + 1) * 2; q[0] = 0.25f * s, q[1] = (r[7] - r[5]) / s, q[2] = (r[2] - r[6]) / s, q[3] = (r[3] - r[1]) / s; }
    else if (r[0] > r[4] && r[0] > r[8]) { const float s = sqrtf(fmaxf(1 + r[0] - r[4] - r[8], 1e-8f)) * 2; q[0] = (r[7] - r[5]) / s, q[1] = 0.25f * s, q[2] = (r[1] + r[3]) / s, q[3] = (r[2] + r[6]) / s; }
    else if (r[4] > r[8]) { const float s = sqrtf(fmaxf(1 + r[4] - r[0] - r[8], 1e-8f)) * 2; q[0] = (r[2] - r[6]) / s, q[1] = (r[1] + r[3]) / s, q[2] = 0.25f * s, q[3] = (r[5] + r[7]) / s; }
    else { const float s = sqrtf(fmaxf(1 + r[8] - r[0] - r[4], 1e-8f)) * 2; q[0] = (r[3] - r[1]) / s, q[1] = (r[2] + r[6]) / s, q[2] = (r[5] + r[7]) / s, q[3] = 0.25f * s; }
}
static void nlerp(float o[4], const float a[4], const float b[4], float t) {
    const float s = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3] < 0 ? -1.0f : 1.0f;
    float n = 0;
    for (int i = 0; i < 4; i++) o[i] = a[i] * (1 - t) + b[i] * s * t, n += o[i] * o[i];
    n = sqrtf(n);
    if (!(n > 1e-6f)) { o[0] = 1, o[1] = o[2] = o[3] = 0; return; }
    for (int i = 0; i < 4; i++) o[i] /= n;
}
static void mat_of(const float q[4], float m[12]) {
    const float w = q[0], x = q[1], y = q[2], z = q[3];
    m[0] = 1 - 2 * (y * y + z * z), m[1] = 2 * (x * y - w * z), m[2] = 2 * (x * z + w * y);
    m[4] = 2 * (x * y + w * z), m[5] = 1 - 2 * (x * x + z * z), m[6] = 2 * (y * z - w * x);
    m[8] = 2 * (x * z - w * y), m[9] = 2 * (y * z + w * x), m[10] = 1 - 2 * (x * x + y * y);
}
// a rigid frame between two frames: rotation t of the way, origin t of the way
static void frame_lerp(float o[12], const float a[12], const float b[12], float t) {
    float qa[4], qb[4], q[4], r[12];
    quat_of(a, qa), quat_of(b, qb), nlerp(q, qa, qb, t), mat_of(q, r);
    for (int i = 0; i < 3; i++) r[i * 4 + 3] = a[i * 4 + 3] * (1 - t) + b[i * 4 + 3] * t;
    memcpy(o, r, sizeof r);
}
// The motion that takes the frame `from` to the frame `to`: rotation to*from^T, so that from's origin lands on to's
static void delta34(float D[12], const float from[12], const float to[12]) {
    float qa[4], qb[4], A[12], B[12];
    quat_of(from, qa), quat_of(to, qb), mat_of(qa, A), mat_of(qb, B);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) D[i * 4 + j] = B[i * 4] * A[j * 4] + B[i * 4 + 1] * A[j * 4 + 1] + B[i * 4 + 2] * A[j * 4 + 2];
    }
    for (int i = 0; i < 3; i++) D[i * 4 + 3] = to[i * 4 + 3] - (D[i * 4] * from[3] + D[i * 4 + 1] * from[7] + D[i * 4 + 2] * from[11]);
}
static void apply_pt(const float D[12], const float p[3], float o[3]) {
    float r[3];
    for (int i = 0; i < 3; i++) r[i] = D[i * 4] * p[0] + D[i * 4 + 1] * p[1] + D[i * 4 + 2] * p[2] + D[i * 4 + 3];
    memcpy(o, r, sizeof r);
}
// Between two rigid motions that agree at the pivot (they do at a joint): the rotation t of the way, the pivot where both put it: no collapse at any angle
static void joint_blend(float o[12], const float a[12], const float b[12], float t, const float pivot[3]) {
    if (t <= 0) { memcpy(o, a, 48); return; }
    if (t >= 1) { memcpy(o, b, 48); return; }
    float qa[4], qb[4], q[4], r[12], pa[3], pb[3], rp[3];
    quat_of(a, qa), quat_of(b, qb), nlerp(q, qa, qb, t), mat_of(q, r);
    apply_pt(a, pivot, pa), apply_pt(b, pivot, pb);
    for (int i = 0; i < 3; i++) rp[i] = r[i * 4] * pivot[0] + r[i * 4 + 1] * pivot[1] + r[i * 4 + 2] * pivot[2];
    for (int i = 0; i < 3; i++) r[i * 4 + 3] = pa[i] * (1 - t) + pb[i] * t - rp[i];
    memcpy(o, r, sizeof r);
}

// ---------------------------------------------------------------------------------------------------------------- the solve
bool coop_arms_solve(int side, const float shoulder[3], float upper, const float target[3], const float thumb[3], float prev_twist, CoopArmSolve *out) {
    const float sg = side ? -1.0f : 1.0f, fore = COOP_ARMS_FORE_LEN;   // (+x is his left)
    float dir[3] = {target[0] - shoulder[0], target[1] - shoulder[1], target[2] - shoulder[2]};
    float d = len3(dir);
    if (!isfinite(d) || !(upper > 1.0f)) return false;
    if (!norm3(dir)) dir[0] = 0, dir[1] = -1, dir[2] = 0, d = 0;
    d = clampf(d, fabsf(upper - fore) + 6.0f, upper + fore - 0.25f);   // never longer than the arm, never folded through itself
    // the elbow hangs down, out to its side and a little back; where that points along the arm itself, out and back decides (both fade into each other: no flip)
    float pole[3] = {sg * 0.6f, -1.0f, -0.35f}, alt[3] = {sg * 0.5f, -0.1f, -0.85f};
    const float pd = dot3(pole, dir), ad = dot3(alt, dir);
    for (int i = 0; i < 3; i++) pole[i] -= dir[i] * pd, alt[i] -= dir[i] * ad;
    const float k = fmaxf(0.0f, 0.7f - len3(pole));
    for (int i = 0; i < 3; i++) pole[i] += alt[i] * k;
    if (!norm3(pole)) return false;
    const float a = (upper * upper - fore * fore + d * d) / (2 * d), h = sqrtf(fmaxf(0.0f, upper * upper - a * a));
    float E[3], u[3], f[3];
    for (int i = 0; i < 3; i++) out->wrist[i] = shoulder[i] + dir[i] * d, E[i] = shoulder[i] + dir[i] * a + pole[i] * h;
    for (int i = 0; i < 3; i++) u[i] = E[i] - shoulder[i], f[i] = out->wrist[i] - E[i];
    if (!norm3(u) || !norm3(f)) return false;
    // The upper arm's natural roll: the T pose (x = sideways, thumb forward) swung to an arm that hangs forward-down-out, then on to where it is. The only place that
    // is singular is behind, above and across the body, where no arm goes.
    const float rest[3] = {sg, 0, 0};
    float mid[3] = {sg * 0.5f, -0.6f, 0.62f}, y0[3] = {0, 0, 1};
    norm3(mid);
    arc_rotate(y0, rest, mid), arc_rotate(y0, mid, u);
    float y1[3] = {y0[0], y0[1], y0[2]};
    arc_rotate(y1, u, f);
    // the hand's roll about the forearm: spread over the shoulder, the elbow and the wrist (one joint doing all of it wrings the sleeve)
    float t[3], twist = prev_twist;
    const float td = dot3(thumb, f);
    for (int i = 0; i < 3; i++) t[i] = thumb[i] - f[i] * td;
    const float tl = len3(t);
    if (tl > 0.15f && norm3(t)) {
        float c[3];
        cross3(c, y1, t);
        float raw = atan2f(dot3(c, f), dot3(y1, t));
        while (raw - prev_twist > PI_F) raw -= 2 * PI_F;
        while (raw - prev_twist < -PI_F) raw += 2 * PI_F;
        raw = clampf(raw, -2.8f, 2.8f);
        twist = prev_twist + (raw - prev_twist) * smooth(tl, 0.15f, 0.5f);
    }
    if (!isfinite(twist)) twist = 0;
    out->twist = twist;
    rotate_about(y0, u, twist * 0.2f);
    rotate_about(y1, f, twist * 0.65f);
    frame34(out->U, u, y0, shoulder);
    frame34(out->F, f, y1, E);
    return finite12(out->U) && finite12(out->F);
}

void coop_arms_head_angles(const float f[3], const float u[3], float *pitch, float *roll) {
    const float hy = atan2f(-f[0], -f[2]);   // the headset's own yaw: the roll is measured in its frame
    *pitch = asinf(clampf(f[1], -1, 1));
    *roll = asinf(clampf(u[0] * cosf(hy) - u[2] * sinf(hy), -1, 1));
}

void coop_arms_head_rot(float yaw, float pitch, float roll, float R[9]) {
    if (!isfinite(yaw)) yaw = 0;
    if (!isfinite(pitch)) pitch = 0;
    if (!isfinite(roll)) roll = 0;
    yaw = clampf(yaw, -1.22f, 1.22f), pitch = clampf(pitch, -0.79f, 0.79f), roll = clampf(roll, -0.6f, 0.6f);
    const float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(-pitch), sp = sinf(-pitch), cr = cosf(roll), sr = sinf(roll);
    // Ry(yaw) * Rx(-pitch) * Rz(roll)
    const float yx[9] = {cy, sy * sp, sy * cp, 0, cp, -sp, -sy, cy * sp, cy * cp};
    for (int i = 0; i < 3; i++) {
        R[i * 3] = yx[i * 3] * cr + yx[i * 3 + 1] * sr;
        R[i * 3 + 1] = -yx[i * 3] * sr + yx[i * 3 + 1] * cr;
        R[i * 3 + 2] = yx[i * 3 + 2];
    }
}

// ---------------------------------------------------------------------------------------------------------------- weights
CoopArmWeight coop_arms_weight_of(uint32_t id, float x, float y) {
    CoopArmWeight w = {1, 0, 0, 0, 0};
    if (id == 1) { w.head = 1; return w; }
    if (id >= 2 && id <= 5) { w.side = id >= 4, w.arm = 1, w.fore = id == 3 || id == 5; return w; }   // a bone's own vertices (stored in its frame)
    if (id < 19) return w;
    const float ax = fabsf(x);
    w.side = x < 0;
    if (y > 112.0f && y < 168.0f && ax < 85.0f) {
        w.arm = smooth(ax, 12.0f, 24.0f);
        if (ax < 28.0f) w.arm *= smooth(y, 117.0f, 130.0f);   // (the flank under the arm stays)
        w.fore = smooth(ax, 40.0f, 53.0f);
    }
    if (ax < 14.0f) w.head = smooth(y, 142.0f, 154.0f) * (1 - smooth(ax, 8.0f, 14.0f));
    return w;
}

// ---------------------------------------------------------------------------------------------------------------- state
typedef struct {
    float w;                  // 0 the game's animation .. 1 real
    float hand[12];           // the controller hand, kept while it fades out
    bool have_hand;
    float twist;
    // this frame's solve
    bool solved;
    uint32_t solved_frame;
    float S[3], Eg[3], En[3];
    float Du[12], Df[12];     // what the upper arm and forearm move by
    float Heff[12];           // the hand as it goes out
    float Hgame[12];          // the hand as the game has it (last seen)
    bool have_game;
    float shift[3];           // the wrist clamp: what a thing in this hand moves by
    float Fg[12];             // the game's forearm (to predict its wrist)
} Arm;
typedef struct { uint32_t vertices; uint16_t tag; int side; float rel[12]; uint32_t frame; bool used; } Held;
#define NHELD 24
static struct {
    Arm arm[2];
    CoopArmWeight weight[COOP_ARMS_MAX_IDS];
    CoopArmsIn in;
    uint32_t frame, last_ms;
    bool started;
    float head_w, yaw, pitch, roll;
    float neck[3];
    bool have_neck;
    float R[9];
    Held held[NHELD];
} G;

void coop_arms_reset(void) { memset(&G, 0, sizeof G); }
void coop_arms_weights_set(uint32_t id, CoopArmWeight w) { if (id < COOP_ARMS_MAX_IDS) G.weight[id] = w, G.weight[id].known = 1; }
bool coop_arms_weights_known(uint32_t id) { return id < COOP_ARMS_MAX_IDS && G.weight[id].known; }
bool coop_arms_active(void) { return G.arm[0].w > 0 || G.arm[1].w > 0 || G.head_w > 0; }

void coop_arms_begin_frame(const CoopArmsIn *in) {
    uint32_t dt = G.started ? in->now_ms - G.last_ms : 0;
    if (dt > 1000) dt = 0, G.arm[0].w = G.arm[1].w = G.head_w = 0;   // (a pause / load: nothing to blend from)
    G.started = true, G.last_ms = in->now_ms, G.in = *in, G.frame++;
    for (uint32_t id = 1; id <= 5; id++)   // the head's and the arms' own bones, whether or not a mesh here uses them (her mesh follows them)
        if (!G.weight[id].known) coop_arms_weights_set(id, coop_arms_weight_of(id, 0, 0));
    const float step = (float)dt / (float)COOP_ARMS_BLEND_MS;
    for (int s = 0; s < 2; s++) {
        Arm *a = &G.arm[s];
        const bool on = in->on[s] && finite12(in->hand[s]);
        if (on) memcpy(a->hand, in->hand[s], 48), a->have_hand = true;
        a->w = clampf(a->w + (on ? step : -step), 0, 1);
        if (a->w <= 0 && !on) a->have_hand = false, a->twist = 0;
    }
    const bool h = in->head_on && isfinite(in->head_yaw + in->head_pitch + in->head_roll);
    if (h) G.yaw = in->head_yaw, G.pitch = in->head_pitch, G.roll = in->head_roll;
    G.head_w = clampf(G.head_w + (h ? step : -step), 0, 1);
    coop_arms_head_rot(G.yaw * G.head_w, G.pitch * G.head_w, G.roll * G.head_w, G.R);
}

// The arm's solve from this draw's own bones (2 / 3 left upper and fore, 4 / 5 right): once a frame
static void solve_frame(float (*b)[12]) {
    for (int s = 0; s < 2; s++) {
        Arm *a = &G.arm[s];
        if (a->solved_frame == G.frame) continue;
        a->solved_frame = G.frame, a->solved = false;
        const float *Ug = b[2 + 2 * s], *Fg = b[3 + 2 * s];
        if (!finite12(Ug) || !finite12(Fg)) continue;
        memcpy(a->Fg, Fg, 48);
        for (int i = 0; i < 3; i++) a->S[i] = Ug[i * 4 + 3], a->Eg[i] = Fg[i * 4 + 3];
        if (!(a->w > 0) || !a->have_hand) continue;
        float upper = 0;
        for (int i = 0; i < 3; i++) upper += (a->Eg[i] - a->S[i]) * (a->Eg[i] - a->S[i]);
        upper = sqrtf(upper);
        if (!(upper > 15.0f && upper < 45.0f)) continue;   // (not an arm: another model's palette)
        const float T[3] = {a->hand[3], a->hand[7], a->hand[11]}, thumb[3] = {a->hand[1], a->hand[5], a->hand[9]};
        CoopArmSolve so;
        if (!coop_arms_solve(s, a->S, upper, T, thumb, a->twist, &so)) continue;
        a->twist = so.twist;
        float U[12], F[12], Fb[12];
        frame_lerp(U, Ug, so.U, a->w);
        for (int i = 0; i < 3; i++) a->En[i] = a->S[i] + U[i * 4] / fmaxf(sqrtf(U[0] * U[0] + U[4] * U[4] + U[8] * U[8]), 1e-4f) * upper, U[i * 4 + 3] = a->S[i];
        memcpy(Fb, Fg, 48);
        frame_lerp(F, Fb, so.F, a->w);
        for (int i = 0; i < 3; i++) F[i * 4 + 3] = a->En[i];
        delta34(a->Du, Ug, U);
        delta34(a->Df, Fg, F);
        for (int i = 0; i < 3; i++) a->shift[i] = so.wrist[i] - T[i];
        // the hand: the controller's orientation at the reached wrist; on the way there, from the game's hand carried along with the forearm
        float real[12], game[12];
        memcpy(real, a->hand, 48);
        for (int i = 0; i < 3; i++) real[i * 4 + 3] = so.wrist[i];
        if (a->have_game) mul34(a->Df, a->Hgame, game);
        else memcpy(game, real, 48);
        frame_lerp(a->Heff, game, real, a->w);
        // the wrist stays on the end of the forearm while the two frames blend
        if (a->w < 1) {
            float end[3], gap[3] = {0, 0, 0};
            for (int i = 0; i < 3; i++) end[i] = a->En[i] + F[i * 4] * COOP_ARMS_FORE_LEN;
            if (a->have_game) for (int i = 0; i < 3; i++) gap[i] = a->Hgame[i * 4 + 3] - (Fg[i * 4 + 3] + Fg[i * 4] * COOP_ARMS_FORE_LEN);
            for (int i = 0; i < 3; i++) a->Heff[i * 4 + 3] = (end[i] + gap[i]) * (1 - a->w) + so.wrist[i] * a->w;
        }
        a->solved = finite12(a->Du) && finite12(a->Df) && finite12(a->Heff);
    }
}

static void neck_motion(float D[12]) {
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) D[i * 4 + j] = G.R[i * 3 + j];
        D[i * 4 + 3] = G.neck[i] - (G.R[i * 3] * G.neck[0] + G.R[i * 3 + 1] * G.neck[1] + G.R[i * 3 + 2] * G.neck[2]);
    }
}
static void edit_body(float (*b)[12], uint32_t count) {
    if (count < 19) return;
    for (int i = 0; i < 3; i++) G.neck[i] = b[1][i * 4 + 3];
    G.neck[1] -= 5.0f;
    G.have_neck = true;
    solve_frame(b);
    static float cache[COOP_ARMS_MAX_IDS][12];
    static uint32_t stamp[COOP_ARMS_MAX_IDS];
    static float key[COOP_ARMS_MAX_IDS];
    float Dh[12], I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    neck_motion(Dh);
    const float fk = b[2][3] + b[4][7] + b[1][11];   // (a second model's body palette in the same frame has its own solve: not reused)
    for (uint32_t id = 1; id < count && id < COOP_ARMS_MAX_IDS; id++) {
        const CoopArmWeight *w = &G.weight[id];
        if (!w->known) continue;
        const Arm *a = &G.arm[w->side];
        const bool arm = w->arm > 0 && a->solved, head = w->head > 0 && G.head_w > 0;
        if (!arm && !head) continue;
        if (stamp[id] != G.frame || key[id] != fk) {
            float D[12];
            memcpy(D, I, sizeof D);
            if (arm) {
                float Da[12];
                joint_blend(Da, a->Du, a->Df, w->fore, a->Eg);
                joint_blend(D, I, Da, w->arm, a->S);
            }
            if (head) {
                float Hm[12];
                joint_blend(Hm, I, Dh, w->head, G.neck);
                mul34(Hm, D, D);
            }
            memcpy(cache[id], D, sizeof D), stamp[id] = G.frame, key[id] = fk;
        }
        mul34(cache[id], b[id], b[id]);
    }
}

static int side_of_hand(const float m[12]) {
    float d[2] = {1e12f, 1e12f};
    for (int s = 0; s < 2; s++) {
        const Arm *a = &G.arm[s];
        if (!a->solved_frame) continue;
        d[s] = 0;
        for (int i = 0; i < 3; i++) { const float v = m[i * 4 + 3] - (a->Fg[i * 4 + 3] + a->Fg[i * 4] * COOP_ARMS_FORE_LEN); d[s] += v * v; }
    }
    if (fminf(d[0], d[1]) > 20.0f * 20.0f) return -1;
    return d[1] < d[0];
}
static float dist2_at(const float m[12], const float p[3]) {
    float s = 0;
    for (int i = 0; i < 3; i++) s += (m[i * 4 + 3] - p[i]) * (m[i * 4 + 3] - p[i]);
    return s;
}
static Held *held_find(uint32_t vertices, uint16_t tag, bool make) {
    Held *old = &G.held[0];
    for (int i = 0; i < NHELD; i++) {
        Held *h = &G.held[i];
        if (h->used && h->vertices == vertices && h->tag == tag) return h;
        if (!h->used || h->frame < old->frame) old = h;
    }
    if (!make) return NULL;
    memset(old, 0, sizeof *old);
    old->used = true, old->vertices = vertices, old->tag = tag;
    return old;
}
// A rigid piece that is not a hand: does it sit in one, and where does it go
// On his back or belt, not in a hand: the game's own place of the piece is away from both of the game's hands. First person also re-places such pieces (the empty
// sheath shares the blade's block while sheathed), and taking that for "in the hand" laid Link's sheath level behind his head on the partner's screen.
#define THING_IN_HAND 35.0f   // (a learned sword or shield sits about 10 from its hand, the sheath on his back 57 and more)
static bool away_from_hands(const float m[12]) {
    bool known = false;
    for (int s = 0; s < 2; s++) {
        if (!G.arm[s].have_game) continue;
        known = true;
        const float p[3] = {G.arm[s].Hgame[3], G.arm[s].Hgame[7], G.arm[s].Hgame[11]};
        if (dist2_at(m, p) < THING_IN_HAND * THING_IN_HAND) return false;
    }
    return known;
}
static void edit_thing(const CoopArmsDraw *d, float m[12], bool own_place) {
    Held *h = held_find(d->vertices, d->tag, false);
    int side = -1;
    float target[12];
    if (d->moved && finite12(d->moved)) {   // the sender's own view put it in a hand: that hand is the nearer controller
        if (own_place && away_from_hands(m)) return;
        float best = 60.0f * 60.0f;
        for (int s = 0; s < 2; s++) {
            const Arm *a = &G.arm[s];
            if (!a->solved || !a->have_hand) continue;
            const float p[3] = {a->hand[3], a->hand[7], a->hand[11]}, v = dist2_at(d->moved, p);
            if (v < best) best = v, side = s;
        }
        if (side < 0) return;
        const Arm *a = &G.arm[side];
        float inv[12], rel[12];
        for (int i = 0; i < 3; i++) {   // rigid inverse of the controller hand
            for (int j = 0; j < 3; j++) inv[i * 4 + j] = a->hand[j * 4 + i];
            inv[i * 4 + 3] = -(a->hand[i] * a->hand[3] + a->hand[4 + i] * a->hand[7] + a->hand[8 + i] * a->hand[11]);
        }
        mul34(inv, d->moved, rel);
        h = held_find(d->vertices, d->tag, true);
        h->side = side, h->frame = G.frame;
        memcpy(h->rel, rel, sizeof rel);
    } else if (h && G.frame - h->frame < 120 && G.arm[h->side].solved && !G.in.on[h->side]) {
        side = h->side;   // (fading out: the view no longer places it, it keeps its grip while the hand goes back)
    } else {   // not placed by the view: a sword or a shield the game itself has in his hand goes with that hand
        const bool sword = d->vertices == 1056 || d->vertices == 630 || d->vertices == 102 || d->vertices == 168 || d->vertices == 348, shield = d->vertices == 2352;
        for (int s = 0; s < 2; s++) {
            const Arm *a = &G.arm[s];
            if (!a->solved || !a->have_game) continue;
            const float p[3] = {a->Hgame[3], a->Hgame[7], a->Hgame[11]}, reach = shield && s == 0 ? 30.0f : sword && s == 1 ? 14.0f : 7.0f;
            if (dist2_at(m, p) < reach * reach) { side = s; break; }
        }
        if (side < 0) return;
        const Arm *a = &G.arm[side];
        float D[12];
        delta34(D, a->Hgame, a->Heff);
        mul34(D, m, m);
        return;
    }
    const Arm *a = &G.arm[side];
    float real[12];
    memcpy(real, a->hand, 48);
    for (int i = 0; i < 3; i++) real[i * 4 + 3] += a->shift[i];
    mul34(a->w >= 1 ? real : a->Heff, h->rel, target);
    if (!finite12(target)) return;
    if (a->w >= 1) memcpy(m, target, 48);
    else frame_lerp(m, m, target, a->w);
}

void coop_arms_edit(const CoopArmsDraw *d, float (*bones)[12], uint32_t count) {
    if (!count) return;
    if (!d->rigid) {
        if (count >= COOP_ARMS_BODY_NBONES) { edit_body(bones, count); return; }
        if (d->kind == COOP_KIND_HAIR || d->kind == COOP_KIND_FACE || d->kind == COOP_KIND_HAT || d->kind == COOP_KIND_EYES) {
            if (G.head_w > 0 && G.have_neck) {
                float Dh[12];
                neck_motion(Dh);
                for (uint32_t i = 0; i < count; i++) mul34(Dh, bones[i], bones[i]);
            }
            return;
        }
        // a skinned thing he holds (the slingshot, the net): the view's placement of its first bone moves all of it
        if (d->moved && finite12(d->moved) && finite12(bones[0])) {
            float m0[12], D[12];
            memcpy(m0, bones[0], 48);
            CoopArmsDraw r = *d;
            r.rigid = true;
            edit_thing(&r, m0, false);   // (a skinned palette's first matrix is no place of the piece)
            delta34(D, bones[0], m0);
            for (uint32_t i = 0; i < count; i++) mul34(D, bones[i], bones[i]);
        }
        return;
    }
    float *m = bones[0];
    if (!finite12(m)) return;
    if (d->kind == COOP_KIND_HANDS) {
        const int s = side_of_hand(m);
        if (s < 0) return;
        Arm *a = &G.arm[s];
        memcpy(a->Hgame, m, 48), a->have_game = true;
        if (a->solved) {
            memcpy(m, a->Heff, 48);
        }
        return;
    }
    if (d->kind == COOP_KIND_EYES) {
        if (G.head_w > 0 && G.have_neck) {
            float Dh[12];
            neck_motion(Dh);
            mul34(Dh, m, m);
        }
        return;
    }
    if (d->kind < 0 && (G.arm[0].solved || G.arm[1].solved)) edit_thing(d, m, true);
}
