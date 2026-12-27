// Co-op pose replay, the renderer's half (included by exec.c just before draw()). See runtime/coop/coop_pose.h for the whole design.
//
// After each of the game's draws, pose_after_draw() asks whether it was a piece of THIS player's Link: a skinned mesh (cbuf mask 0xd8, its bone palette in vertex
// constant buffer 3, the palette's rotations alone in buffer 4) or a piece fixed to one bone (mask 0x18 with depth writes: its matrix in buffer 0 after the
// projection). If so its bones are captured feet-relative for the partner (coop_pose_capture) and, when the partner's pose is there, the SAME draw (same pipeline,
// textures, buffers) is issued again with the partner's bones in a copy of the bone buffer (coop_pose_apply), the partner's hidden flag as the cull mode, and the
// skin hook's look. Works the same under multiview / stereo (the draw goes through draw_ again) and on Android (all of this is shared code).
//
// Identifying Link's draws, ported from TrofishDotRPM/SkyRecomp runtime/nvn/vulkan/exec.c (MIT, Copyright (c) Apolinario-coder and contributors; same game
// build, d824d4b1...): cbuf masks, `link_kind` sizes (coop_pose_link_kind), "the first bone is within 250 units of Link", "his model is loaded in one place"
// (link_range_note) and "what he carries goes where he goes" (link_carried).
#include "../../coop/coop_pose.h"

extern bool coop_pose_replay_on(void);
extern bool coop_pose_default_tint(float tint[8]);
extern bool xr_view_player(float pos[3], float *yaw);
extern bool xr_view_in_event(void);
extern bool xr_fp_hide_head(void);
#include "../../coop/coop_near.h"
#include "../../coop/coop_head.h"
#include "../../coop/coop_skin.h"

#define LINK_CBUFS 0xd8         // vertex constant buffers a skinned mesh of Link's uses
#define LINK_RIGID_CBUFS 0x18   // a piece fixed to one bone uses fewer; it writes depth, many effects don't
#define LINK_BONES_NEAR 250.0f  // the first bone of a mesh of Link's is within this of him
#define LINK_BIG_MESH_BYTES 8000      // bone buffers this big are his (nothing else that is skinned is that big)
#define LINK_MODEL_SLACK 0x100000ull  // how far from his big meshes in memory the rest of his model is
#define LINK_RIGID_ROT 24       // floats into a rigid piece's buffer 1 before its rotation
#define POSE_BUF_SIZE (4u << 20)
#define POSE_CAM_VIEW (MAIN_BASE + 0x5b30e78ull)  // the game's current 3x4 view matrix (rows), see pose_view

#include "../../coop/coop_arms.h"
#include "../../coop/coop_arms_glue.h"
#include "../../coop/coop_carried.h"
static uint64_t pose_moved0, pose_moved3;   // buffer 0 / 3 as this draw used it, where first person had replaced it (else 0)
// "my real arms": the mesh's matrix ids and bind positions (which of its matrices are arm, head ...)
static void pose_note_mesh(const CmdRec *r, bool indexed) {
    const uint8_t *ids = NULL, *pos = NULL;
    uint32_t ids_stride = 0, pos_stride = 0;
    const uint32_t first = (uint32_t)r->x[1], count = (uint32_t)r->x[2];
    if (indexed) return;
    for (int i = 0; i < 2 && i < st.nattrib; i++) {
        const uint32_t a = st.attrib[i], stream = (a >> 8) & 0x1F;
        if (stream >= 16 || stream >= (uint32_t)st.nstream) return;
        const uint32_t stride = st.stream[stream][0];
        if (!stride || !st.vbuf[stream].addr || (uint64_t)(first + count) * stride > st.vbuf[stream].size || (i == 0 && (a & 0xFF) != 0x0b)) return;
        const uint8_t *p = (const uint8_t *)(uintptr_t)st.vbuf[stream].addr + (a >> 13) + (size_t)first * stride;
        if (i == 0) ids = p, ids_stride = stride;
        else pos = p, pos_stride = stride;
    }
    if (ids && pos) coop_arms_note_mesh(ids, ids_stride, pos, pos_stride, count);
}
static Prog *g_pose_prog;      // what the last draw_ ran (null: it drew nothing)
static bool pose_drawing;      // the partner's draw is being issued: never captured, never hidden by first person
static bool pose_tint_on;
static float pose_tint[8];
static uint64_t link_lo = ~0ull, link_hi;  // where in memory his model's big meshes were last frame

