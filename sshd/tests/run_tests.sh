#!/bin/bash
# Builds and runs the SSHD networking / plan / treadmill unit tests on Windows (llvm-mingw clang) or Linux. Network tests use 127.0.0.1 and UDP ports 47800-47819 (co-op) and 47820-47839 (stream / plan) only.
#   bash sshd/tests/run_tests.sh            (from anywhere)
# Compiles only the files under sshd/ (never the generated game code). Output goes to sshd/tests/out/ (git-ignored).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
S="$HERE/.."
OUT="${OUT:-$HERE/out}"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    source "$HERE/../tools/env.sh"
    LIBS="-lws2_32 -liphlpapi -lbthprops -lpthread -lm"; SDLDEPS="${SDL_DEPS:-$HERE/../../work/deps}" ;;
  *) LIBS="-lpthread -lm"; SDLDEPS="${SDL_DEPS:-}" ;;
esac
CC=${CC:-clang}
FLAGS="-O1 -g -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation"
mkdir -p "$OUT"
# One suite per OUT folder: two at once write each other's programs and logs. A holder whose pid is gone is taken over.
OUT_LOCK="$OUT/suite.lock"; out_me="$$ started $(date '+%F %T')"
until ( set -o noclobber; echo "$out_me" > "$OUT_LOCK" ) 2>/dev/null; do
  h=$(cut -d' ' -f1 "$OUT_LOCK" 2>/dev/null)
  if [ -n "$h" ] && kill -0 "$h" 2>/dev/null; then echo "another suite is running in $OUT (pid $(cat "$OUT_LOCK")): not started (set OUT=<another folder>)"; exit 1; fi
  rm -f "$OUT_LOCK"
