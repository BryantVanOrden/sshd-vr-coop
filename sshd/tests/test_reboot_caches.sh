#!/bin/bash
# A reboot in the same process (Join, back to the title) wipes the game's memory and starts the HLE heap over (runtime/dispatch.c). A file that takes memory from that
# heap and keeps the address must forget it then, in an RT_ON_RESET block: coop_enemy.c did not, and the first enemy after a Join was given a vtable of zeros
# (a crash). This checks every runtime source that calls hle_alloc; it says nothing about guest addresses got in other ways.
cd "$(dirname "$0")/../.." || exit 1
fail=0; n=0
for f in $(grep -rl 'hle_alloc(' runtime --include=*.c --include=*.mm --include=*.cpp | grep -v '^runtime/dispatch.c$'); do
    n=$((n + 1))
    grep -q '^RT_ON_RESET(' "$f" || { echo "FAIL: $f takes HLE heap memory and has no RT_ON_RESET"; fail=1; }
done
# the state that has to go at a reboot, by name (the vtable caches first; then pointers, latches and switches that would decide something wrongly in the next boot)
for want in 'runtime/coop/coop_enemy.c:g_ncls = 0' 'runtime/coop/coop_avatar.c:g_q_copy = 0' 'runtime/coop/partner_link.c:g_necls = 0' 'runtime/coop/partner_link.c:g_p2.vt_copy = 0' \
            'runtime/coop/coop_scenes.c:g_ev_obj = 0' 'runtime/coop/coop_scenes.c:g_sc_init = false' 'runtime/coop/coop_scenes.c:&g_start' 'runtime/coop/coop_scenes.c:&g_out' 'runtime/coop/coop_scenes.c:coop_scene_dim(false)' \
            'runtime/coop/coop_together.c:g_tg.stage' 'runtime/coop/coop_together.c:g_mode = -1' 'runtime/coop/coop_avatar.c:g_fail2' 'runtime/xr/xr_firstperson.c:g_gcpu = NULL' \
            'runtime/coop/coop_flags.c:g_adv_said = false' 'runtime/coop/coop_flags.c:g_ev_since = 0' 'runtime/coop/partner_link.c:g_pad = 0, g_zpup = 0' 'runtime/coop/coop_arms_glue.c:coop_arms_reset();' 'runtime/coop/coop_sshd.c:atomic_store(&g_partner_look, -1)'; do
    f=${want%%:*}; t=${want#*:}
    awk '/^RT_ON_RESET\(/{on=1} on{print} on && /(^}|\{.*\})/{on=0}' "$f" | grep -qF "$t" || { echo "FAIL: $f: no RT_ON_RESET clears '$t'"; fail=1; }
done
# Join's own switches are taken back before the game leaves for the start screen
grep -q 'coop_world_forget_join();' runtime/ui/menu.mm || { echo "FAIL: menu.mm: Back to start menu does not take Join's switches back"; fail=1; }
grep -q 'unsetenv("LARECOMP_AUTOLOAD")' runtime/coop/coop_world.c || { echo "FAIL: coop_world.c: forget_join does not unset LARECOMP_AUTOLOAD"; fail=1; }
[ $fail = 0 ] && echo "test_reboot_caches: ok ($n files use the HLE heap)"
exit $fail
