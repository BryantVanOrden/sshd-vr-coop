// See coop_pose.h. Ported in part from TrofishDotRPM/SkyRecomp runtime/hle/coop_pose.c (MIT, Copyright (c) Apolinario-coder and contributors).
#include "coop_pose.h"
#include "coop_head.h"
#include "coop_near.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef COOP_POSE_TEST
extern uint64_t coop_pose_test_now_ms;
uint64_t coop_pose_now_ms(void) { return coop_pose_test_now_ms; }
#else
#include "../platform.h"
uint64_t coop_pose_now_ms(void) { return plat_now_ns() / 1000000ull; }
#endif

#define MAX_BONES 1024
#define MAX_PARTS 64
#define MAX_SLOTS 4096
#define HASH_SLOTS 4096
#define RING 8
#define POS_STEP 4.0f           // translation ints per game unit (1/4 unit), +-8191 units from his feet
#define WIDE_STEP 1.0f          // a bone further off (his Loftwing, flying apart from him): 1 unit
#define WIDE_FROM 4000.0f

// A part of Link, named by its vertex count, kind and where in memory its mesh is (tag): Link has pieces of the same size, both hands.
typedef struct { uint32_t vertices; uint16_t count, tag; uint8_t rigid, hidden; uint32_t first; uint8_t gone; } Part;  // first: into slots. gone: settle(), below

typedef struct {
    float feet[3], yaw;
    uint16_t nbones, nparts;
    uint32_t nslots;
    uint32_t time_ms;  // the sender's clock
    uint32_t world;
    Part parts[MAX_PARTS];
    uint16_t slots[MAX_SLOTS];
    float bones[MAX_BONES][12];  // feet-relative: rotation rows, translation in the last column
} Pose;


static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static CoopPoseStats g_stats;
static CoopPoseSkinHook g_skin;
static bool g_have_skin;

// ---- sending side
// What a frame's draws gathered: every slot of every part as drawn (feet-relative), not yet shared. build_pose() shares the bones that are one and the same
// (with a registry that keeps the sharing stable from frame to frame, so the layout on the wire does not change every time two bones happen to coincide).
typedef struct {
    float feet[3], yaw;
    uint16_t nparts;
    uint32_t nslots;
    uint32_t time_ms, world;
    Part parts[MAX_PARTS];
    float raw[MAX_SLOTS][12];
} Raw;
static Raw g_gather, g_ready_raw;
static Pose g_ready;  // built from g_ready_raw by coop_pose_take
static uint64_t g_gather_frame = ~0ull;
static bool g_ready_new;
static uint32_t g_world;

// ---- receiving side
typedef struct { uint16_t id, nbones, nparts; uint32_t nslots; Part parts[MAX_PARTS]; uint16_t slots[MAX_SLOTS]; bool ok; } Layout;
static Layout g_rx_layout;
static Pose g_ring[RING];
static uint32_t g_ring_time[RING];
static int g_ring_n;
static int64_t g_offset;  // our clock - sender's, as small as seen: the quickest a pose has ever got here
static bool g_have_offset;
static uint64_t g_used_frame = ~0ull;
static uint8_t g_used[MAX_PARTS];
static uint64_t g_last_rx_ms;

// ================================================================== the skin hook
void coop_pose_set_skin_hook(const CoopPoseSkinHook *h) {
    pthread_mutex_lock(&g_lock);
    if (h) g_skin = *h, g_have_skin = true;
    else memset(&g_skin, 0, sizeof g_skin), g_have_skin = false;
    pthread_mutex_unlock(&g_lock);
}
const CoopPoseSkinHook *coop_pose_skin_hook(void) { return g_have_skin && g_skin.begin ? &g_skin : NULL; }

void coop_pose_stats(CoopPoseStats *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}
void coop_pose_stat_replayed(uint64_t frame) {
    static uint64_t last = ~0ull;
    pthread_mutex_lock(&g_lock);
    g_stats.replayed_draws++;
    if (frame != last) last = frame, g_stats.replayed_frames++;
    pthread_mutex_unlock(&g_lock);
}
void coop_pose_diag(int what) {
    if (what >= 0 && what < 8) g_stats.diag[what]++;  // (counters: a race with the reader only blurs a statistic)
}

void coop_pose_set_world(uint32_t h) { g_world = h; }

// ================================================================== the game's table of Link's pieces
static uint64_t g_model_lo, g_model_hi;
void coop_pose_note_model(uint64_t lo, uint64_t hi) { g_model_lo = lo, g_model_hi = hi; }
bool coop_pose_apart_from_model(uint64_t vb) {
    const uint64_t slack = (uint64_t)COOP_POSE_APART_TAG << 12;
    return g_model_hi && (vb + slack < g_model_lo || vb > g_model_hi + slack);
}
static bool blade_size(uint32_t vertices, bool rigid) { return rigid && (vertices == 168 || vertices == 348); }
int coop_pose_piece_kind(uint32_t vertices, bool rigid, uint16_t tag) {
    const int t = (int16_t)tag;
    if (blade_size(vertices, rigid) && (t > COOP_POSE_APART_TAG || t < -COOP_POSE_APART_TAG)) return COOP_KIND_NONE;
    return coop_pose_link_kind(vertices, rigid);
}
int coop_pose_link_kind(uint32_t vertices, bool rigid) {
    if (rigid) {  // (744: his hands, open or in a fist; 750: one gripping a sword)
        if (vertices == 744 || vertices == 750) return COOP_KIND_HANDS;
        if (vertices == 168 || vertices == 348) return COOP_KIND_BELT;  // (the classic tunic's pouches at his belt)
        return vertices == 216 ? COOP_KIND_BUCKLE : vertices == 42 ? COOP_KIND_EYES : vertices == 12 ? COOP_KIND_SHIRT : COOP_KIND_NONE;
    }
    switch (vertices) {
    case 3162: return COOP_KIND_SHIRT;
    case 684: return COOP_KIND_TABARD;
    case 2664: case 948: return COOP_KIND_LOWER;
    case 1476: case 1050: return COOP_KIND_HAIR;
    case 2172: case 240: case 174: return COOP_KIND_FACE;
    case 606: case 1860: return COOP_KIND_TUNIC;
    case 735: return COOP_KIND_HAT;
    case 1662: return COOP_KIND_SLEEVES;
    case 2310: return COOP_KIND_LEGS;
    case 996: return COOP_KIND_BELT;
    default: return COOP_KIND_NONE;
    }
}

// ================================================================== view space <-> relative to his feet
// m = Ry(yaw) * m (rows of a 3x4): Ry maps the z axis to (sin yaw, 0, cos yaw), the game's way of facing
static void yaw_rows(float m[12], float yaw) {
    const float c = cosf(yaw), sn = sinf(yaw);
    for (int k = 0; k < 4; k++) {
        const float a = m[k], b = m[8 + k];
        m[k] = c * a + sn * b, m[8 + k] = -sn * a + c * b;
    }
}
// View space to relative to his feet and to the way he faces (so turning does not change every bone: the angle is any one both ends use; it travels with the pose).
// The view's rotation is orthonormal: its transpose undoes it.
static void to_relative(float out[12], const float m[12], const float v[12], const float feet[3], float yaw) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) out[r * 4 + c] = v[0 + r] * m[c] + v[4 + r] * m[4 + c] + v[8 + r] * m[8 + c];
        float tx = m[3] - v[3], ty = m[7] - v[7], tz = m[11] - v[11];
        out[r * 4 + 3] = v[0 + r] * tx + v[4 + r] * ty + v[8 + r] * tz - feet[r];
    }
    yaw_rows(out, -yaw);
}
static void from_relative(float out[12], float *rot, const float m_in[12], const float v[12], const float feet[3], float yaw) {
    float m[12];
    memcpy(m, m_in, sizeof m);
    yaw_rows(m, yaw);
    float t[3] = {m[3] + feet[0], m[7] + feet[1], m[11] + feet[2]};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            out[r * 4 + c] = v[r * 4] * m[c] + v[r * 4 + 1] * m[4 + c] + v[r * 4 + 2] * m[8 + c];
            if (rot) rot[r * 4 + c] = out[r * 4 + c];
        }
        out[r * 4 + 3] = v[r * 4] * t[0] + v[r * 4 + 1] * t[1] + v[r * 4 + 2] * t[2] + v[r * 4 + 3];
        if (rot) rot[r * 4 + 3] = 0;
    }
}

// ================================================================== capture
static CoopPoseEditFn g_edit;
void coop_pose_set_edit_hook(CoopPoseEditFn fn) { g_edit = fn; }
static void (*g_seen)(uint64_t, uint32_t, const float *);
void coop_pose_set_seen_hook(void (*fn)(uint64_t frame, uint32_t vertices, const float *rel)) { g_seen = fn; }
void coop_pose_to_relative(float out[12], const float m[12], const float view[12], const float feet[3], float yaw) { to_relative(out, m, view, feet, yaw); }