done
out_unlock() { [ "$(head -1 "$OUT_LOCK" 2>/dev/null)" = "$out_me" ] && rm -f "$OUT_LOCK"; }
trap out_unlock EXIT
# The network tests bind fixed 127.0.0.1 ports, so the same test of two checkouts at once fails. Only THOSE tests take the shared lock, one test at a time and after everything else;
# compiling and all other tests need no lock.
# A lock older than 30 min is stale (a killed suite) and is taken over.
TESTS_LOCK=${TESTS_LOCK:-${TMPDIR:-/tmp}/sshd_tests_net.lock}
NET_TESTS=" test_stream_loopback test_compute test_savesync_session test_savesync_2proc test_plan test_plan_net test_coop_units test_coop_session test_coop_pair test_coop_loss test_sshd_flags_net test_sshd_enemy test_sshd_world_coopnet test_coop_world_fetch "
net_lock() {
  [ -d "$(dirname "$TESTS_LOCK")" ] || return 0
  me="run_tests $$ $(pwd) $(date +%T) $1"; local n=0
  until ( set -o noclobber; echo "$me" > "$TESTS_LOCK" ) 2>/dev/null; do
    if [ -n "$(find "$TESTS_LOCK" -mmin +30 2>/dev/null)" ]; then echo "tests lock is stale ($(cat "$TESTS_LOCK" 2>/dev/null)): taking it"; rm -f "$TESTS_LOCK"; continue; fi
    # (a holder that was killed leaves its lock behind, trap or not: no such process and older than 3 min = taken over)
    local h; h=$(sed -n '1s/^run_tests \([0-9]*\) .*/\1/p' "$TESTS_LOCK" 2>/dev/null)
    if [ -n "$h" ] && [ -d /proc/self ] && [ ! -d "/proc/$h" ] && [ -n "$(find "$TESTS_LOCK" -mmin +3 2>/dev/null)" ]; then echo "tests lock: its holder is gone ($(cat "$TESTS_LOCK" 2>/dev/null)): taking it"; rm -f "$TESTS_LOCK"; continue; fi
    [ $((n++ % 15)) -eq 0 ] && echo "$1 waits for the tests lock: $(cat "$TESTS_LOCK" 2>/dev/null)"
    sleep 2
  done
}
net_unlock() { [ -n "${me:-}" ] && [ "$(head -1 "$TESTS_LOCK" 2>/dev/null)" = "$me" ] && rm -f "$TESTS_LOCK"; me=; }
trap 'net_unlock; out_unlock' EXIT
STREAM="$S/stream/stream_proto.c $S/stream/stream_tx.c $S/stream/stream_rx.c $S/stream/compute_host.c $S/stream/compute_client.c $S/stream/devname.c $S/stream/sha256.c $S/stream/save_sync.c $S/stream/sshd_save.c $S/stream/save_journal.c"
rc=0
build() { name=$1; shift; echo "build $name"; $CC $FLAGS -o "$OUT/$name.exe" "$@" 2>"$OUT/$name.build.log" || { echo "BUILD FAILED: $name"; head -30 "$OUT/$name.build.log"; rc=1; return 1; }; [ -s "$OUT/$name.build.log" ] && { echo "  warnings in $name:"; head -10 "$OUT/$name.build.log"; }; return 0; }
run_now() { name=$1; shift; "$OUT/$name.exe" "$@" > "$OUT/$name.log" 2>&1; st=$?; tail -n 3 "$OUT/$name.log"; [ $st -eq 0 ] || { echo "FAILED: $name (exit $st)"; rc=1; }; }
NET_CMDS=()
run() { case "$NET_TESTS" in *" $1 "*) NET_CMDS+=("$(printf '%q ' run_now "$@")");; *) run_now "$@";; esac; }   # (network tests: at the end, under the lock)
plan_net_pair() {
  "$OUT/test_plan_net.exe" a "$OUT/plannet" > "$OUT/plannet_a.log" 2>&1 & pa=$!
  "$OUT/test_plan_net.exe" b "$OUT/plannet" > "$OUT/plannet_b.log" 2>&1 ; sb=$?
  wait $pa; sa=$?
  tail -n 2 "$OUT/plannet_a.log"; tail -n 2 "$OUT/plannet_b.log"
  [ $sa -eq 0 ] && [ $sb -eq 0 ] || { echo "FAILED: test_plan_net (a=$sa b=$sb)"; rc=1; }
}
two_proc() {   # (two processes, as a headset and a computer: "host" answers, "head" runs the cases)
  "$OUT/test_savesync_2proc.exe" host "$OUT/two" > "$OUT/test_savesync_2proc_host.log" 2>&1 & ph=$!
  "$OUT/test_savesync_2proc.exe" head "$OUT/two" > "$OUT/test_savesync_2proc.log" 2>&1; st=$?
  [ $st -eq 0 ] || kill $ph 2>/dev/null
  wait $ph; local hs=$?
  [ $hs -eq 0 ] || [ $st -ne 0 ] || { echo "FAILED: test_savesync_2proc, the computer's side (exit $hs)"; tail -n 3 "$OUT/test_savesync_2proc_host.log"; rc=1; }
  tail -n 2 "$OUT/test_savesync_2proc.log"; [ $st -eq 0 ] || { echo "FAILED: test_savesync_2proc (exit $st)"; rc=1; }
}
compute_test() {   # (it binds the real stream / compute ports: a game streaming on this PC at the same time holds them, so it is skipped then, said so, not failed)
  if tasklist 2>/dev/null | grep -qi "skyrecomp"; then echo "SKIP: test_compute (a skyrecomp.exe is running: its stream ports are taken)"; else run_now test_compute "$OUT/compute"; fi
}
# scratch directories are fresh every run (named children of $OUT only)
for d in merge resend compute two plan plannet wx wn wc cf safety; do [ -d "$OUT/$d" ] && rm -r "$OUT/$d"; done

