// Ported from the sister Breath of the Wild project (runtime/coop_pair_core.c) for SSHD, logic unchanged. See coop_pair_core.h.
#include "coop_pair_core.h"

#include <string.h>

#define FRESH_S 4.5  // a presence datagram this old is still "here" (coop_net_peers already drops older ones)

static bool fresh(const CoopPeer *p) { return p->age_s < FRESH_S; }

bool coop_pair_outranks(CoopPairWho a, CoopPairWho b) {
    bool x = (a.flags & COOP_PRES_HAS_GUEST) != 0, y = (b.flags & COOP_PRES_HAS_GUEST) != 0;
    if (x != y) return x;
    // ("I usually host" is above "already hosting" and "in a world": else the headset that reaches its world first opens a room and
    // the usual host joins it as a guest, into the other player's world)
    x = (a.flags & COOP_PRES_USUALLY_HOST) != 0, y = (b.flags & COOP_PRES_USUALLY_HOST) != 0;
    if (x != y) return x;
    x = (a.flags & COOP_PRES_HOSTING) != 0, y = (b.flags & COOP_PRES_HOSTING) != 0;
    if (x != y) return x;
    x = (a.flags & COOP_PRES_IN_WORLD) != 0, y = (b.flags & COOP_PRES_IN_WORLD) != 0;
    if (x != y) return x;
    return a.id < b.id;
}

static CoopPairWho who_peer(const CoopPeer *p) {
    CoopPairWho w = {p->device_id, p->flags};
    if (w.flags & COOP_PRES_HOSTING) w.flags |= COOP_PRES_IN_WORLD;
    return w;
}
static CoopPairWho who_me(const CoopPairIn *in) {
    CoopPairWho w = {in->my_id, 0};
    if (in->in_world || (in->net_on && in->net_host)) w.flags |= COOP_PRES_IN_WORLD;
    if (in->net_on && in->net_host) w.flags |= COOP_PRES_HOSTING;
    if (in->has_guest) w.flags |= COOP_PRES_HAS_GUEST;
    if (in->usually_host) w.flags |= COOP_PRES_USUALLY_HOST;
    return w;
}

bool coop_pair_is_trusted(const CoopPairIn *in, uint64_t id) {
    for (int i = 0; i < in->ntrusted; i++)
        if (in->trusted[i] == id) return true;
    return false;
}

bool coop_pair_is_quiet(const CoopPair *p, uint64_t id, uint32_t room) {
    for (int i = 0; i < p->nquiet; i++)
        if (p->quiet[i].id == id && p->quiet[i].room == room) return true;
    return false;
}

static void quiet_add(CoopPair *p, uint64_t id, uint32_t room) {
    if (!id || coop_pair_is_quiet(p, id, room)) return;
    int k = p->nquiet < PAIR_QUIET ? p->nquiet++ : p->quiet_next++ % PAIR_QUIET;
    p->quiet[k].id = id, p->quiet[k].room = room;
}

static int find_peer(const CoopPairIn *in, uint64_t id) {
    for (int i = 0; i < in->npeers; i++)
        if (in->peers[i].device_id == id && fresh(&in->peers[i])) return i;
    return -1;
}

int coop_pair_best_host(const CoopPairIn *in) {
    int best = -1;
    for (int i = 0; i < in->npeers; i++) {
        const CoopPeer *p = &in->peers[i];
        if (!fresh(p) || !(p->flags & COOP_PRES_HOSTING) || (p->flags & (COOP_PRES_FULL | COOP_PRES_GUEST)) ||
            p->version != in->version || p->device_id == in->my_id)
            continue;
        if (best < 0 || coop_pair_outranks(who_peer(p), who_peer(&in->peers[best]))) best = i;
    }
    return best;
}

void coop_pair_init(CoopPair *p) { memset(p, 0, sizeof *p); p->view.peer = -1; }

// The partner to name on the screens when nobody is joined: a trusted one that is here, else the first that is.
static int friend_here(const CoopPairIn *in) {
    int first = -1;
    for (int i = 0; i < in->npeers; i++) {
        if (!fresh(&in->peers[i]) || in->peers[i].version != in->version) continue;
        if (coop_pair_is_trusted(in, in->peers[i].device_id)) return i;
        if (first < 0) first = i;
    }
    return first;
}

