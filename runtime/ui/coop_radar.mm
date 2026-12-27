// Co-op partner marker: a small radar in the bottom-right corner (the first visible partner; there is no Zelda actor yet). Link is the triangle in the
// middle pointing up (his facing); the partner is a dot at her offset from him, rotated into his facing, at 1 radar radius = RANGE game units (at the
// rim, with an arrow, when farther). In another stage she is shown as a text line instead of a dot. The numbers come from coop_sshd_view() (a copy under
// a lock, runtime/coop/coop_sshd.c), the math from sshd/coop/sshd_radar.h. LARECOMP_COOP_RADAR=0 turns it off.
#include "../coop/coop_near.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <mutex>

#include "imgui.h"

extern "C" {
#include "../coop/coop_sshd.h"
extern "C" {
#include "../settings.h"
}
}
#include "../../sshd/coop/sshd_radar.h"
#include "../../sshd/coop/sshd_wire.h"

static bool radar_env_on() {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_COOP_RADAR");
        on = !(e && *e == '0');
    }
    return on != 0;
}

// A one-line notice that fades after 5 s ("Partner found: Clawshots"); coop_toast_push can be called from any thread (the game thread does).
static std::mutex g_toast_lock;
extern "C" char g_window_shot_request[256];   // runtime/nvn/vulkan: the next presented picture is written there
static char g_toast_text[160];   // (room for a whole sentence)
static std::chrono::steady_clock::time_point g_toast_t0;
static std::atomic<bool> g_toast_on{false};
extern "C" void coop_toast_push(const char *text) {
    if (!text || !*text) return;
    std::lock_guard<std::mutex> g(g_toast_lock);
    snprintf(g_toast_text, sizeof g_toast_text, "%s", text);
    g_toast_t0 = std::chrono::steady_clock::now();
    g_toast_on = true;
}
static void toast_draw(ImVec2 display, float scale) {
    char text[160];
    float age;
    {
        std::lock_guard<std::mutex> g(g_toast_lock);
        age = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_toast_t0).count();
        if (age > 5.0f) { g_toast_on = false; return; }
        snprintf(text, sizeof text, "%s", g_toast_text);
    }
    {   // (test) LARECOMP_COOP_TOAST_SHOT=<folder>: the window picture once per notice, a second after it came up
        static std::chrono::steady_clock::time_point taken;
        static int n;
        const char *d = getenv("LARECOMP_COOP_TOAST_SHOT");
        if (d && *d && age > 1.0f && taken != g_toast_t0) taken = g_toast_t0, snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s/toast_%02d.png", d, ++n);
    }
    float a = age > 4.0f ? 5.0f - age : 1.0f;  // fade over the last second
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *f = ImGui::GetFont();
    float fs = ImGui::GetFontSize() * 1.25f;
    ImVec2 ts = f->CalcTextSizeA(fs, 1e9f, 0.0f, text);
    if (ts.x > display.x - 32 * scale) fs *= (display.x - 32 * scale) / ts.x, ts = f->CalcTextSizeA(fs, 1e9f, 0.0f, text);   // a long notice shrinks to fit
    ImVec2 p((display.x - ts.x) * 0.5f, display.y * 0.12f);
    float pad = 10 * scale;
    dl->AddRectFilled(ImVec2(p.x - pad, p.y - pad * 0.6f), ImVec2(p.x + ts.x + pad, p.y + ts.y + pad * 0.6f), IM_COL32(10, 14, 20, (int)(190 * a)), 6 * scale);
    dl->AddText(f, fs, ImVec2(p.x + 1, p.y + 1), IM_COL32(0, 0, 0, (int)(230 * a)), text);
    dl->AddText(f, fs, p, IM_COL32(255, 232, 150, (int)(255 * a)), text);
}

