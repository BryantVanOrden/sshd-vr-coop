// sshd-quest close-range quality options: anisotropic filtering + mip bias, model LOD / draw distance,
// shadow map resolution, supersampling, game-side field of view. All OFF by default. Documented in
// sshd/docs/visual-stack.md ("Close-range quality"). Option lookup: environment (LARECOMP_<NAME>) wins over the ini key,
// which wins over the `visual = ultra` preset's value, which wins over the default.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// ini hook (settings.c): true when `key` is one of ours (and was stored)
bool quality_ini(const char *key, const char *val);
void quality_ini_save(void *file);  // FILE *: writes the keys that were set in the ini

bool quality_ultra(void);          // visual = ultra
int quality_aniso(void);           // 0 = the game's own, else 2..16 (ini aniso / LARECOMP_ANISO / ultra)
float quality_mip_bias(void);      // added to the mipmapped colour samplers' LOD bias (negative = sharper); 0 = off
int quality_lod(void);             // 0 game, 1 high, 2 max
float quality_draw_distance(void); // multiplier on the actors' culling distance, 1 = the game's own
int quality_shadow_res(void);      // 1, 2 or 4: render targets of the small projected-shadow textures are this much bigger
float quality_ssaa(void);          // 1 = off, 1.5, 2: multiplier on the internal resolution (output_scale.c)
// game_fov = <h>x<v> degrees (or just <v>): the game's own camera frustum (draw + cull) widened to this. false: not set.
bool quality_game_fov(float *h_deg, float *v_deg);

// textures.c: a render target that gets a fixed bigger allocation (shadow textures); 1 = no
float quality_texture_scale(uint32_t target, uint32_t samples, uint32_t flags, uint32_t w, uint32_t h);

// Game-thread tick, called from the LookAtCamera hook (xr_head.c rt_sshd_lookat) with the camera object: FOV override,
// draw distance, research dumps. Cheap when everything is off.
void quality_camera_tick(uint64_t lookat_obj);

// main.c boot: registers the guest-function wrappers (grass draw distance). Before any game code runs.
void quality_boot(void);