// A room of someone else is there to join: joins at once for a trusted partner (or when the player pressed "Join"), else asks.
static void decide_join(CoopPair *p, const CoopPairIn *in, CoopPairOut *out, CoopPairView *v, int h, bool hosting_alone) {
    const CoopPeer *pe = &in->peers[h];
    uint64_t id = pe->device_id;
    bool quiet = coop_pair_is_quiet(p, id, pe->room_id), trusted = coop_pair_is_trusted(in, id), wants = p->want_id == id;
    v->peer = h, v->peer_id = id;
    if (wants || (trusted && in->auto_trusted && !quiet)) {
        if (in->can_act) {
            out->act = hosting_alone ? PAIR_ACT_YIELD : PAIR_ACT_JOIN;
            out->peer = h, out->notice = PAIR_N_JOINING, out->trust = wants && !trusted;
            v->status = PAIR_S_JOINING;
        } else v->status = PAIR_S_CAN_JOIN;  // (the start screen: it joins when the game is up)
        return;
    }
    if (!quiet) {
        v->status = PAIR_S_ASK, v->prompt = true;
        p->prompt_id = id;
        return;
    }
    v->status = PAIR_S_CAN_JOIN;
}

static void step_inner(CoopPair *p, const CoopPairIn *in, CoopPairOut *out) {
    memset(out, 0, sizeof *out);
    out->peer = -1;
    CoopPairView *v = &p->view;
    memset(v, 0, sizeof *v);
    v->peer = v->update_peer = -1;
    uint64_t now = in->now_ns;
    if (!p->start_ns) p->start_ns = p->trusted_seen_ns = now ? now : 1;
    if (!in->enabled) {
        v->status = PAIR_S_OFF, v->off_reason = in->off_reason;
        if (!in->net_on) p->phase = 0, p->owns_net = false;
        return;
    }
    for (int i = 0; i < in->npeers; i++)
        if (fresh(&in->peers[i]) && coop_pair_is_trusted(in, in->peers[i].device_id)) p->trusted_seen_ns = now;
    v->hint_isolation = in->ntrusted > 0 && now - p->start_ns > PAIR_NO_BEACON_NS && now - p->trusted_seen_ns > PAIR_NO_BEACON_NS;
    for (int i = 0; i < in->npeers; i++)  // (another co-op protocol: that headset needs the update, whatever else is going on)
        if (fresh(&in->peers[i]) && in->peers[i].version != in->version && in->peers[i].device_id != in->my_id) v->update_peer = i;
    if (v->update_peer >= 0 && p->told_update_id != in->peers[v->update_peer].device_id)
        p->told_update_id = in->peers[v->update_peer].device_id, out->notice = PAIR_N_UPDATE;
    if (in->in_world && !p->in_world_was) p->world_ns = now;
    p->in_world_was = in->in_world;

    if (in->session_active) {  // (coop_session.c owns the network: it is in the host's world, and rejoins by itself)
        v->status = in->guest_up ? PAIR_S_GUEST : PAIR_S_LOST;
        p->phase = 0, p->owns_net = false;
        return;
    }
    if (in->net_on && !p->owns_net) {  // (a room made by hand, from Advanced: left alone)
        v->status = PAIR_S_MANUAL;
        return;
    }
    if (!in->net_on && p->owns_net) {  // (the network ended and it was not us: left by hand, or refused, or removed)
        if (p->phase >= 3) quiet_add(p, p->partner_id, p->partner_room);  // (a connected guest: not pulled back into that room by itself)
        p->phase = 0, p->owns_net = false, p->was_up = false;
    }

    // ---- our own room
    if (in->net_on && in->net_host) {
        p->phase = 1;
        if (in->has_guest) {
            v->status = PAIR_S_HOSTING_UP;
            v->peer = friend_here(in);
            if (v->peer >= 0) v->peer_id = in->peers[v->peer].device_id;
            if (!p->had_guest) p->had_guest = true, out->notice = PAIR_N_PARTNER_JOINED;
            return;
        }
        p->had_guest = false;
        int h = coop_pair_best_host(in);
        if (h >= 0 && coop_pair_outranks(who_peer(&in->peers[h]), who_me(in))) {  // (two rooms: the one that outranks keeps its own)
            decide_join(p, in, out, v, h, true);
            return;
        }
        v->status = PAIR_S_HOSTING;
        v->peer = friend_here(in);
        if (v->peer >= 0) v->peer_id = in->peers[v->peer].device_id;
        // (nothing is heard of the partner we know: the one with the higher id goes to the saved address, now and then)
        if (in->can_act && v->hint_isolation && in->have_saved_addr && now - p->addr_ns > PAIR_ADDR_EVERY_NS) {
            for (int i = 0; i < in->ntrusted; i++)
                if (in->trusted[i] < in->my_id) { out->act = PAIR_ACT_JOIN_ADDR; break; }
        }
        return;
    }

    // ---- joined to a room
    if (in->net_on && !in->net_host) {
        int pi = find_peer(in, p->partner_id);
        v->peer = pi, v->peer_id = p->partner_id;
        if (in->guest_up) {
            p->phase = 3;
            v->status = PAIR_S_GUEST;
            if (p->lost_ns) out->notice = PAIR_N_BACK;
            p->was_up = true, p->lost_ns = 0;
            return;
        }
        if (p->was_up) {  // (lost: tried again for a minute)
            p->phase = 4;
            v->status = PAIR_S_LOST;
            if (!p->lost_ns) p->lost_ns = p->try_ns = now, out->notice = PAIR_N_LOST;
            if (now - p->lost_ns > PAIR_GRACE_NS) {
                out->act = PAIR_ACT_STOP, out->notice = PAIR_N_GAVE_UP;
                quiet_add(p, p->partner_id, p->partner_room);
            } else if (now - p->try_ns >= PAIR_RETRY_NS) {
                p->try_ns = now;
                // (the room moved: its host heard again with another room id, or at another port)
                if (pi >= 0 && (in->peers[pi].flags & COOP_PRES_HOSTING) && !(in->peers[pi].flags & COOP_PRES_FULL) &&
                    in->peers[pi].version == in->version && in->peers[pi].room_id != p->partner_room)
                    out->act = PAIR_ACT_JOIN, out->peer = pi;
            }
            return;
        }
        p->phase = 2;
        v->status = PAIR_S_JOINING;
        if (now - p->join_ns > PAIR_JOIN_TIMEOUT_NS) {
            out->act = PAIR_ACT_STOP;
            quiet_add(p, p->partner_id, p->partner_room);  // (not tried again by itself: the button is there)
        }
        return;
    }

    // ---- nothing running
    p->phase = 0;
    if (p->want_id && find_peer(in, p->want_id) < 0) p->want_id = 0;
    int h = coop_pair_best_host(in);
    CoopPairWho me = who_me(in);
    if (h >= 0) {
        // A room is open and we outrank its host (we usually host, it does not): we do not join it. In a world we open our own room and the other
        // one, hosting alone, gives its room up (the code above); not in a world yet we wait for it, for PAIR_USUAL_WAIT_NS, then join as before.
        if (coop_pair_outranks(me, who_peer(&in->peers[h])) && !(in->in_world && in->can_act) && now - p->start_ns < PAIR_USUAL_WAIT_NS) {
            v->status = PAIR_S_SEEN, v->peer = h, v->peer_id = in->peers[h].device_id, v->expect_host_me = true;
            return;
        }
        if (!coop_pair_outranks(me, who_peer(&in->peers[h])) || !(in->in_world && in->can_act)) {
            decide_join(p, in, out, v, h, false);
            return;
        }
    }
    int bad = v->update_peer;
    if (in->in_world && in->can_act) {
        int waiting = -1;  // (another in a world that is about to open a room, and outranks us)
        for (int i = 0; i < in->npeers; i++) {
            const CoopPeer *q = &in->peers[i];
            if (fresh(q) && q->version == in->version && (q->flags & COOP_PRES_IN_WORLD) && !(q->flags & (COOP_PRES_HOSTING | COOP_PRES_GUEST)) &&
                coop_pair_outranks(who_peer(q), me) && (waiting < 0 || coop_pair_outranks(who_peer(q), who_peer(&in->peers[waiting]))))
                waiting = i;
        }
        if (waiting >= 0 && now - p->world_ns < PAIR_WAIT_HOST_NS) {
            v->status = PAIR_S_WAIT_HOST, v->peer = waiting, v->peer_id = in->peers[waiting].device_id;
            return;
        }
        if (now - p->world_ns >= PAIR_HOST_DELAY_NS) {
            out->act = PAIR_ACT_HOST;
            v->status = PAIR_S_HOSTING;
            v->peer = friend_here(in);
            if (v->peer >= 0) v->peer_id = in->peers[v->peer].device_id;
            return;
        }
        v->status = PAIR_S_SEARCHING;
        return;
    }
    if (bad >= 0) {
        v->status = PAIR_S_UPDATE, v->peer = bad, v->peer_id = in->peers[bad].device_id;
        return;
    }
    int f = friend_here(in);
    if (f >= 0) {
        v->status = PAIR_S_SEEN, v->peer = f, v->peer_id = in->peers[f].device_id;
        CoopPairWho other = who_peer(&in->peers[f]);
        v->expect_host_me = coop_pair_outranks(me, other);
        return;
    }
    v->status = PAIR_S_SEARCHING;
    if (in->can_act && v->hint_isolation && in->have_saved_addr && now - p->addr_ns > PAIR_ADDR_EVERY_NS) {
        for (int i = 0; i < in->ntrusted; i++)
            if (in->trusted[i] < in->my_id) { out->act = PAIR_ACT_JOIN_ADDR; break; }
    }
}

