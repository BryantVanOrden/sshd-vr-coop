// sshd-quest VR: the HUD on its own panel (runtime/xr/xr_hudpanel.c; the renderer side is the "HUD panel" block in nvn/vulkan/exec.c).
// SSHD draws its HUD (hearts, item buttons, text, prompts) into the same image as the 3D picture, after the 3D pass, with a centred
// orthographic projection. In stereo that HUD is taken OUT of the eye images: from its first draw on, the draws into the main target go to a
// transparent RGBA image of their own (same size and format as the eye image; alpha = coverage, colour premultiplied), and the eye image stays
// the HUD-less 3D picture. The compositor then puts that one HUD image on a flat panel at a set distance: both eyes see the same panel,
// offset by the panel's parallax, so it is not doubled (the old way, a per-eye shift of the ortho draws inside the eye image: xr_hud.c).
//
// Who shows the panel is a "consumer" (so the HUD never disappears when nothing can show it):
//   * the side-by-side preview (LARECOMP_SSHD_SBS=1, device.c) registers itself and draws the panel over each eye's half;
//   * the Quest / stream path calls xr_hudpanel_set_consumer(true) and puts xr_hud_image() on an OpenXR quad layer (xr_hud_panel_layout() = its size).
// Under multiview (LARECOMP_SSHD_MV=1: both eyes are two layers of one image) the panel image is 2-layer as well, the HUD drawn into both layers with
// the same unshifted camera block: either layer is THE panel (an OpenXR quad layer copies layer 0, VkImageSubresource arrayLayer 0).
// Env: LARECOMP_SSHD_HUD_PANEL=0 off (the old per-eye shift), LARECOMP_SSHD_HUD_DEPTH_M (panel distance, default 1.75), LARECOMP_SSHD_HUD_SCALE
// (the panel's size as a fraction of the eye image: default 0.85, i.e. 3 m wide at 1.75 m for the game's ~92 degree field; was 0.6 at 2 m: tiny),
// LARECOMP_SSHD_HUD_DROP (how far the panel's centre hangs below the centre of the view, as a fraction of the eye image's height: default 0.075, so
// the hearts sit in the upper part of the view and the HUD no longer floats mid-picture; xr_hudpanel_drop()).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// ---- for the display path (Quest / stream host; no change to xr.c needed to try it: call these from where the eye layers are made)
// Say that somebody will show the panel (true) / not any more (false). Until then the HUD stays in the eye images.
void xr_hudpanel_set_consumer(bool on);

typedef struct {
    uint64_t vk_image;     // VkImage handle (the renderer's device): the HUD, RGBA8 UNORM, alpha = coverage, colour PREMULTIPLIED by alpha
                           // (OpenXR: XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT without UNPREMULTIPLIED_ALPHA_BIT; or copy it into the
                           // quad layer's swapchain image, which is a VkCmdCopyImage between the two UNORM views)
    uint32_t width, height;
    int vk_format;         // VkFormat value
    uint64_t frame;        // present count of the frame the image belongs to (changes when a new HUD image was drawn)
    bool origin_lower_left;// true: image row 0 is the screen's bottom (flip v when sampling / copying)
} XrHudImage;
// The newest HUD image; false when the frame had no HUD (menus, cutscenes, title: those are screen mode, the HUD is in the picture).
// Valid until the next present on the render thread (the image is rewritten by the next frame's HUD).
bool xr_hud_image(XrHudImage *out);
// Where the panel hangs: distance in metres, and its size in metres for the game's field of view (head-locked and centred by default;
// whoever shows it may follow gaze instead, a "follows gaze" setting).
void xr_hud_panel_layout(float *dist_m, float *width_m, float *height_m);

// ---- renderer side
void xr_hudpanel_set_flat_frame(bool flat);   // device.c, once per present: the next frame is a flat (screen quad) frame: no HUD split
bool xr_hudpanel_enabled(void);            // consumer registered and not switched off (still: only stereo world frames get split)
// exec.c: is this draw (vertex cbuf 0 u / size, target rt_w x rt_h) the first HUD draw of the frame? Then the HUD redirect starts.
bool xr_hudpanel_trigger(const float *u, uint64_t size, unsigned rt_w, unsigned rt_h);
void xr_hudpanel_set_active(bool on);      // exec.c: the redirect is on for the frame being built (xr_hud.c leaves the ortho draws alone then)
bool xr_hudpanel_active(void);
// The panel's geometry for a compositor that draws it into the eye image of `eye_x` (view-space x offset of that eye in game units: + = left eye):
// the horizontal shift in NDC (+ = right) of the whole panel image, and its size as a fraction of the eye image.
float xr_hudpanel_shift_ndc(float eye_x);
float xr_hudpanel_scale(void);
float xr_hudpanel_drop(void);              // fraction of the eye image's height the panel's centre sits BELOW the view centre (a quad layer: move it down by drop * height_m)

// Reading text (a message window, a choice, item-get, a sign, a shop): drawn on the HUD panel's quad layer at the panel's own pixels and in the letters' own
// proportions, also when the HUD otherwise stays in the eye images (LARECOMP_SSHD_XR_HUDQUAD=0). LARECOMP_SSHD_XR_TEXT=0 off.
void xr_hudpanel_set_text(bool on);        // the Quest path: text may go to the panel
bool xr_hudpanel_text_on(void);
bool xr_hudpanel_reading(void);            // ...and the view is a conversation or a shop right now
float xr_hudpanel_text_raise(void);
void xr_hudpanel_set_frame_text(bool text);   // the HUD image being drawn is a reading one
bool xr_hudpanel_frame_text(void);
