// Skyward Sword HD co-op, step 1: both games exchange live player state (position, facing, stage) over sshd/coop.
// Settings coop_enable / coop_role / coop_host / coop_join / coop_code (larecomp.ini) or the environment:
//   LARECOMP_COOP=host | join:<ip[:port]>   LARECOMP_COOP_ROLE=link|zelda   LARECOMP_COOP_CODE=<join code>
//   LARECOMP_COOP_BIND=<ip> (tests: 127.0.0.1)   LARECOMP_COOP_PROBE=1 (find Link's fields, see coop_sshd.c)
//   LARECOMP_COOP_STAGE_WATCH=1 (log every stage-shaped string that changes: the stage field may be the wrong one, see coop_sshd.c)
//   LARECOMP_COOP_POS_OFF / _ROT_OFF / _STAGE_OFF = hex offsets (override the built-in ones while they are being checked)
// The partner's state is logged once a second ("[coop] partner Zelda at x y z in <stage>, rtt N ms") and drawn as a radar marker (runtime/ui/coop_radar.mm).
//   LARECOMP_COOP_RADAR=0 hides the radar.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
// Once per presented frame, on the render thread (runtime/ui/save_editor.mm save_editor_frame). Cheap when co-op and the probe are off.
void coop_sshd_frame(uint64_t frame);
// Stops the co-op thread (joins it, then the session and the transport are freed). Any thread, repeatable; also registered with atexit.
void coop_sshd_shutdown(void);

// A copy of what the radar needs, taken under a lock (the co-op thread writes the partner half, the render thread the self half).
typedef struct {
    bool active;            // co-op is on
    bool have_self;         // Link's position was read
    bool have_partner;      // a partner state arrived and its position is usable
    bool same_stage;
    uint8_t partner_role;   // SSHD_ROLE_*
    int8_t self_room, partner_room;
    int8_t self_layer, partner_layer;  // the stage layer: the same stage on another layer is another world state
    char self_stage[8], partner_stage[8];
    float self_pos[3], self_yaw;       // radians, forward = (sin yaw, cos yaw) in (x, z)
    float partner_pos[3], partner_yaw;
    float partner_age_s;               // since the state was received
    uint16_t partner_health, partner_max_health;
    int rtt_ms;
    bool host;                         // this game hosts the session
    bool partner_up;                   // the partner is connected now
    char partner_name[24];             // the partner's player name ("" until known)
    uint8_t my_look;                   // SSHD_ROLE_*: how I appear to the partner
} CoopSshdView;
// false (and *v zeroed) when co-op is off. Cheap; call from the render thread each frame.
bool coop_sshd_view(CoopSshdView *v);
// What to call the partner on screen (HUD tag, radar, menu): their own player name; when they have none, or it is just a character's name ("Link" / "Zelda": the default a player gets from the seat
// they joined in), the character they APPEAR as now (the look in their state: a partner who plays Zelda must not be tagged "Link"). Returns `out`.
const char *coop_sshd_partner_label(const CoopSshdView *v, char *out, unsigned cap);
// Any thread, lock-free: the partner's chosen look (SSHD_ROLE_LINK / SSHD_ROLE_ZELDA), -1 before their first state arrives.
int coop_sshd_partner_look(void);
// Any thread: show a one-line notice on screen for 5 s (runtime/ui/coop_radar.mm); no-op when the overlay is not built.
void coop_toast_push(const char *text);
// Any thread: co-op is on (the session thread runs).
bool coop_sshd_enabled(void);
// Any thread: this process is a co-op guest and LARECOMP_COOP_WORLD names the host's wiiking2.sav (copied into path). Used by the save mount.
bool coop_sshd_world_copy_source(char *path, size_t cap);
// Any thread: the session is connected to the partner (events are delivered; before that they would be lost).
bool coop_sshd_partner_up(void);
// Any thread: the co-op settings have been read (coop_sshd_enabled is final from here on).
bool coop_sshd_ready(void);
// Any thread: a reliable event (type >= 64) to the partner; false when not connected or the queue is full.
bool coop_sshd_send_event(uint16_t type, const void *data, int len);
// Any thread: Link's current stage (8 chars, NUL padded), room and layer, read from the game; false when no game is running.
bool coop_sshd_live_stage(char stage[8], int8_t *room, int8_t *layer);
// Any thread: appear as Link (SSHD_ROLE_LINK) or Zelda (SSHD_ROLE_ZELDA) from now on (the in-game menu; the partner sees it at once).
void coop_sshd_set_look(int look);
#ifdef __cplusplus
}
#endif
