// Session plan on the LAN: see plan.h. Ported from the sister Breath of the Wild project's runtime/plan_net.c. A separate small datagram on its own port (47830, "SSPL"; that project's is
// 47610 "SWPL", so the two games never read each other's plans); the compute stream protocol (stream/stream_proto.h) is not touched. Two kinds:
//   "SSPL1\tH\tid=..\tname=..\trole=..\tslots=..\tfree=..\tplan=..\tver=..\tlock=.."   presence, every 2 s: who is here and which plan (and version) it holds
//   "SSPL1\tP\n<plan text>"                                                          the plan itself (plan.h's text format)
// A plan is pushed to the devices of it when it is locked or unlocked (a few times), and again whenever a device of it is heard holding an older version or none.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../stream/net_shim.h"
#include "plan.h"

#define LOG plan_log
#define MAXDEV 16

typedef struct {
    bool used;
    PlanDevice d;
    struct sockaddr_in from;
    uint64_t last_ms, last_push_ms;
} Seen;

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static Seen seen[MAXDEV];
static ns_sock sock = NS_INVALID;
static uint16_t port = PLAN_PORT;
static uint32_t targets[8];
static int ntargets;
static uint64_t targets_ms;
static int push_left;          // (m) more broadcasts of the current plan
static uint64_t push_next_ms;
static pthread_t worker_thread;
static volatile int worker_run;
static bool loopback_only;
static struct { uint32_t ip; uint16_t port; } peers[8];   // extra unicast targets
static int npeers;

void plan_net_set_port(uint16_t p) { port = p; }
void plan_net_loopback_only(bool on) { loopback_only = on; }
void plan_net_add_peer(const char *ip, uint16_t p) {
    uint32_t a;
    pthread_mutex_lock(&m);
    if (ip && ns_parse_ip(ip, &a) == 0 && npeers < 8) peers[npeers].ip = a, peers[npeers++].port = p;
    pthread_mutex_unlock(&m);
}

static void refresh_targets(uint64_t now) {
    if (targets_ms && now - targets_ms < 15000) return;
    targets_ms = now;
    ntargets = 0;
    if (!loopback_only) {
        ntargets = ns_broadcast_addrs(targets, 7);
        targets[ntargets++] = 0xFFFFFFFFu;
    }
}
static void send_all(const uint8_t *buf, int n) {
    for (int i = 0; i < ntargets; i++) {
        struct sockaddr_in to = ns_addr(targets[i], port);
        ns_send(sock, buf, n, &to);
    }
    for (int i = 0; i < npeers; i++) {
        struct sockaddr_in to = ns_addr(peers[i].ip, peers[i].port);
        ns_send(sock, buf, n, &to);
    }
}

static bool plan_has(const Plan *p, uint64_t id) {
    for (int i = 0; i < p->nplayers; i++) if (p->p[i].compute_id == id || p->p[i].headset_id == id) return true;
    return false;
}

static void me_device(PlanDevice *d, const Plan *p) {
    memset(d, 0, sizeof *d);
    d->id = plan_my_id();
    plan_my_name(d->name);
    d->role = plan_my_role();
    d->slots = plan_my_slots();
    int here[PLAN_MAX];
    int nh = 0;
    for (int i = 0; i < p->nplayers; i++) if (p->p[i].compute_id == d->id) here[nh++] = i;
    d->free_slots = d->slots - nh > 0 ? d->slots - nh : 0;
    d->plan_id = p->id, d->plan_version = p->version, d->plan_locked = p->locked;
    PlanOffer o;
    plan_offer_get(&o);
    if (o.pending && o.plan_version > d->plan_version) d->plan_id = o.plan_id, d->plan_version = o.plan_version, d->plan_locked = true;   // (a plan I was asked about: seen, the sender need not repeat it)
    snprintf(d->addr, sizeof d->addr, "this device");
    d->online = true, d->me = true;
}

static void send_hello(void) {
    Plan p;
    plan_get(&p);
    PlanDevice d;
    me_device(&d, &p);
    uint8_t buf[512];
    int n = snprintf((char *)buf, sizeof buf, "SSPL1\tH\tid=%016llx\tname=%s\trole=%d\tslots=%d\tfree=%d\tplan=%016llx\tver=%u\tlock=%d", (unsigned long long)d.id, d.name, d.role,
                     d.slots, d.free_slots, (unsigned long long)d.plan_id, (unsigned)d.plan_version, d.plan_locked ? 1 : 0);
    if (n > 0 && n < (int)sizeof buf) send_all(buf, n);
}

