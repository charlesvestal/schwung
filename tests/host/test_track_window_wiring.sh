#!/usr/bin/env bash
# The Track buttons go through Move's track window (src/host/track_window.h):
# no site maps a Track CC to a slot as `43 - cc` any more, a track with no
# slot gets no slot effect, and the window is fed from all three sources.
set -euo pipefail
cd "$(dirname "$0")/../.."
SHIM=src/schwung_shim.c
JS=src/shadow/shadow_ui.js
fail() { echo "FAIL: $1"; exit 1; }

# No slot computed straight from the CC.
grep -nE '(slot|_slot|slotIndex|new_slot|lp_slot)[A-Za-z_]* *= *(43|TRACK_CC_END) - ' "$SHIM" "$JS" \
  && fail "a Track CC is still mapped to a slot without the window"
grep -q 'uint8_t)(43 - i)' "$SHIM" && fail "the long-press re-tap ignores the window"

# Shim: every slot effect hangs off a window-mapped slot.
grep -q 'const int new_slot = tw_slot_for_button(&g_track_window, track_k,' "$SHIM" \
  || fail "the press block does not map through the window"
grep -q 'if (pressed && new_slot >= 0) {' "$SHIM" \
  || fail "slot effects are not gated on the track having a slot"
grep -q 'track_press_slot\[i\] >= 0 &&' "$SHIM" \
  || fail "a long-press on a track with no slot can fire"
grep -q 'const int retap_cc = tw_cc_for_slot(&g_track_window, lp_slot);' "$SHIM" \
  || fail "the re-tap does not use the slot's button in the current window"
grep -q 'shadow_held_track = tw_slot_for_button(&g_track_window, k, SHADOW_CHAIN_INSTANCES);' "$SHIM" \
  || fail "the held track is not window-mapped"
grep -q 'shadow_volume_knob_touched && shadow_held_track_button < 0' "$SHIM" \
  || fail "track 5-8 + volume would be read as master volume"

# Fed by: model, LEDs (Session only), and arrows Move gets.
grep -q 'tw_on_model(&g_track_window, tw_n,' "$SHIM" || fail "the model does not feed the window"
grep -q 'tw_on_selected(&g_track_window, tw_sel, tw_seq,' "$SHIM" || fail "the selection does not re-anchor"
grep -q 'tw_on_led(&g_track_window, mo\[i + 2\], mo\[i + 3\], 1);' "$SHIM" || fail "the LEDs do not re-anchor"
grep -q 'tw_on_track_press(&g_track_window, track_k, tw_seq,' "$SHIM" || fail "Track presses do not arm the re-anchor"
# Arrows are counted from the buffer Move reads, before compaction.
arrow=$(grep -n 'tw_on_arrow(&g_track_window' "$SHIM" | head -1 | cut -d: -f1)
compact=$(grep -n 'shadow_midi_in_compact(global_mmap_addr + MIDI_IN_OFFSET);' "$SHIM" | head -1 | cut -d: -f1)
drain=$(grep -n '^    shadow_drain_midi_inject();' "$SHIM" | head -1 | cut -d: -f1)
[ -n "$arrow" ] && [ -n "$compact" ] && [ -n "$drain" ] || fail "arrow count, drain or compaction not found"
[ "$arrow" -gt "$drain" ] && [ "$arrow" -lt "$compact" ] \
  || fail "arrows must be counted after the inject drain and before compaction"

# JS: both Track-button sites go through trackButtonSlot().
[ "$(grep -c 'trackButtonSlot(d1)' "$JS")" -ge 2 ] || fail "a shadow_ui Track site skips the window"
grep -q 'shadow_get_track_window' src/shadow/shadow_ui.c || fail "the window is not exposed to JS"

# Solo on track 5-8 silences the slots through the mix only.
grep -q 'if (shadow_solo_count > 0 || shadow_outside_solo) {' src/host/shadow_chain_mgmt.h \
  || fail "shadow_effective_volume ignores a solo on track 5-8"
blk=$(awk '/^void shadow_apply_outside_solo/,/^}/' src/host/shadow_chain_mgmt.c)
echo "$blk" | grep -qE 'save_state|\.soloed|shadow_solo_count' \
  && fail "an outside solo must not touch slot flags or persist"

# Session pad rows are tracks inside the window (clip_state.c).
grep -q 'g_clip_state.track_window = ctrl ? (int)ctrl->track_window : 0;' src/host/shadow_led_queue.c \
  || fail "clip_state does not get the track window"
# Song.abl at a set change: a track 5-8 solo reaches the shim.
grep -q '"slot:move_outside_solo"' "$JS" || fail "the set-change path drops a track 5-8 solo"
grep -q 'strcmp(key, "slot:move_outside_solo")' src/host/shadow_chain_mgmt.c \
  || fail "the shim does not take slot:move_outside_solo"
echo "PASS: Track buttons go through the window"
