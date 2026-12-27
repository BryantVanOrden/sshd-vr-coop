// "Play together" tab of the start screen (Settings page, before the game boots): who plays Link and who plays Zelda, flat or VR, which device renders for each, the save file,
// the KAT Walk treadmill - and the devices on the Wi-Fi that share the plan. One device proposes and locks the plan; it goes to every device in it (sshd/plan, UDP 47830); a device that
// holds a locked plan with a player for it sets up ITS game from it: co-op (host or join the host's address), stream host for a headset player this PC renders for, the treadmill.
//
// Nothing here runs until the tab is opened (no network thread, no switches): a solo player who never opens it sees no change. The plan's effects are environment switches for
// this run only (LARECOMP_COOP / LARECOMP_COOP_ROLE / LARECOMP_SSHD_STREAM / LARECOMP_KAT_PLAN), set by plan_tab_apply_for_play() when PLAY is pressed (and when the plan locks): nothing about
// the plan is written into larecomp.ini. SSHD_PLAN=0 turns the planner off entirely.
// Decisions live in sshd/plan/plan_apply.c (tested); this file is the screen.
//
// TEST HOOK (screenshots only): LARECOMP_PLAN_DEMO=1 fakes the devices on the Wi-Fi and starts no network; =locked also shows a locked plan; =pending shows an offered plan.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"

extern "C" {
#include "../paths.h"
#include "../coop/coop_world.h"
#include "../rt.h"
#include "../settings.h"
#include "../../sshd/plan/plan.h"
#include "../../sshd/plan/plan_apply.h"
#include "../../sshd/stream/devname.h"
void launcher_play_seed(const char *seed);  // ui/launcher.mm
}