build test_stream_proto "$HERE/test_stream_proto.c" "$S/stream/stream_proto.c" $LIBS && run test_stream_proto
build test_stream_loopback "$HERE/test_stream_loopback.c" "$S/stream/stream_proto.c" $LIBS && run test_stream_loopback
build test_savemerge "$HERE/test_savemerge.c" "$S/stream/save_sync.c" "$S/stream/sshd_save.c" "$S/stream/sha256.c" "$S/stream/stream_proto.c" $LIBS && run test_savemerge "$OUT/merge"
build test_screen_place "$HERE/test_screen_place.c" -I"$HERE/../../runtime/xr" -lm && run test_screen_place
build test_joydual "$HERE/test_joydual.c" && run test_joydual
build test_render_scale "$HERE/test_render_scale.c" -lm && run test_render_scale
build test_start_note "$HERE/test_start_note.c" && run test_start_note "$OUT/startnote"
build test_sshd_save "$HERE/test_sshd_save.c" "$S/stream/sshd_save.c" && run test_sshd_save
build test_save_cut "$HERE/test_save_cut.c" "$S/stream/save_sync.c" "$S/stream/sshd_save.c" "$S/stream/sha256.c" "$S/stream/stream_proto.c" $LIBS && run test_save_cut "$OUT/cut"
build test_save_resend "$HERE/test_save_resend.c" -DNS_CLOCK_SKEW "$S/stream/save_sync.c" "$S/stream/sshd_save.c" "$S/stream/sha256.c" "$S/stream/stream_proto.c" $LIBS && run test_save_resend "$OUT/resend"
# save safety (rolling backups, the write journal after a crash, the player settings that travel with the save sync): scratch folder, a child process plays the crash
build test_save_safety -std=gnu11 "$HERE/test_save_safety.c" "$S/stream/saves_backup.c" "$S/stream/save_journal.c" "$S/stream/player_settings.c" "$S/stream/save_sync.c" "$S/stream/sshd_save.c" "$S/stream/sha256.c" "$S/stream/stream_proto.c" $LIBS && run test_save_safety "$OUT/safety"
build test_compute "$HERE/test_compute.c" $STREAM $LIBS && NET_CMDS+=("compute_test")   # ports 47820/47821, 47835
# the headset's save through whole sessions: normal end, dropped link, crashed compute, both sides changed (a relay on 47836, the host on 47837)
mkdir -p "$OUT/session"; rm -rf "$OUT/session"
build test_savesync_session "$HERE/test_savesync_session.c" -DNS_CLOCK_SKEW $STREAM $LIBS && run test_savesync_session "$OUT/session"
build test_stream_ui "$HERE/test_stream_ui.c" -lm && run test_stream_ui
build test_stream_adapt "$HERE/test_stream_adapt.c" && run test_stream_adapt   # the bitrate follows the link (stream_adapt.h)
build test_savesync_2proc "$HERE/test_savesync_2proc.c" $STREAM $LIBS && case "$NET_TESTS" in *) NET_CMDS+=("two_proc");; esac
build test_save_pick "$HERE/test_save_pick.c" "$S/stream/save_pick.c" && run test_save_pick "$OUT/pick"
mkdir -p "$OUT/startrec"; rm -rf "$OUT/startrec"
build test_start_record -std=gnu11 "$HERE/test_start_record.c" "$S/stream/start_record.c" "$S/stream/sshd_save.c" && run test_start_record "$OUT/startrec"
build test_env_lock -I"$S/../runtime/ui" "$HERE/test_env_lock.c" $LIBS && run test_env_lock "$S/../runtime/ui/menu.mm"
build test_press_gate "$HERE/test_press_gate.c" && run test_press_gate
build test_menu_fit -w -I"$S/../third_party/imgui" -I"$S/../runtime/ui" "$HERE/test_menu_fit.c" $LIBS && run test_menu_fit "$S/../runtime/ui/menu.mm" "$S/../fonts/Baloo2-SemiBold.ttf"
mkdir -p "$OUT/voices"
build test_voices -std=gnu11 "$HERE/voices_test.c" -lpthread && run test_voices "$OUT/voices"   # voice acting: what plays when, on a fake message window
build test_gpu_wait "$HERE/test_gpu_wait.c" && run test_gpu_wait
build test_xr_gpugov "$HERE/test_xr_gpugov.c" && run test_xr_gpugov
build test_fov "$HERE/test_fov.c" "$S/../runtime/xr/xr_fov.c" -lm && run test_fov
build test_eyeheight "$HERE/test_eyeheight.c" -lm && run test_eyeheight
build test_fp_face "$HERE/test_fp_face.c" && run test_fp_face
build test_plan "$HERE/test_plan.c" "$S/plan/plan.c" "$S/plan/plan_net.c" $LIBS && run test_plan "$OUT/plan"
build test_plan_apply "$HERE/test_plan_apply.c" "$S/plan/plan.c" "$S/plan/plan_apply.c" "$S/plan/plan_net.c" $LIBS && run test_plan_apply
build test_plan_net "$HERE/test_plan_net.c" "$S/plan/plan.c" "$S/plan/plan_apply.c" "$S/plan/plan_net.c" $LIBS && NET_CMDS+=("plan_net_pair")
COOP="$S/coop/coop_net.c"
build test_sound_list "$HERE/test_sound_list.c" "$S/../runtime/hle/sound_list.c" -lpthread && run test_sound_list
build test_audio_downmix "$HERE/test_audio_downmix.c" && run test_audio_downmix
if [ -n "$SDLDEPS" ] && [ -d "$SDLDEPS/include/SDL3" ]; then   # the compressed replacement textures (custom_tex.c needs SDL3 to read PNGs)
  build test_sktx -std=gnu11 -w -I"$SDLDEPS/include" "$HERE/test_sktx.c" "$S/../runtime/nvn/sktx.c" "$S/../runtime/nvn/tegra.c" "$S/../runtime/nvn/astc.c" -L"$SDLDEPS/lib" -lSDL3 $LIBS && PATH="$SDLDEPS/bin:$PATH" run test_sktx "$OUT"
