#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# The finger-drumming layouts' JS half: the Edit Pads screen, driven for real,
# and the seams between it, the C table and the shim, which fail SILENTLY -- a
# name spelled differently in C and JS loads as "Move" after every reboot, and a
# layout applied before the compaction plays into a list that is still moving.

if ! command -v node >/dev/null 2>&1; then echo "FAIL: node required" >&2; exit 1; fi
fail() { echo "FAIL: $*" >&2; exit 1; }

node --input-type=module -e '
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
const S = await import(process.cwd() + "/src/shared/pad_layout_screen.mjs");
const { PAD_FOLLOW: F, PAD_SILENT } = S;

/* defaults: the rack order on the left, the right following */
const d = S.normalizePads(null);
assert.deepEqual(d.slice(0, 8), [1, 2, 3, 4, F, F, F, F]);
assert.deepEqual(d.slice(24), [13, 14, 15, 16, F, F, F, F]);
assert.deepEqual(S.normalizePads([99, F, -1, "x", 20, 7]).slice(0, 6), [1, 2, 3, 4, F, 7]);
assert.deepEqual(S.normalizePads(d), d);
assert.deepEqual(S.padsFromLeft([1, 3, 7, 11, 6, 4, 2, 9, 10, 12, 15, 13, 14, 16, 5, 8]).slice(0, 13),
                 [1, 3, 7, 11, F, F, F, F, 6, 4, 2, 9, F]);

/* the screen */
let pads = null, said = [], saves = 0, mirror = false, both = true;
const scr = S.createPadLayoutScreen({ pads: () => pads, mirror: () => mirror, bothHands: () => both,
    changed: (l) => { pads = l; saves++; }, announce: (t) => said.push(t) });
scr.enter();
assert.match(said[0], /Press a pad.*sound 1/);
assert.ok(scr.onMidi(0x90, 69, 100)); assert.equal(scr.selected(), 1);
scr.turn(1); assert.equal(pads[1], 3); assert.match(said.at(-1), /sound 3/);
scr.turn(99); assert.equal(pads[1], PAD_SILENT); assert.match(said.at(-1), /silent/);
const n = saves; scr.turn(1); assert.equal(saves, n, "no write at the end of the range");
assert.ok(scr.onMidi(0x80, 69, 0)); assert.equal(scr.selected(), 1, "a release chooses nothing");
scr.onMidi(0x90, 72, 1); scr.turn(-5); assert.equal(pads[4], F);
scr.turn(1); assert.equal(pads[4], 1); scr.turn(-1); assert.equal(pads[4], F);
scr.onMidi(0x90, 99, 1); scr.click(); assert.equal(scr.selected(), 0, "click wraps");
for (const [st, n1] of [[0xB0, 69], [0x90, 67], [0x90, 100], [0x90, 16]]) assert.ok(!scr.onMidi(st, n1, 1));

/* drawn inside the screen, following pads as their partner */
const texts = [], rects = []; let foot = "";
const g = { print: (x, y, t) => texts.push([x, y, t]), fillRect: (...r) => rects.push(r),
            textWidth: (t) => t.length * 6, drawFooter: (l) => { foot = l[0]; } };
pads = S.padsFromLeft([5, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]);
const bottom = () => { texts.length = 0; scr.draw(g); return texts.filter((t) => t[1] === 42).map((t) => t[2]); };
assert.deepEqual(bottom(), ["5", "2", "3", "4", "5", "2", "3", "4"]);
mirror = true; assert.deepEqual(bottom(), ["5", "2", "3", "4", "4", "3", "2", "5"]);
for (const [x, y, t] of texts) assert.ok(x >= 0 && x + t.length * 6 <= 128 && y < 54, t + " at " + x + "," + y);
for (const [x, y, w, h] of rects) assert.ok(x >= 0 && x + w <= 128 && y + h <= 54, "rect");
both = false; scr.onMidi(0x90, 72, 1); scr.draw(g); assert.match(foot, /Both Hands is off/);

/* one order, three places */
const c = readFileSync("src/shadow/shadow_ui.c", "utf8");
const names = /js_shadow_pad_layout_set[\s\S]*?NAMES\[PAD_LAYOUT_COUNT\] =\s*\{([^}]*)\}/.exec(c)[1].match(/"[^"]*"/g).map((s) => s.slice(1, -1));
assert.deepEqual(names, S.PAD_LAYOUT_IDS, "features.json names differ between C and JS");
const h = readFileSync("src/host/pad_layout.h", "utf8");
const ids = /enum \{\s*PAD_LAYOUT_MOVE[\s\S]*?\}/.exec(h)[0].match(/PAD_LAYOUT_[A-Z_]+/g).filter((s) => s !== "PAD_LAYOUT_COUNT");
assert.deepEqual(ids.map((s) => s.slice(11).toLowerCase()), S.PAD_LAYOUT_IDS);
assert.equal(S.PAD_LAYOUT_IDS[S.PAD_LAYOUT_CUSTOM], "custom");
const G = await import(process.cwd() + "/src/shadow/shadow_ui_global_grid.mjs");
const row = G.allGlobalParams().find((p) => p.key === "pad_layout");
assert.equal(row.options.length, S.PAD_LAYOUT_IDS.length);
assert.equal(row.default, 0, "a new install keeps Move as it is");
const io = (v) => G.createGlobalGridIo({ readParam: (k) => v[k], writeParam() {} });
const vis = (key, v) => io(v).visible(G.allGlobalParams().find((p) => p.key === key).visible_if);
assert.ok(vis("pad_mirror", { pad_both_hands: "1" }) && !vis("pad_mirror", { pad_both_hands: "0" }));
assert.ok(vis("edit_pads", { pad_layout: "5" }) && !vis("edit_pads", { pad_layout: "1" }));
'

shim=src/schwung_shim.c
line() { command grep -n "$1" "$2" | tail -1 | cut -d: -f1; }
[ "$(line '^        shadow_midi_in_compact(global_mmap_addr' $shim)" -lt "$(line 'pad_layout_rewrite_in(shadow_control' $shim)" ] \
  || fail "the layout must run after the compaction"
[ "$(line 'pad_layout_rewrite_in(shadow_control' $shim)" -lt "$(line 'POST-IOCTL: HAND MOVE THE TAP' $shim)" ] \
  || fail "the layout must run before the synthetic presses, which speak Move's pads"
[ "$(line 'shadow_flush_pending_leds();  ' $shim)" -lt "$(line 'pad_layout_leds_final(shadow' $shim)" ] \
  || fail "the last look at the pads must follow every writer of lights"
command grep -q 'pad_layout_id    = 0' $shim || fail "shim init leaves a stale layout in shared memory"
command grep -q 'view === VIEWS.PAD_LAYOUT && onScreen' src/shadow/shadow_ui.js \
  || fail "Edit Pads does not take the pads, so choosing one would play it"

echo "PASS: pad layout UI -- editor, drawing, stored names and seams"
