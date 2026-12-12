#!/usr/bin/env bash
# Move->Schwung (link_audio_routing) skips the deferred per-slot FX, because
# the rebuild path runs them itself. But when every Link track starves, the
# mix falls back to the non-rebuild path IN THE SAME FRAME, and that path
# reads the deferred buffer if it is marked valid. The skip used to mark a
# zeroed buffer valid, so a slot whose synth was playing contributed exact
# silence for as long as the Link inputs stayed active but delivered nothing
# (measured on hardware 2026-12-12: notes dispatched, slot not idle, its
# /schwung-pub-audio ring all zeros). Left NOT valid, the fallback runs the FX
# inline on the synth output instead.
set -euo pipefail
cd "$(dirname "$0")/../.."
src=src/schwung_shim.c

block=$(awk '/if \(skip_deferred_fx\) \{/{on=1} on{print} on && /\} else if/{exit}' "$src")
if [ -z "$block" ]; then
  echo "FAIL: skip_deferred_fx block not found in $src"
  exit 1
fi
if grep -q 'shadow_slot_fx_deferred_valid\[s\] *= *1' <<<"$block"; then
  echo "FAIL: the skip_deferred_fx branch marks the deferred FX buffer valid;"
  echo "  the starve fallback would then mix its zeros instead of running the FX"
  exit 1
fi
echo "PASS: skipped deferred FX are left not valid"

# The fallback path must still have its inline branch for a slot without
# deferred FX output, or leaving the buffer not valid would drop the slot.
if ! grep -q 'Fallback: FX not deferred' "$src"; then
  echo "FAIL: the non-rebuild path no longer runs FX inline for a slot without deferred output"
  exit 1
fi
echo "PASS: the non-rebuild path runs FX inline when nothing was deferred"
