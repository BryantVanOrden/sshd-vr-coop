#include <time.h>
// The held-item rule of first person (runtime/xr/xr_body.c held_any), with synthetic matrices and no game data:
//   1. a rigid model fixed to his moving game hand (a tool's grip, 1020 vertices) is accepted by the general rule (12 presents with the same offset while the hand moves
//      against his chest), whichever way his body is turned, and is then drawn through the controller's hand x its offset from the game hand of that present;
//   0. NEVER INVISIBLE: held_any never answers "do not draw" (2) for the colour draw of a model, accepted, refused, never near the hand, or put away;
//   2. a model of the world that happens to have the same vertex count, far from the hand, is left alone (not moved, not hidden);
//   3. put away (out of the hand's reach) it is left to the other rules (the game's place), not hidden;
//   4. a model 65 units from the hanging hand (the sword on his back) is never "held", however long its offset stays the same and however he moves.
// Not covered here: skinned items (the Bow, the Bellows, the Clawshots: their bone test reads guest memory ranges) and the draw order hand-after-item.
#include "xr/xr_hand_latch.h"
char g_window_shot_request[256];   // (the window picture hook, hookshot.c)
#include "../../runtime/xr/xr_body.c"

static uint64_t g_now = 100;
static float g_ctl[2][12];
static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int coop_pose_link_kind(uint32_t vertices, bool rigid) { (void)vertices, (void)rigid; return -1; }
uint64_t renderer_present_count(void) { return g_now; }
bool sshd_shield_raised(void) { return false; }
bool sshd_spinning(void) { return false; }
bool sshd_sword_blade(float d[3]) { (void)d; return false; }
static int g_sword_drawn;
int sshd_sword_drawn(void) { return g_sword_drawn; }
void xr_fx_sword(const float A[12]) { (void)A; }   // (xr_fx.c: the sword's light, not under test here)
bool xr_arms_draw(uint64_t *slots, const XrBodyDraw *d) { (void)slots, (void)d; return false; }
static float g_fore[12]; static bool g_fore_on;   // (his forearm -> ours, as xr_arms.c gives it for the last present with a forearm shown)
bool xr_arms_forearm_delta(int side, uint64_t nowp, float D[12]) { (void)nowp; if (!g_fore_on || side != 1) return false; memcpy(D, g_fore, 48); return true; }
bool xr_fp_dir_to_view(const float w[3], float v[3]) { memcpy(v, w, 12); return true; }
bool xr_fp_hand_ray(int side, float o[3], float d[3]) { (void)side, (void)o, (void)d; return false; }   // (no ray: items keep the game's angle here; the turn has its own test, test_item_axis)
bool xr_fp_to_view(const float W[12], float MV[12]) { memcpy(MV, W, 48); return true; }
bool xr_aim_now(float s[3], float p[3], bool *h) { (void)s, (void)p, (void)h; return false; }
bool xr_eye_mirror_point(const float t[3], float p[3]) { (void)t, (void)p; return false; }
float xr_fp_eye_dy(void) { return 150.0f; }
bool xr_fp_hand_view(int side, float MV[12]) { memcpy(MV, g_ctl[side], 48); return true; }
bool xr_fp_hands_follow(void) { return true; }
void xr_fp_head_seen(float dy) { (void)dy; }
void xr_fp_head_view(const float t[3], const float lp[3]) { (void)t, (void)lp; }
bool xr_fp_hide_arms(void) { return true; }
bool xr_fp_blend_gap(void) { return false; }
static uint32_t g_action;
char g_window_shot_request[256];
static bool g_claw_t; static float g_claw_v[3]; bool xr_fp_claw_view(float v[3]) { if (g_claw_t) memcpy(v, g_claw_v, 12); return g_claw_t; }
uint64_t plat_now_ns(void) { static uint64_t t; return t += 1000; }
static bool g_carry_held_t; bool xr_carry_held(void) { return g_carry_held_t; }
uint32_t xr_fp_action(void) { return g_action; }
void xr_view_stage(char out[9]) { memset(out, 0, 9); }
bool xr_fp_hide_head(void) { return true; }
float xr_fp_blend(void) { return 1.0f; }
bool xr_fp_running(void) { return false; }
void xr_fp_set_hand_mesh(int side, const float f[3], const float t[3], const float p[3]) { (void)side, (void)f, (void)t, (void)p; }
static bool g_first_person = true;
bool xr_view_first_person(void) { return g_first_person; }
bool xr_view_player(float pos[3], float *yaw) { pos[0] = pos[1] = pos[2] = 0, *yaw = 0; return true; }
bool zskin_patched(void) { return false; }

static void rot_y(float m[12], float deg, float x, float y, float z) {   // a 3x4: turned about y, placed at x y z
    float a = deg * 0.01745329f, c = cosf(a), s = sinf(a);
    float r[12] = {c, 0, s, x, 0, 1, 0, y, -s, 0, c, z};
    memcpy(m, r, sizeof r);
}
static float g_buf[4][216] __attribute__((aligned(16)));   // constant buffers: a perspective projection (16 floats), then the model-view (12)
static void draw_init(XrBodyDraw *d, uint64_t slots[18], int b, uint64_t vb, uint32_t count, const float M[12]) {
    memset(d, 0, sizeof *d), memset(slots, 0, 18 * sizeof slots[0]);
    memset(g_buf[b], 0, sizeof g_buf[b]);
    g_buf[b][0] = 1.2f, g_buf[b][5] = 1.6f, g_buf[b][10] = 1e-5f, g_buf[b][11] = 1.0f, g_buf[b][14] = -1.0f;
    memcpy(g_buf[b] + 16, M, 48);
    d->n = 4, d->a[0].fmt = 0x22, d->a[0].base = vb, d->a[0].stride = 36, d->count = count;
    slots[0] = (uint64_t)(uintptr_t)g_buf[b], slots[1] = 864;
}
static void hand_set(int side, const float H[12]) { memcpy(g_hgame[side], H, 48), g_hgame_frame[side] = g_now; }

