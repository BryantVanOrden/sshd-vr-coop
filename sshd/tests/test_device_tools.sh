#!/bin/bash
# The device tools (sshd/tools/install_headsets.sh, set_ini.sh, pull_backups.sh) against a fake adb (fake_adb.sh): no device is ever touched.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
T=$HERE/../tools
OUT=${OUT:-$HERE/out}/devtools
rm -rf "$OUT"; mkdir -p "$OUT"
export ADB="bash $HERE/fake_adb.sh"
# (the tools call "$ADB" as one word: a wrapper file)
printf '#!/bin/bash\nexec bash "%s" "$@"\n' "$HERE/fake_adb.sh" > "$OUT/adb"; chmod +x "$OUT/adb"
export ADB="$OUT/adb" FAKE_DEV="$OUT/dev" FAKE_LOG="$OUT/calls.log" STAMP_DIR="$OUT/stamps"
export BACKUPS="$OUT/backups" DEST="$OUT/pulled"
fails=0; checks=0
ok() { checks=$((checks + 1)); if ! eval "$1"; then fails=$((fails + 1)); echo "FAIL: $1"; fi; }
PKG=com.sshdquest.quest
DIR=$FAKE_DEV/Android/data/$PKG/files
mkdir -p "$DIR"

# ---- set_ini.sh
printf 'volume = 1.00\r\nhd_textures = 1\r\nplayer_name = Ana\r\n' > "$DIR/skyrecomp.ini"
: > "$FAKE_LOG"
bash "$T/set_ini.sh" --dry-run SER hd_textures=0 antialias=smaa > "$OUT/dry.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "grep -q 'before: hd_textures = 1' $OUT/dry.txt"; ok "grep -q 'after:  antialias = smaa' $OUT/dry.txt"
ok "grep -q '^volume = 1.00' $DIR/skyrecomp.ini"; ok "grep -q 'hd_textures = 1' $DIR/skyrecomp.ini"   # (the dry run changed nothing)
ok "! grep -q push $FAKE_LOG"; ok "[ ! -d $BACKUPS ]"
bash "$T/set_ini.sh" SER hd_textures=0 antialias=smaa > "$OUT/real.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "grep -q 'hd_textures = 0' $DIR/skyrecomp.ini"; ok "grep -q 'antialias = smaa' $DIR/skyrecomp.ini"
ok "grep -q 'player_name = Ana' $DIR/skyrecomp.ini"
ok "[ \$(tr -cd '\r' < $DIR/skyrecomp.ini | wc -c) -ge 3 ]"   # (CRLF kept)
b=$(ls -d "$BACKUPS"/SER-* | head -1)
ok "grep -q 'hd_textures = 1' $b/skyrecomp.ini"             # the backup is the file as it was
bash "$T/set_ini.sh" SER --restore "$b" > "$OUT/restore.txt" 2>&1
ok "grep -q 'hd_textures = 1' $DIR/skyrecomp.ini"; ok "! grep -q antialias $DIR/skyrecomp.ini"
FAKE_RUNNING=1 bash "$T/set_ini.sh" SER volume=0.5 > "$OUT/run.txt" 2>&1; rc=$?
ok "[ $rc = 3 ]"; ok "grep -q 'is running' $OUT/run.txt"; ok "grep -q 'volume = 1.00' $DIR/skyrecomp.ini"
FAKE_LOCKED=1 bash "$T/set_ini.sh" SER volume=0.5 > "$OUT/lock.txt" 2>&1; rc=$?
ok "[ $rc = 3 ]"; ok "grep -q 'lock screen' $OUT/lock.txt"
PKG=com.example.other bash "$T/set_ini.sh" SER volume=0.5 > "$OUT/other.txt" 2>&1; rc=$?
ok "[ $rc = 2 ]"; ok "grep -q refused $OUT/other.txt"
mkdir -p "$OUT/loc"; printf 'a = 1\n' > "$OUT/loc/skyrecomp.ini"
bash "$T/set_ini.sh" --local "$OUT/loc" a=2 b=3 > /dev/null 2>&1; ok "grep -q '^a = 2' $OUT/loc/skyrecomp.ini"; ok "grep -q '^b = 3' $OUT/loc/skyrecomp.ini"

# ---- pull_backups.sh
mkdir -p "$DIR/save-backups/20261220-090000-auto/save/save_0" "$DIR/save/save_0"
echo A > "$DIR/save-backups/20261220-090000-auto/save/save_0/wiiking2.sav"; echo B > "$DIR/save/save_0/wiiking2.sav"
bash "$T/pull_backups.sh" -s SER --dry-run > "$OUT/pdry.txt" 2>&1; ok "grep -q 'would pull' $OUT/pdry.txt"; ok "[ ! -d $DEST ]"
bash "$T/pull_backups.sh" -s SER > "$OUT/pull.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "[ -f $DEST/SER/save-backups/20261220-090000-auto/save/save_0/wiiking2.sav ]"; ok "[ -f $DEST/SER/save/save_0/wiiking2.sav ]"
ok "[ -f $DIR/save/save_0/wiiking2.sav ]"   # (read only: the device still has them)
bash "$T/pull_backups.sh" -s SER -p com.example.other > "$OUT/pother.txt" 2>&1; rc=$?; ok "[ $rc = 2 ]"