static uint32_t bone_hash(const float *m) {
    uint32_t h = 2166136261u;
    const uint8_t *b = (const uint8_t *)m;
    for (int i = 0; i < 48; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

void coop_pose_capture(uint64_t frame, uint32_t vertices, uint16_t tag, bool rigid, bool hidden, const float *bones, uint32_t count, const float view[12],
                       const float feet[3], float yaw) {
    if (frame != g_gather_frame) {
        if (g_gather_frame != ~0ull && g_gather.nparts) {
            pthread_mutex_lock(&g_lock);
            memcpy(&g_ready_raw, &g_gather, offsetof(Raw, raw) + sizeof g_gather.raw[0] * g_gather.nslots);
            g_ready_new = true;
            g_stats.nparts = g_gather.nparts, g_stats.nslots = g_gather.nslots;
            pthread_mutex_unlock(&g_lock);
        }
        g_gather_frame = frame;
        g_gather.nparts = 0, g_gather.nslots = 0;
        g_gather.time_ms = (uint32_t)coop_pose_now_ms();
        g_gather.world = g_world;
        memcpy(g_gather.feet, feet, sizeof g_gather.feet);
        g_gather.yaw = yaw;
    }
    Raw *p = &g_gather;
    if (p->nparts == MAX_PARTS || p->nslots + count > MAX_SLOTS || count > 0xfff || !count) return;
    float(*dst)[12] = &p->raw[p->nslots];
    for (uint32_t i = 0; i < count; i++) to_relative(dst[i], bones + i * 12, view, p->feet, p->yaw);
    if (g_edit) g_edit(frame, vertices, tag, rigid, dst, count, view, p->feet, p->yaw);
    // A part drawn twice in a frame (another pass) with the very same bones is stored once: the receiver wraps around its same-named parts
    for (int k = 0; k < p->nparts; k++) {
        const Part *o = &p->parts[k];
        if (o->vertices == vertices && o->tag == tag && o->rigid == (uint8_t)rigid && o->hidden == (uint8_t)hidden && o->count == count && !memcmp(p->raw[o->first], dst, count * 48))
            return;  // (one that is drawn culled and one that is not are two: some of his meshes are drawn in more than one pass)
    }
    Part *part = &p->parts[p->nparts++];
    part->vertices = vertices, part->tag = tag, part->rigid = rigid, part->hidden = hidden, part->count = (uint16_t)count, part->first = p->nslots, part->gone = 0;
    p->nslots += count;
}

// ---- sharing bones: the registry. A class is a set of (part, slot)s whose matrices are one and the same; its id is permanent. A slot keeps its class while its matrix
// stays equal to the class's other members' (checked every frame); one that differs is split off into a class of its own (equal ones among the split-offs together) and
// is never merged back. Only slots never seen before are grouped by equality. So the layout changes when a bone is first seen or a coincidence ends, not whenever
// two bones happen to be equal.
typedef struct { uint64_t key; uint16_t n; uint16_t *id; } PartMap;
#define MAX_PMAPS 160
#define NONE_CLS 0xffff
#define CLS_LIMIT 60000
static PartMap g_pmaps[MAX_PMAPS];
static int g_npmaps;
static uint32_t g_next_cls = 1;
static uint32_t g_reg_resets;

static uint64_t part_key(const Part *q, int occurrence) {
    uint64_t h = 1469598103934665603ull;
#define PM(x) h = (h ^ (uint64_t)(x)) * 1099511628211ull
    PM(q->vertices), PM(q->tag), PM(q->rigid), PM(q->count), PM(occurrence);
#undef PM
    return h ? h : 1;
}
static void reg_reset(void) {
    for (int i = 0; i < g_npmaps; i++) free(g_pmaps[i].id);
    memset(g_pmaps, 0, sizeof g_pmaps);
    g_npmaps = 0, g_next_cls = 1, g_reg_resets++;
}
static uint32_t slot_hash(const float *m) { return bone_hash(m); }

// ---- a layout that holds still
// A change of layout (a part more or less, or the same parts in another order) costs a whole keyframe with the slot table, 12 to 16 KB: a few a second and the budget is
// gone. In close-ups pieces come and go from frame to frame, and draws are sorted anew. So the parts are put in one order by name, and one that was not drawn this
// time stays in the pose for HOLD_MS with its last bones, marked gone (and hidden): a bit per message.
#define HOLD_MS 20000u
static int name_cmp(const Part *a, const Part *b) {
    if (a->vertices != b->vertices) return a->vertices < b->vertices ? -1 : 1;
    if (a->tag != b->tag) return a->tag < b->tag ? -1 : 1;
    if (a->rigid != b->rigid) return (int)a->rigid - b->rigid;
    return (int)a->count - b->count;
}
static void append(Raw *to, uint32_t *seen, const Raw *from, const Part *q, uint32_t at, bool gone) {
    Part *n = &to->parts[to->nparts];
    *n = *q;
    n->first = to->nslots, n->gone = gone;
    if (gone) n->hidden = 1;
    memcpy(to->raw[to->nslots], from->raw[q->first], (size_t)q->count * 48);
    seen[to->nparts++] = at;
    to->nslots += q->count;
}
static const Raw *settle(const Raw *r) {
    static Raw out[2];
    static uint32_t seen[2][MAX_PARTS];
    static int cur;
    const Raw *was = &out[cur];
    const uint32_t *was_seen = seen[cur];
    Raw *to = &out[cur ^= 1];
    uint32_t *to_seen = seen[cur];
    memcpy(to->feet, r->feet, sizeof to->feet);
    to->yaw = r->yaw, to->time_ms = r->time_ms, to->world = r->world;
    to->nparts = 0, to->nslots = 0;
    // this frame's, by name (those of one name keep the order they were drawn in, the culled after the others)
    int order[MAX_PARTS];
    for (int i = 0; i < r->nparts; i++) {
        int k = i;
        while (k) {
            const Part *o = &r->parts[order[k - 1]], *q = &r->parts[i];
            const int c = name_cmp(o, q);
            if (c < 0 || (!c && o->hidden <= q->hidden)) break;
            order[k] = order[k - 1], k--;
        }
        order[k] = i;
    }
    // what the last pose held that this frame has not: the parts of a name beyond the number drawn now
    bool kept[MAX_PARTS] = {false};
    int room_parts = MAX_PARTS - r->nparts;
    uint32_t room_slots = MAX_SLOTS - r->nslots;
    for (int i = 0; i < was->nparts && was->world == r->world; i++) {
        const Part *q = &was->parts[i];
        int nth = 0, now_n = 0;
        for (int k = 0; k < i; k++) nth += !name_cmp(&was->parts[k], q);
        for (int k = 0; k < r->nparts; k++) now_n += !name_cmp(&r->parts[k], q);
        if (nth < now_n || r->time_ms - was_seen[i] > HOLD_MS || !room_parts || q->count > room_slots) continue;
        kept[i] = true, room_parts--, room_slots -= q->count;
    }
    // merged: of one name, this frame's first
    for (int i = 0, k = 0;;) {
        while (k < was->nparts && !kept[k]) k++;
        const bool a = i < r->nparts, b = k < was->nparts && was->world == r->world;
        if (!a && !b) break;
        if (a && (!b || name_cmp(&r->parts[order[i]], &was->parts[k]) <= 0)) append(to, to_seen, r, &r->parts[order[i]], r->time_ms, false), i++;
        else append(to, to_seen, was, &was->parts[k], was_seen[k], true), k++;
    }
    return to;
}

// Raw -> Pose (shared bones, slots into them). false: does not fit.
static bool share(const Raw *r, Pose *p);
static bool build_pose(const Raw *r, Pose *p) { return share(settle(r), p); }
static bool share(const Raw *r, Pose *p) {
    static uint32_t cid[MAX_SLOTS];  // class id per slot (NONE_CLS: to be decided)
    static int32_t cls_rep[HASH_SLOTS * 2];  // open-address table: class id -> rep slot + 1
    static uint32_t cls_key[HASH_SLOTS * 2];
    static int32_t val_tab[HASH_SLOTS * 2];  // value hash -> slot + 1 (first-seen grouping)
    p->nparts = r->nparts, p->nslots = r->nslots, p->time_ms = r->time_ms, p->world = r->world;
    memcpy(p->feet, r->feet, sizeof p->feet);
    p->yaw = r->yaw;
    memcpy(p->parts, r->parts, sizeof(Part) * r->nparts);
    if (g_next_cls > CLS_LIMIT) reg_reset();
    // 1. each slot's remembered class
    PartMap *pms[MAX_PARTS];
    for (int i = 0; i < r->nparts; i++) {
        const Part *q = &r->parts[i];
        int occ = 0;
        for (int k = 0; k < i; k++) occ += r->parts[k].vertices == q->vertices && r->parts[k].tag == q->tag && r->parts[k].rigid == q->rigid && r->parts[k].count == q->count;
        const uint64_t key = part_key(q, occ);
        PartMap *pm = NULL;
        for (int k = 0; k < g_npmaps; k++) if (g_pmaps[k].key == key) { pm = &g_pmaps[k]; break; }
        if (!pm) {
            if (g_npmaps == MAX_PMAPS) { reg_reset(); return share(r, p); }
            pm = &g_pmaps[g_npmaps++];
            pm->key = key, pm->n = q->count, pm->id = malloc(q->count * 2);
            if (!pm->id) { g_npmaps--; return false; }
            for (uint32_t k = 0; k < q->count; k++) pm->id[k] = NONE_CLS;
        }
        pms[i] = pm;
    }
    // class ids are up to 60000: they do not fit a uint16 NONE marker below, so ids are stored as uint16 (CLS_LIMIT < 0xffff)
    for (int i = 0; i < r->nparts; i++)
        for (uint32_t k = 0; k < r->parts[i].count; k++) cid[r->parts[i].first + k] = pms[i]->id[k];
    // 2. verify: the first slot of a class seen this frame is its representative; a member that differs is split off
    memset(cls_rep, 0, sizeof cls_rep);
    const uint32_t tmask = HASH_SLOTS * 2 - 1;
    for (int gone = 0; gone < 2; gone++)
        for (int i = 0; i < r->nparts; i++) {
            if (r->parts[i].gone != gone) continue;
            for (uint32_t s = r->parts[i].first; s < r->parts[i].first + r->parts[i].count; s++) {
                uint32_t c = cid[s];
                if (c == NONE_CLS) continue;
                uint32_t h = (c * 2654435761u) & tmask;
                while (cls_rep[h] && cls_key[h] != c) h = (h + 1) & tmask;
                if (!cls_rep[h]) { cls_rep[h] = (int32_t)s + 1, cls_key[h] = c; continue; }
                // (split off: a new class of its own, below. A gone part's slot holds an old value: it takes its class's)
                if (!gone && memcmp(r->raw[s], r->raw[cls_rep[h] - 1], 48)) cid[s] = NONE_CLS + 1;
            }
        }
    // 3. the new ones: slots never seen (NONE_CLS) group by equal value; split-offs (NONE_CLS + 1) group by equal value among themselves, never into an old class
    memset(val_tab, 0, sizeof val_tab);
    static uint32_t val_cls[HASH_SLOTS * 2];
    for (int pass = 0; pass < 2; pass++) {
        const uint32_t want = pass == 0 ? NONE_CLS : NONE_CLS + 1;
        if (pass == 1) memset(val_tab, 0, sizeof val_tab);
        for (uint32_t s = 0; s < r->nslots; s++) {
            if (cid[s] != want) continue;
            if (pass == 0) {  // grouped with equal-valued slots of any class this frame: the equal first-seen ones, and slots whose class rep is equal
                uint32_t h = slot_hash(r->raw[s]) & tmask;
                int found = 0;
                while (val_tab[h]) {
                    if (!memcmp(r->raw[val_tab[h] - 1], r->raw[s], 48)) { found = 1; break; }
                    h = (h + 1) & tmask;
                }
                if (found) cid[s] = (uint32_t)val_cls[h];
                else { if (g_next_cls >= 0xfffe) return false; cid[s] = g_next_cls++, val_tab[h] = (int32_t)s + 1, val_cls[h] = cid[s]; }
            } else {
                uint32_t h = slot_hash(r->raw[s]) & tmask;
                int found = 0;
                while (val_tab[h]) {
                    if (!memcmp(r->raw[val_tab[h] - 1], r->raw[s], 48)) { found = 1; break; }
                    h = (h + 1) & tmask;
                }
                if (found) cid[s] = (uint32_t)val_cls[h];
                else { if (g_next_cls >= 0xfffe) return false; cid[s] = g_next_cls++, val_tab[h] = (int32_t)s + 1, val_cls[h] = cid[s]; }
            }
        }
    }
    // remember, and make the dense numbering: classes in the order of their first slot
    static int32_t dense_of[65536];
    static uint32_t dense_stamp[65536];
    static uint32_t stamp;
    stamp++;
    p->nbones = 0;
    for (int i = 0; i < r->nparts; i++) {
        PartMap *pm = pms[i];
        for (uint32_t k = 0; k < r->parts[i].count; k++) {
            const uint32_t s = r->parts[i].first + k, c = cid[s];
            pm->id[k] = (uint16_t)c;
            if (dense_stamp[c] != stamp) {
                if (p->nbones == MAX_BONES) return false;
                dense_stamp[c] = stamp, dense_of[c] = p->nbones;
                memcpy(p->bones[p->nbones], r->raw[s], 48);
                p->nbones++;
            }
            p->slots[s] = (uint16_t)dense_of[c];
        }
    }
    for (int i = 0; i < r->nparts; i++)   // (a class's value is a live slot's where it has one)
        for (uint32_t s = r->parts[i].first; s < r->parts[i].first + r->parts[i].count && !r->parts[i].gone; s++) memcpy(p->bones[p->slots[s]], r->raw[s], 48);
    return true;
}

// ================================================================== the bone state on the wire
// A bone as both ends hold it: its 3x3 (floats, rebuilt from what was sent, so both ends agree to float rounding) and its translation in ints (1/POS_STEP of a unit, or
// whole units for a bone far from him). Most of Link's bone matrices are not pure rotations (a bind-pose scale sits in each), so a bone is not sent as a rotation but as the
// rotation that turns the partner's current 3x3 into the new one: D = M * inverse(base). For a bone that only moves, D is a pure rotation (the scale cancels), so it is three
// small integers, plus the translation's change in ints. A bone D cannot describe (scale animated) is sent whole.
typedef struct { float r[9]; int16_t t[3]; uint8_t wide, pad; } SBone;
#define ABS_STEP 2048.0f  // a whole 3x3 entry in 1/2048, 14 bits on the wire (+-4)
#define QD 512.0f         // a delta rotation: x, y, z of its unit quaternion in 1/512 (w >= 0): 0.23 degrees a step

static void mul3(float o[9], const float a[9], const float b[9]) {
    float r[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
    memcpy(o, r, sizeof r);
}
static bool inv3(float o[9], const float m[9]) {
    const float a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], k = m[8];
    const float det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
    if (fabsf(det) < 1e-9f) return false;
    const float id = 1 / det;
    const float r[9] = {(e * k - f * h) * id, (c * h - b * k) * id, (b * f - c * e) * id, (f * g - d * k) * id, (a * k - c * g) * id, (c * d - a * f) * id,
                        (d * h - e * g) * id, (b * g - a * h) * id, (a * e - b * d) * id};
    memcpy(o, r, sizeof r);
    return true;
}
// The quaternion (w >= 0) of a rotation matrix that is nearly orthonormal; false if it is not (within `tol`) or mirrors.
static bool quat3(float q[4], const float m[9], float tol) {
    for (int i = 0; i < 3; i++)
        for (int j = i; j < 3; j++) {
            const float d = m[i * 3] * m[j * 3] + m[i * 3 + 1] * m[j * 3 + 1] + m[i * 3 + 2] * m[j * 3 + 2];  // rows: D D^T
            if (fabsf(d - (i == j ? 1.0f : 0.0f)) > tol) return false;
        }
    const float det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (det <= 0) return false;
    const float r00 = m[0], r01 = m[1], r02 = m[2], r10 = m[3], r11 = m[4], r12 = m[5], r20 = m[6], r21 = m[7], r22 = m[8];
    const float tr = r00 + r11 + r22;
    if (tr > 0) { float s = sqrtf(tr + 1) * 2; q[0] = 0.25f * s; q[1] = (r21 - r12) / s; q[2] = (r02 - r20) / s; q[3] = (r10 - r01) / s; }
    else if (r00 > r11 && r00 > r22) { float s = sqrtf(1 + r00 - r11 - r22) * 2; q[0] = (r21 - r12) / s; q[1] = 0.25f * s; q[2] = (r01 + r10) / s; q[3] = (r02 + r20) / s; }
    else if (r11 > r22) { float s = sqrtf(1 + r11 - r00 - r22) * 2; q[0] = (r02 - r20) / s; q[1] = (r01 + r10) / s; q[2] = 0.25f * s; q[3] = (r12 + r21) / s; }
    else { float s = sqrtf(1 + r22 - r00 - r11) * 2; q[0] = (r10 - r01) / s; q[1] = (r02 + r20) / s; q[2] = (r12 + r21) / s; q[3] = 0.25f * s; }
    const float n = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; i++) q[i] /= n;
    if (q[0] < 0) for (int i = 0; i < 4; i++) q[i] = -q[i];
    return true;
}
// out = Rq * r, Rq the rotation of the quaternion (x, y, z) = q / QD, w the positive rest
static void apply_q(float out[9], const int16_t q[3], const float r[9]) {
    const float x = q[0] / QD, y = q[1] / QD, z = q[2] / QD;
    const float w2 = 1 - x * x - y * y - z * z, w = w2 > 0 ? sqrtf(w2) : 0;
    const float R[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y), 2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x),
                        2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)};
    mul3(out, R, r);
}
static int16_t round16(float v) { v = roundf(v); return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static float t_step(const SBone *s) { return s->wide ? WIDE_STEP : POS_STEP; }
static void state_matrix(float m[12], const SBone *s) {
    const float ps = t_step(s);
    for (int i = 0; i < 3; i++) m[i * 4] = s->r[i * 3], m[i * 4 + 1] = s->r[i * 3 + 1], m[i * 4 + 2] = s->r[i * 3 + 2], m[i * 4 + 3] = s->t[i] / ps;
}

// What is sent for one bone
enum { B_SAME, B_DELTA, B_ABS, B_DELTA9 };
// q, dt: the bone's change from the base as a rotation (x, y, z) and translation ints; rq, rdt: what is written (those less the reference bone's, when there is one);
// d9: for a bone whose change is not a pure rotation (a scale animated): D - I in 1/1024.
typedef struct { uint8_t mode; int16_t q[3], dt[3], rq[3], rdt[3]; int16_t d9[9]; int16_t a[9], t[3]; uint8_t wide; } BoneCode;
static void code_abs(BoneCode *c, SBone *out, const float m[12]) {
    c->mode = B_ABS;
    const float tmax = fmaxf(fabsf(m[3]), fmaxf(fabsf(m[7]), fabsf(m[11])));
    c->wide = tmax > WIDE_FROM;
    const float ps = c->wide ? WIDE_STEP : POS_STEP;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) { float v = roundf(m[i * 4 + j] * ABS_STEP); c->a[i * 3 + j] = (int16_t)(v > 8191 ? 8191 : v < -8192 ? -8192 : v); }
        c->t[i] = round16(m[i * 4 + 3] * ps);
    }
    for (int i = 0; i < 9; i++) out->r[i] = c->a[i] / ABS_STEP;
    memcpy(out->t, c->t, sizeof out->t);
    out->wide = c->wide;
}
// This bone as a delta from `base`, or whole if it cannot be. `dead`: the dead band, in steps.
uint64_t g_why_abs[4];
static void code_bone(BoneCode *c, SBone *out, const SBone *base, const float m[12], int dead) {
    memset(c, 0, sizeof *c);
    float m3[9] = {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10]}, inv[9], D[9], q[4];
    const float ps = t_step(base);
    const float tf[3] = {m[3] * ps, m[7] * ps, m[11] * ps};
    if (fabsf(tf[0]) > 30000 || fabsf(tf[1]) > 30000 || fabsf(tf[2]) > 30000) { g_why_abs[0]++; return code_abs(c, out, m); }
    if (!inv3(inv, base->r)) { g_why_abs[1]++; return code_abs(c, out, m); }
    mul3(D, m3, inv);
    int worst = 0;
    for (int i = 0; i < 3; i++) {
        c->dt[i] = round16(tf[i]) - base->t[i];
        if (abs(c->dt[i]) > worst) worst = abs(c->dt[i]);
    }
    const bool rot = quat3(q, D, 8e-3f);
    if (rot) {
        for (int i = 0; i < 3; i++) { c->q[i] = round16(q[1 + i] * QD); if (abs(c->q[i]) > worst) worst = abs(c->q[i]); }
    } else {  // not a pure rotation: D - I as nine small ints, if it is small
        g_why_abs[2]++;
        for (int i = 0; i < 9; i++) {
            const float e = (D[i] - (i % 4 == 0 ? 1.0f : 0.0f)) * QD;
            if (!(fabsf(e) < 4000)) return code_abs(c, out, m);
            c->d9[i] = round16(e);
            if (abs(c->d9[i]) > worst) worst = abs(c->d9[i]);
        }
    }
    if (worst > 20000) { g_why_abs[3]++; return code_abs(c, out, m); }
    out->wide = base->wide;
    if (worst <= dead) { c->mode = B_SAME; *out = *base; return; }
    if (rot) {
        c->mode = B_DELTA;
        apply_q(out->r, c->q, base->r);
    } else {
        c->mode = B_DELTA9;
        float D9[9];
        for (int i = 0; i < 9; i++) D9[i] = c->d9[i] / QD + (i % 4 == 0 ? 1.0f : 0.0f);
        mul3(out->r, D9, base->r);
    }
    for (int i = 0; i < 3; i++) out->t[i] = (int16_t)(base->t[i] + c->dt[i]);
}

