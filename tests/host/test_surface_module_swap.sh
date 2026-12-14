#!/usr/bin/env bash
# A module replaced IN PLACE (same slot, same position) on the E16 and the EC4.
# The controller is keyed on slot + position, so without the module id a swap is
# no change at all and the knobs go on writing the OLD module parameters into
# the new one. test_lcxl3_surface.sh has the same case for the LCXL3.
# No apostrophes in this file (the node program is single-quoted).
set -euo pipefail
cd "$(dirname "$0")/../.."
command -v node >/dev/null || { echo "FAIL: node is required" >&2; exit 1; }
node --input-type=module -e '
import { createEc4Surface, DEFAULT_SETUP } from "./src/shared/ec4_surface.mjs";
import { createSurface } from "./src/shared/e16_surface.mjs";
import { PAGE_KNOBS } from "./src/shared/param_pages/page_plan.mjs";
let fails = 0;
const eq = (n, g, w) => { const a = JSON.stringify(g), b = JSON.stringify(w);
  if (a !== b) { console.log("FAIL " + n + "\n  got  " + a + "\n  want " + b); fails++; } else console.log("ok   " + n); };
const page = (name, keys) => ({ kind: PAGE_KNOBS, name, level: name, keys });
const HDR = [0xF0, 0x00, 0x00, 0x00, 0x4E, 0x2C, 0x1B];
const DEVICES = {
  E16: { make: createSurface, alive: [0xF0, 0x00, 0x21, 0x5B, 0x02, 0x01, 0x53, 0xF7] },
  EC4: { make: createEc4Surface, alive: HDR.concat([0x4E, 0x28, 0x10 | DEFAULT_SETUP, 0x4E, 0x24, 0x10, 0xF7]) },
};
const PLAN = { obxd: [page("Main", ["cutoff"]), page("Env", ["attack"]), page("Mod", ["rate"])],
               osirus: [page("Virus", ["shape"])], freeverb: [page("Verb", ["size"])], gate: [page("Gate", ["depth"])] };
for (const dev of ["E16", "EC4"]) for (const nav of ["map", "knobs"]) {
  const at = dev + "+" + nav + ": ";
  const chain = { slots: [{ synth: "obxd", fx: ["freeverb"] }, {}, {}, {}] }, writes = [], made = [];
  let t = 1000, contract = true;
  const s = DEVICES[dev].make({ now: () => t, send: () => true, chainOf: () => chain, pulsesPerDetentOf: () => 1,
    navigationOf: () => nav,
    makeController: (focus) => {
      const id = focus.component === "synth" ? chain.slots[0].synth : chain.slots[0].fx[0];
      const c = { id, pages: contract ? PLAN[id] : [], pageIndex: 0, state: { values: {} }, load() {}, tick() {},
        goToPage(i) { this.pageIndex = i; },
        onKnobTurn(slot) { writes.push(id + ":" + this.pages[this.pageIndex].keys[slot]); } };
      made.push(c); return c; } });
  const run = (ms) => { for (let i = 0; i < ms / 16; i++) { t += 16; if (i % 30 === 0) s.feedMidi(DEVICES[dev].alive); s.tick(); } };
  const turn = () => { for (let i = 0; i < 3; i++) s.feedMidi([0xB0, 1, 1]); run(100); };
  s.setEnabled(true); run(500); turn();
  eq(at + "before the swap the knob writes OB-Xd", writes.at(-1), "obxd:cutoff");

  contract = false; chain.slots[0].synth = "osirus"; run(500); writes.length = 0; turn();
  eq(at + "a swap whose contract has not arrived writes nothing", writes, []);
  made.at(-1).pages = PLAN.osirus; run(500); turn();
  eq(at + "then the knob writes the new module only", [...new Set(writes)], ["osirus:shape"]);
  const n = made.length; run(3000);
  eq(at + "one controller per swap, not one per tick", made.length, n);

  /* A chain read that did not answer names no module: that is not a swap. */
  chain.slots[0].synth = ""; run(200); chain.slots[0].synth = "osirus"; run(200);
  eq(at + "a module name missing for a moment is not a swap", made.length, n);

  /* Another position changing is not this one changing. */
  chain.slots[0].fx[0] = "gate"; run(500);
  eq(at + "swapping an effect leaves the synth page alone", made.length, n);
}
console.log(fails ? "FAILED " + fails : "PASS"); process.exit(fails ? 1 : 0);
'
