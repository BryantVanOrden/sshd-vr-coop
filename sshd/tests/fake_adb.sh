#!/bin/bash
# A fake adb for test_device_tools.sh: a "device" is a folder ($FAKE_DEV); /sdcard/... maps into it. Every call is appended to $FAKE_LOG.
# Env: FAKE_STATE (device | offline), FAKE_RUNNING (1: pidof answers), FAKE_LOCKED (1), FAKE_TEMP (battery temperature in tenths of a degree), FAKE_PUSH_FAIL (1)
echo "adb $*" >> "${FAKE_LOG:-/dev/null}"
while [ "${1:-}" = -s ]; do shift 2; done
dev() { echo "$FAKE_DEV${1#/sdcard}"; }
case "$1" in
    get-state) echo "${FAKE_STATE:-device}"; [ "${FAKE_STATE:-device}" = device ] ;;
    get-serialno) echo FAKESERIAL ;;
    connect) echo "connected to $2" ;;
    install) echo "Performing Streamed Install"; echo "Success" ;;
    push) shift; [ "$1" = --sync ] && shift
          [ -z "${FAKE_PUSH_FAIL:-}" ] || exit 1
          mkdir -p "$(dirname "$(dev "$2")")"; cp "$1" "$(dev "$2")" ;;
    pull) shift; [ -e "$(dev "$1")" ] || { echo "adb: error: failed to stat remote object '$1'" >&2; exit 1; }
          if [ -d "$(dev "$1")" ] || [ "${1: -2}" = "/." ]; then mkdir -p "$2"; cp -r "$(dev "${1%/.}")/." "$2"; else mkdir -p "$(dirname "$2")"; cp "$(dev "$1")" "$2"; fi ;;
    shell) shift
        case "$1" in
            "cd /sdcard/"*md5sum*) bash -c "${1//\/sdcard/$FAKE_DEV}" ;;
            pidof) [ -n "${FAKE_RUNNING:-}" ] && echo 4242 ;;
            dumpsys) case "$2" in battery) echo "  temperature: ${FAKE_TEMP:-300}" ;; window) [ -n "${FAKE_LOCKED:-}" ] && echo "isKeyguardShowing=true" ;; esac ;;
            stat) f=$(dev "$4"); [ -f "$f" ] && stat -c %s "$f" ;;
            chmod|mkdir) ;;
            "[ -d"*) p=${*:3:1}; [ -d "$(dev "$p")" ] && echo yes ;;
            *) case "$*" in "[ -d "*) p=${3}; [ -d "$(dev "$p")" ] && echo yes ;; mkdir*|chmod*) ;; esac ;;
        esac ;;
esac
exit 0
