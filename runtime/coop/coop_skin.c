// Shared by the P2 renderer path (zelda_skin.c) and the pose-replay path (coopreplay's replay calls coop_skin_* per replayed draw). See coop_skin.h and sshd/docs/zelda-skin.md.
// The table (work/zelda_skin/retarget.bin, made by sshd/tools/zelda_skin/make_retarget.py from the player's own game dump) maps every matrix id of Zelda's five models to terms
//     P'_j = sum_i w_i * P_link[m_i] * N_ij        (P_link = the live, view-multiplied palette entry of one of Link's 19 bones)
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "coop_pose.h"
#include "coop_skin.h"
#include "coop_head.h"
#include "zelda_skin.h"
#include "coop_sshd.h"
#include "sshd_wire.h"

#define MAXN 512
static int g_nmod;
typedef struct { uint32_t lm; float w; float N[12], Nl[12]; } Term;   // N: vertices in model space, Nl: in the node's local space (single-node matrix ids)
typedef struct { uint16_t mid, nterms; uint32_t first; } Entry;
typedef struct { char name[17]; uint32_t nmtx, nent; Entry *e; Term *t; } Model;

static Model g_mod[8];
static float g_rest[COOP_SKIN_NLINK][12];
// ---------------------------------------------------------------------------------------------------------------- the table
bool coop_skin_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("[zskin] table %s: not found\n", path); return false; }
    char magic[4]; uint32_t nm;
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "ZSK2", 4) || fread(&nm, 4, 1, f) != 1 || nm > 8 || fread(g_rest, 4, COOP_SKIN_NLINK * 12, f) != COOP_SKIN_NLINK * 12) { fclose(f); LOG("[zskin] table %s: bad header\n", path); return false; }
    for (uint32_t i = 0; i < nm; i++) {
        Model *m = &g_mod[g_nmod];
        char nm16[16];
        if (fread(nm16, 1, 16, f) != 16) break;
        memcpy(m->name, nm16, 16); m->name[16] = 0;
        uint32_t hdr[2];
        if (fread(hdr, 4, 2, f) != 2) break;
        m->nmtx = hdr[0], m->nent = hdr[1];
        m->e = calloc(m->nent, sizeof(Entry));
        size_t cap = 64, nt = 0;
        m->t = malloc(cap * sizeof(Term));
        for (uint32_t k = 0; k < m->nent; k++) {
            uint16_t h[2];
            if (fread(h, 2, 2, f) != 2) goto bad;
            m->e[k].mid = h[0], m->e[k].nterms = h[1], m->e[k].first = (uint32_t)nt;
            for (int q = 0; q < h[1]; q++) {
                if (nt == cap) m->t = realloc(m->t, (cap *= 2) * sizeof(Term));
                if (fread(&m->t[nt].lm, 4, 1, f) != 1 || fread(&m->t[nt].w, 4, 1, f) != 1 || fread(m->t[nt].N, 4, 12, f) != 12 || fread(m->t[nt].Nl, 4, 12, f) != 12) goto bad;
                nt++;
            }
        }
        g_nmod++;
    }
    fclose(f);
    LOG("[zskin] table %s: %d models:", path, g_nmod);
    for (int i = 0; i < g_nmod; i++) LOG(" %s(%u matrices)", g_mod[i].name, g_mod[i].nmtx);
    LOG("\n");
    return g_nmod > 0;
bad:
    fclose(f);
    LOG("[zskin] table %s: truncated\n", path);
    return false;
}

// ---------------------------------------------------------------------------------------------------------------- 3x4 math (row-major, implicit last row 0 0 0 1)
void coop_skin_mul34(const float *A, const float *B, float *C) {
    float o[12];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
            o[r * 4 + c] = A[r * 4] * B[c] + A[r * 4 + 1] * B[4 + c] + A[r * 4 + 2] * B[8 + c] + (c == 3 ? A[r * 4 + 3] : 0.0f);
    memcpy(C, o, sizeof o);
}
void coop_skin_inv_rigid(const float *V, float *O) {   // rotation + translation only
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) O[r * 4 + c] = V[c * 4 + r];
    for (int r = 0; r < 3; r++) O[r * 4 + 3] = -(O[r * 4] * V[3] + O[r * 4 + 1] * V[7] + O[r * 4 + 2] * V[11]);
}
void coop_skin_world_pos(const float *V, const float *m, float *w) {   // translation of palette matrix m (view space) -> world
    float t[3] = {m[3] - V[3], m[7] - V[7], m[11] - V[11]};
    for (int c = 0; c < 3; c++) w[c] = V[c] * t[0] + V[4 + c] * t[1] + V[8 + c] * t[2];
}