namespace {

bool g_started, g_off;
int g_demo = -1;                         // 0 no, 1 demo, 2 demo with a locked plan, 3 demo with an offered plan
Plan g_draft;                            // what this tab edits (the current plan, locked or not)
bool g_have;
uint64_t g_seen_id;
uint32_t g_seen_version;
bool g_seen_locked;
std::vector<PlanDevice> g_devs;
std::string g_msg;                       // the last thing that did not work, as a sentence
char g_peer[64];
std::string g_data_dir;
std::vector<std::string> g_env_set;      // the switches this tab set for the run (so only those are removed)
std::string g_last_sig;

int demo_mode() {
    if (g_demo >= 0) return g_demo;
    const char *e = getenv("LARECOMP_PLAN_DEMO");
    g_demo = !e || !*e ? 0 : strstr(e, "pending") ? 3 : strstr(e, "locked") ? 2 : 1;
    return g_demo;
}

void set_env(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");   // (an empty value removes it)
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}
void clear_env() {
    for (const std::string &k : g_env_set) set_env(k.c_str(), NULL);
    g_env_set.clear();
}
void put_env(const char *k, const char *v) {
    set_env(k, v);
    g_env_set.push_back(k);
}

void make_demo() {
    g_devs.clear();
    auto add = [](uint64_t id, const char *n, int role, int slots, bool online, bool me, const char *addr) {
        PlanDevice d;
        memset(&d, 0, sizeof d);
        d.id = id, d.role = role, d.slots = slots, d.free_slots = slots, d.online = online, d.me = me;
        snprintf(d.name, sizeof d.name, "%s", n);
        snprintf(d.addr, sizeof d.addr, "%s", me ? "this device" : addr);
        g_devs.push_back(d);
    };
    add(0xA1, "GAMING-PC", PLAN_ROLE_COMPUTE, 1, true, true, "");
    add(0xB2, "Pixel 8", PLAN_ROLE_COMPUTE, 1, true, false, "192.168.1.42");
    add(0xD4, "Quest 3 Alex", PLAN_ROLE_HEADSET, 1, true, false, "192.168.1.51");
    add(0xD5, "Quest 3S Ana", PLAN_ROLE_HEADSET, 1, true, false, "192.168.1.52");
    add(0xC3, "Sam laptop", PLAN_ROLE_COMPUTE, 1, false, false, "192.168.1.60");
}

void ensure_started() {
    if (g_started) return;
    g_started = true;
    if (demo_mode()) {
        make_demo();
        PlanHost h;
        memset(&h, 0, sizeof h);
        h.device_id = 0xA1, h.device_name = "GAMING-PC", h.role = PLAN_ROLE_COMPUTE, h.slots = 1, h.data_dir = "build/plan-demo";
        plan_set_host(&h);
        plan_make_default(&g_draft, 2);
        snprintf(g_draft.p[0].name, PLAN_NAME, "Alex");
        snprintf(g_draft.p[1].name, PLAN_NAME, "Ana");
        g_draft.p[0].vr = 1, g_draft.p[0].input = PLAN_IN_HEADSET, g_draft.p[0].headset_id = 0xD4;
        snprintf(g_draft.p[0].headset_name, PLAN_NAME, "Quest 3 Alex");
        g_draft.p[0].kat = 1, g_draft.p[0].save_slot = 1;
        g_draft.p[1].vr = 1, g_draft.p[1].input = PLAN_IN_HEADSET, g_draft.p[1].render = PLAN_RENDER_HEADSET, g_draft.p[1].headset_id = 0xD5;
        snprintf(g_draft.p[1].headset_name, PLAN_NAME, "Quest 3S Ana");
        g_draft.p[1].compute_id = 0, g_draft.p[1].save_slot = 2;
        plan_fix(&g_draft);
        snprintf(g_draft.name, sizeof g_draft.name, "Friday co-op");
        if (demo_mode() == 2) g_draft.locked = true, g_draft.id = 99, g_draft.version = 1;
        g_have = true;
        return;
    }
    if (!plan_enabled()) { g_off = true; return; }
    char name[DEVNAME_LEN];
    devname_default(name, sizeof name, NULL, 0);
    static char dev_name[DEVNAME_LEN];
    snprintf(dev_name, sizeof dev_name, "%s", name);
    g_data_dir = std::string(rt_data_root()) + "/plan";
    PlanHost h;
    memset(&h, 0, sizeof h);
    h.device_id = plan_device_id_for(dev_name);
    h.device_name = dev_name;
#ifdef SKY_XR
    h.role = PLAN_ROLE_HEADSET;   // (a Quest is what a VR player wears: another device's planner can pick it)
#else
    h.role = PLAN_ROLE_COMPUTE;
#endif
    h.slots = 1;   // one game process = one player: a PC runs one player of the plan (a second player needs another device)
    h.data_dir = g_data_dir.c_str();
    plan_set_host(&h);
    plan_start();
    plan_get(&g_draft);
    g_have = true;
    g_seen_id = g_draft.id, g_seen_version = g_draft.version, g_seen_locked = g_draft.locked;
    if (!g_draft.id && !g_draft.nplayers) plan_make_default(&g_draft, 2);
}

// the current plan from the module when it changed there (a plan arrived, locked, unlocked); the draft otherwise stays this tab's
void refresh() {
    if (demo_mode()) return;
    g_devs.resize(16);
    int n = plan_net_devices(g_devs.data(), 16);
    g_devs.resize(n > 0 ? n : 0);
    Plan cur;
    plan_get(&cur);
    if (cur.id != g_seen_id || cur.version != g_seen_version || cur.locked != g_seen_locked) {
        g_draft = cur;
        g_seen_id = cur.id, g_seen_version = cur.version, g_seen_locked = cur.locked;
        if (!g_draft.nplayers) plan_make_default(&g_draft, 2);
    }
}

PlanDecision decide() {
    PlanDecision d;
    plan_decide(&g_draft, g_devs.data(), (int)g_devs.size(), demo_mode() ? 0xA1 : plan_my_id(), &d);
    return d;
}

// The plan's effect on this run (see the top). `p`: the locked plan.
void apply_decision(const PlanDecision &d) {
    clear_env();
    if (!d.active) return;
    if (d.coop && (d.coop_host || d.coop_join[0])) {
        std::string c = d.coop_host ? "host" : std::string("join:") + d.coop_join;
        put_env("LARECOMP_COOP", c.c_str());
        put_env("LARECOMP_COOP_ROLE", d.character == PLAN_CHAR_ZELDA ? "zelda" : "link");
        if (!d.coop_host) {   // as Multiplayer's Join does: the host's world first, in this device's own folder for it (runtime/coop/coop_world.h), never over my own save
            char dir[1024];
            coop_world_guest_dir(d.coop_host_name[0] ? d.coop_host_name : "host", 0, dir, sizeof dir);
            put_env("LARECOMP_SAVE_DIR", dir);
            put_env("LARECOMP_COOP_FETCH", "1");
            put_env("LARECOMP_COOP_NAME", d.name);
            set_env("LARECOMP_COOP_FETCHED", NULL);
        }
    }
    if (d.stream_host) put_env("LARECOMP_SSHD_STREAM", "host");
    if (d.stream_client) {
        put_env("LARECOMP_SSHD_STREAM", "client");
        if (d.stream_addr[0]) put_env("LARECOMP_SSHD_STREAM_HOST", d.stream_addr);
    }
    if (d.motion) put_env("LARECOMP_SSHD_JOYDUAL", "1");     // tracked controllers -> a dual Joy-Con pair
    if (d.stream_host && d.vr) put_env("LARECOMP_SSHD_HEAD_GAME", "1");  // the head turns the game camera (culling follows)
    if (d.kat) put_env("LARECOMP_KAT_PLAN", "1");
    snprintf(g_settings.plan_name, sizeof g_settings.plan_name, "%s", d.name);
    std::string sig = d.note;
    sig += d.coop ? (d.coop_host ? "|h" : "|j" + std::string(d.coop_join)) : "|s";
    if (sig != g_last_sig) {
        g_last_sig = sig;
        LOG("[plan] this run: %s (co-op %s%s%s, stream host %s, treadmill %s, save file %d)\n", d.note, d.coop ? (d.coop_host ? "host" : "join ") : "off", d.coop_join, "",
            d.stream_host ? "on" : "off", d.kat ? "on" : "off", d.save_slot);
    }
}

const PlanDevice *dev_by_id(uint64_t id) {
    for (const PlanDevice &d : g_devs) if (d.id == id) return &d;
    return NULL;
}

std::string dev_label(const PlanDevice &d) {
    return d.me ? std::string(d.name) + " (this one)" : std::string(d.name);
}

void edit_done() {   // the draft changed: made valid, saved, the module's copy replaced
    plan_fix(&g_draft);
    if (!demo_mode()) {
        plan_edit(&g_draft);
        Plan cur;
        plan_get(&cur);
        g_seen_id = cur.id, g_seen_version = cur.version, g_seen_locked = cur.locked;
    }
}

// who renders for a player: this device, another PC / phone, or the player's own headset (standalone)
struct RenderOpt { int render; uint64_t id; std::string name; };

void player_rows(int i) {
    PlanPlayer &q = g_draft.p[i];
    ImGui::PushID(i);
    char title[96];
    snprintf(title, sizeof title, "Player %d - %s (%s)", i + 1, q.name, q.character == PLAN_CHAR_ZELDA ? "Zelda" : "Link");
    opt_section(title);
    bool ch = false;
    if (opt_text("Name", q.name, sizeof q.name, "Player", "Who this is. Shown to the other devices and used for the treadmill.")) ch = true;
    int c = q.character;
    static const char *const chars[] = {"Link", "Zelda"};
    if (opt_choice("Plays as", &c, chars, 2, 0, "Link or Zelda. One world has one Link and one Zelda.")) q.character = c, ch = true;
    int vr = q.vr;
    static const char *const modes[] = {"Flat screen", "VR headset"};
    if (opt_choice("Plays in", &vr, modes, 2, 0, "A flat screen (monitor, TV, phone) or a VR headset (a Quest, on its own or streamed from a PC).")) {
        q.vr = vr, q.input = vr ? PLAN_IN_HEADSET : PLAN_IN_KEYBOARD;
        if (!vr) q.kat = 0, q.render = q.render == PLAN_RENDER_HEADSET ? PLAN_RENDER_PC : q.render;
        ch = true;
    }
    // which device renders: the choices are this PC, the other PCs / phones heard, and (VR) the player's own headset
    std::vector<RenderOpt> ro;
    for (const PlanDevice &d : g_devs) if (d.role == PLAN_ROLE_COMPUTE && (d.me || d.online)) ro.push_back({d.me ? PLAN_RENDER_PC : PLAN_RENDER_PHONE, d.id, dev_label(d)});
    if (q.vr) ro.push_back({PLAN_RENDER_HEADSET, 0, "Own headset"});
    int cur = 0;
    for (size_t k = 0; k < ro.size(); k++)
        if (ro[k].render == PLAN_RENDER_HEADSET ? q.render == PLAN_RENDER_HEADSET : (q.render != PLAN_RENDER_HEADSET && ro[k].id == q.compute_id)) cur = (int)k;
    if (!ro.empty()) {
        std::vector<const char *> nm;
        for (const RenderOpt &r : ro) nm.push_back(r.name.c_str());
        if (opt_choice("Plays on", &cur, nm.data(), (int)nm.size(), 0, "Which device runs the game for this player: a PC or phone on the Wi-Fi, or (VR) their own Quest on its own.")) {
            q.render = ro[cur].render;
            if (ro[cur].render == PLAN_RENDER_HEADSET) q.compute_id = 0, q.compute_name[0] = 0;
            else {
                q.compute_id = ro[cur].id;
                const PlanDevice *d = dev_by_id(ro[cur].id);
                snprintf(q.compute_name, sizeof q.compute_name, "%s", d ? d->name : "");
            }
            ch = true;
        }
    }
    if (q.vr) {   // the headset: one of the Quests heard
        std::vector<const PlanDevice *> hs;
        for (const PlanDevice &d : g_devs) if (d.role == PLAN_ROLE_HEADSET && d.online) hs.push_back(&d);
        std::vector<std::string> hn = {"Not chosen"};
        int hc = 0;
        for (size_t k = 0; k < hs.size(); k++) { hn.push_back(hs[k]->name); if (hs[k]->id == q.headset_id) hc = (int)k + 1; }
        std::vector<const char *> hp;
        for (const std::string &s : hn) hp.push_back(s.c_str());
        if (opt_choice("Headset", &hc, hp.data(), (int)hp.size(), 0, "The Quest this player wears. It has to be on and on this Wi-Fi to appear here.")) {
            q.headset_id = hc ? hs[hc - 1]->id : 0;
            snprintf(q.headset_name, sizeof q.headset_name, "%s", hc ? hs[hc - 1]->name : "");
            ch = true;
        }
    } else {
        int in = q.input == PLAN_IN_GAMEPAD ? 1 : 0;
        static const char *const ins[] = {"Keyboard", "Gamepad"};
        if (opt_choice("Controls", &in, ins, 2, 0, "Keyboard and mouse, or a gamepad, on the device that plays.")) q.input = in ? PLAN_IN_GAMEPAD : PLAN_IN_KEYBOARD, ch = true;
    }
    int sv = q.save_slot < 1 ? 1 : q.save_slot;
    if (opt_int("Save file", &sv, 1, PLAN_SAVE_SLOTS, 1, 1, "File %d", "Which of the game's three save files this player uses. Pick it on the game's file-select screen: the game does not take it from outside yet.")) q.save_slot = sv, ch = true;
    if (q.vr) {
        bool kat = q.kat != 0;
        if (opt_toggle("Treadmill", &kat, false, "The KAT Walk treadmill drives this player's walking (VR players only). Which treadmill: pick it on that device, under \"Treadmill on this device\".")) q.kat = kat, ch = true;
    }
    if (ch) edit_done();
    ImGui::PopID();
}

}  // namespace