# ---- install_headsets.sh
G=$OUT/game; mkdir -p "$G/exefs"; for f in main sdk subsdk0 subsdk1 main.npdm; do echo "$f" > "$G/exefs/$f"; done
echo ROMFS > "$G/romfs.bin"; echo CODE > "$OUT/libskygame.so"; echo id-dyn > "$OUT/libskygame.so.id"; echo APK > "$OUT/app.apk"
export SSHD_ROOT="$OUT/root" SSHD_GAME="$G" SSHD_LIB="$OUT/libskygame.so" HEADSETS="AA:5555 BB:5555"
inst() { bash "$T/install_headsets.sh" --apk "$OUT/app.apk" "$@"; }
: > "$FAKE_LOG"
inst --dry-run > "$OUT/idry.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "[ ! -s $FAKE_LOG ]"; ok "grep -q 'headset 2' $OUT/idry.txt"; ok "grep -q 'no adb call is made' $OUT/idry.txt"   # (a dry run makes no adb call at all)
inst --dry-run --probe > "$OUT/iprobe.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "! grep -q -E 'install|push|connect' $FAKE_LOG"; ok "grep -q 'game is not running' $OUT/iprobe.txt"
: > "$FAKE_LOG"
inst > "$OUT/inst.txt" 2>&1; rc=$?
ok "[ $rc = 0 ]"; ok "[ \$(grep -c 'install -r' $FAKE_LOG) = 2 ]"; ok "[ -f $DIR/extracted/libskygame.so ]"; ok "[ -f $DIR/extracted/exefs/subsdk1 ]"; ok "[ -f $DIR/extracted/romfs.bin ]"
ok "grep -q -- '--sync' $FAKE_LOG"; ok "! grep -q example.other $FAKE_LOG"
: > "$FAKE_LOG"
inst --only 2 > "$OUT/inst2.txt" 2>&1; ok "grep -q 'romfs.bin already there' $OUT/inst2.txt"; ok "[ \$(grep -c 'install -r' $FAKE_LOG) = 1 ]"   # (resumable: the second run skips the finished file)
FAKE_RUNNING=1 inst > "$OUT/irun.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "grep -q 'the game is running' $OUT/irun.txt"
: > "$FAKE_LOG"; FAKE_RUNNING=1 inst > /dev/null 2>&1; ok "! grep -q 'install' $FAKE_LOG"
FAKE_TEMP=500 inst --only 1 > "$OUT/ihot.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "grep -q 'rest first' $OUT/ihot.txt"
: > "$FAKE_LOG"
FAKE_STATE=offline inst --only 1 > "$OUT/ioff.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "[ \$(grep -c 'connect' $FAKE_LOG) = 1 ]"   # one adb connect
FAKE_STATE=offline inst --only 1 > "$OUT/ioff2.txt" 2>&1; ok "grep -q 'less than an hour ago' $OUT/ioff2.txt"; ok "[ \$(grep -c 'connect' $FAKE_LOG) = 1 ]"   # not a second one within the hour
inst --pkg com.example.other --dry-run > "$OUT/iother.txt" 2>&1; rc=$?; ok "[ $rc = 2 ]"
# ---- verify_push.sh (the checksum pass after a push)
P=$OUT/pc; Q=$DIR/packs/quest; mkdir -p "$P/a" "$P/b" "$Q"
printf 'AAAAAAAA' > "$P/a/one.png"; printf 'BBBBBBBB' > "$P/b/two.png"; cp "$P/a/one.png" "$P/b/two.png" "$Q/"
vp() { SERIAL=SER bash "$T/verify_push.sh" "$@" /sdcard/Android/data/$PKG/files/packs/quest "$P/a" "$P/b"; }
vp > "$OUT/v1.txt" 2>&1; rc=$?; ok "[ $rc = 0 ]"; ok "grep -q '2 files match' $OUT/v1.txt"
printf 'BBBBXBBB' > "$Q/two.png"   # (same size, one wrong byte)
ok "[ \$(stat -c %s $Q/two.png) = \$(stat -c %s $P/b/two.png) ]"
vp > "$OUT/v2.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "grep -q 'differs   two.png' $OUT/v2.txt"; ok "grep -q 'VERIFY FAILED: 1 of 2' $OUT/v2.txt"; ok "! grep -q one.png $OUT/v2.txt"
rm "$Q/two.png"; vp > "$OUT/v3.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "grep -q 'missing   two.png' $OUT/v3.txt"
cp "$P/b/two.png" "$Q/"; : > "$Q/stale.png"
vp > "$OUT/v4.txt" 2>&1; rc=$?; ok "[ $rc = 0 ]"
vp --exact > "$OUT/v5.txt" 2>&1; rc=$?; ok "[ $rc = 1 ]"; ok "grep -q 'extra     stale.png' $OUT/v5.txt"

echo "device tools: $checks checks, $fails failed"
[ $fails = 0 ]
