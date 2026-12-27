// sshd-quest VR: the game camera's field of view, widened so the game DRAWS and CULLS what a headset eye can see.
// The Quest stereo code (xr_stereo.c / xr.c, not touched here) calls xr_fov_request() with the per-eye FOV it got from
// xrLocateViews (about 94 x 99 degrees); the game camera's own FOV is about 92 x 60, so without this the view is cropped
// (nothing exists outside the game's frustum: it is neither drawn nor, for actors, even alive in the draw list).
//
// How it works (runtime/quality.c, called from the LookAtCamera hook xr_head.c rt_sshd_lookat on the game thread): before the
// game builds its frustum from dCamera_c's view FOV (mView.mFov, then setFrustum -> EGG::Screen::SetFovy + mFrustum_c::set),
// that FOV is replaced by the vertical angle that covers both requested angles at the game's own aspect ratio:
//     tan(fovy/2) = max(tan(v/2), tan(h/2) / aspect)
// so the projection written to the vertex constant buffer (cbuf 0) AND the culling frustum (actor cull test, draw lists) are
// both the wider one. The picture then holds the requested angles and more; the stereo code re-projects to exactly the
// eye's frustum (xr_fov_game_tan() gives the tangents the game now draws with).
#pragma once
#include <stdbool.h>

// Any thread. h_deg / v_deg: full horizontal / vertical field of view the consumer needs, degrees. 0 for h: only v counts.
// Both 0 (or xr_fov_release()): no request. The ini / env `game_fov = <h>x<v>` is used when there is no request.
void xr_fov_request(float h_deg, float v_deg);
void xr_fov_release(void);
// The active request (request first, then the ini / env value). false: none.
bool xr_fov_wanted(float *h_deg, float *v_deg);
// The vertical FOV (degrees) the game camera should use given its aspect ratio (width / height), or 0 when nothing is wanted.
float xr_fov_game_fovy(float aspect);
// What the game camera was set to last (degrees, vertical), 0 when no override is active. For the stereo code and the logs.
float xr_fov_applied_fovy(void);
