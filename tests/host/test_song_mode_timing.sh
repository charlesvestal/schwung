#!/usr/bin/env bash
# Song Mode timing against a simulated Move, plus the path its clock takes.
set -euo pipefail
cd "$(dirname "$0")/../.."

node tests/host/test_song_mode_timing.mjs

# The count must be published every frame (overlay_sync only runs on state
# changes) and reach JS under the name ui.js reads.
grep -q 'shadow_overlay_shm->transport_pulses = (uint32_t)shadow_transport_pulses;' src/schwung_shim.c \
  || { echo "FAIL: shim does not publish transport_pulses each frame" >&2; exit 1; }
grep -q '"transportPulses", JS_NewUint32(ctx, shadow_overlay->transport_pulses)' src/shadow/shadow_ui.c \
  || { echo "FAIL: shadow_get_overlay_state does not return transportPulses" >&2; exit 1; }
echo "PASS: transport pulses reach Song Mode"