int coop_skin_model_for(uint32_t palette_n) {
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].nmtx == palette_n) return i;
    return -1;
}
const char *coop_skin_model_name(int model) { return model >= 0 && model < g_nmod ? g_mod[model].name : "?"; }

void coop_skin_link_world(const float *pal, const float *view, int link_is_skin, float W[COOP_SKIN_NLINK][12]) {
    float Vi[12];
    coop_skin_inv_rigid(view, Vi);
    for (int i = 0; i < COOP_SKIN_NLINK; i++) {
        float P[12];
        coop_skin_mul34(Vi, pal + i * 12, P);
        if (link_is_skin) coop_skin_mul34(P, g_rest[i], W[i]); else memcpy(W[i], P, sizeof P);
    }
}

static float g_hand[2][12];
static bool g_hand_on[2];
void coop_skin_set_hand(int side, const float W[12]) {
    if (side < 0 || side > 1) return;
    g_hand_on[side] = W != NULL;
    if (!W) return;
    memcpy(g_hand[side], W, sizeof g_hand[side]);
    for (int c = 0; c < 3; c++) {   // (no scale of the game's in the virtual forearm: the table has its own)
        float l = sqrtf(W[c] * W[c] + W[4 + c] * W[4 + c] + W[8 + c] * W[8 + c]);
        if (l > 1e-4f) for (int r = 0; r < 3; r++) g_hand[side][r * 4 + c] /= l;
    }
    for (int r = 0; r < 3; r++) g_hand[side][r * 4 + 3] -= g_hand[side][r * 4] * 26.5f;   // the forearm bone that would hold this hand straight: elbow behind the wrist
}

bool coop_skin_build(int model, const float W[COOP_SKIN_NLINK][12], const float *view, int z_local, const float *orig, uint32_t n, float *out) {
    if (model < 0 || model >= g_nmod || n > MAXN) return false;
    Model *m = &g_mod[model];
    memcpy(out, orig, n * 48);
    float P[COOP_SKIN_NLINK][12];
    for (int i = 0; i < COOP_SKIN_NLINK; i++) coop_skin_mul34(view, W[i], P[i]);
    for (int s = 0; s < 2; s++)
        if (g_hand_on[s] && !strcmp(m->name, s ? "Zelda_handR" : "Zelda_handL")) coop_skin_mul34(view, g_hand[s], P[s ? 5 : 3]);
    for (uint32_t k = 0; k < m->nent; k++) {
        const Entry *e = &m->e[k];
        if (e->mid >= n) continue;
        float acc[12] = {0};
        for (int q = 0; q < e->nterms; q++) {
            const Term *t = &m->t[e->first + q];
            float r[12];
            coop_skin_mul34(P[t->lm], z_local ? t->Nl : t->N, r);
            for (int i = 0; i < 12; i++) acc[i] += t->w * r[i];
        }
        memcpy(out + e->mid * 12, acc, sizeof acc);
    }
    return true;
}
void coop_skin_rot_only(float *pal, uint32_t n) { for (uint32_t i = 0; i < n; i++) pal[i * 12 + 3] = pal[i * 12 + 7] = pal[i * 12 + 11] = 0.0f; }

const float *coop_skin_rest(int bone) { return g_rest[bone]; }

// The pieces on the local player's head (coop_head.h), for the pose replay (exec_pose.inc) and the local Zelda (zelda_skin.c): both on the render thread.
static CoopHead g_head;
void coop_skin_head_note(const float m[12], uint64_t now) { coop_head_note(&g_head, m, now); }
void coop_skin_head_last(float m[12]) { memcpy(m, g_head.last, sizeof g_head.last); }
bool coop_skin_head_has(uint64_t vbuf, uint32_t vertices, bool rigid, const float m[12], uint64_t now) {
    const bool on = coop_head_has(&g_head, rigid ? 0 : coop_head_key(vbuf, vertices), vertices, m, now);
    if (on) {
        static uint32_t told[32];
        static int n;
        int i = 0;
        while (i < n && told[i] != vertices) i++;
        if (i == n && n < 32) told[n++] = vertices, LOG("[zskin] f%llu: %u vertices (%s), in no table, are on his head (at %.1f %.1f %.1f)\n", (unsigned long long)now, vertices, rigid ? "rigid" : "skinned", m[3], m[7], m[11]);
    }
    return on;
}
int coop_skin_model_by_name(const char *name) { for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, name)) return i; return -1; }