else echo "skip test_sktx (no SDL3 in $SDLDEPS)"; fi
if [ -n "$SDLDEPS" ] && [ -d "$SDLDEPS/include/SDL3" ]; then   # button prompts: the scheme chosen, the Touch and Steam pictures (runtime/nvn/prompt_scheme.h, prompt_icons.c)
  build test_prompts -std=gnu11 -I"$SDLDEPS/include" "$HERE/test_prompts.c" -L"$SDLDEPS/lib" -lSDL3 $LIBS && PATH="$SDLDEPS/bin:$PATH" run test_prompts
else echo "skip test_prompts (no SDL3 in $SDLDEPS)"; fi
if [ -f "$SDLDEPS/lib/libavutil.dll.a" ] || [ -f "$SDLDEPS/lib/libavutil.so" ]; then
  build test_movie_audio "$HERE/test_movie_audio.c" -I"$SDLDEPS/include" -L"$SDLDEPS/lib" -lavutil && PATH="$SDLDEPS/bin:$PATH" run test_movie_audio
else echo "skip test_movie_audio (no FFmpeg in $SDLDEPS)"; fi
build test_movie_yuv "$HERE/test_movie_yuv.c" && run test_movie_yuv
build test_prompt_text "$HERE/test_prompt_text.c" && run test_prompt_text   # the game's messages in the words of the controls in use
if command -v python >/dev/null; then python -B -P "$HERE/test_make_text.py" || { echo "FAILED: test_make_text"; rc=1; }; else echo "skip test_make_text (no python)"; fi
build test_xr_maincopy "$HERE/test_xr_maincopy.c" && run test_xr_maincopy
build test_xr_knockdown "$HERE/test_xr_knockdown.c" -lm && run test_xr_knockdown
build test_xr_rope "$HERE/test_xr_rope.c" -lm && run test_xr_rope
build test_xr_climb "$HERE/test_xr_climb.c" -lm && run test_xr_climb
build test_xr_gamecam "$HERE/test_xr_gamecam.c" && run test_xr_gamecam
build test_xr_lookstart "$HERE/test_xr_lookstart.c" -lm && run test_xr_lookstart
build test_xr_mirror "$HERE/test_xr_mirror.c" -lm && run test_xr_mirror
build test_bosskey "$HERE/test_bosskey.c" -lm && run test_bosskey   # the boss key puzzle's VR math (xr_bosskey_math.h)
build test_coop_pose "$HERE/test_coop_pose.c" "$S/../runtime/coop/coop_pose.c" "$S/../runtime/coop/coop_near.c" -DCOOP_POSE_TEST -lpthread -lm && run test_coop_pose
build test_coop_arms "$HERE/test_coop_arms.c" "$S/../runtime/coop/coop_arms.c" "$S/../runtime/coop/coop_pose.c" "$S/../runtime/coop/coop_near.c" -DCOOP_POSE_TEST -lpthread -lm && run test_coop_arms
build test_zskin_own "$HERE/test_zskin_own.c" -lm && run test_zskin_own
build test_coop_head "$HERE/test_coop_head.c" -lm && run test_coop_head
build test_coop_near "$HERE/test_coop_near.c" "$S/../runtime/coop/coop_near.c" -lm && run test_coop_near
build test_sshd_wire "$HERE/test_sshd_wire.c" "$S/coop/sshd_wire.c" -lm && run test_sshd_wire
build test_sshd_together "$HERE/test_sshd_together.c" "$S/coop/sshd_together.c" && run test_sshd_together
build test_coop_units "$HERE/test_coop_units.c" $COOP $LIBS && run test_coop_units
build test_coop_session "$HERE/test_coop_session.c" $COOP "$S/coop/coop_session.c" "$S/coop/sshd_wire.c" $LIBS && run test_coop_session
# fake_peer: the stand-in second player for a running game (needs one, so only compiled here)
build fake_peer "$HERE/fake_peer.c" $COOP "$S/coop/sshd_wire.c" $LIBS
build test_coop_pair "$HERE/test_coop_pair.c" $COOP "$S/coop/coop_pair.c" "$S/coop/coop_pair_core.c" $LIBS && run test_coop_pair
build test_coop_loss "$HERE/test_coop_loss.c" $COOP $LIBS && run test_coop_loss
build test_sshd_flags "$HERE/test_sshd_flags.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" "$S/stream/sshd_save.c" && run test_sshd_flags
build test_sshd_grant_fx "$HERE/test_sshd_grant_fx.c" "$S/coop/sshd_grant_fx.c" && run test_sshd_grant_fx
build test_sshd_flags_safe "$HERE/test_sshd_flags_safe.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_flags_safe
build test_sshd_flags_tables "$HERE/test_sshd_flags_tables.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_flags_tables "$S/coop/data"
# two model games with the real flag router between them, random interleavings (saves, reloads, quits, disconnects, take-overs)
build test_sshd_story_sim -O2 "$HERE/test_sshd_story_sim.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_story_sim 3000 && run test_sshd_story_sim 3000 --apart
build test_sshd_story "$HERE/test_sshd_story.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_story
build test_sshd_scenes "$HERE/test_sshd_scenes.c" "$S/coop/sshd_scenes.c" && run test_sshd_scenes "$OUT/stall_files"
build test_sshd_keys -O2 "$HERE/test_sshd_keys.c" "$S/coop/sshd_keys.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_keys
build test_sshd_share -O2 "$HERE/test_sshd_share.c" "$S/coop/sshd_share.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" && run test_sshd_share
build test_sshd_doors "$HERE/test_sshd_doors.c" && run test_sshd_doors
mkdir -p "$OUT/join"
build test_coop_join_save "$HERE/test_coop_join_save.c" "$S/coop/coop_join_save.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" "$S/stream/sshd_save.c" && run test_coop_join_save "$OUT/join"
build test_sshd_flags_net "$HERE/test_sshd_flags_net.c" $COOP "$S/coop/coop_session.c" "$S/coop/sshd_flags.c" "$S/coop/sshd_story.c" "$S/coop/sshd_tables_builtin.c" $LIBS && run test_sshd_flags_net
build test_sshd_enemy "$HERE/test_sshd_enemy.c" $COOP "$S/coop/sshd_enemy.c" $LIBS && run test_sshd_enemy
# co-op world / per-player records: record format, store, chunked transfer (loss / reorder / resume), the protocol, and over the real transport
mkdir -p "$OUT/wx" "$OUT/wn" "$OUT/wc" "$OUT/cf"
WORLD="$S/coop/sshd_world_xfer.c $S/coop/sshd_flags.c $S/coop/sshd_story.c $S/coop/sshd_tables_builtin.c $S/stream/sshd_save.c"
build test_sshd_world_xfer "$HERE/test_sshd_world_xfer.c" $WORLD && run test_sshd_world_xfer "$OUT/wx"
build test_sshd_world_net "$HERE/test_sshd_world_net.c" "$S/coop/sshd_world_net.c" $WORLD && run test_sshd_world_net "$OUT/wn"
build test_sshd_world_coopnet "$HERE/test_sshd_world_coopnet.c" $COOP "$S/coop/coop_session.c" "$S/coop/sshd_world_net.c" $WORLD $LIBS && run test_sshd_world_coopnet "$OUT/wc"
# the runtime's guest fetch (runtime/coop/coop_world.c, with stand-ins for the runtime's paths / settings / timers) against an in-process host; takes ~25 s (an unreachable host is waited for 20 s)
build test_coop_world_fetch -std=gnu11 "$HERE/test_coop_world_fetch.c" "$S/../runtime/coop/coop_world.c" $COOP "$S/coop/coop_session.c" "$S/coop/sshd_world_net.c" $WORLD $LIBS && run test_coop_world_fetch "$OUT/cf"
build test_treadmill -DSSHD_TREADMILL_PURE "$HERE/test_treadmill.c" "$S/kat/treadmill.c" -lm && run test_treadmill
build test_kat_link "$HERE/test_kat_link.c" "$S/kat/kat_link.c" $LIBS && run test_kat_link   # the treadmills over Wi-Fi
build test_motion_hands "$HERE/test_motion_hands.c" -lm && run test_motion_hands
build test_motion "$HERE/../../tools/test_motion.c" -lm && run test_motion
build test_xr_controls -DXRCTL_PURE "$HERE/test_xr_controls.c" "$S/../runtime/xr/xr_controls.c" -lm && run test_xr_controls
build test_sling "$HERE/test_sling.c" -lm && run test_sling
build test_arm_pose "$HERE/test_arm_pose.c" -lm && run test_arm_pose
build test_hand_side -I"$S/../runtime" "$HERE/test_hand_side.c" -lm && run test_hand_side   # left or right hand by the thumb (xr_hand_side.h)
build test_coop_carried -I"$S/../runtime" "$HERE/test_coop_carried.c" -lm && run test_coop_carried   # co-op: which pieces loaded apart from Link's body are his (coop_carried.h): the sword, at once
build test_held_items -w -I"$S/../runtime" -I"$S/../runtime/nvn" -I"$S/stream" -I"$S/coop" "$HERE/test_held_items.c" -lm && run test_held_items   # first person: what he holds goes to the controller's hand (xr_body.c held_any)
build test_xr_fx "$HERE/test_xr_fx.c" -lm && run test_xr_fx   # the Skyward Strike's particles go with the drawn sword (xr_fx.c)
build test_blend_gap -I"$S/../runtime" "$HERE/test_blend_gap.c" -lm && run test_blend_gap   # first person: the blend gap only in a running blend (runtime/xr/xr_blend_gap.h)
build test_item_axis -I"$S/../runtime" "$HERE/test_item_axis.c" -lm && run test_item_axis
build test_solid_ray -I"$S/../runtime" "$HERE/test_solid_ray.c" -lm && run test_solid_ray   # first person: the aim ring stops on actors (runtime/xr/xr_solid_ray.h)
build test_throw -I"$S/../runtime" "$HERE/test_throw.c" -lm && run test_throw   # first person: where a thrown thing goes (runtime/xr/xr_throw.h)
# kat.c needs SDL3 (HID): compile-only check, the reader itself needs a device
if [ -n "$SDLDEPS" ] && [ -d "$SDLDEPS/include" ]; then
  echo "build kat.c (compile only)"; $CC $FLAGS -c -I"$SDLDEPS/include" -o "$OUT/kat.o" "$S/kat/kat.c" 2>"$OUT/kat.build.log" && echo "kat.c: compiles" || { echo "BUILD FAILED: kat.c"; head -20 "$OUT/kat.build.log"; rc=1; }
  $CC $FLAGS -c -I"$SDLDEPS/include" -o "$OUT/treadmill_rt.o" "$S/kat/treadmill.c" 2>"$OUT/treadmill_rt.log" && echo "treadmill.c (runtime build): compiles" || { echo "BUILD FAILED: treadmill.c runtime build"; head -20 "$OUT/treadmill_rt.log"; rc=1; }
  # the per-player readers, driven by the simulation (no hardware is opened); needs SDL3's library
  if [ -f "$SDLDEPS/lib/libSDL3.dll.a" ] || [ -f "$SDLDEPS/lib/libSDL3.so" ]; then
    PATH="$SDLDEPS/bin:$PATH" LD_LIBRARY_PATH="$SDLDEPS/lib:${LD_LIBRARY_PATH:-}" build test_kat_readers -I"$SDLDEPS/include" "$HERE/test_kat_readers.c" "$S/kat/kat.c" -L"$SDLDEPS/lib" -lSDL3 $LIBS && PATH="$SDLDEPS/bin:$PATH" LD_LIBRARY_PATH="$SDLDEPS/lib:${LD_LIBRARY_PATH:-}" run test_kat_readers
    PATH="$SDLDEPS/bin:$PATH" LD_LIBRARY_PATH="$SDLDEPS/lib:${LD_LIBRARY_PATH:-}" build test_kat_sshd -I"$SDLDEPS/include" "$HERE/test_kat_sshd.c" "$S/kat/kat_link.c" "$S/kat/kat.c" "$S/kat/treadmill.c" -L"$SDLDEPS/lib" -lSDL3 $LIBS && PATH="$SDLDEPS/bin:$PATH" LD_LIBRARY_PATH="$SDLDEPS/lib:${LD_LIBRARY_PATH:-}" run test_kat_sshd   # the runtime's call site (runtime/hle/kat_sshd.c), through the simulation
  fi