// ================================================================== bit stream
typedef struct { uint8_t *p; size_t cap, bit; bool err; } BW;
typedef struct { const uint8_t *p; size_t nbits, bit; bool err; } BR;
static void bw_bit(BW *w, int b) {
    if (w->bit >= w->cap * 8) { w->err = true; return; }
    if (!(w->bit & 7)) w->p[w->bit >> 3] = 0;
    if (b) w->p[w->bit >> 3] |= (uint8_t)(1u << (w->bit & 7));
    w->bit++;
}
static void bw_put(BW *w, uint32_t v, int n) { for (int i = 0; i < n; i++) bw_bit(w, (int)(v >> i) & 1); }
static int br_bit(BR *r) {
    if (r->bit >= r->nbits) { r->err = true; return 0; }
    int b = r->p[r->bit >> 3] >> (r->bit & 7) & 1;
    r->bit++;
    return b;
}
static uint32_t br_get(BR *r, int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v |= (uint32_t)br_bit(r) << i; return v; }
static void bw_eg(BW *w, int32_t v, int k) {  // signed Exp-Golomb of order k
    uint32_t zig = ((uint32_t)v << 1) ^ (uint32_t)(v >> 31);
    uint64_t wv = (uint64_t)zig + (1ull << k);
    int nb = 0;
    while ((wv >> nb) > 0) nb++;
    for (int i = 0; i < nb - k - 1; i++) bw_bit(w, 0);
    for (int i = nb - 1; i >= 0; i--) bw_bit(w, (int)(wv >> i) & 1);
}
static int32_t br_eg(BR *r, int k) {
    int z = 0;
    while (!br_bit(r)) { if (++z > 24 || r->err) { r->err = true; return 0; } }
    uint64_t wv = 1;
    for (int i = 0; i < z + k; i++) wv = wv << 1 | (uint64_t)br_bit(r);
    uint32_t zig = (uint32_t)(wv - (1ull << k));
    return (int32_t)(zig >> 1) ^ -(int32_t)(zig & 1);
}
static int eg_len(int32_t v, int k) {  // bits of bw_eg(v, k)
    uint32_t zig = ((uint32_t)v << 1) ^ (uint32_t)(v >> 31);
    uint64_t wv = (uint64_t)zig + (1ull << k);
    int nb = 0;
    while ((wv >> nb) > 0) nb++;
    return 2 * nb - k - 1;
}
static int bits_for(unsigned n) { int b = 1; while ((1u << b) < n) b++; return b; }  // bits to hold 0..n-1

