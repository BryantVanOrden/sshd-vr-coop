// See plan_apply.h.
#include "plan_apply.h"

#include <stdio.h>
#include <string.h>

static const PlanDevice *find_dev(const PlanDevice *devs, int n, uint64_t id) {
    for (int i = 0; id && i < n; i++) if (devs[i].id == id) return &devs[i];
    return NULL;
}

bool plan_decide(const Plan *p, const PlanDevice *devs, int ndevs, uint64_t my_id, PlanDecision *o) {
    memset(o, 0, sizeof *o);
    o->player = -1;
    if (!p || !p->locked || !p->id || p->nplayers < 1) { snprintf(o->note, sizeof o->note, "no locked plan"); return false; }
    // this device's player: a compute slot or the headset itself
    int me = -1, here = 0;
    for (int i = 0; i < p->nplayers; i++) {
        const PlanPlayer *q = &p->p[i];
        bool mine = (q->compute_id && q->compute_id == my_id) || (!q->compute_id && q->headset_id && q->headset_id == my_id);
        if (mine) { here++; if (me < 0) me = i; }
    }
    if (me < 0) {
        // the player's headset, rendered by another device: this headset is that device's stream client
        for (int i = 0; i < p->nplayers; i++) {
            const PlanPlayer *q = &p->p[i];
            if (!(q->vr && q->headset_id == my_id && q->compute_id && q->compute_id != my_id)) continue;
            o->active = true, o->player = i, o->character = q->character, o->vr = 1, o->save_slot = q->save_slot;
            o->stream_client = true, o->motion = q->input == PLAN_IN_HEADSET;
            snprintf(o->name, sizeof o->name, "%s", q->name);
            const PlanDevice *d = find_dev(devs, ndevs, q->compute_id);
            if (d && d->addr[0] && strcmp(d->addr, "this device")) snprintf(o->stream_addr, sizeof o->stream_addr, "%s", d->addr);
            snprintf(o->note, sizeof o->note, "%s as %s: this headset shows %s's picture", q->name,
                     q->character == PLAN_CHAR_ZELDA ? "Zelda" : "Link", q->compute_name);
            return true;
        }
        snprintf(o->note, sizeof o->note, "this device has no player in \"%s\"", p->name);
        return false;
    }
    const PlanPlayer *q = &p->p[me];
    o->active = true, o->player = me, o->character = q->character, o->vr = q->vr, o->save_slot = q->save_slot, o->kat = q->kat && q->vr;
    o->motion = q->vr && q->input == PLAN_IN_HEADSET;
    snprintf(o->name, sizeof o->name, "%s", q->name);
    char note[200];
    snprintf(note, sizeof note, "%s as %s", q->name, q->character == PLAN_CHAR_ZELDA ? "Zelda" : "Link");
    if (here > 1) { o->problem = true; snprintf(o->note, sizeof o->note, "%s; %d players are planned on this device, only %s runs here", note, here, q->name); }

    // stream host: the player's headset is another device and this one renders
    if (q->vr && q->input == PLAN_IN_HEADSET && q->compute_id == my_id && q->headset_id && q->headset_id != my_id) {
        o->stream_host = true;
        snprintf(o->headset, sizeof o->headset, "%s", q->headset_name);
    }
    // co-op
    int g = q->group;
    if (g >= 0 && g < PLAN_MAX && plan_group_size(p, g) > 1) {
        int h = p->host[g];
        if (h < 0 || h >= p->nplayers || p->p[h].group != g) h = me;   // (plan_fix picks one; a stray value: this device hosts)
        o->coop = true;
        if (h == me) o->coop_host = true;
        else {
            const PlanPlayer *hp = &p->p[h];
            snprintf(o->coop_host_name, sizeof o->coop_host_name, "%s", hp->name);
            uint64_t hid = hp->compute_id ? hp->compute_id : hp->headset_id;   // where the host's game runs
            const PlanDevice *d = find_dev(devs, ndevs, hid);
            if (d && d->addr[0] && strcmp(d->addr, "this device")) snprintf(o->coop_join, sizeof o->coop_join, "%s", d->addr);
            else if (!o->problem) {
                o->problem = true;
                snprintf(o->note, sizeof o->note, "%s joins %s; waiting to hear %s on the Wi-Fi", note, hp->name, hp->compute_id ? hp->compute_name : hp->headset_name);
            }
        }
    }
    if (!o->note[0]) snprintf(o->note, sizeof o->note, "%s%s%s%s%s", note, o->coop ? (o->coop_host ? ", hosting the world" : ", joining the world") : ", solo",
                              o->stream_host ? ", streaming to the headset" : "", o->kat ? ", treadmill on" : "", o->vr && !o->stream_host ? ", VR" : "");
    return true;
}
