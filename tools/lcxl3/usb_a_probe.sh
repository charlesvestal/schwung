#!/usr/bin/env bash
# Does Move's USB-A port work with a Launch Control XL 3? Reads the surface's
# own report from Move's log for 30 s. Needs this build on Move, the LCXL3 on
# USB-A, and Global Settings -> Surfaces -> Surface = LCXL3.
# Changes nothing on Move except switching the debug log on, and back off if it
# was off.
set -euo pipefail
host="${1:-ableton@move.local}"
dir=/data/UserData/schwung
surface=$(ssh "$host" "grep -o '\"external_surface\": *[0-9]*' $dir/shadow_config.json 2>/dev/null | grep -o '[0-9]*\$'" || true)
[ "$surface" = 3 ] || { echo "Set Global Settings > Surfaces > Surface to LCXL3 on Move first."; exit 1; }
was=$(ssh "$host" "[ -e $dir/debug_log_on ] && echo on || { touch $dir/debug_log_on; echo off; }")
trap '[ "$was" = on ] || ssh "$host" "rm -f $dir/debug_log_on"' EXIT
echo "Listening for 30 s. Unplug the LCXL3 and plug it back in now."
log=$(ssh "$host" "timeout 30 tail -n 0 -F $dir/debug.log 2>/dev/null" | grep 'lcxl3:' || true)
[ -z "$log" ] || echo "$log"
case "$log" in
    *"SysEx works"*)    echo "RESULT: works directly on USB-A." ;;
    *"NO SysEx reply"*) echo "RESULT: controls only -- no names, values or colours. Use the relay (docs/LCXL3_SURFACE.md)." ;;
    *"connected"*)      echo "RESULT: connected, but the SysEx test did not finish. Run this again." ;;
    *)                  echo "RESULT: no answer on USB-A. Check power (try a powered hub), then use the relay (docs/LCXL3_SURFACE.md)." ;;
esac