// The second Link's own hearts (runtime/coop/partner_link.c, LARECOMP_COOP_AVATAR=link2): the game's HUD shows only Link 1's, so P2's are a row of small hearts at the top right
// (quarter hearts: hp / cap as the save counts them). hp < 0 hides the row.
static std::atomic<int> g_p2_hp{-1}, g_p2_cap{0}, g_p2_flash{0};
extern "C" void coop_p2_hearts_set(int hp, int cap, int flash) { g_p2_hp = hp; g_p2_cap = cap; g_p2_flash = flash; }
static void heart_shape(ImDrawList *dl, ImVec2 c, float r, ImU32 col) {
    dl->AddCircleFilled(ImVec2(c.x - r * 0.5f, c.y - r * 0.25f), r * 0.55f, col, 14);
    dl->AddCircleFilled(ImVec2(c.x + r * 0.5f, c.y - r * 0.25f), r * 0.55f, col, 14);
    dl->AddTriangleFilled(ImVec2(c.x - r * 1.02f, c.y - r * 0.05f), ImVec2(c.x + r * 1.02f, c.y - r * 0.05f), ImVec2(c.x, c.y + r * 1.05f), col);
}
static void p2_hearts_draw(ImVec2 display, float scale) {
    int hp = g_p2_hp.load(), cap = g_p2_cap.load();
    if (hp < 0 || cap <= 0) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    int n = (cap + 3) / 4;
    float r = 9 * scale, step = 22 * scale;
    float x0 = display.x - 20 * scale - step * (n > 12 ? 12 : n), y0 = 30 * scale;
    ImFont *f = ImGui::GetFont();
    dl->AddText(f, ImGui::GetFontSize() * 0.9f, ImVec2(x0 - 34 * scale, y0 - 9 * scale), IM_COL32(255, 245, 220, 240), "P2");
    for (int i = 0; i < n; i++) {
        float x = x0 + (i % 12) * step + r, y = y0 + (i / 12) * step;
        int q = hp - i * 4; if (q < 0) q = 0; if (q > 4) q = 4;
        heart_shape(dl, ImVec2(x, y), r + 1.5f * scale, IM_COL32(0, 0, 0, 200));
        heart_shape(dl, ImVec2(x, y), r, IM_COL32(70, 20, 25, 230));
        if (q) heart_shape(dl, ImVec2(x, y), r * (0.35f + 0.65f * q / 4.0f), g_p2_flash.load() ? IM_COL32(255, 255, 255, 255) : IM_COL32(230, 40, 50, 255));
    }
}

// A scene being joined (runtime/coop/coop_scenes.c): the picture is dimmed while the text runs by.
static std::atomic<bool> g_scene_dim{false};
extern "C" void coop_scene_dim(bool on) { g_scene_dim = on; }
static void scene_dim_draw(ImVec2 display, float scale) {
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 150));
    const char *t = "Joining your partner's scene";
    ImFont *f = ImGui::GetFont();
    float fs = ImGui::GetFontSize() * 1.25f;
    ImVec2 ts = f->CalcTextSizeA(fs, 1e9f, 0.0f, t);
    dl->AddText(f, fs, ImVec2((display.x - ts.x) * 0.5f, display.y * 0.22f), IM_COL32(255, 232, 150, 255), t);
    (void)scale;
}

extern "C" bool coop_radar_wanted(void) {
    {   // test aid: LARECOMP_COOP_TOAST_TEST=<text> pushes that notice every 10 s (the notices' place in the streamed and headset pictures)
        static const char *test = getenv("LARECOMP_COOP_TOAST_TEST");
        static auto next = std::chrono::steady_clock::now();
        if (test && std::chrono::steady_clock::now() >= next) next = std::chrono::steady_clock::now() + std::chrono::seconds(10), coop_toast_push(test);
    }
    CoopSshdView v;
    return g_scene_dim.load() || g_toast_on.load() || g_p2_hp.load() >= 0 || (radar_env_on() && coop_sshd_view(&v));
}

