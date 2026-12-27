// sshd-quest VR: wider game-side field of view (see xr_fov.h). The write into the game camera is in runtime/quality.c.
#include "xr_fov.h"
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include "../quality.h"

static _Atomic uint64_t g_req;    // h (low 32 bits) and v (high 32 bits) as float bits; 0 = none
static _Atomic uint32_t g_applied;

static uint64_t pack(float h, float v) { uint32_t a, b; memcpy(&a, &h, 4), memcpy(&b, &v, 4); return (uint64_t)a | (uint64_t)b << 32; }

void xr_fov_request(float h_deg, float v_deg) {
    if (!(v_deg > 10.0f && v_deg < 170.0f) || (h_deg != 0 && !(h_deg > 10.0f && h_deg < 175.0f))) { atomic_store(&g_req, 0); return; }
    atomic_store(&g_req, pack(h_deg, v_deg));
}
void xr_fov_release(void) { atomic_store(&g_req, 0); }

bool xr_fov_wanted(float *h_deg, float *v_deg) {
    uint64_t r = atomic_load(&g_req);
    if (r) {
        uint32_t a = (uint32_t)r, b = (uint32_t)(r >> 32);
        memcpy(h_deg, &a, 4), memcpy(v_deg, &b, 4);
        return true;
    }
    return quality_game_fov(h_deg, v_deg);
}

float xr_fov_game_fovy(float aspect) {
    float h, v;
    if (!xr_fov_wanted(&h, &v)) return 0;
    if (!(aspect > 0.2f && aspect < 10.0f)) aspect = 16.0f / 9.0f;
    const float k = 3.14159265f / 360.0f;  // degrees -> half angle in radians
    float tv = tanf(v * k), th = h > 0 ? tanf(h * k) / aspect : 0;
    float t = tv > th ? tv : th;
    float fovy = 2.0f * atanf(t) / 3.14159265f * 180.0f;
    if (fovy > 170.0f) fovy = 170.0f;
    return fovy;
}

void xr_fov_set_applied(float fovy) { uint32_t a; memcpy(&a, &fovy, 4); atomic_store(&g_applied, a); }
float xr_fov_applied_fovy(void) { uint32_t a = atomic_load(&g_applied); float f; memcpy(&f, &a, 4); return f; }
