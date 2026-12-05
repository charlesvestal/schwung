#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# #738: WHILE A SCENE SNAPSHOT IS ARMED, THE KNOB SHOWS -- AND STEPS FROM --
# THE SNAPSHOT'S VALUE, NOT THE BASE.
#
# Armed, a turn edits the snapshot (the chain stores a lock and leaves the base
# alone). The grid read a scene-driven key from `:base`, so ~200 ms after the
# hand stopped the cell snapped back to the pre-edit knob, and the next turn
# stepped from there and overwrote the lock. Audio was right throughout.
#
# The fake device below models the chain's answers for one scene-driven param:
#   :base       -> the knob (never changed by an armed write)
#   plain key   -> the lock while armed and locked, else the knob
# which is chain_scene_edit_read in front of the plain-key base answer.
#
# NO APOSTROPHES inside the node script: it is a single-quoted bash string.

if ! command -v node >/dev/null 2>&1; then
  echo "FAIL: node is required" >&2
  exit 1
fi

node --input-type=module -e '
const R = process.cwd();
const C = await import(R + "/src/shared/param_pages/page_controller.mjs");

let fails = 0;
const ok = (c, m) => { if (!c) { console.error("FAIL: " + m); fails++; } };

const HIER = { levels: { root: { label: "Braids", knobs: ["cutoff"],
  params: [{ key: "cutoff" }] } } };
const CP = [{ key: "cutoff", name: "Cutoff", type: "float", min: 0, max: 1, step: 0.01 }];

function device() {
  const d = { base: 0.10, lock: null, armed: false, reads: [], writes: [] };
  d.io = {
    getParam: (k) => {
      d.reads.push(k);
      if (k === "synth:ui_hierarchy") return JSON.stringify(HIER);
      if (k === "synth:chain_params") return JSON.stringify(CP);
      if (k === "synth:cutoff:base") return d.base.toFixed(6);
      if (k === "synth:cutoff") return (d.armed && d.lock !== null ? d.lock : d.base).toFixed(6);
      if (k === "synth:cutoff:modulated") return "1";
      return "";
    },
    setParam: (k, v) => {
      d.writes.push([k, v]);
      if (k !== "synth:cutoff") return;
      /* chain_scene_edit_write: armed, a write is a LOCK, the base is untouched */
      if (d.armed) d.lock = Number(v); else d.base = Number(v);
    },
    isModulated: () => true,            /* the snapshot drives cutoff */
    sceneArmed: () => d.armed,
  };
  return d;
}

function settle(ctl, ms) {
  /* Enough ticks and wall time for throttled writes to flush and the settle
   * window to expire, so the cursor reads the value back. */
  let t = 10000;
  for (let i = 0; i < 80; i++) { t += ms / 80; ctl.tick(t); }
  return t;
}

/* ---- armed: the cell keeps the edited value, and the next turn steps from it ---- */
{
  const d = device();
  const ctl = C.createController(d.io);
  ctl.load({ slot: 0, component: "synth" });
  settle(ctl, 1000);
  ok(Math.abs(Number(ctl.state.values.cutoff) - 0.10) < 1e-6,
     "before arming the cell shows the knob (0.10), got " + ctl.state.values.cutoff);

  d.armed = true;
  let t = 20000;
  for (let i = 0; i < 20; i++) ctl.onKnobTurn(0, 1, t += 30);
  settle(ctl, 2000);
  const edited = Number(ctl.state.values.cutoff);
  ok(edited > 0.15, "armed turns should raise the shown value, got " + edited);
  ok(d.lock !== null && Math.abs(d.lock - edited) < 0.02,
     "the snapshot lock should match what is shown: lock " + d.lock + " shown " + edited);
  ok(Math.abs(d.base - 0.10) < 1e-6, "an armed turn must not move the knob, base is " + d.base);

  /* THE BUG: after the settle the cell read :base and snapped to 0.10 */
  ok(Math.abs(Number(ctl.state.values.cutoff) - 0.10) > 0.02,
     "after letting go the cell must NOT snap back to the knob (0.10)");

  /* and the next turn must continue from the edited value, not from 0.10 */
  const before = Number(ctl.state.values.cutoff);
  ctl.onKnobTurn(0, 1, t += 2000);
  settle(ctl, 1000);
  ok(d.lock > before - 1e-6,
     "the next turn must step from the edited value " + before + ", lock is now " + d.lock);
}

/* ---- disarmed: the cell shows the knob again (:base), as before ---- */
{
  const d = device();
  d.lock = 0.80; d.armed = false;
  const ctl = C.createController(d.io);
  ctl.load({ slot: 0, component: "synth" });
  settle(ctl, 1000);
  ok(d.reads.includes("synth:cutoff:base"), "disarmed, a scene-driven key is read from :base");
  ok(Math.abs(Number(ctl.state.values.cutoff) - 0.10) < 1e-6,
     "disarmed the cell shows the knob (0.10), got " + ctl.state.values.cutoff);
}

/* ---- armed: :base is not asked at all ---- */
{
  const d = device();
  d.armed = true; d.lock = 0.80;
  const ctl = C.createController(d.io);
  ctl.load({ slot: 0, component: "synth" });
  settle(ctl, 1000);
  ok(!d.reads.includes("synth:cutoff:base"), "armed, the cursor must not read :base");
  ok(Math.abs(Number(ctl.state.values.cutoff) - 0.80) < 1e-6,
     "armed the cell shows the snapshot lock (0.80), got " + ctl.state.values.cutoff);
}

if (fails) { console.error(fails + " failure(s)"); process.exit(1); }
console.log("PASS: an armed scene snapshot shows and steps from its own value (#738)");
'
