#!/usr/bin/env bash
#
# Move->Schwung with more than 4 tracks: tracks 5 and up must reach the rebuild, and a
# 4-track set must not change at all. The summing is unit-tested in
# test_la_extra_tracks.c; this pins how schwung_shim.c wires it, because the
# two ways to get it wrong are both in the CALL SITE:
#
#   1. Counting tracks 5-8 toward the frame gate. On a 4-track set their rings
#      are never written, so they would read as starving tracks, and an
#      set with one stalled extra track would bias the fallback.
#   2. Summing them outside the rebuild (after the gate fell back to Move's
#      native mix, which already contains them) -- doubling them.
#
# Plus the stem rule: the Move stem is written under the rebuild ONLY from the
# tracks-5-8 sum, never from Move's mailbox, or a stem sum doubles tracks 1-4.

set -u
cd "$(dirname "$0")/../.."
SRC=src/schwung_shim.c
fail=0
ok()  { echo "  ok:   $1"; }
bad() { echo "  FAIL: $1"; fail=1; }

echo "link audio tracks 5-8: shim wiring"

line_of() { grep -nF -- "$1" "$SRC" | head -1 | cut -d: -f1; }

slot_loop=$(line_of 'int r = shim_read_move_channel(s, la_cache[s], FRAMES_PER_BLOCK);')
extra_loop=$(line_of 'la_extra_valid[t] = (shim_read_move_channel(SHADOW_CHAIN_INSTANCES + t,')
gate=$(line_of 'int la_gate = la_rebuild_gate(&shim_la_gate, la_real, la_concealed);')
sum=$(line_of 'if (la_sum_extra_tracks(la_acc,')
label=$(grep -n '^skip_la_rebuild:' "$SRC" | head -1 | cut -d: -f1)

for v in slot_loop extra_loop gate sum label; do
    if [ -z "${!v}" ]; then bad "could not find $v in $SRC"; fi
done
[ "$fail" -eq 0 ] || { echo "FAIL"; exit 1; }

# The extra tracks are read in the same pre-gate pass, after the slot loop.
if [ "$slot_loop" -lt "$extra_loop" ] && [ "$extra_loop" -lt "$gate" ]; then
    ok "tracks 5-8 read in the pre-gate pass, after tracks 1-4"
else
    bad "tracks 5-8 read out of order (slot=$slot_loop extra=$extra_loop gate=$gate)"
fi

# Nothing between the extra-track read and the gate may touch the gate counts.
if sed -n "${extra_loop},${gate}p" "$SRC" | sed '$d' | grep -qE 'la_real|la_concealed'; then
    bad "tracks 5-8 feed la_real/la_concealed -- a missing track would read as starving"
else
    ok "tracks 5-8 do not count toward the frame gate"
fi

# The sum runs only on the rebuild side of the gate.
if [ "$gate" -lt "$sum" ] && [ "$sum" -lt "$label" ]; then
    ok "tracks 5-8 summed only when the frame rebuilds (not on fallback)"
else
    bad "la_sum_extra_tracks is outside the rebuild block (gate=$gate sum=$sum label=$label)"
fi

# Move stem: exactly two writers -- the native one (non-rebuild) and ours.
n_move=$(grep -c 'shadow_stem_store(SAMPLER_STEM_MOVE' "$SRC")
if [ "$n_move" -eq 2 ]; then
    ok "Move stem has exactly two writers"
else
    bad "Move stem has $n_move writers, expected 2 (native mix + tracks 5-8)"
fi
if sed -n "${sum},${label}p" "$SRC" | grep -q 'shadow_stem_store(SAMPLER_STEM_MOVE, extra_dry'; then
    ok "under the rebuild the Move stem is the tracks-5-8 sum"
else
    bad "rebuild Move stem is not written from the tracks-5-8 sum"
fi

# Rebuild still needs >= 4 active tracks, whatever the ring count is.
if grep -q 'shim_move_channel_count() >= 4' "$SRC"; then
    ok "rebuild still turns on at >= 4 active tracks"
else
    bad "the >= 4 track rebuild condition changed"
fi

echo
[ "$fail" -eq 0 ] && echo "PASS" || echo "FAIL"
exit "$fail"
