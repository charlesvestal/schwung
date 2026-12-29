#!/usr/bin/env bash
# AN EMPTY SLOT MUST NEVER SILENCE MOVE'S TRACK.
#
# Under Move->Schwung an ACTIVE slot mixes Move's track through its fade
# envelope; an inactive one passes it straight through. Boot loaded a preset
# named "Untitled" into every empty slot (that is an empty slot's name), set
# `active` and left the fade at gain 0, target 0. The set switch's "clear" did
# not reset `active`, so those tracks were silent in every set until a reboot
# (hardware, 2026-12-24: audio on all four Link inputs, exact zeros out).
set -euo pipefail
cd "$(dirname "$0")/../.."
c=src/host/shadow_chain_mgmt.c
fail=0
say() { echo "FAIL: $1" >&2; fail=1; }

# 1. A slot is turned on in ONE place, which starts the fade too.
raw=$(grep -nE '(shadow|host)_chain_slots\[[a-z]+\]\.active *= *1' src/host/*.c src/schwung_shim.c || true)
[ -z "$raw" ] || say "a slot is activated without shadow_slot_activate: $raw"

# 2. Boot: a slot file that says "{}" ends the restore before the name lookup.
boot=$(awk '/^int shadow_inprocess_load_chain\(void\)/,/Fall back to name-based lookup/' "$c")
tail=$(awk '/if \(asize > 10\)/{on=1} on' <<<"$boot")
grep -A1 'shadow_slot_deactivate(&shadow_chain_slots\[i\]);' <<<"$tail" | grep -q 'continue;' \
  || say "boot looks up a preset by name for a slot whose saved state is empty"

# 3. Behaviour, on the real activation code and the real fade.
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
{
  cat <<'C'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shadow_chain_types.h"
#define SHADOW_PATCH_INDEX_NONE 32767
static shadow_chain_slot_t shadow_chain_slots[4];
static void *shadow_plugin_v2;
static int loaded;
static int shadow_slot_has_loaded_component(void *p, void *i) { (void)p; (void)i; return loaded; }
static int shadow_key_is_fx_module(const char *k) { return strcmp(k, "fx1:module") == 0; }
static void shadow_slot_refresh_default_fwd(int s) { (void)s; }
static void shadow_ui_state_update_slot(int s) { (void)s; }
static void shadow_slot_load_capture(int s, int i) { (void)s; (void)i; }
static void capture_clear(shadow_capture_rules_t *r) { memset(r, 0, sizeof(*r)); }
static int shadow_midi_out_log_enabled(void) { return 0; }
static void shadow_midi_out_logf(const char *f, ...) { (void)f; }
C
  awk '/^static void shadow_slot_after_forwarded_write\(/,/^}/' "$c"
  awk '/^static inline void shadow_fade_advance\(/,/^}/' src/host/shadow_chain_mgmt.h
  cat <<'C'
static int bad;
#define CHECK(x, m) do { if (!(x)) { printf("FAIL: %s\n", m); bad = 1; } } while (0)
static float gain_after_fade(int s) {
    for (int i = 0; i < SLOT_FADE_SAMPLES + 8; i++) shadow_fade_advance(s);
    return shadow_chain_slots[s].fade.gain;
}
/* What reaches the mix of Move's track, as schwung_shim.c decides it. */
static float move_gain(int s) { return shadow_chain_slots[s].active ? gain_after_fade(s) : 1.0f; }
int main(void) {
    for (int i = 0; i < 4; i++) shadow_chain_slots[i].fade.step = SLOT_FADE_STEP;

    shadow_slot_activate(&shadow_chain_slots[0]);
    CHECK(move_gain(0) == 1.0f, "an activated slot never fades in");

    /* The state seen on the device, then a switch to a set where it is empty. */
    shadow_chain_slots[1].active = 1;
    CHECK(move_gain(1) == 0.0f, "harness: the device's stuck slot should be silent");
    shadow_slot_after_forwarded_write(1, "clear", "");
    CHECK(!shadow_chain_slots[1].active, "a cleared slot stays active");
    CHECK(move_gain(1) == 1.0f, "a cleared slot silences Move's track");

    /* ...and the next set loads something into it. */
    loaded = 1;
    shadow_slot_after_forwarded_write(1, "load_file", "/x.json");
    CHECK(shadow_chain_slots[1].active && move_gain(1) == 1.0f,
          "a slot loaded after a clear is silent");
    return bad;
}
C
} > "$tmp/t.c"
cc="${CC:-cc}"
"$cc" -Wall -Isrc/host -o "$tmp/t" "$tmp/t.c"
"$tmp/t" || fail=1

[ "$fail" = 0 ] || exit 1
echo "PASS: an empty slot passes Move's track, at boot and after a set switch"