static void send_plan(const Plan *p) {
    uint8_t buf[1500];
    int h = snprintf((char *)buf, sizeof buf, "SSPL1\tP\n");
    int n = plan_to_text(p, (char *)buf + h, sizeof buf - (size_t)h);
    if (n <= 0) { LOG("[plan] the plan does not fit one datagram\n"); return; }
    send_all(buf, h + n);
    // (and straight to the devices of it that were heard: the broadcast may not cross some routers)
    pthread_mutex_lock(&m);
    for (int i = 0; i < MAXDEV; i++) {
        if (!seen[i].used || !plan_has(p, seen[i].d.id)) continue;
        struct sockaddr_in to = seen[i].from;   // (its own socket is bound to its port: reply where it speaks from)
        ns_send(sock, buf, h + n, &to);
    }
    pthread_mutex_unlock(&m);
}

void plan_net_send_plan(void) {
    pthread_mutex_lock(&m);
    push_left = 4;
    push_next_ms = 0;
    pthread_mutex_unlock(&m);
}

static void on_hello(const char *text, const struct sockaddr_in *from) {
    PlanDevice d;
    memset(&d, 0, sizeof d);
    char buf[512];
    snprintf(buf, sizeof buf, "%s", text);
    for (char *tok = strtok(buf, "\t"); tok; tok = strtok(NULL, "\t")) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = tok, *v = eq + 1;
        if (!strcmp(k, "id")) d.id = strtoull(v, NULL, 16);
        else if (!strcmp(k, "name")) snprintf(d.name, sizeof d.name, "%s", v);
        else if (!strcmp(k, "role")) d.role = atoi(v);
        else if (!strcmp(k, "slots")) d.slots = atoi(v);
        else if (!strcmp(k, "free")) d.free_slots = atoi(v);
        else if (!strcmp(k, "plan")) d.plan_id = strtoull(v, NULL, 16);
        else if (!strcmp(k, "ver")) d.plan_version = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(k, "lock")) d.plan_locked = atoi(v) != 0;
    }
    if (!d.id || d.id == plan_my_id()) return;
    uint64_t now = ns_now_ms();
    pthread_mutex_lock(&m);
    int slot = -1;
    for (int i = 0; i < MAXDEV; i++) if (seen[i].used && seen[i].d.id == d.id) slot = i;
    if (slot < 0) for (int i = 0; i < MAXDEV; i++) if (!seen[i].used) { slot = i; break; }
    if (slot < 0) { pthread_mutex_unlock(&m); return; }
    bool fresh = !seen[slot].used;
    if (fresh) memset(&seen[slot], 0, sizeof seen[slot]);
    seen[slot].used = true;
    seen[slot].d = d;
    seen[slot].from = *from;
    seen[slot].last_ms = now;
    uint64_t last_push = seen[slot].last_push_ms;
    pthread_mutex_unlock(&m);
    if (fresh) LOG("[plan] heard %s \"%s\" at %s\n", d.role == PLAN_ROLE_HEADSET ? "a headset" : "a compute", d.name, "the LAN");
    // repair: a device of my plan that holds an older version of it (or none) gets it (not more often than every 3 s)
    Plan p;
    plan_get(&p);
    if (p.id && plan_has(&p, d.id) && now - last_push >= 3000 &&
        ((d.plan_id == p.id && d.plan_version < p.version) || (d.plan_id != p.id && p.locked))) {
        pthread_mutex_lock(&m);
        for (int i = 0; i < MAXDEV; i++) if (seen[i].used && seen[i].d.id == d.id) seen[i].last_push_ms = now;
        pthread_mutex_unlock(&m);
        static uint64_t logged_dev[8]; static uint32_t logged_ver[8];
        int li = (int)(d.id % 8);
        if (logged_dev[li] != d.id || logged_ver[li] != p.version) {
            logged_dev[li] = d.id, logged_ver[li] = p.version;
            LOG("[plan] %s holds %s: sending it the plan \"%s\" v%u\n", d.name, d.plan_id == p.id ? "an older version" : "no plan or another one", p.name, (unsigned)p.version);
        }
        send_plan(&p);
    }
}