// A network is not started more than once in PAIR_ACT_GAP_NS (a start that fails, a join that ends at once: no loop of tries).
void coop_pair_step(CoopPair *p, const CoopPairIn *in, CoopPairOut *out) {
    step_inner(p, in, out);
    if (out->act != PAIR_ACT_NONE && out->act != PAIR_ACT_STOP && p->last_act_ns && in->now_ns - p->last_act_ns < PAIR_ACT_GAP_NS) {
        out->act = PAIR_ACT_NONE, out->peer = -1, out->notice = PAIR_N_NONE, out->trust = false;
    }
}

void coop_pair_acted(CoopPair *p, const CoopPairIn *in, const CoopPairOut *out, bool ok) {
    uint64_t now = in->now_ns;
    if (out->act != PAIR_ACT_NONE && out->act != PAIR_ACT_STOP) p->last_act_ns = now;
    switch (out->act) {
    case PAIR_ACT_HOST:
        if (ok) p->phase = 1, p->owns_net = true, p->had_guest = false;
        break;
    case PAIR_ACT_JOIN:
    case PAIR_ACT_YIELD: {
        const CoopPeer *pe = out->peer >= 0 && out->peer < in->npeers ? &in->peers[out->peer] : NULL;
        if (!pe) break;
        if (ok) {
            bool relost = p->phase == 4 && p->was_up;  // (a lost partner's room moved: it stays "lost" until it is heard again)
            p->phase = relost ? 4 : 2, p->owns_net = true, p->partner_id = pe->device_id, p->partner_room = pe->room_id;
            p->join_ns = now, p->was_up = relost, p->try_ns = now;
            if (!relost) p->lost_ns = 0;
            if (p->want_id == pe->device_id) p->want_id = 0;
        } else quiet_add(p, pe->device_id, pe->room_id);  // (it did not start: not hammered)
        break;
    }
    case PAIR_ACT_JOIN_ADDR:
        p->addr_ns = now;
        if (ok) p->phase = 2, p->owns_net = true, p->partner_id = 0, p->partner_room = 0, p->join_ns = now, p->was_up = false, p->lost_ns = 0;
        break;
    case PAIR_ACT_STOP:
        p->phase = 0, p->owns_net = false, p->was_up = false, p->lost_ns = 0;
        break;
    default: break;
    }
}

void coop_pair_answer(CoopPair *p, const CoopPeer *peer, bool join) {
    if (!peer) return;
    if (join) p->want_id = peer->device_id;
    else quiet_add(p, peer->device_id, peer->room_id);
    p->prompt_id = 0;
}

void coop_pair_left(CoopPair *p, const CoopPeer *peer) {
    uint64_t id = peer ? peer->device_id : p->partner_id;
    uint32_t room = peer ? peer->room_id : p->partner_room;
    quiet_add(p, id, room);
    p->want_id = 0, p->was_up = false, p->lost_ns = 0, p->owns_net = false, p->phase = 0;
}

void coop_pair_net_ended(CoopPair *p) { p->phase = 0, p->owns_net = false, p->was_up = false; }
