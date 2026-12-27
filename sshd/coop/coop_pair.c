/* coop_pair.c - see coop_pair.h. Logic follows the sister Breath of the Wild project's runtime/coop_pair.c, without its settings / plan / pc-mode coupling. */
#include "coop_pair.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct CoopPairDriver {
    CoopNet *net;
    CoopPairCfg cfg;
    CoopPair st;
    CoopPeer last_peers[PAIR_PEERS];
    int last_npeers;
    char partner_name[COOP_NAME_LEN];
    bool discovering;
};

const char *coop_pair_status_name(int s) {
    static const char *const n[PAIR_S_COUNT] = {"off", "searching", "seen", "waiting-for-host", "hosting", "hosting-with-partner", "ask",
                                                "can-join", "joining", "guest", "lost", "update", "manual"};
    return s >= 0 && s < PAIR_S_COUNT ? n[s] : "?";
}

static void logf_(CoopPairDriver *d, const char *msg) { if (d->cfg.hooks.log) d->cfg.hooks.log(d->cfg.hooks.user, msg); }

CoopPairDriver *coop_pair_driver_create(CoopNet *net, const CoopPairCfg *cfg) {
    CoopPairDriver *d = (CoopPairDriver *)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->net = net, d->cfg = *cfg;
    coop_pair_init(&d->st);
    return d;
}
void coop_pair_driver_destroy(CoopPairDriver *d) {
    if (!d) return;
    if (d->discovering) coop_net_presence_set(d->net, NULL);
    free(d);
}
void coop_pair_driver_set_cfg(CoopPairDriver *d, const CoopPairCfg *cfg) { d->cfg = *cfg; }

static int peer_index_by_id(CoopPairDriver *d, uint64_t id) {
    for (int i = 0; i < d->last_npeers; i++)
        if (d->last_peers[i].device_id == id) return i;
    return -1;
}
static bool is_trusted(const CoopPairDriver *d, uint64_t id) {
    for (int i = 0; i < d->cfg.ntrusted; i++) if (d->cfg.trusted[i] == id) return true;
    return false;
}
static void trust_add(CoopPairDriver *d, uint64_t id) {
    if (!id || is_trusted(d, id)) return;
    if (d->cfg.ntrusted == 4) memmove(&d->cfg.trusted[0], &d->cfg.trusted[1], 3 * sizeof d->cfg.trusted[0]), d->cfg.ntrusted = 3;
    d->cfg.trusted[d->cfg.ntrusted++] = id;
    if (d->cfg.hooks.trusted_changed) d->cfg.hooks.trusted_changed(d->cfg.hooks.user, d->cfg.trusted, d->cfg.ntrusted);
}

void coop_pair_driver_answer(CoopPairDriver *d, bool join) {
    int i = peer_index_by_id(d, d->st.prompt_id);
    if (i < 0) return;
    CoopPeer p = d->last_peers[i];
    coop_pair_answer(&d->st, &p, join);
    if (join) trust_add(d, p.device_id);
}
void coop_pair_driver_join(CoopPairDriver *d, uint64_t id) {
    int i = peer_index_by_id(d, id);
    if (i < 0) return;
    CoopPeer p = d->last_peers[i];
    coop_pair_answer(&d->st, &p, true);
    trust_add(d, p.device_id);
}
void coop_pair_driver_left(CoopPairDriver *d) { coop_pair_left(&d->st, NULL); }

void coop_pair_driver_view(CoopPairDriver *d, CoopPairView *out, CoopPeer *partner, bool *valid) {
    *out = d->st.view;
    if (valid) *valid = false;
    if (partner && valid && out->peer >= 0 && out->peer < d->last_npeers) *partner = d->last_peers[out->peer], *valid = true;
}