static void on_datagram(const uint8_t *buf, int n, const struct sockaddr_in *from) {
    if (n < 8 || memcmp(buf, "SSPL1\t", 6)) return;
    char text[1600];
    if (n >= (int)sizeof text) return;
    memcpy(text, buf, (size_t)n), text[n] = 0;
    if (text[6] == 'H') on_hello(text + 8, from);
    else if (text[6] == 'P') {
        const char *body = strchr(text, '\n');
        Plan p;
        if (body && plan_from_text(body + 1, &p)) {
            char nm[PLAN_NAME];
            snprintf(nm, sizeof nm, "%s", p.sender_name[0] ? p.sender_name : "another device");
            plan_receive(&p, p.sender_id, nm);
        }
    }
}

static void *worker(void *arg) {
    (void)arg;
    uint64_t next_hello = 0;
    while (worker_run) {
        ns_wait(sock, 150);
        uint8_t buf[1600];
        struct sockaddr_in from;
        int guard = 0, n;
        while (guard++ < 100 && (n = ns_recv(sock, buf, sizeof buf, &from)) > 0) on_datagram(buf, n, &from);
        uint64_t now = ns_now_ms();
        refresh_targets(now);
        if (now >= next_hello) {
            next_hello = now + 2000;
            send_hello();
        }
        pthread_mutex_lock(&m);
        bool push = push_left > 0 && now >= push_next_ms;
        if (push) push_left--, push_next_ms = now + 700;
        for (int i = 0; i < MAXDEV; i++) if (seen[i].used && now - seen[i].last_ms > 15000) seen[i].used = false;
        pthread_mutex_unlock(&m);
        if (push) {
            Plan p;
            plan_get(&p);
            if (p.id) send_plan(&p);
        }
    }
    return NULL;
}

void plan_net_stop(void) {
    if (!worker_run) return;
    worker_run = 0;
    pthread_join(worker_thread, NULL);
    ns_close(sock);
    sock = NS_INVALID;
    pthread_mutex_lock(&m);
    memset(seen, 0, sizeof seen);
    pthread_mutex_unlock(&m);
}

void plan_net_start(void) {
    ns_init();
    const char *e = getenv("SSHD_PLAN_PORT");
    if (e && atoi(e) > 0) port = (uint16_t)atoi(e);
    sock = ns_udp(port, 1);
    if (sock == NS_INVALID) { LOG("[plan] LAN: port %u could not be opened: no discovery, no sync\n", (unsigned)port); return; }
    worker_run = 1;
    if (pthread_create(&worker_thread, NULL, worker, NULL)) { worker_run = 0; LOG("[plan] LAN: no worker thread\n"); return; }
    LOG("[plan] LAN: listening and announcing on UDP %u (this device %016llx)\n", (unsigned)port, (unsigned long long)plan_my_id());
}

int plan_net_devices(PlanDevice *out, int max) {
    Plan p;
    plan_get(&p);
    int n = 0;
    if (max > 0) me_device(&out[n++], &p);
    uint64_t now = ns_now_ms();
    pthread_mutex_lock(&m);
    for (int i = 0; i < MAXDEV && n < max; i++) {
        if (!seen[i].used) continue;
        out[n] = seen[i].d;
        out[n].age_s = (double)(now - seen[i].last_ms) / 1000.0;
        out[n].online = out[n].age_s < 5.0;
        ns_ip_text(&seen[i].from, out[n].addr, sizeof out[n].addr);
        out[n].me = false;
        n++;
    }
    pthread_mutex_unlock(&m);
    // the computes the stream presence knows (host->list_computes): the ones the plan datagrams have not told us about
    const PlanHost *h = plan_host();
    if (h->list_computes && n < max) {
        PlanDevice ci[8];
        int nc = h->list_computes(h->ctx, ci, 8);
        for (int i = 0; i < nc && n < max; i++) {
            bool have = false;
            for (int j = 0; j < n; j++) have |= out[j].id == ci[i].id;
            if (!have) out[n++] = ci[i];
        }
    }
    return n;
}
