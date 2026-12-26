#!/usr/bin/env bash
# Build the probe, copy it to the Move, run it, bring the results back.
# Read-only on Move: nothing is installed, restarted or changed. The one thing
# written is /data/UserData/schwung/link-tap/ (about 12 MB for 10 s).
#   tools/link-tap/run_on_move.sh [host] [seconds]
set -euo pipefail
HOST="${1:-move.local}" SECS="${2:-10}"
cd "$(dirname "$0")/../.."
tools/link-tap/build.sh
D=/data/UserData/schwung/link-tap
ssh "ableton@$HOST" "mkdir -p $D"
scp -q build/link-tap/link_tap_probe "ableton@$HOST:$D/"
# Reading another process needs the same user or root; try the ordinary user first.
if ! ssh "ableton@$HOST" "$D/link_tap_probe --seconds $SECS --out $D"; then
    ssh "ableton@$HOST" "grep -q 'as root' $D/report.txt" || exit 1
    echo "--- the ableton user may not read Move's memory; trying root"
    ssh "root@$HOST" "$D/link_tap_probe --seconds $SECS --out $D"
fi
mkdir -p build/link-tap/results
scp -q "ableton@$HOST:$D/report.txt" "ableton@$HOST:$D/*.pcm" build/link-tap/results/
echo "results: build/link-tap/results/"