static bool pose_unit_rows(const float *V) {
    for (int r = 0; r < 3; r++) if (fabsf(V[r * 4] * V[r * 4] + V[r * 4 + 1] * V[r * 4 + 1] + V[r * 4 + 2] * V[r * 4 + 2] - 1) > 2e-3f) return false;
    return true;
}

// The view matrix the bones are in: the game's camera (3x4 rows, main+0x5b30e78: Trofish's CAM_VIEW, the same build), read once per presented frame so that every draw of a
// frame converts with the same one. (The draw's own constant buffer 0 is not it: Link's shaders do not read buffer 0, and a rigid piece keeps its model matrix there.)
// A second source for the same matrix, in case the guest address is not it in some build: the view of the draws of the frame (a constant buffer 0 with the projection in
// its first 16 floats, row 3 = 0 0 -1 0, and the view at float 16; the most common one over a frame is the camera's: as runtime/xr/xr_body.c does it).
static struct { float v[12]; int n; } pose_vc[6];
static uint64_t pose_vc_frame;
static float pose_vmain[12];
static bool pose_vmain_ok;
static void pose_view_note(void) {
    const uint64_t now = renderer_present_count();
    if (now != pose_vc_frame) {
        int b = 0;
        for (int i = 1; i < 6; i++) if (pose_vc[i].n > pose_vc[b].n) b = i;
        if (pose_vc[b].n >= 3) memcpy(pose_vmain, pose_vc[b].v, sizeof pose_vmain), pose_vmain_ok = true;
        memset(pose_vc, 0, sizeof pose_vc);
        pose_vc_frame = now;
    }
    const Range *b0 = &st.ubuf[0][0];
    if (!b0->addr || b0->size < 112) return;
    const float *u = (const float *)(uintptr_t)b0->addr;
    if (!(fabsf(u[12]) < 1e-3f && fabsf(u[13]) < 1e-3f && fabsf(u[14] + 1) < 1e-3f && fabsf(u[15]) < 1e-3f && fabsf(u[0]) > 0.1f) || !pose_unit_rows(u + 16)) return;
    for (int i = 0; i < 6; i++) if (pose_vc[i].n && !memcmp(pose_vc[i].v, u + 16, 48)) { pose_vc[i].n++; return; }
    for (int i = 0; i < 6; i++) if (!pose_vc[i].n) { memcpy(pose_vc[i].v, u + 16, 48), pose_vc[i].n = 1; return; }
}
static bool pose_view(bool skinned, float view[12]);
// coop_near.h: the partner stands inside my head (first person): decided once a present
static bool pose_partner_too_near(uint64_t frame, const float me[3]) {
    static uint64_t at = ~0ull, off_until;
    static int on = -1;
    static bool inside;
    if (on < 0) {
        const char *e = getenv("LARECOMP_COOP_NEAR_HIDE"), *u = getenv("LARECOMP_COOP_NEAR_OFF_UNTIL");   // (tests: off, or off before a present)
        on = !e || *e != '0';
        off_until = u ? strtoull(u, NULL, 10) : 0;
    }
    if (frame == at) return inside;
    at = frame;
    static int live = -1;   // (tests: LARECOMP_COOP_NEAR_FILE=1: a file near_off in the data folder switches the hiding off while it is there)
    static bool off;
    if (live < 0) live = getenv("LARECOMP_COOP_NEAR_FILE") != NULL;
    if (live && frame % 30 == 0) { FILE *f = fopen("near_off", "r"); off = f != NULL; if (f) fclose(f); }
    CoopNearIn in = {.first_person = on && !off && frame >= off_until && xr_fp_hide_head(), .in_event = xr_view_in_event()};
    float m[12];
    const bool was = inside;
    inside = false;
    if (coop_pose_partner_feet(in.them) && pose_view(true, m)) {
        for (int i = 0; i < 3; i++) in.eye[i] = -(m[i] * m[3] + m[4 + i] * m[7] + m[8 + i] * m[11]), in.me[i] = me[i];
        inside = coop_near_update(&in, coop_pose_now_ms());
    }
    if (inside != was) LOG("[pose] partner %s (eye %.0f %.0f %.0f, them %.0f %.0f %.0f%s)\n", inside ? "too close: not drawn" : "drawn again", in.eye[0], in.eye[1], in.eye[2],
                         in.them[0], in.them[1], in.them[2], in.in_event ? ", story scene" : "");
    return inside;
}
static bool pose_view(bool skinned, float view[12]) {
    static uint64_t frame = ~0ull, good_frame;
    static float v[12];
    static bool ok;
    static uint64_t n_ok, n_bad;
    (void)skinned;
    const uint64_t now = renderer_present_count();
    if (now != frame) {
        frame = now;
        const float *g = xr_view_game_cam();  // (the render thread: as it was when this frame was queued)
        float t[12];
        memcpy(t, g, sizeof t);  // (one copy: the game thread may be writing it)
        if (pose_unit_rows(t)) { memcpy(v, t, sizeof v), good_frame = now, ok = true, n_ok++; }
        else {
            n_bad++;
            static int told;
            if (told++ < 8) {
                LOG("[pose] camera at main+0x5b30e78 is not a view matrix (present %llu):", (unsigned long long)now);
                for (int i = 0; i < 12; i++) LOG(" %.4f", t[i]);
                LOG("  (good %llu, bad %llu so far)\n", (unsigned long long)n_ok, (unsigned long long)n_bad);
            }
        }
        if (now % 600 == 0) LOG("[pose] camera matrix: %llu frames good, %llu bad\n", (unsigned long long)n_ok, (unsigned long long)n_bad);
    }
    if (ok && now - good_frame < 90) { memcpy(view, v, sizeof v); return true; }  // (a bad frame uses the last good one)
    if (pose_vmain_ok) {
        static int told;
        if (told++ < 3) LOG("[pose] using the view of the frame's draws instead of the camera address\n");
        memcpy(view, pose_vmain, sizeof pose_vmain);
        return true;
    }
    return false;
}