static void put_abs(BW *w, const BoneCode *c) {
    bw_bit(w, c->wide);
    for (int i = 0; i < 9; i++) bw_put(w, (uint16_t)c->a[i] & 0x3fff, 14);
    for (int i = 0; i < 3; i++) bw_put(w, (uint16_t)c->t[i], 16);
}
static void get_abs(BR *r, SBone *s) {
    s->wide = (uint8_t)br_bit(r);
    for (int i = 0; i < 9; i++) { const uint32_t u = br_get(r, 14); s->r[i] = (float)((u & 0x2000) ? (int32_t)u - 0x4000 : (int32_t)u) / ABS_STEP; }
    for (int i = 0; i < 3; i++) s->t[i] = (int16_t)br_get(r, 16);
}

// ================================================================== the wire
// byte 0: 0xB0 | flags (1: a keyframe, every bone absolute; 2: the layout is in this message), u16 seq, u16 base (a delta: the message it is relative to),
// u16 ack (the newest message of the PARTNER's that this side has decoded: the partner may base its deltas on it), u32 time (ms, sender's clock), feet (3 f32),
// u32 world, u16 layout id, then a bit stream: [layout: nbones 11, nparts 7, per part (vertices 24, count 12, tag 16, rigid 1), slots at bits_for(nbones) each],
// the parts' hidden flags (1 bit each), then, with header flag 8 (some part was not drawn this time: settle()), a gone flag per part, then, in a delta, the Exp-Golomb orders for the rotation and the translation ints (3 bits each), then each bone: a key: "abs"; a delta: 0 same / 10 delta (3 rotation
// ints, 3 translation ints, Exp-Golomb) / 11 abs (wide flag, nine 3x3 entries and three translation ints, 16 bits each).
// Deltas are against the newest message the partner has ACKNOWLEDGED (so a lost message costs nothing later); with no ack yet (the partner's own poses have not
// arrived) against the previous one, with a keyframe every KEY_FALLBACK messages.
#define HDR 35
#define REF_MAX_BONES 512      // reference-bone prediction is learned for layouts up to this many bones
#define REF_NONE 0xffff
#define LEARN_MSGS 80          // messages of statistics before a reference table is made
#define RELEARN_MS 30000
#define HIST_TX 32
#define HIST_RX 32
#define IDLE_HEARTBEAT_MS 400  // nothing moved: a message at least this often
#define BASE_MAX_AGE 12  // an acked base older than this many messages is not used (the receiver keeps HIST_RX)
#define KEY_FALLBACK 4
#define KEY_MAX_MS 30000
#define LAYOUT_NOACK_MS 500
#define LAYOUT_ALWAYS_MS 10000
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

typedef struct { uint16_t seq, layout, nbones, base_seq; bool used, has_base; uint32_t time_ms; uint64_t hidden, gone; float feet[3], yaw; SBone q[MAX_BONES]; } Hist;
static Hist g_txh[HIST_TX], g_rxh[HIST_RX];
static struct { uint16_t seq, acked, layout, nbones; bool have; int since_key; uint64_t layout_ms, key_ms, tx_ms, learn_ms; bool force_key;
                uint8_t ref_active, ref_pending, ref_next, partner_ref; uint16_t ref_pending_seq; uint64_t ref_sent_ms; int nlearn; } g_txs;
// Reference bones: a bone often moves as another does (the two ends of a limb, a joint and its neighbour); its change is then written as the difference to that bone's.
// The sender learns the table from the changes it has seen (which earlier bone's change is nearest), sends it in a message (flag 4, an epoch number), and uses it only
// from the message after the partner has acknowledged that one. Tables are kept by epoch (4 of them) on both sides; a delta names the epoch it uses.
typedef struct { uint8_t epoch, ok; uint16_t layout, nbones; uint16_t ref[REF_MAX_BONES]; } RefTab;
static RefTab g_tx_ref[4], g_rx_ref[4];
static uint8_t g_rx_ref_latest;  // the newest table this side holds (told to the partner in every message)
static int32_t (*g_lcost)[REF_MAX_BONES];  // [c][r]: the summed |change of c - change of r| over the learning window
static int32_t g_lown[REF_MAX_BONES];
static struct { bool have; uint16_t seq; } g_rxs;  // the newest decoded: what is acked back

