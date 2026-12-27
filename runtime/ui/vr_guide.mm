// The VR controls guide: one animated card per action of our Touch mapping (runtime/xr/xr_controls.c, sshd/docs/vr-views-controls.md), drawn procedurally into ImGui draw
// lists (no asset files, crisp at any size, ImGui's clock). Ported from the sister Breath of the Wild project's runtime/ui/vr_guide.mm: the Touch controller drawing
// (draw_ctl) and the card idea are its; the figure, the keyframes and the cards are SSHD's own and much smaller. Each card: a figure seen as in a mirror (your right hand is on the
// right of the picture) whose hand goes to the body zone or moves the way the gesture does, and the two Touch controllers with the button or stick lit; a hold fills a ring.
// The same cards, as GIFs for the docs: sshd/tools/make_vr_guide.py.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"

namespace {

enum Btn { BT_NONE, BT_GRIP, BT_TRIG, BT_A, BT_B, BT_X, BT_Y, BT_STICK, BT_CLICK, BT_MENU, BT_N };
enum Zone { Z_NONE, Z_R_SHOULDER, Z_R_HIP, Z_L_HIP };
enum Motion { M_NONE, M_SWING, M_STAB, M_SHIELD, M_BASH, M_SPIN };
// side 0 left, 1 right; the button is down in the press window of the loop; sx, sy: the stick pushed (y down)
struct Press { int side; Btn b; bool hold; float sx, sy; };
struct Card {
    const char *title, *how;
    Zone zone;
    Motion motion;
    Press p[2];   // up to two buttons (both sticks held, ...)
    int np;
    float loop;
};

const Card k_cards[] = {
    {"Move", "Left stick: walk where you look. Click it: crouch and sneak (again: stand up)", Z_NONE, M_NONE, {{0, BT_STICK, false, 0, -1}}, 1, 4.0f},
    {"Roll", "While dashing, squeeze the left grip", Z_NONE, M_NONE, {{0, BT_GRIP, false, 0, 0}}, 1, 4.0f},
    {"Turn", "Right stick left / right: smooth turn (snap in the VR tab)", Z_NONE, M_NONE, {{1, BT_STICK, false, 1, 0}}, 1, 4.0f},
    {"Map", "Click the right stick", Z_NONE, M_NONE, {{1, BT_CLICK, false, 0, 0}}, 1, 4.0f},
    {"Action / talk / pick up", "Right A", Z_NONE, M_NONE, {{1, BT_A, false, 0, 0}}, 1, 4.0f},
    {"Dash", "Hold right B while you move", Z_NONE, M_NONE, {{1, BT_B, true, 0, 0}}, 1, 4.0f},
    {"Back / sheathe", "Right B", Z_NONE, M_NONE, {{1, BT_B, false, 0, 0}}, 1, 4.0f},
    {"Fi", "Tap left X: talk to Fi, the dowsing target, hints", Z_NONE, M_NONE, {{0, BT_X, false, 0, 0}}, 1, 4.0f},
    {"VR menu", "Hold left X for 1 second (hold it again to close)", Z_NONE, M_NONE, {{0, BT_X, true, 0, 0}}, 1, 5.0f},
    {"Center the aim", "Left Y: the pointer and the view back to the middle", Z_NONE, M_NONE, {{0, BT_Y, false, 0, 0}}, 1, 4.0f},
    {"Pause / Gear", "Left Menu button", Z_NONE, M_NONE, {{0, BT_MENU, false, 0, 0}}, 1, 4.0f},
    {"Use the item", "Right trigger: slingshot, bow, bombs, clawshots, beetle. Aim with your right hand", Z_NONE, M_NONE, {{1, BT_TRIG, false, 0, 0}}, 1, 4.0f},
    {"Lock on", "Left trigger", Z_NONE, M_NONE, {{0, BT_TRIG, false, 0, 0}}, 1, 4.0f},
    {"Draw the sword", "Right grip at your right shoulder", Z_R_SHOULDER, M_NONE, {{1, BT_GRIP, false, 0, 0}}, 1, 5.0f},
    {"Item wheel", "Hold the right trigger, pick with the stick, let go", Z_NONE, M_NONE, {{1, BT_TRIG, true, 0, 0}}, 1, 5.0f},
    {"Harp / Loftwing charge", "Right grip at your right hip", Z_R_HIP, M_NONE, {{1, BT_GRIP, true, 0, 0}}, 1, 5.0f},
    {"Adventure Pouch", "Hold the right grip (not at shoulder or hip)", Z_NONE, M_NONE, {{1, BT_GRIP, true, 0, 0}}, 1, 5.0f},
    {"Look around / dowsing", "Hold the left grip at your left hip", Z_L_HIP, M_NONE, {{0, BT_GRIP, false, 0, 0}}, 1, 5.0f},
    {"Shield", "Squeeze the left grip (not at your hip)", Z_NONE, M_SHIELD, {{0, BT_GRIP, true, 0, 0}}, 1, 5.0f},
    {"Sword swing", "Swing the right controller: Link swings the same way (direction matters)", Z_NONE, M_SWING, {}, 0, 4.0f},
    {"Stab", "Thrust the right controller straight ahead", Z_NONE, M_STAB, {}, 0, 4.0f},
    {"Shield bash", "Squeeze the left grip again, or push your left hand forward", Z_NONE, M_BASH, {}, 0, 5.0f},
    {"Spin attack", "Swing both controllers", Z_NONE, M_SPIN, {}, 0, 5.0f},
    {"Recenter", "Hold both stick clicks for 1 second", Z_NONE, M_NONE, {{0, BT_CLICK, true, 0, 0}, {1, BT_CLICK, true, 0, 0}}, 2, 5.0f},
};
const int k_ncards = (int)(sizeof k_cards / sizeof *k_cards);

struct Hl {
    float on[BT_N] = {}, prog[BT_N] = {}, ring[BT_N] = {};
    float sx = 0, sy = 0;
};
const ImU32 GOLD = IM_COL32(236, 194, 84, 255);
ImU32 C(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
float lerpf(float a, float b, float u) { return a + (b - a) * u; }
float sm(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return t * t * (3 - 2 * t); }
ImU32 mixc(ImU32 a, ImU32 b, float u) {
    auto ch = [&](int sh) { return (int)lerpf((float)((a >> sh) & 255), (float)((b >> sh) & 255), u); };
    return IM_COL32(ch(0), ch(8), ch(16), ch(24));
}
ImU32 fade(ImU32 c, float a) { return (c & 0x00FFFFFF) | ((ImU32)(((c >> 24) & 255) * (a < 0 ? 0 : a > 1 ? 1 : a)) << 24); }

// ---- the controller (Quest Touch Plus seen from above), ported from that vr_guide.mm (draw_ctl). c: centre, u: size, left: mirrored
void draw_ctl(ImDrawList *dl, ImVec2 c, float u, bool left, const Hl &h) {
    const ImU32 body = C(40, 46, 50), face = C(52, 60, 64), edge = C(176, 190, 196), dim = C(92, 104, 110), lit = GOLD;
    auto P = [&](float x, float y) { return ImVec2(c.x + (left ? -x : x) * u, c.y + y * u); };
    const float lw = fmaxf(1.5f, u * 0.045f);
    auto quad = [&](ImVec2 *o, float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3) {
        ImVec2 q[4] = {P(x0, y0), P(x1, y1), P(x2, y2), P(x3, y3)};
        for (int i = 0; i < 4; i++) o[i] = left ? q[3 - i] : q[i];
    };
    const ImVec2 hc = P(0.02f, -0.14f), hr(0.40f * u, 0.33f * u);
    ImVec2 hq[4];
    quad(hq, -0.25f, -0.02f, 0.19f, -0.02f, 0.10f, 0.84f, -0.16f, 0.84f);
    const ImVec2 endc = P(-0.03f, 0.84f);
    const float endr = 0.13f * u;
    dl->AddEllipseFilled(hc, ImVec2(hr.x + lw, hr.y + lw), edge, 0, 40);
    dl->AddPolyline(hq, 4, edge, ImDrawFlags_Closed, lw * 2);
    dl->AddCircleFilled(endc, endr + lw, edge, 24);
    dl->AddConvexPolyFilled(hq, 4, body);
    dl->AddCircleFilled(endc, endr, body, 24);
    dl->AddEllipseFilled(hc, hr, body, 0, 40);
    dl->AddEllipseFilled(P(0.03f, -0.15f), ImVec2(hr.x * 0.86f, hr.y * 0.82f), face, 0, 40);
    auto circ = [&](Btn b, float x, float y, float r, const char *name, float stick = 0) {
        ImVec2 p = P(x, y);
        float on = h.on[b];
        if (b == BT_CLICK || b == BT_STICK) on = fmaxf(h.on[BT_CLICK], h.on[BT_STICK]);
        float pulse = on > 0 ? 1.0f + 0.10f * sinf((float)ImGui::GetTime() * 14) : 1.0f;
        if (on > 0) dl->AddCircleFilled(p, r * u * 1.9f, fade(lit, 0.22f * on), 20);
        if (stick > 0) dl->AddCircleFilled(p, r * u * 1.28f, C(24, 28, 30), 24);
        ImVec2 q = p;
        if (stick > 0 && (h.sx != 0 || h.sy != 0)) q = ImVec2(p.x + h.sx * r * u * 0.7f, p.y + h.sy * r * u * 0.7f);
        dl->AddCircleFilled(q, r * u * pulse, mixc(dim, lit, on), 20);
        dl->AddCircle(q, r * u * pulse, mixc(edge, C(255, 240, 200), on), 20, fmaxf(1.0f, u * 0.03f));
        if (stick > 0) dl->AddCircle(q, r * u * 0.62f * pulse, fade(mixc(edge, C(255, 240, 200), on), 0.45f), 20, fmaxf(1.0f, u * 0.02f));
        if (name && name[0] && u > 40) {
            float fs = r * u * 1.5f;
            ImFont *f = ImGui::GetFont();
            ImVec2 ts = f->CalcTextSizeA(fs, 1e9f, 0, name);
            dl->AddText(f, fs, ImVec2(q.x - ts.x * 0.5f, q.y - ts.y * 0.5f), mixc(C(214, 224, 228), C(30, 40, 30), on), name);
        }
        float rb = h.ring[b];
        if (rb > 0) dl->AddCircle(p, r * u * (1.2f + 1.6f * rb), fade(lit, 1 - rb), 24, fmaxf(1.5f, u * 0.05f));
        if (h.prog[b] > 0 && h.prog[b] < 1) {
            dl->PathArcTo(p, r * u * 1.5f, -1.5708f, -1.5708f + 6.2832f * h.prog[b], 28);
            dl->PathStroke(lit, 0, fmaxf(2.0f, u * 0.07f));
        } else if (h.prog[b] >= 1) dl->AddCircle(p, r * u * 1.5f, lit, 28, fmaxf(2.0f, u * 0.07f));
    };
    circ(BT_CLICK, -0.14f, -0.15f, 0.115f, NULL, 1);
    circ(left ? BT_Y : BT_B, 0.20f, -0.28f, 0.07f, left ? "Y" : "B");
    circ(left ? BT_X : BT_A, 0.23f, -0.07f, 0.07f, left ? "X" : "A");
    if (left) circ(BT_MENU, 0.06f, 0.07f, 0.042f, NULL);
    else dl->AddCircleFilled(P(0.06f, 0.07f), 0.042f * u, dim, 16);
    auto pad = [&](Btn b, const ImVec2 *q, ImVec2 g0, ImVec2 g1) {
        float on = h.on[b];
        ImVec2 m((q[0].x + q[1].x + q[2].x + q[3].x) * 0.25f, (q[0].y + q[1].y + q[2].y + q[3].y) * 0.25f);
        auto grow = [&](float k, ImVec2 *o) { for (int i = 0; i < 4; i++) o[i] = ImVec2(m.x + (q[i].x - m.x) * k, m.y + (q[i].y - m.y) * k); };
        ImVec2 e[4];
        if (on > 0) { grow(1.45f, e); dl->AddConvexPolyFilled(e, 4, fade(lit, 0.25f * on)); }
        dl->AddConvexPolyFilled(q, 4, mixc(dim, lit, on));
        dl->AddPolyline(q, 4, mixc(edge, C(255, 240, 200), on), ImDrawFlags_Closed, fmaxf(1.0f, u * 0.025f));
        float rb = h.ring[b];
        if (rb > 0) { grow(1.2f + 1.4f * rb, e); dl->AddPolyline(e, 4, fade(lit, 1 - rb), ImDrawFlags_Closed, fmaxf(1.5f, u * 0.05f)); }
        if (h.prog[b] > 0) {
            float k = fminf(1.f, h.prog[b]);
            dl->AddLine(g0, g1, fade(lit, 0.25f), fmaxf(2.0f, u * 0.05f));
            dl->AddLine(g0, ImVec2(g0.x + (g1.x - g0.x) * k, g0.y + (g1.y - g0.y) * k), lit, fmaxf(2.0f, u * 0.05f));
        }
    };
    ImVec2 tq[4], gq[4];
    quad(tq, -0.20f, -0.60f, 0.06f, -0.60f, 0.10f, -0.47f, -0.24f, -0.47f);
    pad(BT_TRIG, tq, P(-0.20f, -0.68f), P(0.06f, -0.68f));
    quad(gq, -0.32f, 0.10f, -0.23f, 0.10f, -0.175f, 0.62f, -0.265f, 0.62f);
    pad(BT_GRIP, gq, P(-0.38f, 0.10f), P(-0.325f, 0.62f));
}

// ---- the figure, seen as in a mirror: the player's right hand is on the right of the picture. Units: the shoulders at +-0.5, y down, the hips at y 0.28
struct Xf { float ox, oy, S; ImVec2 P(float x, float y) const { return ImVec2(ox + x * S, oy + y * S); } };
const float k_zx[4] = {0, 0.50f, 0.36f, -0.36f}, k_zy[4] = {0, -0.80f, 0.28f, 0.28f};

void draw_body(ImDrawList *dl, const Xf &x) {
    const ImU32 line = C(120, 140, 146), fillc = C(34, 44, 48);
    dl->AddCircleFilled(x.P(0, -1.08f), 0.17f * x.S, fillc, 24);
    dl->AddCircle(x.P(0, -1.08f), 0.17f * x.S, line, 24, fmaxf(1.5f, x.S * 0.03f));
    dl->AddRectFilled(x.P(-0.46f, -0.86f), x.P(0.46f, 0.30f), fillc, 0.12f * x.S);
    dl->AddRect(x.P(-0.46f, -0.86f), x.P(0.46f, 0.30f), line, 0.12f * x.S, 0, fmaxf(1.5f, x.S * 0.03f));
    dl->AddLine(x.P(-0.46f, 0.28f), x.P(-0.18f, 0.28f), line, fmaxf(1.5f, x.S * 0.03f));   // (the belt, either side)
    dl->AddLine(x.P(0.18f, 0.28f), x.P(0.46f, 0.28f), line, fmaxf(1.5f, x.S * 0.03f));
}
void zone_glow(ImDrawList *dl, const Xf &x, int z, float act) {
    if (!z) return;
    ImVec2 p = x.P(k_zx[z], k_zy[z]);
    dl->AddCircleFilled(p, 0.19f * x.S, fade(GOLD, 0.10f + 0.30f * act), 28);
    dl->AddCircle(p, 0.19f * x.S, fade(GOLD, 0.55f + 0.4f * act), 28, fmaxf(1.5f, x.S * 0.03f));
}
void hand_dot(ImDrawList *dl, ImVec2 p, float r, float lit) {
    dl->AddCircleFilled(p, r, mixc(C(150, 170, 176), GOLD, lit), 20);
    dl->AddCircle(p, r, C(230, 240, 240), 20, fmaxf(1.5f, r * 0.15f));
}

// one card's animation at loop phase t: returns the caption lit amount
void draw_card_scene(ImDrawList *dl, ImVec2 a, ImVec2 b, const Card &c, double now) {
    float w = b.x - a.x, h = b.y - a.y;
    float t = fmodf((float)now / c.loop, 1.0f);
    // the phases: 0..0.2 rest, 0.2..0.8 the action (buttons down 0.38..0.72), 0.8..1 rest
    float act = sm((t - 0.18f) / 0.12f) * (1 - sm((t - 0.78f) / 0.12f));
    float press = (t > 0.38f && t < 0.72f) ? 1.0f : 0.0f;
    dl->PushClipRect(a, b, true);
    // figure on the left 46%, the controllers on the right
    float fw = w * 0.46f;
    Xf x{a.x + fw * 0.5f, a.y + h * 0.60f, fminf(fw * 0.62f, h * 0.44f)};
    draw_body(dl, x);
    zone_glow(dl, x, c.zone, act);
    const float restx[2] = {-0.52f, 0.52f}, resty = -0.02f;
    ImVec2 hp[2] = {x.P(restx[0], resty), x.P(restx[1], resty)};
    float hs[2] = {1, 1};
    ImVec2 trail[24];
    int ntr = 0;
    float lit[2] = {0, 0};
    float mp = sm((t - 0.2f) / 0.55f);   // motion progress
    if (c.zone) {   // the hand goes to the zone and the button is pressed there
        int side = c.p[0].side;
        ImVec2 z = x.P(k_zx[c.zone], k_zy[c.zone]), r = hp[side];
        float u = act;
        hp[side] = ImVec2(lerpf(r.x, z.x, u), lerpf(r.y, z.y, u));
        lit[side] = press;
    }
    switch (c.motion) {
    case M_SWING: {   // a diagonal slash across the body, from the upper right
        for (int i = 0; i < 24; i++) {
            float u = i / 23.0f;
            trail[i] = x.P(lerpf(0.80f, -0.40f, u) + 0.16f * sinf(3.14159f * u), lerpf(-0.90f, 0.35f, u));
        }
        ntr = (int)(24 * mp);
        if (ntr > 0) hp[1] = trail[ntr - 1];
        lit[1] = (mp > 0.02f && mp < 0.98f) ? 1.0f : 0;
        break;
    }
    case M_STAB: {   // towards the viewer: the hand grows and a trail line drawn straight ahead
        hs[1] = 1.0f + 0.9f * sm(fminf(1.0f, mp * 2.0f)) * (mp < 0.85f ? 1.0f : 1.0f - (mp - 0.85f) / 0.15f);
        hp[1] = x.P(0.30f, -0.30f);
        lit[1] = (mp > 0.1f && mp < 0.9f) ? 1.0f : 0;
        break;
    }
    case M_SHIELD: {   // the left hand up in front of the chest, grip held
        ImVec2 up = x.P(-0.34f, -0.45f), r = hp[0];
        hp[0] = ImVec2(lerpf(r.x, up.x, act), lerpf(r.y, up.y, act));
        lit[0] = press;
        break;
    }
    case M_BASH: {   // up, then shaken side to side
        ImVec2 up = x.P(-0.34f, -0.45f), r = hp[0];
        float shake = (t > 0.45f && t < 0.75f) ? sinf((t - 0.45f) * 70.0f) * 0.10f * x.S : 0.0f;
        hp[0] = ImVec2(lerpf(r.x, up.x, act) + shake, lerpf(r.y, up.y, act));
        lit[0] = (t > 0.45f && t < 0.75f) ? 1.0f : 0.0f;
        break;
    }
    case M_SPIN: {   // both hands swing round
        for (int s = 0; s < 2; s++) {
            float ang = (s ? 0 : 3.14159f) + mp * 6.28318f;
            hp[s] = x.P(cosf(ang) * 0.95f, -0.25f + sinf(ang) * 0.22f);
            lit[s] = (mp > 0.02f && mp < 0.98f) ? 1.0f : 0;
        }
        break;
    }
    default: break;
    }
    if (ntr > 1) for (int i = 1; i < ntr; i++) dl->AddLine(trail[i - 1], trail[i], fade(C(90, 200, 255), 0.85f), fmaxf(2.0f, x.S * 0.06f));
    if (c.motion == M_STAB && act > 0) dl->AddLine(x.P(0.30f, -0.30f), x.P(0.30f, -0.95f), fade(C(90, 200, 255), 0.7f * act), fmaxf(2.0f, x.S * 0.06f));
    for (int s = 0; s < 2; s++) hand_dot(dl, hp[s], 0.085f * x.S * hs[s], lit[s]);
    // the controllers
    Hl hl[2];
    for (int i = 0; i < c.np; i++) {
        const Press &p = c.p[i];
        Hl &h = hl[p.side];
        float on = p.hold ? (press > 0 ? 1.0f : 0.0f) : (t > 0.40f && t < 0.52f ? 1.0f : 0.0f);
        h.on[p.b] = on;
        if (p.hold && t > 0.38f) h.prog[p.b] = fminf(1.0f, (t - 0.38f) / 0.34f);
        if (p.hold && t >= 0.72f) h.prog[p.b] = 0;
        if (!p.hold && on > 0) h.ring[p.b] = (t - 0.40f) / 0.12f;
        if (p.b == BT_STICK) {
            float k = sinf(t * 6.28318f * 2.0f);   // pushed to and fro
            h.sx = p.sx * k, h.sy = p.sy ? p.sy * (0.5f + 0.5f * k) : 0;
            h.on[p.b] = 0.0f;
            if (p.sy == 0) h.on[p.b] = 0.35f;
        }
    }
    float u = fminf(w * 0.24f, h * 0.50f) * 1.0f;
    ImVec2 cL(a.x + fw + (w - fw) * 0.28f, a.y + h * 0.40f), cR(a.x + fw + (w - fw) * 0.72f, a.y + h * 0.40f);
    // a motion moves the controller's picture a little with the hand
    if (c.motion) {
        cR.x += (hp[1].x - x.P(restx[1], resty).x) * 0.25f, cR.y += (hp[1].y - x.P(restx[1], resty).y) * 0.25f;
        cL.x += (hp[0].x - x.P(restx[0], resty).x) * 0.25f, cL.y += (hp[0].y - x.P(restx[0], resty).y) * 0.25f;
    }
    draw_ctl(dl, cL, u, true, hl[0]);
    draw_ctl(dl, cR, u, false, hl[1]);
    ImFont *f = ImGui::GetFont();
    float fs = fmaxf(10.0f, h * 0.075f);
    dl->AddText(f, fs, ImVec2(cL.x - fs * 0.6f, cL.y + u * 1.02f), C(150, 170, 176), "L");
    dl->AddText(f, fs, ImVec2(cR.x - fs * 0.3f, cR.y + u * 1.02f), C(150, 170, 176), "R");
    dl->PopClipRect();
}

}  // namespace

// The cards, in the current window: two columns (three on a wide page), each animated
extern "C" void vr_guide_cards(float scale) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    double now = ImGui::GetTime();
    float avail = ImGui::GetContentRegionAvail().x;
    int cols = avail >= 1700 * scale ? 3 : avail >= 480 * scale ? 2 : 1;
    float gap = 14 * scale, cw = (avail - gap * (cols - 1)) / cols, fig_h = cw * 0.52f, ch = fig_h + 112 * scale;
    ImVec2 start = ImGui::GetCursorScreenPos();
    for (int i = 0; i < k_ncards; i++) {
        const Card &c = k_cards[i];
        ImVec2 a(start.x + (i % cols) * (cw + gap), start.y + (i / cols) * (ch + gap)), b(a.x + cw, a.y + ch);
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
        ImGui::InvisibleButton("##card", ImVec2(cw, ch), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        bool foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
        bool hov = ImGui::IsItemHovered();
        if (ImGui::IsRectVisible(a, b)) {
            float r = 14 * scale;
            dl->AddRectFilled(a, b, hov || foc ? C(24, 48, 46) : C(18, 38, 36), r);
            dl->AddRect(a, b, foc ? GOLD : C(70, 100, 98), r, 0, foc ? 3 * scale : fmaxf(1, scale));
            float pad = 10 * scale;
            ImVec2 fa(a.x + pad, a.y + pad), fb(b.x - pad, a.y + fig_h);
            dl->AddRectFilled(fa, fb, C(12, 24, 24), 10 * scale);
            draw_card_scene(dl, fa, fb, c, now);
            float ty = a.y + fig_h + 8 * scale, tw = cw - 2 * pad - 8 * scale;
            ImFont *f = ImGui::GetFont();
            float fs = ImGui::GetFontSize();
            dl->AddText(f, fs, ImVec2(a.x + pad + 4 * scale, ty), C(240, 236, 220), c.title, NULL, tw);
            dl->AddText(f, fs * 0.8f, ImVec2(a.x + pad + 4 * scale, ty + fs * 1.25f), C(170, 186, 184), c.how, NULL, tw);
        }
        ImGui::PopID();
    }
    int rows = (k_ncards + cols - 1) / cols;
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rows * (ch + gap)));
    ImGui::Dummy(ImVec2(cw, 1));
}
