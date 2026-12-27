// See coop_near.h.
#include "coop_near.h"
#include <math.h>
#include <stdatomic.h>

// How far above their feet my eye may be and still be in their body (they are about 170 tall); the wider pair holds what is hidden already.
#define EYE_LOW_HIDE (-40.0f)
#define EYE_HIGH_HIDE 230.0f
#define EYE_LOW_SHOW (-60.0f)
#define EYE_HIGH_SHOW 250.0f

bool coop_near_rule(bool hidden, const CoopNearIn *in) {
    if (!in->first_person) return false;
    const float eye = hypotf(in->eye[0] - in->them[0], in->eye[2] - in->them[2]), dy = in->eye[1] - in->them[1];
    const float feet = hypotf(in->me[0] - in->them[0], in->me[2] - in->them[2]), fy = fabsf(in->me[1] - in->them[1]);
    const float r = hidden ? COOP_NEAR_SHOW : COOP_NEAR_HIDE;
    if (eye < r && dy > (hidden ? EYE_LOW_SHOW : EYE_LOW_HIDE) && dy < (hidden ? EYE_HIGH_SHOW : EYE_HIGH_HIDE)) return true;
    // A story scene that stands both on one spot: it stays hidden (and starts hidden) whatever my head does, until the scene ends or the two are apart.
    return in->in_event && feet < r && fy < 100.0f;
}

void coop_beside(CoopBeside *b, float side, const float feet[3], float yaw, float out[2]) {
    out[0] = out[1] = 0;
    if (side == 0) { b->have = false; return; }
    if (!b->have || hypotf(feet[0] - b->feet[0], feet[2] - b->feet[1]) > 150.0f) b->have = true, b->dir[0] = -cosf(yaw), b->dir[1] = sinf(yaw);
    b->feet[0] = feet[0], b->feet[1] = feet[2];
    out[0] = side * b->dir[0], out[1] = side * b->dir[1];
}

static atomic_bool g_hidden;
static _Atomic uint64_t g_at;

static _Atomic uint64_t g_scene_at;
void coop_near_scene(bool on, uint64_t now_ms) { atomic_store(&g_scene_at, on ? now_ms : 0); }

bool coop_near_update(const CoopNearIn *in, uint64_t now_ms) {
    const uint64_t s = atomic_load(&g_scene_at);
    static bool linger;   // after the scene: not back while we still stand on one spot (it would pop into my body)
    const bool scene = s && now_ms - s < 500;
    if (scene) linger = true;
    else if (linger && !(hypotf(in->me[0] - in->them[0], in->me[2] - in->them[2]) < 80.0f && fabsf(in->me[1] - in->them[1]) < 100.0f)) linger = false;
    const bool h = scene || linger || coop_near_rule(coop_near_hidden(now_ms), in);
    atomic_store(&g_hidden, h), atomic_store(&g_at, now_ms);
    return h;
}
bool coop_near_hidden(uint64_t now_ms) { return atomic_load(&g_hidden) && now_ms - atomic_load(&g_at) < 500; }