static uint16_t layout_id(const Pose *p) {
    uint32_t h = 2166136261u;
#define MIX(x) h = (h ^ (uint32_t)(x)) * 16777619u
    MIX(p->nbones), MIX(p->nparts);
    for (int i = 0; i < p->nparts; i++) {
        const Part *q = &p->parts[i];
        MIX(q->vertices), MIX(q->count), MIX(q->tag), MIX(q->rigid);
        for (uint32_t k = 0; k < q->count; k++) MIX(p->slots[q->first + k]);
    }
#undef MIX
    uint16_t id = (uint16_t)(h ^ (h >> 16));
    return id ? id : 1;
}

// ---- the budget: what was sent over about the last second, as kbit/s. Over the budget the dead band widens (slow small motions stop being sent) and the messages come
// less often (COOP_POSE budget, LARECOMP_COOP_POSE_KBIT, default 100); the dead band falls back when it is not needed.
static double g_win_bytes;
static uint64_t g_win_ms;
static double budget_kbit(void) { static double b = -1; if (b < 0) { const char *e = getenv("LARECOMP_COOP_POSE_KBIT"); b = e ? atof(e) : 100.0; if (b < 10) b = 10; } return b; }
static double window_kbit(uint64_t now) {
    if (g_win_ms) g_win_bytes *= exp(-(double)(now - g_win_ms) / 1000.0);
    g_win_ms = now;
    return g_win_bytes * 8.0 / 1000.0;
}
uint32_t coop_pose_min_interval_ms(void) {  // how soon the next message may follow: 50 ms at or under the budget, up to 250 ms far over it
    pthread_mutex_lock(&g_lock);
    const double ratio = window_kbit(coop_pose_now_ms()) / budget_kbit();
    pthread_mutex_unlock(&g_lock);
    return (uint32_t)(50.0 * (ratio < 1 ? 1 : ratio > 5 ? 5 : ratio));
}

static size_t encode(Pose *p, uint8_t *out, size_t cap, bool force_key, bool *was_key) {
    if (cap < HDR + 16 || !p->nparts) return 0;
    const uint64_t now = coop_pose_now_ms();
    const uint16_t lid = layout_id(p);
    const bool layout_changed = !g_txs.have || g_txs.layout != lid || g_txs.nbones != p->nbones;
    // the base of a delta: the newest acked message that still matches, else the previous one
    const Hist *base = NULL;
    bool acked_base = false;
    if (!layout_changed && g_txs.acked) {
        const Hist *h = &g_txh[g_txs.acked % HIST_TX];
        if (h->used && h->seq == g_txs.acked && h->layout == lid && h->nbones == p->nbones && (uint16_t)(g_txs.seq - h->seq) <= BASE_MAX_AGE) base = h, acked_base = true;
    }
    if (!base && !layout_changed && g_txs.since_key < KEY_FALLBACK) {
        const Hist *h = &g_txh[g_txs.seq % HIST_TX];
        if (h->used && h->seq == g_txs.seq && h->layout == lid && h->nbones == p->nbones) base = h;
    }
    const bool key = !base || force_key || g_txs.force_key || now - g_txs.key_ms >= KEY_MAX_MS;
    if (key && !force_key && !g_txs.force_key && g_txs.have && now - g_txs.key_ms < 250) return 0;  // (a keyframe is big: no more often than 4 times a second while none has been acknowledged)
    if (layout_changed) g_txs.ref_active = g_txs.ref_pending = 0, g_txs.nlearn = 0;
    if (g_txs.ref_pending && g_txs.partner_ref == g_txs.ref_pending) g_txs.ref_active = g_txs.ref_pending, g_txs.ref_pending = 0;  // (the partner says it holds it)
    const RefTab *rt = NULL;  // the reference table this delta uses
    if (!key && g_txs.ref_active) {
        const RefTab *t = &g_tx_ref[g_txs.ref_active & 3];
        if (t->ok && t->epoch == g_txs.ref_active && t->layout == lid && t->nbones == p->nbones) rt = t;
    }
    uint64_t hidden_mask = 0, gone_mask = 0;
    for (int i = 0; i < p->nparts; i++) hidden_mask |= (uint64_t)(p->parts[i].hidden ? 1 : 0) << i, gone_mask |= (uint64_t)(p->parts[i].gone ? 1 : 0) << i;
    static int dead0 = -1;  // the dead band: a bone within this many steps of what the partner already has is not sent (their value stays)
    if (dead0 < 0) { const char *e = getenv("LARECOMP_COOP_POSE_DEAD"); dead0 = e ? atoi(e) : 3; }
    const double over = window_kbit(now) / budget_kbit();
    const int dead = dead0 + (over > 0.7 ? (int)fmin(24.0, (over - 0.7) * 16.0) : 0);
    static BoneCode code[MAX_BONES];
    static SBone state[MAX_BONES];  // what the partner will hold after this message
    long cost_r[6] = {0}, cost_t[6] = {0};
    int n_changed = 0;
    for (int b = 0; b < p->nbones; b++) {
        if (key) code_abs(&code[b], &state[b], p->bones[b]), n_changed++;
        else {
            code_bone(&code[b], &state[b], &base->q[b], p->bones[b], dead);
            if (code[b].mode != B_SAME) n_changed++;
        }
    }
    // what is written: the changes less those of the reference bones (which the partner has decoded before this bone: they come earlier)
    static int16_t app_q[MAX_BONES][3], app_dt[MAX_BONES][3];  // the change each bone applies (zero for one that stays or is sent whole)
    for (int b = 0; b < p->nbones; b++) {
        const BoneCode *c0 = &code[b];
        const bool delta = c0->mode == B_DELTA, d9 = c0->mode == B_DELTA9;
        for (int i = 0; i < 3; i++) app_q[b][i] = delta ? c0->q[i] : 0, app_dt[b][i] = delta || d9 ? c0->dt[i] : 0;
    }
    for (int b = 0; b < p->nbones && !key; b++) {
        BoneCode *c = &code[b];
        if (c->mode != B_DELTA && c->mode != B_DELTA9) continue;
        const int r = rt ? rt->ref[b] : REF_NONE;
        for (int i = 0; i < 3; i++) {
            c->rq[i] = c->mode == B_DELTA ? (int16_t)(c->q[i] - (r != REF_NONE ? app_q[r][i] : 0)) : 0;
            c->rdt[i] = (int16_t)(c->dt[i] - (r != REF_NONE ? app_dt[r][i] : 0));
        }
        for (int k = 0; k < 6; k++)
            for (int i = 0; i < 3; i++) {
                if (c->mode == B_DELTA) cost_r[k] += eg_len(c->rq[i], k);
                cost_t[k] += eg_len(c->rdt[i], k);
            }
        if (c->mode == B_DELTA9) for (int i = 0; i < 9; i++) for (int k = 0; k < 6; k++) cost_r[k] += eg_len(c->d9[i], k);
    }
    // learning which bone to use as a reference for which
    bool send_refs = false;
    if (!key && g_txs.ref_pending && now - g_txs.ref_sent_ms >= 400) send_refs = true;  // (not acknowledged yet: again)
    if (!key && p->nbones <= REF_MAX_BONES && !g_txs.ref_pending) {
        if (!g_lcost) g_lcost = calloc(REF_MAX_BONES, sizeof *g_lcost);
        if (g_lcost) {
            for (int c = 0; c < p->nbones; c++) {
                if (code[c].mode == B_ABS || code[c].mode == B_DELTA9) continue;
                int own = 0;
                for (int i = 0; i < 3; i++) own += abs(code[c].q[i]) + abs(code[c].dt[i]);
                g_lown[c] += own;
                for (int r = 0; r < c; r++) {
                    if (code[r].mode == B_ABS || code[r].mode == B_DELTA9) { g_lcost[c][r] += own + 1; continue; }
                    int d = 0;
                    for (int i = 0; i < 3; i++) d += abs(code[c].q[i] - code[r].q[i]) + abs(code[c].dt[i] - code[r].dt[i]);
                    g_lcost[c][r] += d;
                }
            }
            if (++g_txs.nlearn >= LEARN_MSGS && (!g_txs.ref_active || now - g_txs.learn_ms >= RELEARN_MS)) {
                uint8_t e = (uint8_t)(g_txs.ref_next + 1 ? g_txs.ref_next + 1 : 1);
                if (e == g_txs.ref_active) e = (uint8_t)(e + 1 ? e + 1 : 1);
                g_txs.ref_next = e;
                RefTab *t = &g_tx_ref[e & 3];
                t->epoch = e, t->layout = lid, t->nbones = (uint16_t)p->nbones, t->ok = 1;
                int used = 0;
                for (int c = 0; c < p->nbones; c++) {
                    int best = -1;
                    long bc = 0;
                    for (int r = 0; r < c; r++) if (best < 0 || g_lcost[c][r] < bc) best = r, bc = g_lcost[c][r];
                    t->ref[c] = best >= 0 && bc * 10 < (long)g_lown[c] * 8 ? (uint16_t)best : REF_NONE;
                    used += t->ref[c] != REF_NONE;
                }
                g_txs.ref_pending = e, g_txs.learn_ms = now;
                send_refs = true;
                g_txs.nlearn = 0;
                memset(g_lcost, 0, sizeof *g_lcost * REF_MAX_BONES);
                memset(g_lown, 0, sizeof g_lown);
                static int told;
                if (told++ < 6) fprintf(stderr, "[pose] reference table %u made: %d of %d bones follow another\n", e, used, p->nbones);
            }
        }
    }
    // nothing moved since the last message, which is the base: only a heartbeat now and then (the partner holds the last pose)
    if (!key && !n_changed && base->seq == g_txs.seq && base->hidden == hidden_mask && base->gone == gone_mask && !memcmp(base->feet, p->feet, 12) && base->yaw == p->yaw && now - g_txs.tx_ms < IDLE_HEARTBEAT_MS) return 0;
    const bool with_layout = layout_changed || g_txs.force_key || force_key || (!acked_base && now - g_txs.layout_ms >= LAYOUT_NOACK_MS) || now - g_txs.layout_ms >= LAYOUT_ALWAYS_MS;
    const uint16_t seq = (uint16_t)(g_txs.seq + 1 ? g_txs.seq + 1 : 1);
    out[0] = (uint8_t)(0xB0 | (key ? 1 : 0) | (with_layout ? 2 : 0) | (send_refs ? 4 : 0) | (gone_mask ? 8 : 0));
    out[1] = (uint8_t)seq, out[2] = (uint8_t)(seq >> 8);
    const uint16_t bseq = key ? 0 : base->seq;
    out[3] = (uint8_t)bseq, out[4] = (uint8_t)(bseq >> 8);
    const uint16_t ack = g_rxs.have ? g_rxs.seq : 0;
    out[5] = (uint8_t)ack, out[6] = (uint8_t)(ack >> 8);
    put32(out + 7, p->time_ms);
    memcpy(out + 11, p->feet, 12);
    put32(out + 23, p->world);
    out[27] = (uint8_t)lid, out[28] = (uint8_t)(lid >> 8);
    memcpy(out + 29, &p->yaw, 4);
    out[33] = rt ? rt->epoch : 0;
    out[34] = g_rx_ref_latest;
    BW w = {out + HDR, cap - HDR, 0, false};
    if (with_layout) {
        bw_put(&w, p->nbones, 11), bw_put(&w, p->nparts, 7);
        for (int i = 0; i < p->nparts; i++) {
            const Part *q = &p->parts[i];
            bw_put(&w, q->vertices, 24), bw_put(&w, q->count, 12), bw_put(&w, q->tag, 16), bw_put(&w, q->rigid, 1);
        }
        const int sb = bits_for(p->nbones);
        for (uint32_t i = 0; i < p->nslots; i++) bw_put(&w, p->slots[i], sb);
    }
    if (send_refs) {
        const RefTab *t = &g_tx_ref[g_txs.ref_pending & 3];
        bw_put(&w, t->epoch, 8);
        const int sb = bits_for(p->nbones);
        for (int b = 0; b < p->nbones; b++) {
            bw_bit(&w, t->ref[b] != REF_NONE);
            if (t->ref[b] != REF_NONE) bw_put(&w, t->ref[b], sb);
        }
    }
    for (int i = 0; i < p->nparts; i++) bw_bit(&w, p->parts[i].hidden);
    for (int i = 0; i < p->nparts && gone_mask; i++) bw_bit(&w, p->parts[i].gone);
    int kr = 0, kt = 0;  // the Exp-Golomb orders for the rotation and the translation ints of this message: the cheapest
    for (int k = 1; k < 6; k++) { if (cost_r[k] < cost_r[kr]) kr = k; if (cost_t[k] < cost_t[kt]) kt = k; }
    if (!key) bw_put(&w, (uint32_t)kr, 3), bw_put(&w, (uint32_t)kt, 3);
    uint32_t n_same = 0, n_delta = 0, n_abs = 0;
    uint64_t mag = 0;
    for (int b = 0; b < p->nbones; b++) {
        const BoneCode *c = &code[b];
        if (c->mode == B_SAME) bw_bit(&w, 0), n_same++;
        else if (c->mode == B_DELTA) {
            bw_bit(&w, 1), bw_bit(&w, 0);
            for (int i = 0; i < 3; i++) bw_eg(&w, c->rq[i], kr), mag += (uint64_t)abs(c->rq[i]);
            for (int i = 0; i < 3; i++) bw_eg(&w, c->rdt[i], kt), mag += (uint64_t)abs(c->rdt[i]);
            n_delta++;
        } else if (c->mode == B_DELTA9) {
            bw_bit(&w, 1), bw_bit(&w, 1), bw_bit(&w, 0);
            for (int i = 0; i < 9; i++) bw_eg(&w, c->d9[i], kr), mag += (uint64_t)abs(c->d9[i]);
            for (int i = 0; i < 3; i++) bw_eg(&w, c->rdt[i], kt), mag += (uint64_t)abs(c->rdt[i]);
            n_delta++;
        } else {
            if (!key) bw_bit(&w, 1), bw_bit(&w, 1), bw_bit(&w, 1);
            put_abs(&w, c), n_abs++;
        }
    }
    g_stats.bones_same += n_same, g_stats.bones_delta += n_delta, g_stats.bones_abs += n_abs, g_stats.delta_mag += mag;
    if (w.err) { g_stats.tx_overflow++; return 0; }
    Hist *h = &g_txh[seq % HIST_TX];
    h->used = true, h->seq = seq, h->layout = lid, h->nbones = p->nbones, h->base_seq = bseq, h->has_base = !key, h->time_ms = p->time_ms, h->hidden = hidden_mask, h->gone = gone_mask;
    memcpy(h->feet, p->feet, 12);
    h->yaw = p->yaw;
    memcpy(h->q, state, sizeof(SBone) * p->nbones);
    g_txs.tx_ms = now;
    g_win_bytes += (double)(HDR + (w.bit + 7) / 8) + 36.0;  // (and the datagram headers)
    g_txs.have = true, g_txs.seq = seq, g_txs.layout = lid, g_txs.nbones = p->nbones;
    if (key) g_txs.since_key = 0, g_txs.key_ms = now; else g_txs.since_key++;
    if (with_layout) g_txs.layout_ms = now, g_txs.force_key = false;
    if (send_refs) g_txs.ref_pending_seq = seq, g_txs.ref_sent_ms = now;
    if (was_key) *was_key = key;
    return HDR + (w.bit + 7) / 8;
}

