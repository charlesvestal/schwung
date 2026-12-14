#!/usr/bin/env bash
# A control surface reads every slot's chain while the user works on Move's
# screen. The `+` box opens a position that exists ONLY in chainConfigs until a
# module is picked, and marks the slot stale -- so the surface's next look
# reloaded the slot from the DSP, dropped the position, and the pick then
# returned without a word: "Loading Freeverb", and nothing loaded (hardware,
# 2026-12-13). Runs the real functions, lifted out of shadow_ui.js.
set -euo pipefail
cd "$(dirname "$0")/../.."
node --input-type=module -e '
import { readFileSync } from "node:fs";
const src = readFileSync("src/shadow/shadow_ui.js", "utf8");
const lift = (name, optional) => { const m = src.match(new RegExp("^function " + name + "\\(.*?^}", "ms"));
  if (!m && !optional) { console.log("FAIL: " + name + " not found"); process.exit(1); } return m ? m[0] : ""; };
const mk = new Function("Date", `
  let chainConfigFresh = [], chainConfigs = [], pendingChainInsert = null, reads = 0;
  const dsp = [0,1,2,3].map(() => ({ midiFx: [], synth: { module: "obxd" }, fx: [] }));
  const e16ChainReadAt = [-Infinity, -Infinity, -Infinity, -Infinity];
  const createEmptyChainConfig = () => ({ midiFx: [], synth: null, fx: [] });
  const loadChainConfigFromSlot = (s) => { reads++; chainConfigs[s] = JSON.parse(JSON.stringify(dsp[s])); chainConfigFresh[s] = true; return chainConfigs[s]; };
  const chainEditorKeyAt = (section, index) => section + index;
  /* The REAL target and the REAL record: the id is "slot2", not 2. */
  ${lift("slotChainTarget")}
  ${lift("beginPendingChainInsert")}
  ${lift("ensureChainConfigFresh")}
  ${lift("chainInsertAwaitingPick", true)}
  ${lift("e16ChainShape")}
  return { shape: e16ChainShape, dsp, cfg: (s) => chainConfigs[s], reads: () => reads,
    plus(s, section, at) { chainConfigs[s][section].splice(at, 0, null); chainConfigFresh[s] = false;
                           beginPendingChainInsert(slotChainTarget(s), section, at, 0); },
    pick(s, section, at, m) { chainConfigs[s][section][at] = { module: m }; dsp[s][section][at] = { module: m }; chainConfigFresh[s] = false; },
    cancel(s) { pendingChainInsert = null; chainConfigFresh[s] = false; } };`);
let t = 0, fails = 0;
const eq = (n, g, w) => { if (JSON.stringify(g) !== JSON.stringify(w)) { console.log("FAIL " + n + ": got " + JSON.stringify(g) + " want " + JSON.stringify(w)); fails++; } else console.log("ok   " + n); };
const h = mk({ now: () => t });
const look = () => { for (let i = 0; i < 5; i++) { t += 1100; h.shape(); } };
for (const section of ["fx", "midiFx"]) {
  look(); h.plus(2, section, 0); look();
  eq(section + ": the open position survives the surface looking", h.cfg(2)[section], [null]);
  eq("...and the surface does not report it as a module", h.shape().slots[2][section], [null]);
  h.dsp[1].synth = { module: "braids" }; h.cancel(1); h.plus(2, section, 0); h.cfg(2)[section].pop(); t += 1100;
  eq("...while other slots are still read", h.shape().slots[1].synth, "braids");
  h.pick(2, section, 0, "freeverb"); look();
  eq("...and once picked the slot is read again", h.shape().slots[2][section], ["freeverb"]);
  h.dsp[2][section] = []; h.cancel(2); look();
  h.plus(2, section, 0); h.cancel(2); look();
  eq("...and a cancelled one is dropped", h.cfg(2)[section], []);
}
console.log(fails ? "FAILED" : "PASS"); process.exit(fails ? 1 : 0);
'