fi
# the device tools (install_headsets.sh, set_ini.sh, pull_backups.sh) against a fake adb: no device is touched
OUT="$OUT" bash "$HERE/test_device_tools.sh" > "$OUT/devtools.log" 2>&1 && tail -n 1 "$OUT/devtools.log" || { echo "FAILED: test_device_tools"; tail -n 20 "$OUT/devtools.log"; rc=1; }
OUT="$OUT" bash "$HERE/test_reboot_caches.sh" > "$OUT/reboot.log" 2>&1 && tail -n 1 "$OUT/reboot.log" || { echo "FAILED: test_reboot_caches"; cat "$OUT/reboot.log"; rc=1; }
# ---- the network tests, each under the shared lock
if [ -n "${NO_NET:-}" ]; then   # (for a change that touches no co-op, stream or save code)
  [ $rc -eq 0 ] && echo "PASSED WITHOUT THE NETWORK TESTS (${#NET_CMDS[@]} left out: NO_NET)" || echo "SOME TESTS FAILED"
  exit $rc
fi
for c in "${NET_CMDS[@]}"; do set -- $c; [ "$1" = run_now ] && n=$2 || n=$1; net_lock "$n"; eval "$c"; net_unlock; done
echo "network tests run: ${#NET_CMDS[@]}"
[ $rc -eq 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit $rc