void coop_pose_request_key(void) {
    pthread_mutex_lock(&g_lock);
    g_txs.force_key = true;
    pthread_mutex_unlock(&g_lock);
}

// LARECOMP_COOP_POSE_DUMP=<file>:<after s>:<for s>  writes each built pose (what the encoder gets) in that window, for sshd/tests/pose_bench.c
static void dump_pose(const Pose *p) {
    static int state = -1;
    static FILE *f;
    static uint64_t from_ms, to_ms;
    if (state < 0) {
        const char *e = getenv("LARECOMP_COOP_POSE_DUMP");
        state = 0;
        if (e && *e) {
            char path[512];
            unsigned a = 0, b = 60;
            snprintf(path, sizeof path, "%s", e);
            char *c = strrchr(path, ':');
            if (c && c - path > 2) { *c = 0; b = (unsigned)atoi(c + 1); char *c2 = strrchr(path, ':'); if (c2 && c2 - path > 2) { *c2 = 0; a = (unsigned)atoi(c2 + 1); } }
            f = fopen(path, "wb");
            if (f) state = 1, from_ms = coop_pose_now_ms() + a * 1000ull, to_ms = from_ms + b * 1000ull;
        }
    }
    if (state != 1) return;
    const uint64_t now = coop_pose_now_ms();
    if (now < from_ms) return;
    if (now > to_ms) { fclose(f); f = NULL; state = 2; return; }
    uint32_t head[7] = {0x31445043u, p->time_ms, p->world, p->nparts, p->nslots, p->nbones, 0};
    memcpy(&head[6], &p->yaw, 4);
    fwrite(head, sizeof head, 1, f);
    fwrite(p->feet, 12, 1, f);
    fwrite(p->parts, sizeof(Part), p->nparts, f);
    fwrite(p->slots, 2, p->nslots, f);
    fwrite(p->bones, 48, p->nbones, f);
    fflush(f);
}