int main(void) {
    static const float body[] = {0, 60, -70, 135};   // his body turned by these angles (the game's hand and the item turn with it)
    const float grip[12] = {1, 0, 0, 9.7f, 0, 1, 0, 2.1f, 0, 0, 1, -3.0f};   // the grip's offset from the game hand (measured: 9.7 2.1 -3.0)
    for (int t = 0; t < 4; t++) {
        memset(g_hi, 0, sizeof g_hi), memset(g_hi_A_frame, 0, sizeof g_hi_A_frame);
        float H[12], Hl[12], M[12], want[12];
        for (int p = 0; p < 60; p++, g_now++) {
            rot_y(H, body[t] + (float)p, 40 + (float)p * 0.5f, -30, -60);   // (the game hand keeps moving and turning: no steady streak is needed)
            rot_y(Hl, body[t], -40, -30, -60);
            rot_y(g_ctl[1], 10, 20, -25, -40), rot_y(g_ctl[0], 0, -20, -25, -40);
            g_chest[0] = 0, g_chest[1] = -20, g_chest[2] = -30, g_chest_frame = g_now;   // (his chest bone stays put in the view while the hand moves: the movement proof)
            hand_set(1, H), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            a34_mul(H, grip, M), a34_mul(g_ctl[1], grip, want);
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, 0, 0x3459db000ull, 1020, M);
            int r = held_any(slots, &d, 1920);
            const float *got = (const float *)(uintptr_t)slots[0] + 16;
            float err = 0;
            for (int i = 0; i < 12; i++) err = fmaxf(err, fabsf(got[i] - want[i]));
            CHECK(r != 2, "body %g, present %d: the grip was hidden (never invisible)", (double)body[t], p);
            if (p >= 14) {
                CHECK(r == 1, "body %g, present %d: the grip fixed to the moving hand was not placed (held_any returned %d)", (double)body[t], p, r);
                CHECK(err < 0.01f, "body %g, present %d: placed %.3f off the controller's hand x the grip offset", (double)body[t], p, (double)err);
            }
            xr_body_after_draw();
            // a world model with the same vertex count, 2700 units away: untouched
            float far[12]; rot_y(far, 30, 900, 10, -2600);
            draw_init(&d, slots, 1, 0x345eca000ull, 1020, far);
            uint64_t s0 = slots[0];
            r = held_any(slots, &d, 1920);
            CHECK(r == 0 && slots[0] == s0, "body %g, present %d: a far world model with the same vertex count was touched (returned %d)", (double)body[t], p, r);
            xr_body_after_draw();
            // the sword on his back: 65 units from the hand, the same offset in every present while everything moves
            float back[12], off[12] = {1, 0, 0, -57, 0, 1, 0, 14, 0, 0, 1, 27};
            a34_mul(Hl, off, back);
            draw_init(&d, slots, 2, 0x345978000ull, 1932, back);
            s0 = slots[0];
            r = held_any(slots, &d, 1920);
            CHECK(r == 0 && slots[0] == s0, "body %g, present %d: the model on his back (65 units from the hand) was taken for held (returned %d)", (double)body[t], p, r);
            xr_body_after_draw();
        }
        // put away: 300 units from the hand, still near him: not drawn
        float away[12], off2[12] = {1, 0, 0, 0, 0, 1, 0, 160, 0, 0, 1, 60};
        hand_set(1, H), xr_body_hi_hand(1, g_now);
        a34_mul(H, off2, away);
        XrBodyDraw d; uint64_t slots[18];
        draw_init(&d, slots, 0, 0x3459db000ull, 1020, away);
        int r = held_any(slots, &d, 1920);
        CHECK(r != 2, "body %g: the grip put away (170 units from the hand) was hidden: it must be left to the other rules (returned %d)", (double)body[t], r);
        xr_body_after_draw();
        g_now += 10;
    }
    // The Beetle (768 vertices, rigid, strapped 9 units up his right forearm): in reach of the right game hand it is placed from the first present, with the FOREARM's transform
    // while a forearm is shown, with the hand's otherwise; launched (far from the hand) it is left alone.
    for (int t = 0; t < 2; t++) {
        memset(g_hi, 0, sizeof g_hi), memset(g_hi_A_frame, 0, sizeof g_hi_A_frame);
        g_fore_on = t == 0;
        rot_y(g_fore, 25, 12, -8, 5);
        float H[12], Hl[12], M[12], want[12], A[12], hi[12];
        const float strap[12] = {1, 0, 0, -9.0f, 0, 1, 0, -0.7f, 0, 0, 1, -0.3f};
        for (int p = 0; p < 20; p++, g_now++) {
            rot_y(H, 30 + (float)p * 2, 30, -35, -45), rot_y(Hl, 0, -40, -30, -60);
            rot_y(g_ctl[1], 10, 20, -25, -40), rot_y(g_ctl[0], 0, -20, -25, -40);
            hand_set(1, H), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            a34_mul(H, strap, M);
            if (g_fore_on) a34_mul(g_fore, M, want);
            else a34_inv(H, hi), a34_mul(g_ctl[1], hi, A), a34_mul(A, M, want);
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, 0, 0x34565d000ull, 768, M);
            int r = held_any(slots, &d, 1920);
            const float *got = (const float *)(uintptr_t)slots[0] + 16;
            float err = 0;
            for (int i = 0; i < 12; i++) err = fmaxf(err, fabsf(got[i] - want[i]));
            CHECK(r == 1, "Beetle, %s, present %d: on his arm and not placed (held_any returned %d)", g_fore_on ? "forearm shown" : "no forearm", p, r);
            CHECK(err < 0.01f, "Beetle, %s, present %d: placed %.3f off the %s's transform", g_fore_on ? "forearm shown" : "no forearm", p, (double)err, g_fore_on ? "forearm" : "hand");
            xr_body_after_draw();
        }
        float fly[12]; rot_y(fly, 0, 100, 40, -900);
        hand_set(1, H), xr_body_hi_hand(1, g_now);
        XrBodyDraw d; uint64_t slots[18];
        draw_init(&d, slots, 0, 0x34565d000ull, 768, fly);
        uint64_t s0 = slots[0];
        int r = held_any(slots, &d, 1920);
        CHECK(r == 0 && slots[0] == s0, "Beetle in flight (900 units off): touched (returned %d)", r);
        xr_body_after_draw();
        g_now += 10;
    }
    g_fore_on = false;
    // The sword's other buffers. A piece that is rigid to the blade FOLLOWS in every present of a fast slash, wherever its own origin lies (at the hilt, 20 or 60 units up the
    // blade), with the blade's block of this present or of the last one (drawn before it): never gone while the sword is drawn. The scabbard, which stays on his back while
    // the sword moves, is hidden with his body after at most 3 presents and stays hidden until the sword is put away.
    for (int order = 0; order < 2; order++) for (int off = 0; off < 3; off++) {
        memset(g_hi, 0, sizeof g_hi);
        static const float up[3] = {0.0f, 20.0f, 60.0f};
        float H[12], B[12], piece[12], scab[12], A[12], want[12];
        const float grip2[12] = {1, 0, 0, 9.7f, 0, 1, 0, 3.1f, 0, 0, 1, -3.0f}, along[12] = {1, 0, 0, 0, 0, 1, 0, up[off], 0, 0, 1, 0};
        uint64_t vbp = 0x345911000ull + (uint64_t)off * 0x1000 + (uint64_t)order * 0x8000, vbs = 0x345915000ull + (uint64_t)off * 0x1000 + (uint64_t)order * 0x8000;
        rot_y(A, 20, 5, -3, 8);
        int scab_followed = 0;
        for (int p = 0; p < 40; p++, g_now++) {
            rot_y(H, 10 + (float)p * 40, 30 + 40.0f * sinf((float)p * 0.9f), -35 + 20.0f * cosf((float)p * 0.7f), -45);   // (slashes: 40 degrees and up to 35 units a present, to and fro)
            hand_set(1, H);
            a34_mul(H, grip2, B);
            a34_mul(B, along, piece);
            rot_y(scab, 0, -30, -35, -95);   // (on his back: it does not move with the hand)
            XrBodyDraw d; uint64_t slots[18];
            g_held_vb[0] = 0x34591c000ull, g_held_placed_frame[0] = g_now, memcpy(g_held_A[0], A, 48), g_held_A_frame[0] = g_now;
            if (order == 0) memcpy(g_held[0].blk, B, 48), g_held[0].blk_frame = g_now;   // (the blade's block of this present; order 1: still last present's when the piece is drawn)
            draw_init(&d, slots, 0, vbp, 168, piece);
            int r = held_any(slots, &d, 1920);
            a34_mul(A, piece, want);
            const float *got = (const float *)(uintptr_t)slots[0] + 16;
            float err = 0;
            for (int i = 0; i < 12; i++) err = fmaxf(err, fabsf(got[i] - want[i]));
            if (order == 0 || p > 0) CHECK(r == 1 && err < 0.01f, "slash, piece %g up the blade, %s, present %d: the piece is not drawn with the blade (returned %d, %.3f off)", (double)up[off], order ? "drawn before the blade" : "after it", p, r, (double)err);
            CHECK(r != 2, "slash, piece %g up the blade, present %d: a piece of the drawn sword was HIDDEN", (double)up[off], p);
            xr_body_after_draw();
            if (order == 1) memcpy(g_held[0].blk, B, 48), g_held[0].blk_frame = g_now;
        }
        (void)scab_followed, (void)scab, (void)vbs;   // (the scabbard: in the real sequence below)
        // put away: the pieces are on his body
        g_now += 10;
        memcpy(g_held[0].blk, B, 48), g_held[0].blk_frame = g_now;
        XrBodyDraw d; uint64_t slots[18];
        draw_init(&d, slots, 0, vbp, 168, piece);
        int r = held_any(slots, &d, 1920);
        CHECK(r == 2, "sheathed: a piece of the sword is not hidden with his body (returned %d)", r);
        xr_body_after_draw();
        g_held_vb[0] = 0;
    }
    // The real sequence through the draw filter: the hilt (the count table's 1056 piece) and a blade buffer, the blade drawn BEFORE the hilt in the present or after it, while
    // the game's own sword turns 90 degrees and moves up to 100 units from one present to the next (a slash; "charged" = with a pause held up first) and the controller moves
    // too. The blade AS DRAWN must sit at its one place on the hilt AS DRAWN: at most the first 5 presents after the sword appears may be off (the place is being learned).
    // ... for every model of the count table: the Goddess Sword (1056), the practice sword (630), the 42-index sword piece and the shield (2352, left hand). The buffers
    // beside the table's piece are whatever the game draws from that model's memory: one that is rigid to it (blade, guard, boss) and one that stays on his body (scabbard,
    // sling). Which real buffer is which is measured for the Goddess Sword only (168 = blade, 1140 = scabbard); the rule does not depend on it.
    static const struct { uint32_t count; int k; const char *name; } MODEL[] = {{1056, 0, "Goddess Sword"}, {630, 0, "practice sword"}, {42, 0, "sword piece of 42"}, {2352, 1, "shield"}};
    // `dropped`: in two presents of the slash the game's hilt draw does not come, so the blade is paired with another present's hilt: one odd sample in the RIGHT pairing. It gave
    // the verdict "on his body" and then the blade was not drawn again until the sword was put away (seen: hilt in the fist, no blade).
    for (int m = 0; m < 4; m++) for (int order = 0; order < 2; order++) for (int charged = 0; charged < 2; charged++) for (int dropped = 0; dropped < 2; dropped++) {
        const int k = MODEL[m].k, hs = k ? 0 : 1;
        g_sword_drawn = 1;
        memset(g_hi, 0, sizeof g_hi), memset(g_swp, 0, sizeof g_swp), memset(g_held, 0, sizeof g_held), g_held_vb[0] = g_held_vb[1] = 0, g_held_placed_frame[0] = g_held_placed_frame[1] = 0;
        float Lreal[12], H[12], hilt[12], blade[12], hn[12], bn[12], hi[12], Ld[12];
        const float grip4[12] = {1, 0, 0, 9.7f, 0, 1, 0, 3.1f, 0, 0, 1, -3.0f};
        rot_y(Lreal, 15, 0.5f, 22.0f, 3.0f);
        uint64_t vbh = 0x34591c000ull + (uint64_t)(m * 8 + order * 4 + charged * 2 + dropped) * 0x100000, vbb = vbh - 0xb000;
        int off_first = 0, off_late = 0, scab_moved = 0; float worst = 0;
        for (int p = 0; p < 80; p++, g_now++) {
            float ph = charged && p > 20 && p < 40 ? 20.0f : (float)p;   // (charged: held still for 20 presents, then the slash)
            rot_y(H, 10 + ph * 90, 50.0f * sinf(ph * 1.3f), -30 + 40.0f * cosf(ph * 0.9f), -70 + 30.0f * sinf(ph * 0.7f));
            rot_y(g_ctl[hs], 10 + (float)p * 7, 20 + 5.0f * sinf((float)p), -25, -40 + (float)(p % 9));
            hand_set(hs, H), xr_body_hi_hand(hs, g_now);
            a34_mul(H, grip4, hilt), a34_mul(hilt, Lreal, blade);
            bool hok = false, bok = false;
            const bool no_hilt = dropped && (p == 50 || p == 62);
            for (int st = 0; st < 2; st++) {
                bool is_hilt = (st == 0) == (order == 1);   // order 0: blade first, then the hilt; order 1: the hilt first
                if (is_hilt && no_hilt) continue;
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, is_hilt ? 0 : 1, is_hilt ? vbh : vbb, is_hilt ? MODEL[m].count : 168, is_hilt ? hilt : blade);
                uint64_t s0 = slots[0];
                bool hid = xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
                CHECK(!hid, "%s, slash (%s, %s), present %d: the %s was hidden", MODEL[m].name, order ? "hilt first" : "blade first", charged ? "charged" : "plain", p, is_hilt ? "hilt" : "blade");
                if (slots[0] != s0) { memcpy(is_hilt ? hn : bn, (const float *)(uintptr_t)slots[0] + 16, 48); if (is_hilt) hok = true; else bok = true; }
                xr_body_after_draw();
            }
            {   // the scabbard: a buffer of the same model that stays on his back while the sword moves
                float scab[12]; rot_y(scab, 0, -30, -35, -95);
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, 2, vbh - 0x6000, 1140, scab);
                uint64_t s0 = slots[0];
                bool hid = xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
                if (!hid && slots[0] != s0) scab_moved++;
                if (p >= 12 && !(charged && p < 48)) CHECK(hid, "%s, slash (%s, %s), present %d: the scabbard on his back is not hidden with his body", MODEL[m].name, order ? "hilt first" : "blade first", charged ? "charged" : "plain", p);
                xr_body_after_draw();
            }
            if (p < 2 || no_hilt) continue;   // (the first presents: the hand's offset is being measured)
            CHECK(hok, "%s, slash, present %d: the table's piece was not placed at the controller", MODEL[m].name, p);
            if (!hok || !bok || !a34_inv(hn, hi)) { if (p >= 6) off_late++; continue; }
            a34_mul(hi, bn, Ld);
            float e = 0;
            for (int i = 0; i < 12; i++) e = fmaxf(e, fabsf(Ld[i] - Lreal[i]) * ((i & 3) == 3 ? 1.0f : 20.0f));
            if (e > 0.5f) { if (p < 7) off_first++; else { off_late++; worst = fmaxf(worst, e); } }
        }
        CHECK(off_late == 0, "%s, slash (%s, %s): the blade as drawn was off its place on the hilt in %d presents after the first 5 (worst %.1f units)", MODEL[m].name, order ? "hilt first" : "blade first", charged ? "charged" : "plain", off_late, (double)worst);
        CHECK(scab_moved <= 10, "%s, slash (%s, %s): the scabbard was carried with the hand in %d presents (at most 10, right after the draw)", MODEL[m].name, order ? "hilt first" : "blade first", charged ? "charged" : "plain", scab_moved);
        CHECK(off_first <= 5, "%s, slash (%s, %s): off in %d of the first presents", MODEL[m].name, order ? "hilt first" : "blade first", charged ? "charged" : "plain", off_first);
    }
    g_sword_drawn = 0, g_held_vb[1] = 0;
    g_held_vb[0] = 0, memset(g_swp, 0, sizeof g_swp);
    // The player who is Zelda: the co-op skin takes her own Link's skinned draws, so the hand rule never learned his model memory from them and placed no hand at all: her sword,
    // shield and items stayed at the game's place. What exec.c hands over instead (xr_body_note_skipped) must be enough for her hand to be told and placed.
    {
        memset(g_own, 0, sizeof g_own);
        g_sword_drawn = 0;
        static float pal[12] __attribute__((aligned(16)));
        rot_y(pal, 0, 5, -40, -20);   // bone 0 of his body, near the eye
        const uint64_t body_vb = 0x3417a4000ull;
        float Hm[12]; rot_y(Hm, 0, 20, -30, -40);
        rot_y(g_ctl[1], 10, 20, -25, -40), rot_y(g_ctl[0], 0, -20, -25, -40);
        for (int learned = 0; learned < 2; learned++) {
            g_now += 1000;
            if (learned) {
                XrBodyDraw b; uint64_t bs[18] = {0};
                memset(&b, 0, sizeof b);
                b.n = 4, b.a[0].fmt = 0x0b, b.a[0].base = body_vb, b.count = 2172;
                bs[6] = (uint64_t)(uintptr_t)pal, bs[7] = 48;
                xr_body_note_skipped(bs, &b, 1920);
            }
            // both hands in a few presents: the two buffers tell each other's side
            float Ho[12]; rot_y(Ho, 0, -20, -30, -40);
            bool moved = false, hid = false;
            for (int p = 0; p < 4; p++, g_now++) for (int h = 0; h < 2; h++) {
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, 2 + h, body_vb + 0x20000 + (uint64_t)h * 0x1000, h ? 744 : 750, h ? Ho : Hm);
                uint64_t s0 = slots[0];
                bool hd = xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
                if (p == 3) moved |= slots[0] != s0, hid |= hd;
                xr_body_after_draw();
            }
            if (learned) CHECK(moved && !hid, "local Zelda: her hand draws were not put at the controllers (hidden %d, moved %d)", hid, moved);
            else CHECK(!moved, "local Zelda: a hand draw was placed although nothing of his model was ever seen");
        }
    }
    // What he carries over his head (action 0x43): a bomb (radius 30) hangs under the right fist, smaller, a pot (radius 60) sits between both hands; neither reaches up to the eyes;
    // when the action ends (put down or thrown) the draw is left alone.
    for (int big = 0; big < 2; big++) {
        memset(g_hi, 0, sizeof g_hi), memset(&g_carry, 0, sizeof g_carry);
        static float verts[2][96][9];
        const float rad = big ? 60.0f : 30.0f, cen[3] = {1.0f, 3.0f, -2.0f};
        for (int v = 0; v < 96; v++) { float a = (float)v * 0.7f, b = (float)v * 0.31f; verts[big][v][0] = cen[0] + rad * cosf(a) * cosf(b), verts[big][v][1] = cen[1] + rad * sinf(b), verts[big][v][2] = cen[2] + rad * sinf(a) * cosf(b); }
        float Hr[12], Hl[12], M[12];
        for (int p = 0; p < 40; p++, g_now++) {
            g_action = p < 20 ? 0x43 : 0;
            rot_y(Hr, 0, 25, -20, -40), rot_y(Hl, 0, -25, -20, -40);
            rot_y(g_ctl[1], 10, 20, -30 + (float)(p % 5), -40), rot_y(g_ctl[0], -10, -20, -30, -40);
            hand_set(1, Hr), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            g_chest[0] = 0, g_chest[1] = -45, g_chest[2] = -45, g_chest_frame = g_now;   // (his chest: under and behind the raised hands)
            {   // his own gear near the raised hands (the sword on his back, 33 units from them, behind the chest line) must not be taken for the carried thing
                float back[12]; rot_y(back, 0, 0, -40, -20);
                XrBodyDraw dg; uint64_t sg[18];
                draw_init(&dg, sg, 1, 0x345978000ull, 1932, back);
                uint64_t g0 = sg[0];
                int rg = held_any(sg, &dg, 1920);
                CHECK(rg == 0 && sg[0] == g0, "carried (%s), present %d: the gear on his back was taken for the carried thing (returned %d)", big ? "pot" : "bomb", p, rg);
                xr_body_after_draw();
            }
            rot_y(M, 30, 0, 50, -40);   // (over both hands, 74 units from each)
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, 0, (uint64_t)(uintptr_t)verts[big], 96, M);
            d.a[0].loc = 0, d.a[0].off = 0, d.a[0].size = sizeof verts[big];
            uint64_t s0 = slots[0];
            int r = held_any(slots, &d, 1920);
            const float *nw = (const float *)(uintptr_t)slots[0] + 16;
            float cv[3];
            for (int k = 0; k < 3; k++) cv[k] = nw[k * 4] * cen[0] + nw[k * 4 + 1] * cen[1] + nw[k * 4 + 2] * cen[2] + nw[k * 4 + 3];
            if (p < 20) {
                CHECK(r == 1, "carried (%s), present %d: not drawn at the hands (returned %d)", big ? "pot" : "bomb", p, r);
                if (big && fabsf(cv[0]) < rad) CHECK(cv[1] + rad <= -5.5f, "carried (%s), present %d: in front of the eyes and its top edge is %.1f units from the eye's height (must stay 6 under it)", big ? "pot" : "bomb", p, (double)(cv[1] + rad));
                float hx = cv[0] - g_ctl[1][3], hy = cv[1] - g_ctl[1][7], hz = cv[2] - g_ctl[1][11], dist = sqrtf(hx * hx + hy * hy + hz * hz);
                if (!big) CHECK(dist < 0.7f * rad + 16.0f && hy < 0, "bomb, present %d: its centre is %.1f units from the right hand, %.1f up (it must hang under the fist)", p, (double)dist, (double)hy);
                else CHECK(fabsf(cv[0] - (g_ctl[0][3] + g_ctl[1][3]) * 0.5f) < 1.5f && fabsf(cv[2] - (g_ctl[0][11] + g_ctl[1][11]) * 0.5f) < 1.5f, "pot, present %d: not between the hands (centre %.1f %.1f %.1f)", p, (double)cv[0], (double)cv[1], (double)cv[2]);
            } else {   // the carry has ended (put down or thrown): at the game's place, which is beside the eye here (64 units): shown; a copy nearer than 60 units is not drawn in the first 40 presents
                if (big || p >= 26) CHECK(slots[0] == s0, "carried (%s), present %d after the carry: still moved", big ? "pot" : "bomb", p);   // (the bomb grows back for 6 presents)
                float nearm[12]; rot_y(nearm, 30, 20, 10, -30);
                XrBodyDraw dn; uint64_t sn[18];
                draw_init(&dn, sn, 2, (uint64_t)(uintptr_t)verts[big], 96, nearm);
                dn.a[0].loc = 0, dn.a[0].off = 0, dn.a[0].size = sizeof verts[big];
                CHECK(held_any(sn, &dn, 1920) == 2, "carried (%s), present %d after the carry: beside the eye (37 units) and drawn", big ? "pot" : "bomb", p);
                xr_body_after_draw();
            }
            xr_body_after_draw();
        }
        g_action = 0;
    }
    // A bomb in the hand is out of the middle of the view, wherever the hand is, drawn at 60 % to 100 % and without a jump; after the throw it grows back over 6 presents.
    {
        static float bv[64][9];
        for (int v = 0; v < 64; v++) bv[v][0] = (v & 1) ? 22.0f : -22.0f, bv[v][1] = (v & 2) ? 36.0f : -22.0f, bv[v][2] = (v & 4) ? 22.0f : -22.0f;   // (a bomb with its fuse)
        static const struct { const char *name; float p[3]; } AT[] = {{"at the chest", {15, -30, -35}}, {"at eye height before the face", {5, -5, -40}}, {"stretched", {20, -20, -70}}, {"held high to throw", {20, 25, -20}}, {"at the hip", {20, -65, -15}}, {"at the chest again", {15, -30, -35}}};
        memset(g_hi, 0, sizeof g_hi), memset(&g_carry, 0, sizeof g_carry);
        g_now += 300;
        float Hr[12], Hl[12], M[12], prev[3] = {0}, hp[3] = {0}, lasts = 0;
        rot_y(Hr, 0, 25, -20, -40), rot_y(Hl, 0, -25, -20, -40), rot_y(M, 0, 0, 50, -40);
        for (int p = 0; p < 6 * 30 + 10; p++, g_now++) {
            bool thrown = p >= 6 * 30;
            const int at = thrown ? 5 : p / 30;
            g_action = thrown ? 0 : 0x43;
            float tgt[3];
            for (int k = 0; k < 3; k++) { float from = AT[at ? at - 1 : 0].p[k], w = (float)(p % 30) / 6.0f; tgt[k] = thrown || w >= 1.0f ? AT[at].p[k] : from + (AT[at].p[k] - from) * w; }
            rot_y(g_ctl[1], 0, tgt[0], tgt[1], tgt[2]), rot_y(g_ctl[0], 0, -20, -30, -40);
            hand_set(1, Hr), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            g_chest[0] = 0, g_chest[1] = -45, g_chest[2] = -45, g_chest_frame = g_now;
            float G[12]; memcpy(G, M, 48);
            if (thrown) G[11] = -90;   // (flying away)
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, 0, (uint64_t)(uintptr_t)bv, 64, G);
            d.a[0].loc = 0, d.a[0].off = 0, d.a[0].size = sizeof bv;
            uint64_t s0 = slots[0];
            int r = held_any(slots, &d, 1920);
            const float *nw = (const float *)(uintptr_t)slots[0] + 16;
            float s = sqrtf(nw[0] * nw[0] + nw[4] * nw[4] + nw[8] * nw[8]) / sqrtf(G[0] * G[0] + G[4] * G[4] + G[8] * G[8]);
            const float mid[3] = {0, 7, 0};
            float cv[3];
            for (int k = 0; k < 3; k++) cv[k] = nw[k * 4] * mid[0] + nw[k * 4 + 1] * mid[1] + nw[k * 4 + 2] * mid[2] + nw[k * 4 + 3];
            if (!thrown) {
                CHECK(r == 1 && s > 0.59f && s < 1.001f, "bomb %s, present %d: not drawn, or its size is %.2f", AT[at].name, p, (double)s);
                if (p % 30 > 20) {
                    float D = sqrtf(cv[0] * cv[0] + cv[1] * cv[1] + cv[2] * cv[2]), th = acosf(-cv[2] / D) * 57.2958f, half = asinf(fminf(29.0f * s / D, 0.95f)) * 57.2958f;
                    CHECK(th - half >= 13.0f, "bomb %s, present %d: it reaches to %.0f degrees from the view's middle (centre %.0f %.0f %.0f, size %.2f)", AT[at].name, p, (double)(th - half), (double)cv[0], (double)cv[1], (double)cv[2], (double)s);
                    float away = sqrtf((cv[0] - tgt[0]) * (cv[0] - tgt[0]) + (cv[1] - tgt[1]) * (cv[1] - tgt[1]) + (cv[2] - tgt[2]) * (cv[2] - tgt[2]));
                    CHECK(away < 45.0f, "bomb %s, present %d: %.0f units from the hand", AT[at].name, p, (double)away);
                }
                if (p > 1) {   // (no jump: what it moves beyond what the hand moved)
                    float j = 0;
                    for (int k = 0; k < 3; k++) { float m = (cv[k] - prev[k]) - (tgt[k] - hp[k]); j += m * m; }
                    CHECK(sqrtf(j) < 22.0f, "bomb %s, present %d: it jumped %.0f units against the hand", AT[at].name, p, (double)sqrtf(j));
                }
                lasts = s;
            } else {
                int n = p - 6 * 30;
                if (n < 5) CHECK(r == 1 && s > lasts - 0.001f && s < 1.0f, "bomb thrown, present %d: size %.2f after %.2f (it grows back)", n, (double)s, (double)lasts);
                if (n < 5) lasts = s;
                if (n >= 6) CHECK(slots[0] == s0, "bomb thrown, present %d: still changed", n);
            }
            for (int k = 0; k < 3; k++) prev[k] = cv[k], hp[k] = tgt[k];
            xr_body_after_draw();
        }
        g_action = 0;
    }
    // The hand walking from the chest up over the head and back, at several places to the side: the bomb goes round from under the hand to on top of it on the far
    // side of the eye, without a jump, out of the middle cone, and never more than about a tenth of one eye's picture.
    {
        static float bv[64][9];
        for (int v = 0; v < 64; v++) { const int w = v % 6; bv[v][0] = w == 0 ? 25.0f : w == 1 ? -25.0f : 0.0f, bv[v][1] = w == 2 ? 63.0f : w == 3 ? 0.0f : 31.5f, bv[v][2] = w == 4 ? 24.0f : w == 5 ? -24.0f : 0.0f; }   // (the bomb's box as measured)
        const float side[4] = {25, 18, 4, 0}, ahead[4] = {-25, -40, -30, -12};
        for (int run = 0; run < 4; run++) {
            memset(g_hi, 0, sizeof g_hi), memset(&g_carry, 0, sizeof g_carry);
            g_now += 300, g_action = 0x43;
            float Hr[12], Hl[12], M[12], prev[3] = {0}, worst_j = 0, worst_cover = 0, worst_cone = 90, near = 1e9f;
            rot_y(Hr, 0, 25, -20, -40), rot_y(Hl, 0, -25, -20, -40), rot_y(M, 0, 0, 50, -40);
            float first_up = 0, top_up = 0;
            for (int p = 0; p < 200; p++, g_now++) {
                const float t = p < 100 ? (float)p / 99.0f : (float)(199 - p) / 99.0f, hy = -35.0f + 65.0f * t;
                rot_y(g_ctl[1], 0, side[run], hy, ahead[run]), rot_y(g_ctl[0], 0, -20, -30, -40);
                hand_set(1, Hr), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                g_chest[0] = 0, g_chest[1] = -45, g_chest[2] = -45, g_chest_frame = g_now;
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, 0, (uint64_t)(uintptr_t)bv, 64, M);
                d.a[0].loc = 0, d.a[0].off = 0, d.a[0].size = sizeof bv;
                CHECK(held_any(slots, &d, 1920) == 1, "walk %d, present %d: the bomb is not drawn at the hand", run, p);
                const float *nw = (const float *)(uintptr_t)slots[0] + 16;
                const float s = g_carry.s;
                float cv[3], rel[3];
                for (int k = 0; k < 3; k++) cv[k] = nw[k * 4] * g_carry.bc[0] + nw[k * 4 + 1] * g_carry.bc[1] + nw[k * 4 + 2] * g_carry.bc[2] + nw[k * 4 + 3], rel[k] = cv[k] - g_ctl[1][k * 4 + 3];
                if (p) { float j = 0; for (int k = 0; k < 3; k++) j += (rel[k] - prev[k]) * (rel[k] - prev[k]); worst_j = fmaxf(worst_j, sqrtf(j)); }
                memcpy(prev, rel, sizeof prev);
                if (p == 0) first_up = rel[1];
                if (p == 99) top_up = rel[1];
                const float D = sqrtf(cv[0] * cv[0] + cv[1] * cv[1] + cv[2] * cv[2]);
                worst_cone = fminf(worst_cone, (acosf(-cv[2] / D) - asinf(fminf(31.5f * s / D, 0.95f))) * 57.2958f);
                near = fminf(near, fminf(sqrtf((cv[0] + 3.2f) * (cv[0] + 3.2f) + cv[1] * cv[1] + cv[2] * cv[2]), sqrtf((cv[0] - 3.2f) * (cv[0] - 3.2f) + cv[1] * cv[1] + cv[2] * cv[2])));
                if (p % 4 == 0) for (int eye = -1; eye <= 1; eye += 2) {   // rays over a Quest 3 eye's field (54 out, 40 in, 44 up, 55 down) against the drawn box as an ellipsoid
                    float all = 0, hit = 0;
                    const float l = eye < 0 ? 1.376f : 0.839f, r = eye < 0 ? 0.839f : 1.376f;
                    for (int iy = 0; iy < 60; iy++) for (int ix = 0; ix < 60; ix++) {
                        const float x = -l + (l + r) * ((float)ix + 0.5f) / 60.0f, y = -1.428f + (0.966f + 1.428f) * ((float)iy + 0.5f) / 60.0f, n2 = x * x + y * y + 1.0f, w = 1.0f / (n2 * sqrtf(n2));
                        const float ax[3] = {25.0f * s, 31.5f * s, 24.0f * s}, o[3] = {((float)eye * 3.2f - cv[0]) / ax[0], -cv[1] / ax[1], -cv[2] / ax[2]}, dir[3] = {x / ax[0], y / ax[1], -1.0f / ax[2]};
                        const float a = dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2], b = 2 * (dir[0] * o[0] + dir[1] * o[1] + dir[2] * o[2]), c = o[0] * o[0] + o[1] * o[1] + o[2] * o[2] - 1;
                        all += w;
                        if (b * b - 4 * a * c > 0 && -b + sqrtf(b * b - 4 * a * c) > 0) hit += w;
                    }
                    worst_cover = fmaxf(worst_cover, 100.0f * hit / all);
                }
                xr_body_after_draw();
            }
            fprintf(stderr, "walk %d (hand %.0f to the side, %.0f ahead): largest step %.1f units a present, nearest %.0f units from an eye, reaches to %.1f degrees from the middle, at most %.1f %% of one eye; under %.0f then over %.0f\n", run, side[run], -ahead[run], worst_j, near, worst_cone, worst_cover, first_up, top_up);
            CHECK(worst_j <= 6.0f, "walk %d: a step of %.1f units", run, worst_j);
            CHECK(worst_cone >= (run == 3 ? 10.0f : 13.0f), "walk %d: it reaches to %.1f degrees from the view's middle", run, worst_cone);
            CHECK(worst_cover <= (run == 3 ? 15.0f : 11.0f),   // (walk 3: the hand 12 units in front of the face)
                                 "walk %d: %.1f %% of one eye", run, worst_cover);
            CHECK(first_up < -8.0f && top_up > 8.0f, "walk %d: not under the hand low and over it high (%.0f, %.0f)", run, first_up, top_up);
        }
        g_action = 0;
    }
    // Outside first person (third person, the flat build) NOTHING of this file may hide or move a draw: the entry of the draw filter itself, with a held item in the hand, a
    // piece of the drawn sword, the scabbard, a hand mesh and a body-sized skinned count.
    {
        memset(g_hi, 0, sizeof g_hi);
        float H[12], M[12];
        rot_y(H, 20, 30, -35, -45);
        const float grip3[12] = {1, 0, 0, 9.7f, 0, 1, 0, 2.1f, 0, 0, 1, -3.0f};
        a34_mul(H, grip3, M);
        static const struct { uint64_t vb; uint32_t count; } what[] = {{0x3459db000ull, 1020}, {0x345911000ull, 168}, {0x345915000ull, 1140}, {0x34187f000ull, 744}, {0x34591c000ull, 1056}, {0x34565d000ull, 768}};
        for (int fp = 0; fp < 2; fp++) for (int p = 0; p < 30; p++, g_now++) {
            g_first_person = fp == 1;
            hand_set(1, H), xr_body_hi_hand(1, g_now);
            g_held_vb[0] = 0x34591c000ull, g_held_placed_frame[0] = g_now, memcpy(g_held[0].blk, M, 48), g_held[0].blk_frame = g_now, memcpy(g_held_A[0], H, 48), g_held_A_frame[0] = g_now;
            int touched = 0;
            for (unsigned w = 0; w < sizeof what / sizeof what[0]; w++) {
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, (int)(w & 3), what[w].vb, what[w].count, M);
                uint64_t s0 = slots[0], s6 = slots[6];
                bool hid = xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
                if (fp == 0) CHECK(!hid && slots[0] == s0 && slots[6] == s6, "not first person, present %d: a %u-vertex draw was %s by the first-person body code", p, what[w].count, hid ? "hidden" : "moved");
                touched += hid || slots[0] != s0;
                xr_body_after_draw();
            }
            if (fp == 1 && p > 20) CHECK(touched > 0, "first person, present %d: the same draws are not touched at all (the test does not reach the rules)", p);
        }
        g_first_person = true, g_held_vb[0] = 0;
    }
    // The True Master Sword's gear, with the places recorded on the PC (100 % save, LARECOMP_SSHD_FP_PIECE_LOG=1): blade 408 + 1128 at the grip, scabbard 1932 at -55.5 6.1 -12.2
    // from his right game hand, shield 2550 and strap 210 at -49.0 8.8 9.0 from his left (in the left hand: 10.3 0 3.2). Slashes over the shoulder bring the game's right hand to
    // his back (within 120 units of the scabbard): neither the scabbard nor the shield is ever drawn while the sword is out, and the blade is never hidden.
    for (int shield_up = 0; shield_up < 2; shield_up++) {
        memset(g_hi, 0, sizeof g_hi), memset(g_hi_A_frame, 0, sizeof g_hi_A_frame), memset(g_swp, 0, sizeof g_swp), memset(g_held, 0, sizeof g_held), g_held_vb[0] = g_held_vb[1] = 0;
        g_gear_sword_at = 0, g_gear_seen_drawn = 0, g_now += 200;
        const float grip5[12] = {1, 0, 0, 9.7f, 0, 1, 0, 2.1f, 0, 0, 1, -3.0f}, scab_at[12] = {1, 0, 0, -55.5f, 0, 1, 0, 6.1f, 0, 0, 1, -12.2f};
        const float back_of_him[12] = {1, 0, 0, -49.0f, 0, 1, 0, 8.8f, 0, 0, 1, 9.0f}, in_hand[12] = {1, 0, 0, 10.3f, 0, 1, 0, 0.0f, 0, 0, 1, 3.2f};
        const float back_at[12] = {1, 0, 0, -49.0f, 0, 1, 0, 8.8f, 0, 0, 1, 9.0f}, hold_at[12] = {1, 0, 0, 10.3f, 0, 1, 0, 0.0f, 0, 0, 1, 3.2f};
        float H0[12], Hl[12], scab[12], sh[12];
        rot_y(H0, 20, 30, -35, -45), rot_y(Hl, 0, -40, -30, -60);
        a34_mul(H0, scab_at, scab);   // (his scabbard, where it lay from the hand standing: it stays there while the hand swings)
        a34_mul(Hl, shield_up ? hold_at : back_at, sh);
        static const struct { uint64_t vb; uint32_t count; int what; const char *name; } G[] = {{0x34598a000ull, 408, 0, "blade 408"}, {0x34598e000ull, 1128, 0, "blade 1128"}, {0x345978000ull, 1932, 1, "scabbard"}, {0x3457d2000ull, 2550, 2, "shield"}, {0x3457e9000ull, 210, 2, "strap"}};
        int blade_placed = 0;
        for (int p = 0; p < 90; p++, g_now++) {
            g_sword_drawn = p < 45;   // (the second half: a stance the probe reads as sheathed while the sword is in the hand)
            float H[12], blade[12];
            float w = p < 30 ? 0.0f : sinf((float)(p - 30) * 0.8f);   // (slashes: the hand travels from the front to beside the scabbard)
            rot_y(H, 20 + (float)p, 30 - 40.0f * fabsf(w), -35, -45 - 60.0f * fabsf(w));
            rot_y(g_ctl[1], 10, 20, -25, -40), rot_y(g_ctl[0], 0, -20, -25, -40);
            g_chest[0] = 0, g_chest[1] = -20, g_chest[2] = -30, g_chest_frame = g_now;
            hand_set(1, H), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            a34_mul(H, grip5, blade);
            for (int g = 0; g < 5; g++) {
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, g & 3, G[g].vb, G[g].count, G[g].what == 0 ? blade : G[g].what == 1 ? scab : sh);
                uint64_t s0 = slots[0];
                bool hid = xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
                if (G[g].what == 0) { if (p >= 14) CHECK(!hid, "gear, present %d: the %s was hidden", p, G[g].name); blade_placed += slots[0] != s0; }   // (the first 12 presents: not yet accepted as held, as before this rule)
                else if (G[g].what == 1 || !shield_up) CHECK(hid, "gear (shield %s), present %d: the %s is in the picture while the sword is out", shield_up ? "in hand" : "on back", p, G[g].name);
                else { uint64_t sl[18]; XrBodyDraw dl; draw_init(&dl, sl, g & 3, G[g].vb, G[g].count, sh); CHECK(gear_rule(sl, &dl) == 0, "gear, present %d: the %s in his left hand is taken for gear on his back", p, G[g].name); }
                xr_body_after_draw();
            }
        }
        CHECK(blade_placed > 60, "gear: the blade was at the controller in only %d draws of 180", blade_placed);
        CHECK(g_gear_seen_drawn == 0, "gear: worn gear stayed in the picture %u times", g_gear_seen_drawn);
        // the sword put away: the gear is left to his body's rules, never moved to a hand
        g_now += 100, g_sword_drawn = 0;
        float H[12]; rot_y(H, 20, -20, -35, -90);
        hand_set(1, H), hand_set(0, Hl), xr_body_hi_hand(1, g_now);
        for (int g = 2; g < 3; g++) {
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, 2, G[g].vb, G[g].count, scab);
            uint64_t s0 = slots[0];
            (void)xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
            CHECK(slots[0] == s0, "gear, sword put away: the %s was moved", G[g].name);
            xr_body_after_draw();
        }
        // every sword's scabbard and every shield by the numbers read from the model files (PLCompItem.arc): on his back with the sword out each is hidden; a shield in his left hand is not
        static const uint32_t ON_BACK[] = {882, 1140, 1458, 1932, 2352, 3702, 2550, 210, 1704, 144};
        for (int i = 0; i < 10; i++) {
            float H2[12], sh2[12];
            g_now += 100, g_sword_drawn = 1;
            rot_y(H2, 20, -20, -35, -90), hand_set(1, H2), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
            XrBodyDraw d; uint64_t slots[18];
            a34_mul(Hl, back_of_him, sh2);
            const uint32_t main_of = ON_BACK[i] == 210 ? 2550 : ON_BACK[i] == 144 ? 1704 : 0;   // (a second part counts as a shield only next to its main part)
            if (main_of) { draw_init(&d, slots, 1, 0x900000 + i * 0x1000, main_of, sh2); gear_rule(slots, &d); }
            draw_init(&d, slots, 1, 0x700000 + i * 0x1000, ON_BACK[i], sh2);
            CHECK(gear_rule(slots, &d) == 1, "gear: the %u-vertex part on his back is not hidden while the sword is out", ON_BACK[i]);
            a34_mul(Hl, in_hand, sh2);
            if (main_of) { draw_init(&d, slots, 2, 0x900000 + i * 0x1000, main_of, sh2); gear_rule(slots, &d); }
            draw_init(&d, slots, 2, 0x800000 + i * 0x1000, ON_BACK[i], sh2);
            CHECK(gear_rule(slots, &d) == (i < 4 ? 1 : 0), "gear: the %u-vertex part at his left hand: %s", ON_BACK[i], i < 4 ? "a scabbard stayed" : "the shield was taken for gear on his back");
        }
        {   // a hand that holds an item does not take the sword or the shield too: the True Master's blade part 20 units from the right game hand (the sheathed
            // sword behind a raised arm) with a Clawshot held in that hand stays where it is; with the hand free it goes to the controller as before
            float H2[12], bl[12];
            for (int busy = 1; busy >= 0; busy--) {
                g_now += 100, g_sword_drawn = 1;
                rot_y(H2, 20, -20, -35, -90), hand_set(1, H2), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                memset(g_hi, 0, sizeof g_hi);
                if (busy) g_hi[0].vb = 0x4573a000ull, g_hi[0].count = 2010, g_hi[0].skin = true, g_hi[0].side = 1, g_hi[0].held = true, g_hi[0].seen = g_now;
                memcpy(bl, H2, 48); bl[3] += 12, bl[7] += 10, bl[11] += 12;
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, 1, 0xb00000, 408, bl);
                int h = inhand_rule(slots, &d);
                CHECK(busy ? h == 0 : h != 0, "in hand: the blade part 20 units from the right game hand, %s: in-hand rule %d", busy ? "a Clawshot held in that hand (must be left alone)" : "the hand free (must be taken as before)", h);
                xr_body_after_draw();
            }
            memset(g_hi, 0, sizeof g_hi);
            {   // ... and while the Clawshots' model is drawn at all (being taken out, not yet held): neither the blade nor the shield goes into a hand
                g_now += 100;
                rot_y(H2, 20, -20, -35, -90), hand_set(1, H2), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                XrBodyDraw d; uint64_t slots[18]; float far[12]; rot_y(far, 0, 0, 200, -300);
                draw_init(&d, slots, 2, 0x4573a000ull, 2010, far); d.a[0].fmt = 0x0b;   // (skinned: the claw model, anywhere)
                inhand_rule(slots, &d);
                memcpy(bl, H2, 48); bl[3] += 12, bl[7] += 10, bl[11] += 12;
                draw_init(&d, slots, 1, 0xb00000, 408, bl);
                int h = inhand_rule(slots, &d);
                CHECK(h == 0, "in hand: the blade part near the right game hand while the Clawshots' model is drawn: in-hand rule %d (must be left alone)", h);
                xr_body_after_draw();
                g_now += 100;   // (the Clawshots put away for over 30 presents: the rule works again; checked by the cases above and below)
            }
        }
        // The general case, no item known: the sheathed blade and shield are fixed to the scabbard. Once seen there with the hands away, a hand passing within 25
        // units does not take them; the moment they leave that place with the hand (a draw) they are taken in that same present. Both orders of drawing.
        for (int after = 0; after < 2; after++) {
            float H2[12], sc[12], bl[12], sh3[12];
            memset(g_inhand, 0, sizeof g_inhand), memset(&g_scab, 0, sizeof g_scab), memset(g_hi, 0, sizeof g_hi);
            g_sword_drawn = 0, g_gear_sword_at = 0;
            XrBodyDraw d; uint64_t slots[18];
            rot_y(sc, 30, -5, -20, -45), rot_y(bl, 30, -3, -12, -47), rot_y(sh3, 30, -8, -24, -52);
#define BACK() do { if (!after) { draw_init(&d, slots, 0, 0xb10000, 1932, sc); inhand_rule(slots, &d); } } while (0)
#define BACK2() do { if (after) { draw_init(&d, slots, 0, 0xb10000, 1932, sc); inhand_rule(slots, &d); } } while (0)
            for (int p = 0; p < 3; p++) {   // standing, hands low and far
                g_now++;
                rot_y(H2, 0, -8 + 30, -24 - 40, -52), hand_set(1, H2), hand_set(0, H2), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                BACK();
                draw_init(&d, slots, 1, 0xb00000, 408, bl);
                CHECK(inhand_rule(slots, &d) == 0, "back: the sheathed blade with the hands away was taken");
                draw_init(&d, slots, 2, 0xb20000, 2550, sh3);
                CHECK(inhand_rule(slots, &d) == 0, "back: the shield on his back with the hands away was taken");
                BACK2();
                xr_body_after_draw();
            }
            for (int p = 0; p < 12; p++) {   // the right and left hand reach over the shoulder past them (an item coming out), the view turning a little
                float turn = (float)p * 1.5f, s2[12], b2[12], h2[12];
                g_now++;
                rot_y(s2, 30 + turn, -5 + turn, -20, -45), memcpy(sc, s2, 48);
                rot_y(b2, 30 + turn, -3 + turn, -12, -47), rot_y(h2, 30 + turn, -8 + turn, -24, -52);
                rot_y(H2, -40 + 7.0f * p, -15 + 2.0f * p + turn, -14, -46), hand_set(1, H2), hand_set(0, H2), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                // (b2, h2 and sc move together: the same place in the scabbard's frame)
                float inv[12], rb[12], rh[12], s0[12], b0[12], h0[12];
                rot_y(s0, 30, -5, -20, -45), rot_y(b0, 30, -3, -12, -47), rot_y(h0, 30, -8, -24, -52);
                a34_inv(s0, inv), a34_mul(inv, b0, rb), a34_mul(inv, h0, rh), a34_mul(sc, rb, b2), a34_mul(sc, rh, h2);
                BACK();
                draw_init(&d, slots, 1, 0xb00000, 408, b2);
                int rb1 = inhand_rule(slots, &d);
                CHECK(rb1 == 0, "back (order %d), present %d: the sheathed blade went into a passing hand (%d)", after, p, rb1);
                CHECK(gear_rule(slots, &d) == 0 && !g_gear_sword_at, "back: the sheathed blade near the hand counted as a drawn sword");
                draw_init(&d, slots, 2, 0xb20000, 2550, h2);
                CHECK(inhand_rule(slots, &d) == 0, "back (order %d), present %d: the shield on his back went into a passing hand", after, p);
                BACK2();
                xr_body_after_draw();
            }
            {   // the draw: the hand has the hilt and the blade moves with it, turned away from where it sat
                g_now++;
                rot_y(sc, 30, -5, -20, -45), rot_y(H2, 80, 12, -30, -40), hand_set(1, H2), hand_set(0, H2), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                float b3[12]; rot_y(b3, 100, 14, -26, -44);
                BACK();
                draw_init(&d, slots, 1, 0xb00000, 408, b3);
                int h = inhand_rule(slots, &d);
                CHECK(h == 1, "back (order %d): the first present of a draw: the blade in the hand is not at the controller (%d)", after, h);
                BACK2();
                xr_body_after_draw();
            }
#undef BACK
#undef BACK2
            g_sword_drawn = 0, g_gear_sword_at = 0;
        }
        memset(g_inhand, 0, sizeof g_inhand), memset(&g_scab, 0, sizeof g_scab);
        {   // 144 and 210 vertices alone are NOT a shield (a link of the Clawshots' chain has 144): near him with no shield worn, and with the Hylian shield on his
            // back 60 units away, the gear rule and the in-hand rule leave it alone; right at his left hand too (the left claw's first link)
            float H2[12], lk[12], bk[12];
            for (int worn = 0; worn < 2; worn++) for (int at_hand = 0; at_hand < 2; at_hand++) for (int c = 0; c < 2; c++) {
                g_now += 100, g_sword_drawn = 1;
                rot_y(H2, 20, -20, -35, -90), hand_set(1, H2), hand_set(0, Hl), xr_body_hi_hand(1, g_now), xr_body_hi_hand(0, g_now);
                XrBodyDraw d; uint64_t slots[18];
                a34_mul(Hl, back_of_him, bk);
                if (worn) { draw_init(&d, slots, 1, 0xa00000, c ? 2550 : 1704, bk); gear_rule(slots, &d); }
                if (at_hand) a34_mul(Hl, in_hand, lk); else { memcpy(lk, bk, 48); lk[3] += 60, lk[11] -= 20; }
                draw_init(&d, slots, 2, 0xa10000, c ? 210 : 144, lk);
                int g = gear_rule(slots, &d), h = inhand_rule(slots, &d);
                CHECK(g == 0 && h == 0, "gear: a %u-vertex model %s, %s: taken for a shield part (gear rule %d, in-hand rule %d)", c ? 210 : 144, at_hand ? "at his left game hand" : "60 units from his back", worn ? "the shield on his back" : "no shield worn", g, h);
                xr_body_after_draw();
            }
        }
        // The sword's parts are never learned by the general rule, in either hand (the sheathed hilt went into the LEFT hand while the Slingshot's pouch was drawn).
        // The same grip with another count is learned (the control), and with the Beetle there the counts are its wings and are learned too.
        for (int c = 0; c < 4; c++) {
            static const uint32_t counts[4] = {1020, 408, 1128, 408};
            memset(g_hi, 0, sizeof g_hi), memset(g_hi_A_frame, 0, sizeof g_hi_A_frame);
            g_sword_drawn = 1;
            int placed = 0;
            for (int p = 0; p < 60; p++) {
                float H[12], M[12];
                g_now++;
                rot_y(H, (float)p, -40.0f - 0.5f * (float)p, -30, -60);
                g_chest[0] = 0, g_chest[1] = -20, g_chest[2] = -30, g_chest_frame = g_now;
                hand_set(0, H), xr_body_hi_hand(0, g_now);
                a34_mul(H, grip, M);
                XrBodyDraw d; uint64_t slots[18];
                draw_init(&d, slots, p & 3, 0xc00000 + c * 0x1000, counts[c], M);
                if (c == 3) g_beetle_at = g_now;
                placed += held_any(slots, &d, 1920) == 1;
                xr_body_after_draw();
            }
            CHECK(c == 1 || c == 2 ? placed == 0 : placed > 0, "general rule: a %u-vertex grip fixed to the moving left hand%s was placed in %d of 60 presents", counts[c], c == 3 ? " with the Beetle there" : "", placed);
        }
        g_beetle_at = 0, g_sword_drawn = 0;
        memset(g_hi, 0, sizeof g_hi);
        // the True Master's blade is at the controller from its first draw, also in the middle of a swing and drawn before the hand; put away, it stays on his back
        g_now += 200, g_sword_drawn = 1;
        memset(g_hi, 0, sizeof g_hi), memset(g_inhand, 0, sizeof g_inhand);
        for (int p = 0; p < 40; p++) {
            float H[12], B[12], back[12];
            g_now++;
            rot_y(H, 20 + 17.0f * (float)p, 40.0f * sinf((float)p), -35, -45 - 30.0f * cosf((float)p));
            a34_mul(H, grip5, B), a34_mul(Hl, back_of_him, back);
            bool away = p >= 30, hand_first = p % 3 != 2;
            XrBodyDraw d; uint64_t slots[18];
            if (hand_first) hand_set(1, H), xr_body_hi_hand(1, g_now);
            draw_init(&d, slots, p & 3, 0x900000, 408, away ? back : B);
            uint64_t s0 = slots[0];
            (void)xr_body_hide_draw(slots, 18, 0, 1920, 1080, &d);
            if (!away && (p || hand_first)) CHECK(slots[0] != s0, "blade, present %d (drawn %s the hand): not at the controller", p, hand_first ? "after" : "before");
            if (away && p >= 32) CHECK(slots[0] == s0, "blade put away, present %d: still moved to the hand", p);
            if (!hand_first) hand_set(1, H), xr_body_hi_hand(1, g_now);
            xr_body_after_draw();
        }
        g_sword_drawn = 0;
        // the shield, always drawn before the hand: in the fist while the game has it there, let go once the game has put it on his back (it was never checked again)
        g_now += 200;
        memset(g_inhand, 0, sizeof g_inhand);
        for (int p = 0; p < 30; p++) {
            float held[12], bk[12];
            g_now++;
            a34_mul(Hl, in_hand, held), a34_mul(Hl, back_of_him, bk);
            bool away = p >= 20;
            XrBodyDraw d; uint64_t slots[18];
            draw_init(&d, slots, p & 3, 0xb00000, 2550, away ? bk : held);
            uint64_t s0 = slots[0];
            int h = inhand_rule(slots, &d);
            if (p >= 1 && !away) CHECK(h == 1 && slots[0] != s0, "shield drawn before the hand, present %d: not in the fist", p);
            if (away && p >= 21) CHECK(h == 0 && slots[0] == s0, "shield put away, present %d: still drawn in the fist", p);
            hand_set(0, Hl), xr_body_hi_hand(0, g_now);
        }
    }
    {   // one present, one controller pose (xr_hand_latch.h): a sample that arrives between two draws waits for the next present; only the sample is kept, not the view
        XrHandLatch l = {0};
        XrHandSample a = {{1, 2, 3}, {0, 0, 0, 1}, {0, 0, 0, 1}}, b = {{9, 9, 9}, {0, 0, 0, 1}, {0, 0, 0, 1}}, got;
        CHECK(!xr_hand_latch(&l, 0, NULL, &got), "latch: a pose out of nothing at present 0");
        CHECK(xr_hand_latch(&l, 0, &a, &got) && got.p[0] == 1, "latch: the first sample of a present is not the one used");
        CHECK(xr_hand_latch(&l, 0, &b, &got) && got.p[0] == 1, "latch: a second sample changed the pose inside the present");
        CHECK(xr_hand_latch(&l, 0, NULL, &got) && got.p[0] == 1, "latch: the pose is gone inside the present");
        CHECK(xr_hand_latch(&l, 1, &b, &got) && got.p[0] == 9, "latch: the next present did not take the new sample");
        CHECK(!xr_hand_latch(&l, 2, NULL, &got), "latch: an old pose lives on without a controller");
    }
    {   // the Clawshots' chain (chain_map): the map takes the line's start with the held item (D x), leaves its far end where the game has it, and the points between
        // evenly on one straight line
        float D[12]; rot_y(D, 12, 30, 25, -10);   // our item against the game's: turned 12 degrees and moved
        memset(g_chain, 0, sizeof g_chain);
        g_now += 10;
        float hand[12]; rot_y(hand, 0, 20, -30, -40);
        memcpy(g_hgame[1], hand, 48), g_hgame_frame[1] = g_now;
        memcpy(g_chain_D[1].D, D, 48), g_chain_D[1].frame = g_now, xr_fp_hand_view(1, g_chain_D[1].MV);
        ChainEnd *c = &g_chain[1];
        c->Eg[0] = 120, c->Eg[1] = 60, c->Eg[2] = -900, c->frame = g_now;
        float P0[3], u[3], L, Af[12];
        bool ok = chain_map(1, g_now, P0, u, &L, Af);
        CHECK(ok, "chain: no map");
        if (ok) {
            float prev[3] = {0}, want0[3];
            for (int k = 0; k < 3; k++) want0[k] = D[k * 4] * P0[0] + D[k * 4 + 1] * P0[1] + D[k * 4 + 2] * P0[2] + D[k * 4 + 3];
            for (int i = 0; i <= 10; i++) {
                float t = (float)i / 10, x[3], y[3];
                for (int k = 0; k < 3; k++) x[k] = P0[k] + u[k] * L * t;
                for (int k = 0; k < 3; k++) y[k] = Af[k * 4] * x[0] + Af[k * 4 + 1] * x[1] + Af[k * 4 + 2] * x[2] + Af[k * 4 + 3];
                if (i == 0) CHECK(fabsf(y[0] - want0[0]) + fabsf(y[1] - want0[1]) + fabsf(y[2] - want0[2]) < 0.05f, "chain: its first link is not with the held item (%.1f %.1f %.1f, wanted %.1f %.1f %.1f)", (double)y[0], (double)y[1], (double)y[2], (double)want0[0], (double)want0[1], (double)want0[2]);
                if (i == 10) CHECK(fabsf(y[0] - c->Eg[0]) + fabsf(y[1] - c->Eg[1]) + fabsf(y[2] - c->Eg[2]) < 0.05f, "chain: its last link is not at the game's far end (%.1f %.1f %.1f)", (double)y[0], (double)y[1], (double)y[2]);
                if (i >= 2) {   // evenly: equal steps along one straight line
                    float st[3] = {y[0] - prev[0], y[1] - prev[1], y[2] - prev[2]}, all[3], sl = 0, al = 0, dot = 0;
                    for (int k = 0; k < 3; k++) all[k] = c->Eg[k] - want0[k], sl += st[k] * st[k], al += all[k] * all[k], dot += st[k] * all[k];
                    CHECK(fabsf(sqrtf(sl) - sqrtf(al) / 10) < 0.05f && dot > 0.9999f * sqrtf(sl * al), "chain: link %d is not evenly on the line (step %.2f of %.2f)", i, (double)sqrtf(sl), (double)(sqrtf(al) / 10));
                }
                memcpy(prev, y, 12);
            }
            c->frame = 0;
            CHECK(!chain_map(1, g_now, P0, u, &L, Af), "chain: a map without a claw away");
        }
    }
    {   // the chain's links, end to end (chain_rule): 30 draws of one buffer on a line from the game's right hand; the first present learns, from the second on every
        // link is moved: the first with the held item, the last left at the game's far end; another model near the line is never touched; the switch off: nothing
        float D[12]; rot_y(D, 10, 25, 30, -8);
        for (int on = 2; on >= 0; on--) {   // 2: a long flight (the links 80 units apart), 1: a short one (20 apart), 0: the switch off
            const float gap = on == 2 ? 80.0f : 20.0f, first = on == 2 ? 70.0f : 30.0f;
            const int sd = on == 1 ? 0 : 1;   // (the short flight is the LEFT claw's)
            const float Lf = first + 29 * gap, Lt = Lf;
            memset(g_chain, 0, sizeof g_chain), memset(g_cg, 0, sizeof g_cg), g_cg_frame = 0;
            g_chain_on = on != 0;
            g_now += 20;
            float hand[12]; rot_y(hand, 0, 20, -30, -40);
            const float dir[3] = {0.2f, 0.1f, -0.9747f};
            int moved_first = 0, moved_any = 0, hidden_any = 0, other_moved = 0, stray_moved = 0; float first_err = 99, last_err = 99;
            for (int p = 0; p < 3; p++, g_now++) {
                hand_set(sd, hand), g_hgame_frame[!sd] = 0;
                memcpy(g_hi_A[sd], D, 48), g_hi_A_frame[sd] = g_now;
                memcpy(g_chain_D[sd].D, D, 48), g_chain_D[sd].frame = g_now, xr_fp_hand_view(sd, g_chain_D[sd].MV);
                g_chain_claw_seen = g_now;
                g_claw_t = true, g_claw_v[0] = 20 + dir[0] * Lt, g_claw_v[1] = -30 + dir[1] * Lt, g_claw_v[2] = -40 + dir[2] * Lt;   // (my claw object: out, at the head)
                for (int i = 0; i < 30; i++) {
                    float M[12]; rot_y(M, 0, 20 + dir[0] * (first + i * gap), -30 + dir[1] * (first + i * gap), -40 + dir[2] * (first + i * gap));
                    XrBodyDraw dl; uint64_t sl[18];
                    draw_init(&dl, sl, 1, 0x4574e000ull, 144, M);
                    int r = chain_rule(sl, &dl);
                    const float *N = (const float *)(uintptr_t)sl[0] + 16;
                    if (r == 1) moved_any++;
                    if (r == 2) hidden_any++;
                    if (p == 2 && i == 0) {   // (it is 30 of 610 units along: with the held item, less that part of the way to the far end's own place)
                        moved_first = r;
                        float w[3], E[3] = {20 + dir[0] * Lt, -30 + dir[1] * Lt, -40 + dir[2] * Lt}, t = first / Lt;
                        for (int k = 0; k < 3; k++) w[k] = D[k * 4] * M[3] + D[k * 4 + 1] * M[7] + D[k * 4 + 2] * M[11] + D[k * 4 + 3] - t * (D[k * 4] * E[0] + D[k * 4 + 1] * E[1] + D[k * 4 + 2] * E[2] + D[k * 4 + 3] - E[k]);
                        first_err = fabsf(N[3] - w[0]) + fabsf(N[7] - w[1]) + fabsf(N[11] - w[2]);
                    }
                    if (p == 2 && i == 29) {   // the last link: at the game's far end when the links reach it; else its part of the way to the claw object's place
                        float w[3], E[3] = {20 + dir[0] * Lt, -30 + dir[1] * Lt, -40 + dir[2] * Lt}, t = Lf / Lt;
                        for (int k = 0; k < 3; k++) w[k] = D[k * 4] * M[3] + D[k * 4 + 1] * M[7] + D[k * 4 + 2] * M[11] + D[k * 4 + 3] - t * (D[k * 4] * E[0] + D[k * 4 + 1] * E[1] + D[k * 4 + 2] * E[2] + D[k * 4 + 3] - E[k]);
                        last_err = fabsf(N[3] - w[0]) + fabsf(N[7] - w[1]) + fabsf(N[11] - w[2]);
                    }
                    xr_body_after_draw();
                }
                for (int i = 0; i < 5; i++) {   // other draws of the link model, off the chain's line (the other claw's, coiled at its hand): never moved, and the chain is still found
                    float M[12]; rot_y(M, 0, -200, 50, -100 + i * 5.0f);
                    XrBodyDraw dl; uint64_t sl[18];
                    draw_init(&dl, sl, 1, 0x4574e000ull, 144, M);
                    if (chain_rule(sl, &dl) == 1) stray_moved++;
                    xr_body_after_draw();
                }
                {   float M[12]; rot_y(M, 0, 20 + dir[0] * 200, -30 + dir[1] * 200, -40 + dir[2] * 200);   // something else, right on the line
                    XrBodyDraw dl; uint64_t sl[18];
                    draw_init(&dl, sl, 2, 0x45999000ull, 500, M);
                    other_moved += chain_rule(sl, &dl);
                    xr_body_after_draw();
                }
            }
            if (on) {
                CHECK(moved_first == 1 && first_err < 0.5f, "chain links: the first link is %.1f units from its place at the held item (moved %d)", (double)first_err, moved_first);
                CHECK(last_err < 0.5f, "chain links (%s): the last link is %.1f units from its place on the way to the far end", sd ? "right" : "left", (double)last_err);
                CHECK(moved_any == 60, "chain links: %d link draws moved in three presents (60 wanted: the first present learns)", moved_any);
                // a second shot later: its learning present is not drawn (no jump from the game's place), the first shot of a run cannot know
                CHECK(hidden_any == (on == 2 ? 0 : 30), "chain links: %d draws hidden in the learning present (the first shot of a run: 0, a later one: all 30)", hidden_any);
                g_now += 40; hidden_any = 0;
                hand_set(sd, hand); g_chain_claw_seen = g_now;
                for (int i = 0; i < 6; i++) { float M[12]; rot_y(M, 0, 20 + dir[0] * (first + i * gap), -30 + dir[1] * (first + i * gap), -40 + dir[2] * (first + i * gap)); XrBodyDraw dl; uint64_t sl[18]; draw_init(&dl, sl, 1, 0x4574e000ull, 144, M); if (chain_rule(sl, &dl) == 2) hidden_any++; xr_body_after_draw(); }
                CHECK(hidden_any == 6, "chain links: the learning present of a second shot drew %d of 6 links at the game's place", 6 - hidden_any);
            } else CHECK(moved_any == 0 && hidden_any == 0, "chain links: LARECOMP_SSHD_FP_CHAIN=0 and %d draws moved, %d hidden", moved_any, hidden_any);
            CHECK(other_moved == 0, "chain links: another model on the line was moved (%d)", other_moved);
            CHECK(stray_moved == 0, "chain links: %d draws of the link model off the line were moved", stray_moved);
        }
        {   // TWO chains of mine at once (hanging from the right claw, the left one fired), the game hands 30 units apart: every link goes with its OWN hand's
            // transform, also the first links, which lie within 30 units of both lines
            memset(g_chain, 0, sizeof g_chain), memset(g_cg, 0, sizeof g_cg), g_cg_frame = 0;
            g_chain_on = 1, g_now += 200;
            float hand[2][12], Dh[2][12]; rot_y(hand[1], 0, 20, -30, -40), rot_y(hand[0], 0, -10, -30, -40), rot_y(Dh[1], 10, 25, 30, -8), rot_y(Dh[0], -14, -30, 22, -5);
            const float dr[2][3] = {{0.50f, 0.05f, -0.8646f}, {0.05f, 0.10f, -0.9937f}};   // (the left chain crosses the right one's line about 60 units out: links there are nearer to the OTHER hand's line)
            int wrong = 0, moved = 0; float worst = 0;
            for (int p = 0; p < 4; p++, g_now++) {
                for (int sd = 0; sd < 2; sd++) { hand_set(sd, hand[sd]); memcpy(g_hi_A[sd], Dh[sd], 48), g_hi_A_frame[sd] = g_now; memcpy(g_chain_D[sd].D, Dh[sd], 48), g_chain_D[sd].frame = g_now, xr_fp_hand_view(sd, g_chain_D[sd].MV); }
                g_chain_claw_seen = g_now, g_claw_t = true, g_claw_v[0] = 500, g_claw_v[1] = 0, g_claw_v[2] = -900;
                for (int sd = 1; sd >= 0; sd--) for (int i = 0; i < 20; i++) {
                    const float a = 30 + i * 25.0f, Lr = 30 + 19 * 25.0f, o0[3] = {hand[sd][3], hand[sd][7], hand[sd][11]};
                    const float bow = i < 5 ? (float)(5 - i) * 4.5f * (sd ? -1.0f : 1.0f) : 0;   // (the first links leave the claw's mouth, not the hand's origin: up to 22 units off the line, towards the other hand)
                    float M[12]; rot_y(M, 0, o0[0] + dr[sd][0] * a + bow, o0[1] + dr[sd][1] * a, o0[2] + dr[sd][2] * a);
                    XrBodyDraw dl; uint64_t sl[18];
                    draw_init(&dl, sl, 1, 0x4574e000ull, 144, M);
                    int r = chain_rule(sl, &dl);
                    const float *N = (const float *)(uintptr_t)sl[0] + 16;
                    if (p == 3) {
                        float w[3], E[3] = {o0[0] + dr[sd][0] * Lr, o0[1] + dr[sd][1] * Lr, o0[2] + dr[sd][2] * Lr}, t = a / Lr, err;
                        for (int k = 0; k < 3; k++) w[k] = Dh[sd][k * 4] * M[3] + Dh[sd][k * 4 + 1] * M[7] + Dh[sd][k * 4 + 2] * M[11] + Dh[sd][k * 4 + 3] - t * (Dh[sd][k * 4] * E[0] + Dh[sd][k * 4 + 1] * E[1] + Dh[sd][k * 4 + 2] * E[2] + Dh[sd][k * 4 + 3] - E[k]);
                        err = fabsf(N[3] - w[0]) + fabsf(N[7] - w[1]) + fabsf(N[11] - w[2]);
                        moved += r == 1; if (err > 5.0f) wrong++; if (err > worst) worst = err;   // (5 units: a bowed link's place along the line differs a little from the test's own reckoning; the other hand's transform is 50 units off)
                    }
                    xr_body_after_draw();
                }
            }
            CHECK(moved == 40 && wrong == 0, "two chains, hands 30 units apart: %d of 40 links moved, %d with the other hand's transform or off their place (worst %.1f units)", moved, wrong, (double)worst);
        }
        {   // the PARTNER's chain: a row of links that begins 1 m beside me, at no hand of mine, while my Clawshots are out and in my fists (my claw object at my
            // right game hand), more than a second after my last row: never moved and never hidden, in any present
            memset(g_chain, 0, sizeof g_chain), memset(g_cg, 0, sizeof g_cg), g_cg_frame = 0;
            g_chain_on = 1, g_now += 200;
            float hand[12], handl[12]; rot_y(hand, 0, 20, -30, -40), rot_y(handl, 0, -20, -30, -40);
            const float dir[3] = {0.2f, 0.1f, -0.9747f};
            int moved = 0, hidden = 0;
            for (int p = 0; p < 6; p++, g_now++) {
                hand_set(1, hand), hand_set(0, handl);
                memcpy(g_chain_D[1].D, D, 48), g_chain_D[1].frame = g_now, xr_fp_hand_view(1, g_chain_D[1].MV);
                memcpy(g_chain_D[0].D, D, 48), g_chain_D[0].frame = g_now, xr_fp_hand_view(0, g_chain_D[0].MV);
                g_chain_claw_seen = g_now;
                g_claw_t = true, g_claw_v[0] = 20, g_claw_v[1] = -30, g_claw_v[2] = -40;
                for (int i = 0; i < 20; i++) {
                    float M[12]; rot_y(M, 0, 120 + dir[0] * (30 + i * 40.0f), -30 + dir[1] * (30 + i * 40.0f), -40 + dir[2] * (30 + i * 40.0f));
                    XrBodyDraw dl; uint64_t sl[18];
                    draw_init(&dl, sl, 1, 0x4574e000ull, 144, M);
                    int r = chain_rule(sl, &dl);
                    moved += r == 1, hidden += r == 2;
                    xr_body_after_draw();
                }
            }
            CHECK(moved == 0 && hidden == 0, "chain: the partner's links 1 m beside me: %d moved, %d hidden in six presents (none wanted)", moved, hidden);
            // my Clawshots put away (no claw object): the rule does not run at all, also for a row at my own hand
            g_claw_t = false, moved = hidden = 0, g_now += 200;
            for (int p = 0; p < 3; p++, g_now++) {
                hand_set(1, hand), g_chain_claw_seen = g_now;
                for (int i = 0; i < 20; i++) { float M[12]; rot_y(M, 0, 20 + dir[0] * (30 + i * 20.0f), -30 + dir[1] * (30 + i * 20.0f), -40 + dir[2] * (30 + i * 20.0f)); XrBodyDraw dl; uint64_t sl[18]; draw_init(&dl, sl, 1, 0x4574e000ull, 144, M); int r = chain_rule(sl, &dl); moved += r == 1, hidden += r == 2; xr_body_after_draw(); }
            }
            CHECK(moved == 0 && hidden == 0, "chain: no claw object of mine and %d links moved, %d hidden", moved, hidden);
        }
        g_claw_t = false;
        g_chain_on = 1;
    }
    {   // the cost of the chain rule: 223 link draws a present (a long flight), 2000 presents; the average and the 99th percentile per present are printed (and must
        // stay far under a millisecond: a loose bound, the number is for the report)
        static double ms[2000];
        float D[12]; rot_y(D, 10, 25, 30, -8);
        float hand[12]; rot_y(hand, 0, 20, -30, -40);
        const float dir[3] = {0.2f, 0.1f, -0.9747f};
        memset(g_chain, 0, sizeof g_chain), memset(g_cg, 0, sizeof g_cg), g_cg_frame = 0;
        double base = 0;
        for (int pass = 0; pass < 2; pass++) {   // pass 0: the rule switched off (the test's own draw set-up alone), pass 1: on
        memset(g_chain, 0, sizeof g_chain), memset(g_cg, 0, sizeof g_cg), g_cg_frame = 0;
        g_chain_on = pass, g_chain_log = 0, g_now += 300;
        int moved = 0;
        for (int p = 0; p < 2000; p++, g_now++) {
            hand_set(1, hand);
            memcpy(g_chain_D[1].D, D, 48), g_chain_D[1].frame = g_now, xr_fp_hand_view(1, g_chain_D[1].MV);
            g_chain_claw_seen = g_now, g_claw_t = true, g_claw_v[0] = 20 + dir[0] * 1800, g_claw_v[1] = -30 + dir[1] * 1800, g_claw_v[2] = -40 + dir[2] * 1800;
            struct timespec t0, t1;
            timespec_get(&t0, TIME_UTC);
            for (int i = 0; i < 223; i++) {
                float M[12]; rot_y(M, 0, 20 + dir[0] * (8 + i * 8.0f), -30 + dir[1] * (8 + i * 8.0f), -40 + dir[2] * (8 + i * 8.0f));
                XrBodyDraw dl; uint64_t sl[18];
                draw_init(&dl, sl, 1, 0x4574e000ull, 144, M);
                moved += chain_rule(sl, &dl) == 1;
                xr_body_after_draw();
            }
            timespec_get(&t1, TIME_UTC);
            ms[p] = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        }
        double sum = 0; for (int p = 0; p < 2000; p++) sum += ms[p];
        for (int a = 1; a < 2000; a++) { double v = ms[a]; int b = a - 1; while (b >= 0 && ms[b] > v) ms[b + 1] = ms[b], b--; ms[b + 1] = v; }
        if (!pass) { base = sum / 2000; continue; }
        printf("chain rule cost: 223 link draws a present, 2000 presents: %.4f ms a present on average with the rule, %.4f without (the test's own draw set-up): the rule %.4f ms; 99th percentile with the rule %.4f ms; %d links moved\n", sum / 2000, base, sum / 2000 - base, ms[1979], moved);
        CHECK(moved >= 223 * 1990 && sum / 2000 - base < 0.5, "chain rule cost: %d links moved (wanted at least %d), %.3f ms a present", moved, 223 * 1990, sum / 2000 - base);
        }
        g_chain_on = 1;
    }
    printf("test_held_items: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