static bool do_act(CoopPairDriver *d, const CoopPairOut *out, const CoopPeer *peers, int np) {
    char line[160];
    bool ok = false;
    switch (out->act) {
    case PAIR_ACT_HOST: {
        CoopHostCfg h;
        memset(&h, 0, sizeof h);
        h.port = d->cfg.session_port;
        h.lan_only = true;   /* a pair room has no code: nobody from outside this network */
        ok = coop_net_host(d->net, &h);
        snprintf(line, sizeof line, "[pair] hosting a pair room: %s", ok ? "started" : coop_net_error(d->net));
        logf_(d, line);
        break;
    }
    case PAIR_ACT_JOIN:
    case PAIR_ACT_YIELD: {
        if (out->peer < 0 || out->peer >= np) return false;
        const CoopPeer *p = &peers[out->peer];
        char addr[96];
        snprintf(addr, sizeof addr, "%s:%u", p->addr, (unsigned)p->port);
        ok = coop_net_join(d->net, addr, "");   /* (leaves our own room first) */
        snprintf(line, sizeof line, "[pair] joining %s at %s: %s", p->name, addr, ok ? "started" : coop_net_error(d->net));
        logf_(d, line);
        if (ok) {
            snprintf(d->partner_name, sizeof d->partner_name, "%s", p->name);
            snprintf(d->cfg.saved_addr, sizeof d->cfg.saved_addr, "%s", addr);
            if (out->trust || is_trusted(d, p->device_id)) trust_add(d, p->device_id);
        }
        break;
    }
    case PAIR_ACT_JOIN_ADDR:
        if (!d->cfg.saved_addr[0]) return false;
        ok = coop_net_join(d->net, d->cfg.saved_addr, "");
        break;
    case PAIR_ACT_STOP:
        coop_net_leave(d->net);
        ok = true;
        break;
    default: return true;
    }
    return ok;
}

void coop_pair_driver_tick(CoopPairDriver *d) {
    uint64_t now = coop_net_now_ns();
    CoopPairHooks *hk = &d->cfg.hooks;
    bool up = hk->game_up ? hk->game_up(hk->user) : true;
    bool in_world = up && (hk->in_world ? hk->in_world(hk->user) : false);
    bool enabled = d->cfg.enabled;
    CoopNetInfo ni;
    coop_net_info(d->net, &ni);
    bool net_on = ni.state != COOP_S_OFF && ni.state != COOP_S_REFUSED, net_host = net_on && ni.host;

    if (ni.state == COOP_S_REFUSED) {   /* the host sent us away or refused: not joined again by itself */
        coop_net_leave(d->net);
        coop_pair_left(&d->st, NULL);
        net_on = net_host = false;
    }
    if (enabled && !d->discovering) d->discovering = true;
    if (!enabled && d->discovering) d->discovering = false, coop_net_presence_set(d->net, NULL);
    if (enabled) {
        CoopPresenceInfo me;
        memset(&me, 0, sizeof me);
        me.role = d->cfg.role;
        memcpy(me.name, d->cfg.name, sizeof me.name), memcpy(me.model, d->cfg.model, sizeof me.model);
        me.in_world = in_world || net_host, me.usually_host = d->cfg.usually_host;
        coop_net_presence_set(d->net, &me);
    }
    CoopPeer peers[PAIR_PEERS];
    int np = enabled ? coop_net_peers(d->net, peers, PAIR_PEERS) : 0;

    CoopPairIn in;
    memset(&in, 0, sizeof in);
    in.enabled = enabled, in.off_reason = PAIR_OFF_SETTING;
    in.can_act = up, in.my_id = 0;
    in.my_id = coop_net_device_id(d->net);
    in.in_world = in_world, in.usually_host = d->cfg.usually_host, in.auto_trusted = d->cfg.auto_trusted;
    in.net_on = net_on, in.net_host = net_host;
    in.has_guest = net_host && ni.partner_up;
    in.guest_up = net_on && !net_host && ni.partner_up;
    in.have_saved_addr = d->cfg.saved_addr[0] != 0;
    in.peers = peers, in.npeers = np, in.trusted = d->cfg.trusted, in.ntrusted = d->cfg.ntrusted, in.version = (int)COOP_PROTOCOL;
    in.now_ns = now;

    CoopPairOut out;
    coop_pair_step(&d->st, &in, &out);
    bool ok = true;
    if (out.act != PAIR_ACT_NONE) {
        ok = do_act(d, &out, peers, np);
        coop_pair_acted(&d->st, &in, &out, ok);
    }
    if (out.notice && (out.act == PAIR_ACT_NONE || ok) && hk->notice) {
        const char *who = d->partner_name;
        if (out.peer >= 0 && out.peer < np) who = peers[out.peer].name;
        else if (d->st.view.update_peer >= 0 && d->st.view.update_peer < np && out.notice == PAIR_N_UPDATE) who = peers[d->st.view.update_peer].name;
        else if (d->st.view.peer >= 0 && d->st.view.peer < np) who = peers[d->st.view.peer].name;
        hk->notice(hk->user, out.notice, who);
    }
    memcpy(d->last_peers, peers, sizeof(CoopPeer) * (size_t)np);
    d->last_npeers = np;
}