size_t coop_pose_take(uint8_t *out, size_t cap) {
    pthread_mutex_lock(&g_lock);
    if (!g_ready_new) { pthread_mutex_unlock(&g_lock); return 0; }
    g_ready_new = false;
    bool key = false;
    const bool built = build_pose(&g_ready_raw, &g_ready);
    if (built) dump_pose(&g_ready);
    size_t n = built ? encode(&g_ready, out, cap, false, &key) : 0;
    g_stats.nbones = g_ready.nbones;
    if (n) {
        g_stats.tx_msgs++, g_stats.tx_bytes += n, g_stats.last_msg_bytes = (float)n;
        if (key) g_stats.tx_keys++;
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}

#ifdef COOP_POSE_TEST
size_t coop_pose_test_encode(uint8_t *out, size_t cap, bool force_key) {
    pthread_mutex_lock(&g_lock);
    memcpy(&g_ready_raw, &g_gather, sizeof g_ready_raw);
    bool key;
    size_t n = build_pose(&g_ready_raw, &g_ready) ? encode(&g_ready, out, cap, force_key, &key) : 0;
    pthread_mutex_unlock(&g_lock);
    return n;
}
#endif

// ---- receive
static void log_once_pieces(const Pose *in) {
    static int test = -1;
    if (test < 0) test = getenv("LARECOMP_COOP_TEST") != NULL;
    if (!test) return;  // (each different list of pieces the partner's Link is drawn with, once)
    static uint32_t seen[64];
    static int nseen;
    uint32_t h = 2166136261u;
    for (int i = 0; i < in->nparts; i++) h = (h ^ (in->parts[i].vertices * 4 + in->parts[i].rigid * 2)) * 16777619u ^ in->parts[i].count ^ (uint32_t)in->parts[i].tag << 16;
    bool known = false;
    for (int i = 0; i < nseen; i++) known |= seen[i] == h;
    if (known || nseen >= 64) return;
    seen[nseen++] = h;
    fprintf(stderr, "[pose] their pieces:");
    for (int i = 0; i < in->nparts; i++) fprintf(stderr, " %u%s/%u@%d", in->parts[i].vertices, in->parts[i].rigid ? "r" : "", in->parts[i].count, (int16_t)in->parts[i].tag);
    fprintf(stderr, "\n");
}

static bool rx_fail(void) { g_stats.rx_bad++; pthread_mutex_unlock(&g_lock); return false; }

bool coop_pose_receive(const uint8_t *data, size_t size) {
    static Pose in;
    static SBone cur[MAX_BONES];
    if (size < HDR + 1 || (data[0] & 0xF0) != 0xB0) return false;
    const bool key = data[0] & 1, with_layout = data[0] >> 1 & 1, with_refs = data[0] >> 2 & 1;
    const bool with_gone = data[0] >> 3 & 1;
    const uint16_t seq = (uint16_t)(data[1] | data[2] << 8), base = (uint16_t)(data[3] | data[4] << 8), ack = (uint16_t)(data[5] | data[6] << 8);
    pthread_mutex_lock(&g_lock);
    g_stats.rx_msgs++, g_stats.rx_bytes += size;
    in.time_ms = get32(data + 7);
    memcpy(in.feet, data + 11, 12);
    memcpy(&in.yaw, data + 29, 4);
    in.world = get32(data + 23);
    const uint16_t lid = (uint16_t)(data[27] | data[28] << 8);
    const uint8_t use_epoch = data[33];
    for (int i = 0; i < 3; i++) if (!isfinite(in.feet[i]) || fabsf(in.feet[i]) > 1e7f) return rx_fail();
    if (!isfinite(in.yaw) || fabsf(in.yaw) > 1000.0f) return rx_fail();
    if (!seq) return rx_fail();
    {   // older than the newest kept (a repeat, or out of order): nothing of it is used. Much older: the other player restarted.
        const int32_t d = g_ring_n ? (int32_t)(in.time_ms - g_ring_time[g_ring_n - 1]) : 1;
        if (d <= 0 && d >= -1000) { pthread_mutex_unlock(&g_lock); return true; }
        if (d < -1000) {
            g_ring_n = 0, g_have_offset = false, g_rxs.have = false, g_rx_layout.ok = false;
            memset(g_rxh, 0, sizeof g_rxh), memset(g_txh, 0, sizeof g_txh), g_txs.acked = 0;
        }
    }
    g_txs.partner_ref = data[34];
    g_txs.acked = ack;  // (what the partner has decoded of what this side sent: the base of the next deltas)
    BR r = {data + HDR, (size - HDR) * 8, 0, false};
    if (with_layout) {
        Layout *L = &g_rx_layout;
        L->ok = false;
        uint32_t nb = br_get(&r, 11), np = br_get(&r, 7);
        if (nb > MAX_BONES || np > MAX_PARTS || !nb || !np) return rx_fail();
        L->nbones = (uint16_t)nb, L->nparts = (uint16_t)np, L->nslots = 0;
        for (uint32_t i = 0; i < np; i++) {
            Part *q = &L->parts[i];
            q->vertices = br_get(&r, 24), q->count = (uint16_t)br_get(&r, 12), q->tag = (uint16_t)br_get(&r, 16), q->rigid = (uint8_t)br_get(&r, 1);
            q->first = L->nslots, q->hidden = 0, q->gone = 0;
            if (L->nslots + q->count > MAX_SLOTS || !q->count) return rx_fail();
            L->nslots += q->count;
        }
        const int sb = bits_for(nb);
        for (uint32_t i = 0; i < L->nslots; i++) {
            L->slots[i] = (uint16_t)br_get(&r, sb);
            if (L->slots[i] >= nb) return rx_fail();
        }
        if (r.err) return rx_fail();
        L->id = lid, L->ok = true;
    }
    const Layout *L = &g_rx_layout;
    if (!L->ok || L->id != lid) { g_stats.rx_dropped_delta++; pthread_mutex_unlock(&g_lock); return false; }  // (no layout yet: waits for one)
    const Hist *bh = NULL;
    if (!key) {
        bh = &g_rxh[base % HIST_RX];
        if (!bh->used || bh->seq != base || bh->layout != lid || bh->nbones != L->nbones) { g_stats.rx_dropped_delta++; pthread_mutex_unlock(&g_lock); return false; }  // (the base is gone)
    }
    if (with_refs) {  // a reference table (kept under its epoch; used only once this side's acknowledgement has told the sender it is here)
        const uint8_t e = (uint8_t)br_get(&r, 8);
        RefTab *t = &g_rx_ref[e & 3];
        t->ok = 0;
        if (L->nbones > REF_MAX_BONES || !e) return rx_fail();
        const int sb = bits_for(L->nbones);
        for (int b = 0; b < L->nbones; b++) {
            t->ref[b] = REF_NONE;
            if (br_bit(&r)) {
                const uint32_t v = br_get(&r, sb);
                if (v >= (uint32_t)b) return rx_fail();  // (a reference comes before the bone)
                t->ref[b] = (uint16_t)v;
            }
        }
        if (r.err) return rx_fail();
        t->epoch = e, t->layout = lid, t->nbones = L->nbones, t->ok = 1;
        g_rx_ref_latest = e;
    }
    const RefTab *rt = NULL;
    if (!key && use_epoch) {
        const RefTab *t = &g_rx_ref[use_epoch & 3];
        if (!t->ok || t->epoch != use_epoch || t->layout != lid || t->nbones != L->nbones) { g_stats.rx_dropped_delta++; pthread_mutex_unlock(&g_lock); return false; }
        rt = t;
    }
    for (int i = 0; i < L->nparts; i++) in.parts[i] = L->parts[i], in.parts[i].hidden = (uint8_t)br_bit(&r);
    for (int i = 0; i < L->nparts; i++) in.parts[i].gone = with_gone ? (uint8_t)br_bit(&r) : 0;
    in.nparts = L->nparts, in.nbones = L->nbones, in.nslots = L->nslots;
    memcpy(in.slots, L->slots, L->nslots * 2);
    const int kr = key ? 0 : (int)br_get(&r, 3), kt = key ? 0 : (int)br_get(&r, 3);
    if (kr > 5 || kt > 5) return rx_fail();
    static int16_t app_q[MAX_BONES][3], app_dt[MAX_BONES][3];  // what each decoded bone applied (for the bones that follow it)
    for (int b = 0; b < L->nbones && !r.err; b++) {
        for (int i = 0; i < 3; i++) app_q[b][i] = app_dt[b][i] = 0;
        if (!key) {
            const SBone *pv = &bh->q[b];
            if (!br_bit(&r)) cur[b] = *pv;
            else {
                const bool quat = !br_bit(&r);
                if (!quat && br_bit(&r)) { get_abs(&r, &cur[b]); continue; }
                const int ref = rt ? rt->ref[b] : REF_NONE;
                int16_t q[3] = {0, 0, 0}, d9[9];
                int32_t dt[3];
                if (quat) for (int i = 0; i < 3; i++) q[i] = (int16_t)(br_eg(&r, kr) + (ref != REF_NONE ? app_q[ref][i] : 0));
                else for (int i = 0; i < 9; i++) d9[i] = (int16_t)br_eg(&r, kr);
                for (int i = 0; i < 3; i++) dt[i] = br_eg(&r, kt) + (ref != REF_NONE ? app_dt[ref][i] : 0);
                if (quat) apply_q(cur[b].r, q, pv->r);
                else {
                    float D9[9];
                    for (int i = 0; i < 9; i++) D9[i] = d9[i] / QD + (i % 4 == 0 ? 1.0f : 0.0f);
                    mul3(cur[b].r, D9, pv->r);
                }
                for (int i = 0; i < 3; i++) {
                    const int32_t v = pv->t[i] + dt[i];
                    if (v < -32768 || v > 32767) r.err = true;
                    cur[b].t[i] = (int16_t)v;
                    app_dt[b][i] = (int16_t)dt[i];
                    if (quat) app_q[b][i] = q[i];
                }
                cur[b].wide = pv->wide;
            }
        } else get_abs(&r, &cur[b]);
    }
    if (r.err) return rx_fail();
    Hist *h = &g_rxh[seq % HIST_RX];
    h->used = true, h->seq = seq, h->layout = lid, h->nbones = L->nbones, h->base_seq = key ? 0 : base, h->has_base = !key, h->time_ms = in.time_ms;
    memcpy(h->q, cur, sizeof(SBone) * L->nbones);
    g_rxs.have = true, g_rxs.seq = seq;  // (newer by time, checked above: also right after the partner restarted and its numbers began again)
    for (int b = 0; b < L->nbones; b++) state_matrix(in.bones[b], &cur[b]);

    const uint64_t now = coop_pose_now_ms();
    g_last_rx_ms = now;
    int64_t off = (int64_t)now - (int64_t)in.time_ms;
    if (!g_have_offset || off < g_offset) g_offset = off;
    else if (off > g_offset) g_offset++;  // (the clocks drift, and a lucky early arrival shouldn't last forever)
    g_have_offset = true;
    if (g_ring_n == RING) {
        memmove(&g_ring[0], &g_ring[1], sizeof g_ring[0] * (RING - 1));
        memmove(&g_ring_time[0], &g_ring_time[1], sizeof g_ring_time[0] * (RING - 1));
        g_ring_n--;
    }
    memcpy(&g_ring[g_ring_n], &in, offsetof(Pose, bones) + sizeof in.bones[0] * in.nbones);
    g_ring_time[g_ring_n++] = in.time_ms;
    log_once_pieces(&in);
    pthread_mutex_unlock(&g_lock);
    return true;
}

// ================================================================== replay
// (called with the lock held) whether the newest pose is recent and of this world
static bool usable(void) {
    if (!g_ring_n || !g_have_offset || !g_world) return false;
    const Pose *last = &g_ring[g_ring_n - 1];
    const int64_t age = (int64_t)coop_pose_now_ms() - g_offset - (int64_t)g_ring_time[g_ring_n - 1];
    if (age > COOP_POSE_STALE_MS + COOP_POSE_DELAY_MS) return false;
    if (coop_pose_now_ms() - g_last_rx_ms > COOP_POSE_STALE_MS) return false;  // (the clock offset hides a silent sender: this does not)
    if (last->world != g_world) return false;
    return true;
}

bool coop_pose_have(void) {
    pthread_mutex_lock(&g_lock);
    bool ok = usable();
    pthread_mutex_unlock(&g_lock);
    return ok;
}

static bool same_part(const Part *a, const Part *b) {
    return a->vertices == b->vertices && a->rigid == b->rigid && a->count == b->count && a->tag == b->tag;
}
// The same piece in another pose: the same name, and as many of that name before it
static const Part *same_in(const Pose *other, const Pose *p, int i) {
    int nth = 0;
    for (int k = 0; k < i; k++) nth += same_part(&p->parts[k], &p->parts[i]);
    for (int k = 0; k < other->nparts; k++)
        if (same_part(&other->parts[k], &p->parts[i]) && !nth--) return &other->parts[k];
    return NULL;
}
// Whether this player's own Link has a piece of this name (it'll want the partner's for itself)
static bool mine(uint32_t vertices, uint16_t tag, bool rigid, uint16_t count) {
    for (int i = 0; i < g_ready_raw.nparts; i++) {
        const Part *q = &g_ready_raw.parts[i];
        if (q->vertices == vertices && q->tag == tag && q->rigid == rigid && q->count == count) return true;
    }
    return false;
}

static float g_side;           // (under g_lock)
static CoopBeside g_beside;
void coop_pose_beside(float side) { pthread_mutex_lock(&g_lock); g_side = side; pthread_mutex_unlock(&g_lock); }

bool coop_pose_partner_feet(float feet[3]) {
    pthread_mutex_lock(&g_lock);
    const bool ok = usable() && g_ring_n > 0;
    if (ok) {
        const Pose *p = &g_ring[g_ring_n - 1];
        float add[2];
        coop_beside(&g_beside, g_side, p->feet, p->yaw, add);
        memcpy(feet, p->feet, 3 * sizeof *feet), feet[0] += add[0], feet[2] += add[1];
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

// (the lock held, usable()) the two poses either side of the moment being played; before the first or past the last, that one alone
static void playing(const Pose **pp, const Pose **pe, float *pt) {
    const uint64_t now = coop_pose_now_ms();
    uint32_t at = (uint32_t)((int64_t)now - g_offset - COOP_POSE_DELAY_MS);
    int later = g_ring_n - 1, earlier = g_ring_n - 1;
    for (int i = 0; i < g_ring_n; i++) {
        if ((int32_t)(g_ring_time[i] - at) >= 0) { later = i; earlier = i ? i - 1 : i; break; }
    }
    const Pose *p = &g_ring[later], *e = &g_ring[earlier];
    float t = 1;
    if (later != earlier) t = (float)(int32_t)(at - g_ring_time[earlier]) / (float)(int32_t)(g_ring_time[later] - g_ring_time[earlier]);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    *pp = p, *pe = e, *pt = t;
}

bool coop_pose_partner_head(const float view[12], float head[12], bool *hidden) {
    pthread_mutex_lock(&g_lock);
    bool ok = false;
    if (usable()) {
        const Pose *p, *e;
        float t;
        playing(&p, &e, &t);
        int pick = -1;   // their hair; without one, their usual face
        for (int want = COOP_KIND_HAIR; pick < 0 && want >= 0; want = want == COOP_KIND_HAIR ? COOP_KIND_FACE : -1)
            for (int i = 0; i < p->nparts && pick < 0; i++)
                if (!p->parts[i].rigid && !p->parts[i].gone && p->parts[i].count < COOP_HEAD_BONES && coop_pose_link_kind(p->parts[i].vertices, false) == want) pick = i;
        if (pick >= 0) {
            const Part *q = &p->parts[pick], *eq = e != p ? same_in(e, p, pick) : q;
            float feet[3], add[2];
            for (int k = 0; k < 3; k++) feet[k] = e->feet[k] + (p->feet[k] - e->feet[k]) * t;
            float dy = p->yaw - e->yaw;
            dy -= 6.28318531f * roundf(dy / 6.28318531f);
            const float yaw = e->yaw + dy * t;
            coop_beside(&g_beside, g_side, feet, yaw, add);
            feet[0] += add[0], feet[2] += add[1];
            const float *to = p->bones[p->slots[q->first]], *from = eq ? e->bones[e->slots[eq->first]] : to;
            float m[12];
            for (int k = 0; k < 12; k++) m[k] = from[k] + (to[k] - from[k]) * t;
            from_relative(head, NULL, m, view, feet, yaw);
            if (hidden) *hidden = q->hidden;
            ok = true;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

bool coop_pose_apply(uint64_t frame, uint32_t vertices, uint16_t tag, uint32_t alt, bool rigid, float *bones, float *rot, uint32_t count, const float view[12],
                     bool *hidden) {
    pthread_mutex_lock(&g_lock);
    bool ok = false;
    if (frame != g_used_frame) { g_used_frame = frame; memset(g_used, 0, sizeof g_used); }
    if (usable()) {
        const Pose *p, *e;
        float t;
        playing(&p, &e, &t);
        const uint64_t now = coop_pose_now_ms();
        {   // how far behind the partner's present the picture is: the delay, or the newest pose's age when it has run out (held)
            float age = (float)((int64_t)now - g_offset - (int64_t)g_ring_time[g_ring_n - 1]);
            g_stats.rx_delay_ms = age > COOP_POSE_DELAY_MS ? age : (float)COOP_POSE_DELAY_MS;
        }
        // Theirs of the same name; else one of the size given as a stand-in (a gripping hand for an open one), or the same size
        // under another name (their model elsewhere in memory), that isn't one this Link draws as itself. The partner's parts are used in turn; a part drawn more
        // often here than there (another pass) wraps around to the first.
        int pick = -1, first_any = -1;
        for (int pass = 0; pass < 3 && pick < 0; pass++)
            for (int i = 0; i < p->nparts && pick < 0; i++) {
                const Part *q = &p->parts[i];
                if (q->rigid != (uint8_t)rigid || q->count != count || q->gone) continue;
                bool fits = pass == 0 ? q->vertices == vertices && q->tag == tag
                                      : (pass == 1 ? alt && q->vertices == alt : q->vertices == vertices) && !mine(q->vertices, q->tag, q->rigid, q->count);
                if (!fits) continue;
                if (first_any < 0) first_any = i;
                if (!g_used[i]) pick = i;
            }
        if (pick < 0) pick = first_any;  // (wraps)
        if (pick >= 0) {
            const Part *q = &p->parts[pick];
            g_used[pick] = 1;
            if (hidden) *hidden = q->hidden;  // (the latest's)
            // Blended part by part, not by bone number: bones that happen to coincide are shared differently from one pose to the next.
            // A part the earlier pose hasn't got appears at once.
            const Part *eq = e != p ? same_in(e, p, pick) : q;
            float feet[3];
            for (int k = 0; k < 3; k++) feet[k] = e->feet[k] + (p->feet[k] - e->feet[k]) * t;
            float dy = p->yaw - e->yaw;  // (the short way round)
            dy -= 6.28318531f * roundf(dy / 6.28318531f);
            const float yaw = e->yaw + dy * t;
            float add[2];
            coop_beside(&g_beside, g_side, feet, yaw, add);
            feet[0] += add[0], feet[2] += add[1];
            for (uint32_t b = 0; b < count; b++) {
                const float *to = p->bones[p->slots[q->first + b]];
                const float *from = eq ? e->bones[e->slots[eq->first + b]] : to;
                float m[12];
                for (int k = 0; k < 12; k++) m[k] = from[k] + (to[k] - from[k]) * t;
                from_relative(bones + b * 12, rot ? rot + b * 12 : NULL, m, view, feet, yaw);
                if (g_seen && rigid) g_seen(frame, vertices, m);
            }
            ok = true;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}