static float pose_my_yaw;
static bool pose_my_pos(float me[3]) {
    static uint64_t frame = ~0ull;
    static float p[3], yaw;
    static bool ok;
    const uint64_t now = renderer_present_count();
    if (now != frame) {
        frame = now;
        ok = xr_view_player(p, &yaw);
    }
    if (ok) memcpy(me, p, sizeof p), pose_my_yaw = yaw;
    return ok;
}

// What he carries is loaded apart from his body: which of it is his is decided in runtime/coop/coop_carried.h.
static bool link_carried(uint32_t vertices, uint64_t vb, const float m[12], const float view[12], const float me[3]) {
    static CoopCarried c;
    float off[3];  // where it is in the world, from his feet (the view's rotation is orthonormal: its transpose undoes it)
    for (int k = 0; k < 3; k++) {
        float w = 0;
        for (int r = 0; r < 3; r++) w += view[r * 4 + k] * (m[r * 4 + 3] - view[r * 4 + 3]);
        off[k] = w - me[k];
    }
    CoopCarriedSaid said = {0};
    const bool his = coop_carried(&c, renderer_present_count(), vertices, vb, off, me, &said);
    if (said.why && getenv("LARECOMP_COOP_TEST"))
        LOG("[pose] carried: %u vertices at %llx: %s (walked %.0f, moved %.0f relative to him)\n", vertices, (unsigned long long)vb, said.why, said.walked, said.slipped);
    if (!his && coop_sword_model(vertices)) {   // (the fault to see again: this sword is missing for both players)
        static uint64_t told[8]; static int n; bool have = false;
        for (int i = 0; i < n; i++) have |= told[i] == vb;
        if (!have && n < 8) { told[n++] = vb; LOG("[pose] FAULT sword: a %u-vertex sword piece near me is not taken for mine (%.0f %.0f %.0f from my feet): the partner does not see it, nor do I see theirs\n", vertices, off[0], off[1], off[2]); }
    }
    return his;
}