// ---- called by the start screen
// Which KAT treadmill walks this device's player (this tab and the VR tab, runtime/ui/menu.mm)
extern "C" int kat_sshd_menu(char names[][64], char serials[][16], int max, char *status, int sn, char *other, int on);   // runtime/hle/kat_sshd.c
extern "C" void kat_sshd_take(void);
extern "C" bool kat_sshd_on(void);
extern "C" void kat_sshd_speeds(float *run, float *dash);
void treadmill_rows(void) {
    opt_section("Treadmill on this device");
    char nm[8][64], sn[8][16], status[96], other[48];
    int nd = kat_sshd_menu(nm, sn, 8, status, sizeof status, other, sizeof other);
    std::vector<std::string> lbl = {"Off (stick)", "Automatic"};
    int cur = (!g_settings.kat_enable && !kat_sshd_on()) || !strcmp(g_settings.kat_serial, "off") ? 0 : 1;   // (a plan may have turned it on for this run)
    for (int i = 0; i < nd; i++) {
        lbl.push_back(std::string(nm[i]) + " " + sn[i]);
        if (cur && !strcmp(g_settings.kat_serial, sn[i])) cur = 2 + i;
    }
    if (cur == 1 && g_settings.kat_serial[0]) lbl.push_back(std::string(g_settings.kat_serial) + " (not connected)"), cur = (int)lbl.size() - 1;   // (the chosen one stays listed)
    std::vector<const char *> names;
    for (auto &l : lbl) names.push_back(l.c_str());
    int v = cur;
    if (opt_choice("Your treadmill", &v, names.data(), (int)names.size(), 0,
                   "Which KAT Walk treadmill walks you. Automatic: your own one, or a free one while yours is unplugged. Unplugged or standing still: the left stick walks, and the "
                   "treadmill takes over again by itself.") && v != cur) {
        g_settings.kat_enable = v != 0;
        if (v < 2) snprintf(g_settings.kat_serial, sizeof g_settings.kat_serial, "%s", v ? "" : "off");
        else if (v - 2 < nd) snprintf(g_settings.kat_serial, sizeof g_settings.kat_serial, "%s", sn[v - 2]);
        settings_save();
    }
    opt_action("In use", status, "What your treadmill does now, or who has the one you want.", false);
    if (other[0] && opt_action("Take the treadmill", "", "The other game lets go of it within a second or two and its player walks with the stick.")) kat_sshd_take();
    if (!cur) return;
    float run0, dash0;   // (measured for whoever owns the treadmill: right without touching the sliders)
    kat_sshd_speeds(&run0, &dash0);
    float run = g_settings.kat_run > 0 ? g_settings.kat_run : run0, dash = g_settings.kat_dash > 0 ? g_settings.kat_dash : dash0;
    if (opt_slider("Treadmill run speed", &run, 0.5f, 9.0f, 0.1f, run0, "%.1f", "How fast you walk for Link's full run. Lower: he runs sooner.")) {
        g_settings.kat_run = run;
        if (dash < run) g_settings.kat_dash = run;
        settings_save();
    }
    if (opt_slider("Treadmill dash speed", &dash, 0.5f, 10.0f, 0.1f, dash0, "%.1f", "From this speed Link dashes and uses stamina. Lower: he dashes sooner.")) {
        g_settings.kat_dash = dash < run ? run : dash;
        settings_save();
    }
}

