// sshd-quest VR: a ray against the shapes an actor is HIT on (xr_solid.c), pure: unit test sshd/tests/test_solid_ray.c.
// The game tests an arrow's collider against the targets' own shapes (cCcS "Tg" list): sphere, capsule, upright cylinder, triangle.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

enum { XR_HIT_SPHERE = 1, XR_HIT_CAPSULE, XR_HIT_CYLINDER };
typedef struct {
    int kind;
    float a[3];    // sphere: centre; capsule: one end; cylinder: centre of the bottom
    float b[3];    // capsule: the other end
    float r, h;    // radius; h: cylinder height, sphere: its stretch upwards (1 = round)
} XrHitShape;

// Whether a shot's attack collider meets a target collider, as the game decides it (main+0xfd425c): the target is on (bit 0 of its
// parameters), the two share a group (bits 1..5) and the target takes the attack's type.
static inline bool xr_shot_meets(uint32_t at_type, uint32_t at_prm, uint32_t tg_types, uint32_t tg_prm) {
    return (tg_prm & 1u) && (at_prm & tg_prm & 0x3eu) && (at_type & tg_types);
}

#define XR_AT_PELLET 0x80u
#define XR_PRM_PELLET 0x28bbu
// What each aiming action shoots, as its attack collider says it (read in the game with LARECOMP_SSHD_CLAW_LOG=1, F402 / F300_1,
// the arrow's, the Beetle's and Link's own claw collider). false: nothing that a target's shape stops (the ring then
// goes by the world alone).
typedef struct { uint32_t type, prm; } XrShot;
static inline bool xr_shot_of(uint32_t action, XrShot *s) {
    if (action == 0x45u) { s->type = 0x2000u, s->prm = 0x20038bbu; return true; }                      // the Bow's arrow
    if (action == 0x46u) { s->type = XR_AT_PELLET, s->prm = XR_PRM_PELLET; return true; }              // the Slingshot's pellet
    if (action == 0x5fu) { s->type = 0x40u, s->prm = 0x209bu; return true; }                           // the Beetle
    if (action == 0x59u || action == 0x5cu || action == 0x5eu) { s->type = 0x4000u, s->prm = 0x2c7bu; return true; }   // the Clawshots
    return false;
}

// Every function: the distance along the unit direction d from o to where the ray enters the shape, at most `max`; `max` when it misses
// or when o is inside (a shape the hand is in is not a target).
static inline float xr_ray_sphere(const float c[3], float r, float sy, const float o[3], const float d[3], float max) {
    float m[3] = {o[0] - c[0], (o[1] - c[1]) / sy, o[2] - c[2]}, e[3] = {d[0], d[1] / sy, d[2]};   // (stretched: squeeze the space; t stays)
    float A = e[0] * e[0] + e[1] * e[1] + e[2] * e[2], B = m[0] * e[0] + m[1] * e[1] + m[2] * e[2], C = m[0] * m[0] + m[1] * m[1] + m[2] * m[2] - r * r;
    float disc = B * B - A * C;
    if (C <= 0.0f || disc <= 0.0f || A < 1e-9f) return max;
    float t = (-B - sqrtf(disc)) / A;
    return t > 0.0f && t < max ? t : max;
}

static inline float xr_ray_cylinder(const float base[3], float r, float h, const float o[3], const float d[3], float max) {
    float t0 = -1e9f, t1 = 1e9f;
    if (fabsf(d[1]) < 1e-6f) { if (o[1] < base[1] || o[1] > base[1] + h) return max; }
    else {
        float p = (base[1] - o[1]) / d[1], q = (base[1] + h - o[1]) / d[1];
        t0 = fminf(p, q), t1 = fmaxf(p, q);
    }
    float mx = o[0] - base[0], mz = o[2] - base[2], A = d[0] * d[0] + d[2] * d[2], B = mx * d[0] + mz * d[2], C = mx * mx + mz * mz - r * r;
    if (A < 1e-9f) { if (C > 0.0f) return max; }
    else {
        float disc = B * B - A * C;
        if (disc <= 0.0f) return max;
        float s = sqrtf(disc);
        t0 = fmaxf(t0, (-B - s) / A), t1 = fminf(t1, (-B + s) / A);
    }
    return t1 < t0 || t0 <= 0.0f || t0 >= max ? max : t0;
}

static inline float xr_ray_capsule(const float a[3], const float b[3], float r, const float o[3], const float d[3], float max) {
    float u[3], m[3], uu = 0, um = 0, ud = 0, md = 0, mm = 0;
    for (int k = 0; k < 3; k++) u[k] = b[k] - a[k], m[k] = o[k] - a[k], uu += u[k] * u[k], um += u[k] * m[k], ud += u[k] * d[k], md += m[k] * d[k], mm += m[k] * m[k];
    if (uu < 1e-6f) return xr_ray_sphere(a, r, 1.0f, o, d, max);
    float s = fminf(fmaxf(um / uu, 0.0f), 1.0f), out = 0;   // o inside?
    for (int k = 0; k < 3; k++) { float w = m[k] - s * u[k]; out += w * w; }
    if (out <= r * r) return max;
    float best = xr_ray_sphere(b, r, 1.0f, o, d, xr_ray_sphere(a, r, 1.0f, o, d, max));
    float A = uu - ud * ud, B = uu * md - um * ud, C = uu * (mm - r * r) - um * um, disc = B * B - A * C;
    if (A > 1e-6f * uu && disc > 0.0f) {   // the side between the ends
        float t = (-B - sqrtf(disc)) / A, along = um + t * ud;
        if (t > 0.0f && t < best && along >= 0.0f && along <= uu) best = t;
    }
    return best;
}

static inline float xr_ray_shape(const XrHitShape *s, const float o[3], const float d[3], float max) {
    if (s->kind == XR_HIT_SPHERE) return xr_ray_sphere(s->a, s->r, s->h, o, d, max);
    if (s->kind == XR_HIT_CAPSULE) return xr_ray_capsule(s->a, s->b, s->r, o, d, max);
    if (s->kind == XR_HIT_CYLINDER) return xr_ray_cylinder(s->a, s->r, s->h, o, d, max);
    return max;
}