// Whether a rigid piece's buffer 1 holds its rotation at LINK_RIGID_ROT (most do; not all: the eyes keep something else).
static bool pose_rigid_rot_copy(const float *m, const Range *b) {
    if (b->size < (LINK_RIGID_ROT + 12) * 4) return false;
    const float *r = (const float *)(uintptr_t)b->addr + LINK_RIGID_ROT;
    for (int i = 0; i < 12; i++)
        if (fabsf(r[i] - (i % 4 == 3 ? 0 : m[i])) > 1e-3f) return false;
    return true;
}
// The cull mode for a piece of the partner's: everything (3) if theirs is hidden; if this one is hidden and theirs is not, back faces, as his other pieces.
static uint8_t pose_cull(uint8_t mine, bool their_hidden) { return their_hidden ? 3 : mine == 3 ? 2 : mine; }
// A piece that may be drawn for another when the partner's Link has that instead: an open hand (744) and the one gripping a sword (750).
static uint32_t pose_stand_in(uint32_t vertices, bool rigid) { return !rigid ? 0 : vertices == 744 ? 750 : vertices == 750 ? 744 : 0; }

// LARECOMP_COOP_TEST=1: the first Link-shaped draws and what became of each, once per kind (what a missing piece is)
static void pose_trace(const char *what, bool skinned, uint32_t vertices, uint32_t nbones, float dist, uint64_t vb) {
    static int test = -1, n;
    static uint64_t seen[256];
    if (test < 0) test = getenv("LARECOMP_COOP_TEST") != NULL;
    if (!test || n >= 256) return;
    const uint64_t key = (uint64_t)vertices << 20 ^ (uint64_t)(skinned ? 1 : 0) << 19 ^ (uint64_t)nbones << 3 ^ (uint64_t)what[0] ^ (uint64_t)what[1] << 8;
    for (int i = 0; i < n; i++) if (seen[i] == key) return;
    seen[n++] = key;
    LOG("[pose] %s draw %u vertices, %u bones, first bone %.0f from him, vb %+lld KB from his model (%llx..%llx), cbufs %u %u %u %u %u: %s\n", skinned ? "skinned" : "rigid", vertices, nbones, dist,
        link_hi ? (long long)((int64_t)vb - (int64_t)link_lo) / 1024 : 0, (unsigned long long)link_lo, (unsigned long long)link_hi, (unsigned)st.ubuf[0][0].size, (unsigned)st.ubuf[0][1].size,
        (unsigned)st.ubuf[0][2].size, (unsigned)st.ubuf[0][3].size, (unsigned)st.ubuf[0][4].size, what);
}