// ---------------------------------------------------------------------------------------------------------------- the Zelda look on the pose replay (coop_pose.h skin hook)
// LARECOMP_COOP_SKIN=zelda: the replayed partner (Link's own pieces drawn with the partner's bones) is recoloured piece by piece: rose-pink dress for the shirt, sleeves and tunic, sky-blue sash for the tabard,
// white-rose hem and legs, gold belt, blonde hair; face, eyes and hands keep their own (warm) skin. This is the quick win: the body stays Link's. The real Zelda mesh on the replayed bones
// is zelda_skin.c's table + coop_skin_build() applied to Zelda's own draws (see sshd/docs/zelda-skin.md section 5); CoopPoseSkin.vbuf_* (a replacement mesh) is not used here.
static void zelda_begin(const CoopPoseDraw *d, CoopPoseSkin *res) {
    if (d->hidden) return;
    float c[8] = {0};
    switch (d->kind) {
        case COOP_KIND_SHIRT: case COOP_KIND_SLEEVES: case COOP_KIND_TUNIC: c[0] = 1.55f, c[1] = 0.80f, c[2] = 1.00f, c[3] = 0.80f, c[4] = 0.10f, c[5] = 0.03f, c[6] = 0.05f; break;
        case COOP_KIND_TABARD: c[0] = 0.70f, c[1] = 0.95f, c[2] = 1.60f, c[3] = 0.75f, c[4] = 0.00f, c[5] = 0.04f, c[6] = 0.10f; break;
        case COOP_KIND_LOWER: case COOP_KIND_LEGS: c[0] = 1.40f, c[1] = 1.00f, c[2] = 1.10f, c[3] = 0.55f, c[4] = 0.10f, c[5] = 0.05f, c[6] = 0.05f; break;
        case COOP_KIND_BELT: case COOP_KIND_BUCKLE: c[0] = 1.60f, c[1] = 1.30f, c[2] = 0.60f, c[3] = 0.60f; break;
        case COOP_KIND_HAIR: c[0] = 1.75f, c[1] = 1.40f, c[2] = 0.55f, c[3] = 0.85f, c[4] = 0.12f, c[5] = 0.08f, c[6] = 0.0f; break;
        default: return;   // face, eyes, hands, hat, held things: untouched (warm skin stays)
    }
    c[7] = 1.0f;
    res->use_tint = true;
    memcpy(res->tint, c, sizeof c);
}
// Who gets the Zelda colours: the partner's own choice ("Appear as" in the Multiplayer menu / join, sent in every state) by default.
// LARECOMP_COOP_SKIN=zelda forces them on (tests without a partner state), =link or =off forces them off.
static int g_skin_force = -1;   // -1 follow the partner's look, 0 off, 1 on
static void skin_env(void) {   // (again on first use: on Android the app reads sshd.env after the constructors ran)
    static _Atomic bool done;
    if (done) return;
    done = true;
    const char *e = getenv("LARECOMP_COOP_SKIN");
    if (e && !strcmp(e, "zelda")) g_skin_force = 1;
}
bool coop_skin_zelda_wanted(void) { skin_env(); return g_skin_force == 1 || (g_skin_force < 0 && coop_sshd_partner_look() == SSHD_ROLE_ZELDA); }
static void zelda_begin_follow(const CoopPoseDraw *d, CoopPoseSkin *res) {
    if (!coop_skin_zelda_wanted()) return;
    if (zskin_replay_piece(d, res)) return;   // her own mesh is drawn instead (zelda_skin.c); until it is, and without the table, the recolour below
    // Her own mesh is on its way (the table is there): plain Link until she is drawn, never the pink one (the recolour looks like a broken figure)
    if (!zskin_mesh_coming()) zelda_begin(d, res);
}
__attribute__((constructor)) static void coop_skin_register(void) {
    const char *e = getenv("LARECOMP_COOP_SKIN");
    if (e && !strcmp(e, "zelda")) g_skin_force = 1;
    else if (e && (!strcmp(e, "link") || !strcmp(e, "off") || !strcmp(e, "0"))) g_skin_force = 0;
    static const CoopPoseSkinHook h = {zelda_begin_follow, NULL};
    coop_pose_set_skin_hook(&h);
    LOG("[zskin] pose replay skin hook: Zelda colours %s\n", g_skin_force == 1 ? "forced on (LARECOMP_COOP_SKIN=zelda)" : g_skin_force == 0 ? "off (LARECOMP_COOP_SKIN)" : "when the partner appears as Zelda");
}