extern "C" uint64_t coop_pose_now_ms(void);
extern "C" bool xr_view_stereo(void);   // runtime/xr/xr_view.c
extern "C" void coop_radar_draw(ImVec2 display, ImFont *font, float scale) {
    CoopSshdView v;
    if (g_scene_dim.load()) scene_dim_draw(display, scale);
    if (g_toast_on.load()) toast_draw(display, scale);
    p2_hearts_draw(display, scale);
    if (!coop_sshd_view(&v)) return;
    if (g_settings.coop_hud_partner && v.partner_up) {  // the partner's name and hearts, top right (settings: Multiplayer > Partner on the HUD)
        char who_line[96];
        char nm_buf[32];
        const char *nm = coop_sshd_partner_label(&v, nm_buf, sizeof nm_buf);
        if (v.partner_max_health) snprintf(who_line, sizeof who_line, "%s   %.2g / %.2g hearts", nm, v.partner_health / 4.0, v.partner_max_health / 4.0);
        else snprintf(who_line, sizeof who_line, "%s", nm);
        ImDrawList *fl = ImGui::GetForegroundDrawList();
        ImFont *ff = font ? font : ImGui::GetFont();
        float fsz = ImGui::GetFontSize() * (font ? 0.6f : 1.0f);
        ImVec2 tsz = ff->CalcTextSizeA(fsz, 1e9f, 0, who_line);
        ImVec2 tp(display.x - tsz.x - 24 * scale, 18 * scale);
        fl->AddRectFilled(ImVec2(tp.x - 10 * scale, tp.y - 4 * scale), ImVec2(tp.x + tsz.x + 10 * scale, tp.y + tsz.y + 4 * scale),
                          IM_COL32(10, 14, 20, 140), 8 * scale);
        fl->AddText(ff, fsz, ImVec2(tp.x + 1, tp.y + 1), IM_COL32(0, 0, 0, 220), who_line);
        fl->AddText(ff, fsz, tp, IM_COL32(255, 230, 150, 245), who_line);
    }
    if (!radar_env_on()) return;
    const float RANGE = 1500.0f;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const float rk = g_settings.coop_radar_size > 0 ? g_settings.coop_radar_size / 100.0f : xr_view_stereo() ? 0.35f : 1.0f;   // (Multiplayer > Radar size)
    const float R = fmaxf(70 * scale * rk, 8 * scale);
    // bottom right, above the free-cam eye; the left corner is the rupee / help HUD. VR: a little further down and right (it covered
    // things); LARECOMP_COOP_RADAR_DX / _DY = fractions of the display to move it (+ = right / down)
    static float rdx = -9, rdy = -9;
    static bool rd_env[2];
    if (rdx == -9) {
        const char *ex = getenv("LARECOMP_COOP_RADAR_DX"), *ey = getenv("LARECOMP_COOP_RADAR_DY");
        rdx = ex ? (float)atof(ex) : -1, rdy = ey ? (float)atof(ey) : -1;
        rd_env[0] = ex != NULL, rd_env[1] = ey != NULL;
    }
    if (!rd_env[0]) rdx = g_settings.vr_radar_dx;   // (VR menu: Radar offset, live; the env var wins)
    if (!rd_env[1]) rdy = g_settings.vr_radar_dy;
    const float odx = rdx > -1 ? rdx : xr_view_stereo() ? 0.03f : 0.0f, ody = rdy > -1 ? rdy : xr_view_stereo() ? 0.05f : 0.0f;
    // The offsets may not push the circle (or the text under it) out of the picture: on the headset the picture is the comfort box, and what hangs out of it is cut off.
    const float margin = 8 * scale;
    ImFont *f = font ? font : ImGui::GetFont();
    const float fs = ImGui::GetFontSize() * (font ? 0.6f : 1.0f);
    const ImVec2 c(fminf(display.x - 18 * scale - R + odx * display.x, display.x - margin - R),
                   fminf(display.y - 70 * scale - R - 22 * scale + ody * display.y, display.y - margin - fs - 4 * scale - R));
    const bool stale = !v.have_partner || v.partner_age_s > 3.0f;
    char who_buf[32];
    const char *who = coop_sshd_partner_label(&v, who_buf, sizeof who_buf);
    dl->AddCircleFilled(c, R, IM_COL32(10, 14, 20, 140), 48);
    dl->AddCircle(c, R, IM_COL32(240, 235, 220, 150), 48, 1.5f * scale);
    dl->AddCircle(c, R * 0.5f, IM_COL32(240, 235, 220, 45), 32, 1.0f * scale);
    dl->AddLine(ImVec2(c.x, c.y - R), ImVec2(c.x, c.y + R), IM_COL32(240, 235, 220, 40), 1.0f * scale);
    dl->AddLine(ImVec2(c.x - R, c.y), ImVec2(c.x + R, c.y), IM_COL32(240, 235, 220, 40), 1.0f * scale);
    const float ak = fmaxf(rk, 0.4f);   // (the arrow, dots, ticks and lines scale with the circle)
    const float t = 7 * scale * ak;  // me: a triangle, nose up
    dl->AddTriangleFilled(ImVec2(c.x, c.y - t), ImVec2(c.x - t * 0.7f, c.y + t * 0.8f), ImVec2(c.x + t * 0.7f, c.y + t * 0.8f), IM_COL32(120, 220, 120, 255));

    char line[96];
    if (!v.have_partner) {
        snprintf(line, sizeof line, "partner: waiting");
    } else if (!v.have_self) {
        snprintf(line, sizeof line, "%s: no position of mine", who);
    } else if (!v.same_stage) {
        snprintf(line, sizeof line, "%s is in %.8s (you: %.8s)", who, v.partner_stage[0] ? v.partner_stage : "?", v.self_stage[0] ? v.self_stage : "?");
    } else {
        float right, fwd, dist;
        sshd_radar_rel(v.self_pos, v.self_yaw, v.partner_pos, &right, &fwd, &dist);
        float k = R / RANGE, px = right * k, py = -fwd * k;  // (screen y grows downward)
        float len = sqrtf(px * px + py * py), edge = R - 6 * scale * ak;
        bool clipped = len > edge;
        if (clipped) px *= edge / len, py *= edge / len;
        ImVec2 p(c.x + px, c.y + py);
        ImU32 col = stale ? IM_COL32(150, 150, 150, 200) : IM_COL32(255, 200, 70, 255);
        dl->AddCircleFilled(p, (clipped ? 4.0f : 6.0f) * scale * ak, col, 16);
        dl->AddCircle(p, (clipped ? 4.0f : 6.0f) * scale * ak, IM_COL32(0, 0, 0, 200), 16, 1.5f * scale);
        // a short tick showing which way she faces, relative to my facing
        float rel = v.partner_yaw - v.self_yaw, hx = -sinf(rel) , hy = -cosf(rel);  // (rel 0 = same way as me = up on the radar; positive yaw = turning left)
        dl->AddLine(p, ImVec2(p.x + hx * 10 * scale * ak, p.y + hy * 10 * scale * ak), col, 2.0f * scale * ak);
        static int dir = -1;
        dir = sshd_radar_dir(right, fwd, dir);
        snprintf(line, sizeof line, "%s  %.1f m %s%s", who, dist / 100.0f, sshd_radar_word(dir), stale ? " (stale)" : "");
    }
    if (coop_near_hidden(coop_pose_now_ms())) return;   // the partner is not drawn (too close): no name / distance either
    const float tw = f->CalcTextSizeA(fs, 1e9f, 0.0f, line).x;   // right-aligned under the circle, kept inside the picture on both sides
    ImVec2 tp(fmaxf(fminf(c.x + R - tw, display.x - margin - tw), margin), c.y + R + 4 * scale);
    dl->AddText(f, fs, ImVec2(tp.x + 1, tp.y + 1), IM_COL32(0, 0, 0, 220), line);
    dl->AddText(f, fs, tp, IM_COL32(255, 245, 220, 240), line);
}