static bool in_range_of_model(uint64_t vb) { return vb + LINK_MODEL_SLACK >= link_lo && vb <= link_hi + LINK_MODEL_SLACK; }
static void pose_after_draw(CmdRec *r, bool indexed) {
    Prog *pr = g_pose_prog;
    g_pose_prog = NULL;
    if (!pr || pose_drawing || !in_pass || !st.rt.depth || !g_is_skyward_100) return;
    if (coop_pose_replay_on()) pose_view_note();
    {   // LARECOMP_COOP_TEST: what Link's big skinned meshes look like to this renderer (their cbuf mask, sizes), once per kind
        static int test = -1, nb;
        static uint32_t seen[32];
        if (test < 0) test = getenv("LARECOMP_COOP_TEST") != NULL;
        if (test && nb < 32 && st.ubuf[0][3].size >= LINK_BIG_MESH_BYTES && st.ubuf[0][3].size % 48 == 0) {
            const uint32_t key = pr->vi->cbuf_mask * 31u + (uint32_t)r->x[2];
            int i = 0;
            while (i < nb && seen[i] != key) i++;
            if (i == nb) {
                seen[nb++] = key;
                LOG("[pose] big palette draw: %u vertices, cbuf_mask %#x, ds1 %d, palette %u bytes (buffer 3), buffer sizes %u %u %u %u %u, vi sizes %u %u %u %u %u %u %u %u\n", (uint32_t)r->x[2],
                    pr->vi->cbuf_mask, st.ds[1], (unsigned)st.ubuf[0][3].size, (unsigned)st.ubuf[0][0].size, (unsigned)st.ubuf[0][1].size, (unsigned)st.ubuf[0][2].size, (unsigned)st.ubuf[0][3].size,
                    (unsigned)st.ubuf[0][4].size, pr->vi->cbuf_size[0], pr->vi->cbuf_size[1], pr->vi->cbuf_size[2], pr->vi->cbuf_size[3], pr->vi->cbuf_size[4], pr->vi->cbuf_size[5], pr->vi->cbuf_size[6],
                    pr->vi->cbuf_size[7]);
            }
        }
    }
    {   // LARECOMP_COOP_TEST: any draw of one of Link's mesh sizes, whatever its constant buffers: the mask and sizes this build gives his meshes (once per size and mask)
        static int test = -1, nb;
        static uint64_t seen[48];
        if (test < 0) test = getenv("LARECOMP_COOP_TEST") != NULL;
        const uint32_t vx = (uint32_t)r->x[2];
        if (test && nb < 48 && (vx == 3162 || vx == 2664 || vx == 684 || vx == 948 || vx == 1476 || vx == 2172 || vx == 606 || vx == 1860 || vx == 735)) {
            const uint64_t key = (uint64_t)vx << 32 | pr->vi->cbuf_mask;
            int i = 0;
            while (i < nb && seen[i] != key) i++;
            if (i == nb) {
                seen[nb++] = key;
                LOG("[pose] Link-sized draw: %u vertices, cbuf_mask %#x, ds1 %d, buffer sizes %u %u %u %u %u %u %u, vbuf0 %llx, in_pass %d depth %d\n", vx, pr->vi->cbuf_mask, st.ds[1], (unsigned)st.ubuf[0][0].size,
                    (unsigned)st.ubuf[0][1].size, (unsigned)st.ubuf[0][2].size, (unsigned)st.ubuf[0][3].size, (unsigned)st.ubuf[0][4].size, (unsigned)st.ubuf[0][5].size, (unsigned)st.ubuf[0][6].size,
                    (unsigned long long)st.vbuf[0].addr, in_pass, st.rt.depth != NULL);
            }
        }
    }
    // (the masks Link's programs have on a phone are exactly 0xd8 and 0x18; a superset is accepted in case another build adds a bit: the size table and the model range decide)
    const bool skinned = (pr->vi->cbuf_mask & LINK_CBUFS) == LINK_CBUFS;
    if (!skinned && !((pr->vi->cbuf_mask & LINK_RIGID_CBUFS) == LINK_RIGID_CBUFS && st.ds[1])) return;
    if (!coop_pose_replay_on()) return;
    coop_pose_diag(COOP_POSE_DIAG_MASKED);
    Range *bones = &st.ubuf[0][skinned ? 3 : 0];
    const uint32_t first = skinned ? 0 : 16;  // floats before the first matrix
    if (!bones->addr || bones->size < (first + 12) * 4 || (skinned && bones->size % 48 >= 256)) { coop_pose_diag(COOP_POSE_DIAG_BAD_BUFFER); pose_trace("bad bone buffer", skinned, (uint32_t)r->x[2], 0, 0, st.vbuf[0].addr); return; }
    const uint32_t nbones = skinned ? (uint32_t)bones->size / 48 : 1, vertices = (uint32_t)r->x[2];
    float me[3], view[12];
    if (!pose_my_pos(me)) { coop_pose_diag(COOP_POSE_DIAG_NO_PLAYER); return; }
    if (!pose_view(skinned, view)) { coop_pose_diag(COOP_POSE_DIAG_NO_VIEW); pose_trace("no view", skinned, vertices, nbones, 0, st.vbuf[0].addr); return; }
    const float *src = (const float *)(uintptr_t)bones->addr;
    float d[3];
    for (int i = 0; i < 3; i++) d[i] = src[first + i * 4 + 3] - (view[i * 4] * me[0] + view[i * 4 + 1] * me[1] + view[i * 4 + 2] * me[2] + view[i * 4 + 3]);
    const float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (dist > LINK_BONES_NEAR) { coop_pose_diag(COOP_POSE_DIAG_NOT_NEAR); pose_trace("not near", skinned, vertices, nbones, dist, st.vbuf[0].addr); return; }
    const uint64_t vb = st.vbuf[0].addr, frame = renderer_present_count();
    const bool big = skinned && bones->size >= LINK_BIG_MESH_BYTES && coop_pose_link_kind(vertices, false) != COOP_KIND_NONE;
    {   // where his model is: his big meshes' vertices, the last frame's
        static uint64_t range_frame = ~0ull, next_lo = ~0ull, next_hi;
        if (frame != range_frame) {
            range_frame = frame;
            if (next_hi) link_lo = next_lo, link_hi = next_hi;
            next_lo = ~0ull, next_hi = 0;
        }
        if (big) {
            if (vb < next_lo) next_lo = vb;
            if (vb > next_hi) next_hi = vb;
        }
    }
    if (link_hi) coop_pose_note_model(link_lo, link_hi);
    // His face in a story scene's close-up is another model, somewhere else in memory, in no table: it is told by sitting on his head (coop_head.h).
    const int kind = coop_pose_link_kind(vertices, !skinned);
    bool on_head = false;
    {
        float m[12];
        const float *p = src + first;
        for (int r_ = 0; r_ < 3; r_++)
            for (int c = 0; c < 4; c++) {
                const float t0 = p[c] - (c == 3 ? view[3] : 0), t1 = p[4 + c] - (c == 3 ? view[7] : 0), t2 = p[8 + c] - (c == 3 ? view[11] : 0);
                m[r_ * 4 + c] = view[r_] * t0 + view[4 + r_] * t1 + view[8 + r_] * t2;
            }
        if (kind == COOP_KIND_HAIR || kind == COOP_KIND_FACE) {
            if (skinned && nbones < COOP_HEAD_BONES) coop_skin_head_note(m, frame);
        } else if (kind == COOP_KIND_NONE && !big && (!skinned || nbones >= 8))
            on_head = coop_skin_head_has(vb, vertices, !skinned, m, frame);
    }
    // Near him is not enough: save statues, villagers. What else is his has its vertices close to those of his big meshes.
    if (!link_hi) { coop_pose_diag(COOP_POSE_DIAG_NOT_HIS); pose_trace("his model's place not known yet", skinned, vertices, nbones, dist, vb); return; }
    if (!big && !on_head && !in_range_of_model(vb) && (skinned || !link_carried(vertices, vb, src + first, view, me))) { coop_pose_diag(COOP_POSE_DIAG_NOT_HIS); pose_trace("not his", skinned, vertices, nbones, dist, vb); return; }
    const uint16_t tag = (uint16_t)(int64_t)(((int64_t)vb - (int64_t)link_lo) >> 12);
    const bool hidden = st.poly[0] == 3;  // (drawn with every face culled: his blade in its sheath)
    if (skinned && nbones >= COOP_ARMS_BODY_NBONES) pose_note_mesh(r, indexed);
    {   // where first person put this piece (a thing in a hand: not his body, whose replaced palettes only hide things)
        const uint64_t moved = !skinned ? pose_moved0 : coop_pose_link_kind(vertices, false) == COOP_KIND_NONE && nbones < COOP_ARMS_BODY_NBONES ? pose_moved3 : 0;
        coop_arms_note_moved(moved ? (const float *)(uintptr_t)moved + first : NULL);
    }
    if (!on_head) {   // (a close-up face is not sent: the partner's screen carries its own, coop_head.h)
        coop_pose_capture(frame, vertices, tag, !skinned, hidden, src + first, nbones, view, me, pose_my_yaw);
        coop_pose_diag(COOP_POSE_DIAG_CAPTURED);
    }
    pose_trace(coop_pose_have() ? "captured, partner there" : "captured", skinned, vertices, nbones, dist, vb);
    if (!coop_pose_have() || pose_partner_too_near(frame, me)) return;   // (not drawn at all, any pass: body, hair, hands, what they hold, shadow)

    // ---- the partner's: this draw again, with a copy of the bones moved to their pose (each copy its own address: copies of one address are shared within a submission)
    static uint8_t *buf;
    static uint32_t used;
    if (!buf) buf = malloc(POSE_BUF_SIZE);
    const uint32_t size = ((uint32_t)bones->size + 255u) & ~255u;
    if (!buf || size > POSE_BUF_SIZE / 4) return;
    if (used + size > POSE_BUF_SIZE) used = 0, guest_copy_flush();
    float *dst = (float *)(buf + used);
    used += size;
    memcpy(dst, src, bones->size);
    // Their rotations alone, for shading: a skinned mesh's in buffer 4, a rigid piece's in buffer 1 at float 24 (after two matrices that are not his)
    Range *rots = skinned ? &st.ubuf[0][4] : &st.ubuf[0][1];
    const uint32_t rfirst = skinned ? 0 : LINK_RIGID_ROT;
    float *rdst = NULL;
    if (rots->addr && (skinned ? rots->size == bones->size : pose_rigid_rot_copy(src + first, rots))) {
        const uint32_t rsize = ((uint32_t)rots->size + 255u) & ~255u;
        if (used + rsize > POSE_BUF_SIZE) used = 0, guest_copy_flush();
        if (used + rsize <= POSE_BUF_SIZE && (float *)(buf + used) != dst) {
            rdst = (float *)(buf + used);
            used += rsize;
            memcpy(rdst, (const void *)(uintptr_t)rots->addr, rots->size);  // (a rigid piece's has more in it)
        }
    }
    bool their_hidden = false;
    if (on_head) {   // this player's own close-up face, on the partner's head
        float theirs[12], mine[12], world[12], T[12];
        coop_skin_head_last(world);
        coop_head_mul(view, world, mine);
        if (!coop_pose_partner_head(view, theirs, &their_hidden) || !coop_head_carry(theirs, mine, src + first, T)) return;
        for (uint32_t i = 0; i < nbones; i++) {
            coop_head_mul(T, src + first + i * 12, dst + first + i * 12);
            if (!rdst) continue;
            float turned[12];   // (the rotations alone: only the 3x3 turns)
            coop_head_mul(T, rdst + rfirst + i * 12, turned);
            for (int k = 0; k < 12; k++) if (k % 4 != 3) rdst[rfirst + i * 12 + k] = turned[k];
        }
    } else if (!coop_pose_apply(frame, vertices, tag, pose_stand_in(vertices, !skinned), !skinned, dst + first, rdst ? rdst + rfirst : NULL, nbones, view, &their_hidden)) {
        coop_pose_diag(COOP_POSE_DIAG_UNMATCHED);  // (a piece their Link is not drawing, a hand gripping a sword when theirs is not: none)
        pose_trace("partner has no such piece", skinned, vertices, nbones, dist, vb);
        return;
    }
    {   // LARECOMP_COOP_TEST: how each kind of part is replayed (the partner's hidden flag, this draw's cull and depth state, its blend)
        static int test = -1, n;
        static uint64_t seen[64];
        if (test < 0) test = getenv("LARECOMP_COOP_TEST") != NULL;
        const uint64_t key = (uint64_t)vertices << 16 | (uint64_t)their_hidden << 15 | (uint64_t)hidden << 14 | (uint64_t)st.poly[0] << 8 | (uint64_t)st.ds[0] << 6 | (uint64_t)st.ds[1] << 5 | (uint64_t)st.ds[2];
        int i = 0;
        while (test && i < n && seen[i] != key) i++;
        if (test && i == n && n < 64) {
            seen[n++] = key;
            LOG("[pose] replay %s %u vertices: theirs hidden %d, mine hidden %d, cull %d front-face %d, depth test %d write %d func %d, blend %d, color targets %d\n", skinned ? "skinned" : "rigid", vertices, their_hidden, hidden,
                st.poly[0], st.poly[1], st.ds[0], st.ds[1], st.ds[2], st.color_state[0] & 1, st.rt.ncolor);
        }
    }
    // the look of this part (the skin hook, runtime/coop/coop_skin.c: Zelda), else the plain default tint if one was asked for
    CoopPoseSkin res;
    memset(&res, 0, sizeof res);
    const CoopPoseSkinHook *hook = coop_pose_skin_hook();
    CoopPoseDraw cd;
    if (hook) {
        memset(&cd, 0, sizeof cd);
        cd.vertices = vertices, cd.tag = tag, cd.rigid = !skinned, cd.hidden = their_hidden, cd.kind = on_head ? COOP_KIND_FACE : coop_pose_piece_kind(vertices, !skinned, tag), cd.nbones = nbones;
        cd.bones = dst + first;
        for (int i = 0; i < pr->fi->ntex && i < 8; i++) cd.tex[cd.ntex++] = shader_texture_object(1, &pr->fi->tex[i]);
        hook->begin(&cd, &res);
        if (res.skip) { if (hook->end) hook->end(&cd); return; }
    } else if (coop_pose_default_tint(res.tint)) res.use_tint = true;

    const Range saved = *bones, saved_rots = *rots, saved_vb = st.vbuf[0];
    const uint8_t cull = st.poly[0];
    bones->addr = (uint64_t)(uintptr_t)dst;
    if (rdst) rots->addr = (uint64_t)(uintptr_t)rdst;
    st.poly[0] = pose_cull(cull, their_hidden);
    CmdRec *rr = r;
    uint8_t rec[512] __attribute__((aligned(8)));
    if (res.vbuf_addr && res.vbuf_size) st.vbuf[0].addr = res.vbuf_addr, st.vbuf[0].size = res.vbuf_size;
    if (res.vertices && r->size <= sizeof rec) memcpy(rec, r, r->size), rr = (CmdRec *)rec, rr->x[2] = res.vertices;
    pose_tint_on = res.use_tint;
    if (res.use_tint) memcpy(pose_tint, res.tint, sizeof pose_tint);
    pose_swap_from = (NvnTexture *)res.tex_from, pose_swap_to = (NvnTexture *)res.tex_to;
    pose_drawing = true;
    draw_(rr, indexed);
    g_pose_prog = NULL;
    pose_drawing = pose_tint_on = false;
    pose_swap_from = pose_swap_to = NULL;
    *bones = saved, *rots = saved_rots, st.vbuf[0] = saved_vb;
    st.poly[0] = cull;
    coop_pose_stat_replayed(frame);
    if (hook && hook->end) hook->end(&cd);
}
