// Is a draw of one of Link's parts the real one, or the copy the game draws a second time for a mirror floor (the Demise arena, B400)?
// Both go into the same target in the same pass with the same projection and a model-view of determinant +1 (measured, PC),
// so only the place tells them apart: the real one is at Link, the copy about 400 units away. Pure (unit test: sshd/tests/test_xr_maincopy.c).
#pragma once
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#define XR_HIS_REACH 250.0f   // (from the middle of his body; his hands, sword and shield stay within about 200 in any pose, the measured copy is 450 away)
// t: the draw's translation in view space; mid: the middle of Link's body in view space
static inline bool xr_at_link(const float t[3], const float mid[3]) {
    float x = t[0] - mid[0], y = t[1] - mid[1], z = t[2] - mid[2];
    return x * x + y * y + z * z < XR_HIS_REACH * XR_HIS_REACH;
}
// The mirror pass also draws into a PART of the eye-sized target: viewport (0, 360) 1279x720 of 1920x1080. The main eye pass starts at (0, 0).
// Exactly that shape (two thirds of the target, from a third down, at the left), so no other part-screen pass (menu pictures, map,
// portraits) is taken for it. Sizes are the game's own (the render scale only changes the host images); the tolerance covers rounding.
static inline bool xr_mirror_viewport(float x, float y, float w, unsigned tw, unsigned th) {
    float tol = 0.002f * (float)tw, dy = y - (float)th / 3.0f, dw = w - (float)tw * (2.0f / 3.0f);
    if (tol < 1.5f) tol = 1.5f;
    return tw >= 640 && x <= tol && dy <= tol && -dy <= tol && dw <= tol && -dw <= tol;
}
// A mirrored draw: is it Link's own reflection? p = its place in the shown camera's view (the reflected world point), V = that camera's
// world -> view (3x4, orthonormal), link = his feet in the world. The floor of the mirror is the plane y = 0 (measured, B400).
// His reflection is left out in first person: the mirror pass cannot hide head and body part by part and shows torn pieces of him.
static inline bool xr_mirrored_link(const float p[3], const float V[12], const float link[3]) {
    float d[3] = {p[0] - V[3], p[1] - V[7], p[2] - V[11]}, w[3];
    for (int c = 0; c < 3; c++) w[c] = V[c] * d[0] + V[4 + c] * d[1] + V[8 + c] * d[2];
    float x = w[0] - link[0], z = w[2] - link[2], up = -w[1] - link[1];
    return x * x + z * z < 90.0f * 90.0f && up > -40.0f && up < 260.0f;
}
// His pieces in the mirror pass, remembered: lying or flung he leaves the cylinder above with most of his bones (measured: legs, belt and tunic came back into the
// water while he was knocked down). A piece of his (by vertex count) seen at Link once stays his: the same vertex data is the same model.
// Forgotten at a stage change (the buffers are reused). Remembered only when the caller knows it is his model (by vertex count AND in his model memory): another
// actor's piece with the same count standing next to him is judged by its place each time.
typedef struct { uint64_t vb[24]; uint32_t count[24]; int n; char stage[9]; } XrMirrorHis;
static inline void xr_mirror_his_stage(XrMirrorHis *h, const char *stage) {
    if (strncmp(h->stage, stage, 8)) h->n = 0, strncpy(h->stage, stage, 8), h->stage[8] = 0;
}
static inline bool xr_mirrored_his(XrMirrorHis *h, uint64_t vb, uint32_t count, bool at_link, bool link_part) {
    for (int i = 0; i < h->n; i++) if (h->vb[i] == vb && h->count[i] == count) return true;
    if (at_link && link_part && h->n < 24) h->vb[h->n] = vb, h->count[h->n] = count, h->n++;
    return at_link;
}
// two world -> view matrices (3x4) of the same camera? (the mirror pass's camera looks from under the floor)
static inline bool xr_same_view(const float a[12], const float b[12]) {
    for (int r = 0; r < 3; r++)
        if (a[r * 4] * b[r * 4] + a[r * 4 + 1] * b[r * 4 + 1] + a[r * 4 + 2] * b[r * 4 + 2] < 0.9f) return false;
    float x = a[3] - b[3], y = a[7] - b[7], z = a[11] - b[11];
    return x * x + y * y + z * z < 150.0f * 150.0f;
}
