/* coop_session.c - see coop_session.h. */
#include "coop_session.h"

#include <stdlib.h>
#include <string.h>

struct CoopSession {
    CoopNet *net;
    CoopSessionHooks h;
    uint8_t mine[COOP_WORLD_MAX], theirs[COOP_WORLD_MAX];
    int mine_len, theirs_len;
    bool resend;      /* our world has to be sent (changed, or a (re)connect) */
};

CoopSession *coop_session_create(CoopNet *net, const CoopSessionHooks *hooks) {
    CoopSession *s = (CoopSession *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->net = net;
    if (hooks) s->h = *hooks;
    return s;
}
void coop_session_destroy(CoopSession *s) { free(s); }

const char *coop_session_notice_text(int k) {
    switch (k) {
    case COOP_SES_N_HOSTING: return "Waiting for your partner...";
    case COOP_SES_N_PARTNER_JOINED: return "%s joined you.";
    case COOP_SES_N_PARTNER_LOST: return "Lost %s. Trying to get back to them...";
    case COOP_SES_N_PARTNER_BACK: return "Back together with %s.";
    case COOP_SES_N_JOINED: return "Joined %s's world.";
    case COOP_SES_N_REFUSED: return "%s could not be joined.";
    case COOP_SES_N_ENDED: return "Co-op ended.";
    case COOP_SES_N_PARTNER_WORLD: return "%s went somewhere else.";
    default: return "";
    }
}

static void toast(CoopSession *s, int kind, const char *name, int arg) {
    if (s->h.on_notice) s->h.on_notice(s->h.user, kind, name ? name : "", arg);
}

void coop_session_set_world(CoopSession *s, const uint8_t *id, int len) {
    if (len < 0 || len > COOP_WORLD_MAX) return;
    if (len == s->mine_len && !memcmp(id, s->mine, (size_t)len)) return;
    memcpy(s->mine, id, (size_t)len), s->mine_len = len;
    s->resend = true;
}

void coop_session_tick(CoopSession *s) {
    CoopNotice n;
    while (coop_net_next_notice(s->net, &n)) {
        switch (n.kind) {
        case COOP_N_HOSTING: toast(s, COOP_SES_N_HOSTING, "", n.role); break;
        case COOP_N_GUEST_JOINED:
            toast(s, COOP_SES_N_PARTNER_JOINED, n.name, n.role);
            s->resend = true, s->theirs_len = 0;
            if (s->h.on_connected) s->h.on_connected(s->h.user, true, n.role == COOP_ROLE_LINK ? COOP_ROLE_ZELDA : COOP_ROLE_LINK, n.role);
            break;
        case COOP_N_CONNECTED:
            toast(s, COOP_SES_N_JOINED, n.name, n.role);
            s->resend = true, s->theirs_len = 0;
            if (s->h.on_connected) s->h.on_connected(s->h.user, false, n.role, n.role == COOP_ROLE_LINK ? COOP_ROLE_ZELDA : COOP_ROLE_LINK);
            break;
        case COOP_N_GUEST_LOST: case COOP_N_HOST_LOST: toast(s, COOP_SES_N_PARTNER_LOST, n.name, n.arg); break;
        case COOP_N_GUEST_BACK: case COOP_N_HOST_BACK: toast(s, COOP_SES_N_PARTNER_BACK, n.name, 0), s->resend = true; break;
        case COOP_N_REFUSED: toast(s, COOP_SES_N_REFUSED, "", n.arg); break;
        case COOP_N_STOPPED: toast(s, COOP_SES_N_ENDED, "", 0); s->theirs_len = 0; break;
        default: break;
        }
    }
    CoopNetInfo info;
    coop_net_info(s->net, &info);
    if (s->resend && info.partner_up && s->mine_len && coop_net_send_event(s->net, COOP_EV_WORLD, s->mine, s->mine_len)) s->resend = false;
    uint16_t type;
    uint8_t data[COOP_EVENT_DATA];
    int len;
    while (coop_net_next_event(s->net, &type, data, &len)) {
        if (type == COOP_EV_WORLD) {
            if (len < 1 || len > COOP_WORLD_MAX) continue;
            memcpy(s->theirs, data, (size_t)len), s->theirs_len = len;
            if (s->h.on_partner_world) s->h.on_partner_world(s->h.user, data, len);
            toast(s, COOP_SES_N_PARTNER_WORLD, info.partner_name, 0);
        } else if (type >= COOP_EV_GAME_FIRST && s->h.on_event) s->h.on_event(s->h.user, type, data, len);
    }
}

bool coop_session_partner_world(CoopSession *s, uint8_t *out, int cap, int *len) {
    if (!s->theirs_len || s->theirs_len > cap) return false;
    memcpy(out, s->theirs, (size_t)s->theirs_len), *len = s->theirs_len;
    return true;
}
bool coop_session_same_world(CoopSession *s) {
    return s->theirs_len && s->theirs_len == s->mine_len && !memcmp(s->theirs, s->mine, (size_t)s->mine_len);
}
bool coop_session_send_event(CoopSession *s, uint16_t type, const void *data, int len) {
    return type >= COOP_EV_GAME_FIRST && coop_net_send_event(s->net, type, data, len);
}
bool coop_session_connected(CoopSession *s) {
    CoopNetInfo i;
    coop_net_info(s->net, &i);
    return i.partner_up;
}