extern "C" void plan_tab_apply_for_play(void) {
    if (!g_started || g_off || demo_mode()) return;
    refresh();
    if (g_draft.locked) apply_decision(decide());
    else apply_decision(PlanDecision{});
}

void tab_play_together(float scale) {
    ensure_started();
    refresh();
    bool locked = g_draft.locked;
    PlanDecision dec = decide();
    // (applied when the decision changes, not every frame: apply_decision rewrites the environment)
    static std::string applied_sig;
    if (locked && !demo_mode() && g_have) {
        std::string sig = std::string(dec.note) + (dec.stream_client ? "|c" : "") + (dec.motion ? "|m" : "") + dec.stream_addr + dec.coop_join;
        if (sig != applied_sig) { applied_sig = sig; apply_decision(dec); }
    } else applied_sig.clear();
    opt_begin("##together", scale);
    if (g_off) {
        opt_section("Play together");
        opt_action("Planner", "Off", "The session planner is turned off (SSHD_PLAN=0). Remove that setting to plan a session with other devices.", true);
        opt_end();
        return;
    }

    // a plan from another device that waits for a yes
    PlanOffer of;
    memset(&of, 0, sizeof of);
    if (demo_mode() == 3) { of.pending = true; snprintf(of.from, sizeof of.from, "Pixel 8"); snprintf(of.line, sizeof of.line, "Alex, Ana: 2 players, one world"); of.you_are = true; snprintf(of.you, sizeof of.you, "Ana"); snprintf(of.on, sizeof of.on, "GAMING-PC"); }
    else if (!demo_mode()) plan_offer_get(&of);
    if (of.pending) {
        opt_section("A plan is waiting");
        char v[96];
        snprintf(v, sizeof v, "from %s", of.from);
        opt_action("Plan offered", v, of.line, false);
        char d[200];
        if (of.you_are) snprintf(d, sizeof d, "You would be %s on %s.", of.you, of.on);
        else snprintf(d, sizeof d, "This device is not in the plan.");
        if (opt_action("Accept it", "", d)) { if (!demo_mode()) plan_offer_answer(true); }
        if (opt_action("Not now", "", "Leave the plan alone. The other device can offer it again.")) { if (!demo_mode()) plan_offer_answer(false); }
    }
    char note[200];
    if (!demo_mode() && plan_notice_get(note, sizeof note)) g_msg = note, plan_notice_clear();

    // ---- the session
    opt_section(locked ? "The plan (locked)" : "Plan a session");
    {
        char sum[160];
        plan_summary(&g_draft, sum, sizeof sum);
        char val[64];
        snprintf(val, sizeof val, "%s", locked ? "Locked" : "Draft");
        opt_action("Session", val, sum, false);
    }
    if (locked) {
        char by[200];
        snprintf(by, sizeof by, "Locked by %s. Every device in the plan sets up its own game from it. Unlock it to change something.", g_draft.sender_name[0] ? g_draft.sender_name : "this device");
        if (opt_action("Unlock", "", by)) {
            if (!demo_mode()) plan_unlock();
            else g_draft.locked = false;
            clear_env();
            g_msg = "Plan unlocked.";
        }
        for (int i = 0; i < g_draft.nplayers; i++) {
            const PlanPlayer &q = g_draft.p[i];
            char l[64], v[96], d[220];
            snprintf(l, sizeof l, "%s", q.name);
            snprintf(v, sizeof v, "%s, %s", q.character == PLAN_CHAR_ZELDA ? "Zelda" : "Link", q.vr ? "VR" : "flat");
            snprintf(d, sizeof d, "%s plays %s %s on %s, save file %d%s.", q.name, q.character == PLAN_CHAR_ZELDA ? "Zelda" : "Link", q.vr ? "in VR" : "on a flat screen",
                     q.render == PLAN_RENDER_HEADSET ? (q.headset_name[0] ? q.headset_name : "their own headset") : (q.compute_name[0] ? q.compute_name : "a device to choose"),
                     q.save_slot, q.kat ? ", treadmill on" : "");
            ImGui::PushID(i);
            opt_action(l, v, d, false);
            ImGui::PopID();
        }
        opt_section("This device in the plan");
        opt_action("Plan for it", dec.active ? (dec.coop ? (dec.coop_host ? "Hosts the world" : "Joins the world") : "Solo") : "Not in it", dec.note, false);
        if (dec.active && !demo_mode() && opt_action("Play with this plan", "", "Start the game now, set up from the plan: co-op, stream to the headset, treadmill.")) launcher_play_seed(g_settings.rando_seed);
    } else {
        // players
        int n = g_draft.nplayers;
        int n0 = n;
        if (opt_int("Players", &n, 1, PLAN_MAX, 1, 2, "%d", "How many people play. Each plays on their own device: this PC, a phone, another PC, or their own Quest.")) {
            if (n > n0) {
                Plan t;
                plan_make_default(&t, n);
                for (int i = n0; i < n; i++) g_draft.p[i] = t.p[i];
            }
            g_draft.nplayers = n;
            edit_done();
        }
        for (int i = 0; i < g_draft.nplayers; i++) player_rows(i);
        char why[220] = "";
        bool ok = plan_validate(&g_draft, why, sizeof why);
        opt_section("Lock it in");
        if (opt_action("Lock the plan", ok ? "Ready" : "Needs a change", ok ? "Lock the plan and send it to every device in it. They then set up their own games from it." : why, false)) {
            if (!ok) g_msg = why;
            else if (demo_mode()) g_draft.locked = true, g_draft.id = 99;
            else if (plan_lock()) {
                plan_net_send_plan();
                plan_get(&g_draft);
                g_seen_id = g_draft.id, g_seen_version = g_draft.version, g_seen_locked = g_draft.locked;
                g_msg = "Locked and sent.";
            } else g_msg = "The plan could not be locked.";
        }
    }
    if (!g_msg.empty()) opt_action("Note", g_msg.c_str(), g_msg.c_str(), false);

    // ---- the devices on the Wi-Fi
    opt_section("Devices on this Wi-Fi");
    if (g_devs.empty()) opt_action("None heard yet", "", "Other devices appear here once they open this tab (or the Quest app is running) on the same Wi-Fi. If nothing shows up, type an address below.", false);
    for (size_t i = 0; i < g_devs.size(); i++) {
        const PlanDevice &d = g_devs[i];
        char l[64], v[64];
        snprintf(l, sizeof l, "%s", d.me ? (std::string(d.name) + " (this one)").c_str() : d.name);
        snprintf(v, sizeof v, "%s, %s", d.role == PLAN_ROLE_HEADSET ? "Headset" : "PC / phone", d.online ? "here" : "gone");
        char ds[160];
        snprintf(ds, sizeof ds, "%s at %s.%s", d.name, d.me ? "this device" : d.addr, d.plan_id ? (d.plan_locked ? " It holds a locked plan." : " It holds a draft plan.") : "");
        ImGui::PushID((int)i);
        opt_action(l, v, ds, false);
        ImGui::PopID();
    }
    if (!demo_mode() && opt_text("Add by address", g_peer, sizeof g_peer, "192.168.1.x", "A device that does not show up (some Wi-Fi networks block discovery): type its address and press Enter.") && g_peer[0]) {
        plan_net_add_peer(g_peer, PLAN_PORT);
        g_msg = std::string("Looking for ") + g_peer;
    }

    // ---- this device's own treadmill (also without a plan)
    treadmill_rows();
    opt_end();
}
