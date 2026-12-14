#!/usr/bin/env bash
# The LCXL3 surface, end to end against an emulated device: what the surface
# SENDS is decoded from USB-MIDI packets onto a model of the LCXL3, so every
# assertion is about what the device would show or what reached a parameter.
# The emulator follows what was measured on a real one (docs/LCXL3_SURFACE.md):
# it enters DAW mode on a CUSTOM mode, answers a mode query only in DAW mode,
# and answers the identity request.
# No apostrophes in this file (the node program is single-quoted).
set -euo pipefail
cd "$(dirname "$0")/../.."
node --input-type=module -e '
import * as S from "./src/shared/lcxl3_surface.mjs";
import * as lc from "./src/shared/lcxl3_protocol.mjs";
import { PAGE_KNOBS } from "./src/shared/param_pages/page_plan.mjs";
let fails = 0;
const eq = (n, g, w) => { const a = JSON.stringify(g), b = JSON.stringify(w);
  if (a !== b) { console.log("FAIL " + n + "\n  got  " + a + "\n  want " + b); fails++; } else console.log("ok   " + n); };
const ok = (n, c) => eq(n, !!c, true);

/* ---- the emulated LCXL3 ---- */
function device(answersOn, sysexWorks) {
  const d = { daw: false, mode: 6, text: {}, config: {}, led: {}, shows: [], rel: {}, out: [], asm: null,
              maxPackets: 0, cables: [], bytes: 0, refuse: false };
  const reply = (...m) => d.out.push(m);
  d.send = (pk, cable) => {
    if (d.refuse) return false;
    d.cables.push(cable);
    if (cable !== answersOn) return true;
    d.bytes += pk.length;
    let run = 0;
    for (let i = 0; i < pk.length; i += 4) {
      const cin = pk[i] & 15, n = cin === 5 ? 1 : cin === 6 ? 2 : 3;
      if (cin >= 8) { msg(pk.slice(i + 1, i + 4)); continue; }
      run++;
      for (let k = 1; k <= n; k++) {
        const b = pk[i + k];
        if (b === 0xF0) d.asm = [b]; else if (d.asm) d.asm.push(b);
        if (b === 0xF7) { d.maxPackets = Math.max(d.maxPackets, run); run = 0; if (sysexWorks) sysex(d.asm); d.asm = null; }
      }
    }
    return true;
  };
  function msg([s, a, v]) {
    if (s === 0x9F && a === 12) { if (v && !d.daw) { reply(0x9F, 12, 127); d.daw = true; reply(0xB6, 30, d.mode); } if (!v) { d.daw = false; } }
    if (!d.daw) return;
    if (s === 0xB7 && a === 30) reply(0xB6, 30, d.mode);
    if (s === 0xB6 && a === 30) { d.mode = v; reply(0xB6, 30, v); }
    if (s === 0xB6 && [69, 72, 73].includes(a)) d.rel[a] = v;
  }
  function sysex(m) {
    if (m[1] === 0x7E) { d.out.push([0xF0,0x7E,0,6,2,0,0x20,0x29,0x48,1,0,1,1,2,12,27,0xF7]); return; }
    const c = m[6];
    if (c === 4) { if (m[8] === 0x7F) d.shows.push(m[7]); else d.config[m[7]] = m[8]; }
    if (c === 6) (d.text[m[7]] = d.text[m[7]] || [])[m[8]] = String.fromCharCode(...m.slice(9, -1));
    if (c === 1) d.led[m[8]] = m.slice(9, 12);
  }
  return d;
}

/* ---- a module with five pages, and a controller that applies turns ---- */
const page = (name, keys) => ({ kind: PAGE_KNOBS, name, level: name, keys });
const meta = {
  cutoff: { type: "float", min: 0, max: 1, label: "Cutoff" },
  osc1: { type: "float", min: 0, max: 1, label: "Osc 1 Filter Env Amount" },
  wave: { type: "enum", options: ["Saw", "Pulse"], min: 0, max: 1, label: "Wave" },
  pan: { type: "float", min: -1, max: 1, label: "Pan" },
};
const getMeta = (k) => meta[k] || { type: "float", min: 0, max: 1, label: k };
function controller() {
  return { pages: [page("Filter", ["cutoff", "osc1"]), page("Osc", ["wave", "pan"]), page("Env", ["attack"]),
                   page("LFO", ["rate"]), page("Amp", ["gain"])],
    pageIndex: 0, metaIndex: { getOrGuess: getMeta }, turns: [],
    state: { values: { cutoff: "0.5", osc1: "0.25", wave: "0", pan: "0", attack: "0.1", rate: "0.2", gain: "1" } },
    load() {}, tick() {}, goToPage(i) { this.pageIndex = i; },
    onKnobTurn(slot, dir) {
      const k = this.pages[this.pageIndex].keys[slot], m = getMeta(k);
      this.turns.push(k);
      const v = Number(this.state.values[k]) + dir * (m.type === "enum" ? 0.25 : 0.01);
      this.state.values[k] = String(Math.max(m.min, Math.min(m.max, m.type === "enum" && Math.abs(v % 1) > 0 ? v : Math.round(v * 100) / 100)));
    } };
}
function rig(opts) {
  const o = opts || {};
  const d = device(o.cable || 2, o.sysex !== false), ctl = controller(), params = {}, globals = {}, logs = [];
  let t = 1000;
  const r = { d, ctl, params, globals, logs, follow: null };
  r.s = S.createLcxl3Surface({ now: () => t, send: d.send, log: (l) => logs.push(l), makeController: () => ctl, moduleNameOf: (id) => (id === "obxd" ? "OB-Xd" : id),
    pulsesPerDetentOf: () => 1, followFocusOf: () => r.follow,
    chainOf: () => ({ slots: [{ synth: "obxd", fx: ["Freeverb"] }, { synth: "DX7" }, {}, {}] }),
    mixer: {
      getSlot: (s, k) => (params[s + k] !== undefined ? params[s + k] : k === "slot:volume" ? "1" : "0"),
      setSlot: (s, k, v) => { params[s + k] = v; return true; },
      getGlobal: (k) => (globals[k] !== undefined ? globals[k] : "0"),
      setGlobal: (k, v) => { globals[k] = v; return true; } } });
  r.run = (ms) => { for (let i = 0; i < ms / 16; i++) { t += 16; r.s.tick(); flush(); } };
  function flush() { const q = d.out; d.out = []; for (const m of q) for (let i = 0; i < m.length; i += 3) r.s.feedMidi(m.slice(i, i + 3)); }
  r.midi = (...m) => r.s.feedMidi(m);
  r.press = (cc) => { r.midi(0xB0, cc, 127); r.midi(0xB0, cc, 0); r.run(1000); };
  r.turn = (enc, n) => r.midi(0xBF, 77 + enc, 64 + n);
  r.fader = (i, v) => { r.midi(0xBF, 5 + i, v); r.run(200); };
  return r;
}

/* ---- connecting ---- */
{
  const r = rig();
  r.run(500);
  eq("switched off: not one byte", r.d.cables.length, 0);
  r.s.setEnabled(true); r.run(4000);
  ok("connected", r.s.present);
  eq("put on the DAW page although DAW mode came up on a custom one", r.d.mode, lc.MODE_CONTROL);
  eq("all three encoder rows relative", [r.d.rel[69], r.d.rel[72], r.d.rel[73]], [127, 127, 127]);
  eq("SysEx found to work", r.s.sysexOk, true);
  ok("everything fits one SPI frame", r.d.maxPackets > 0 && r.d.maxPackets <= 12);

  /* ---- the screen ---- */
  eq("idle: title and the row of names", [r.d.config[0x35], r.d.text[0x35].slice(0, 4)], [3, ["S1 OB-Xd: Filter", "CUTO", "OSC1", ""]]);
  ok("idle: raised", r.d.shows.includes(0x35));
  const B = lc.BOX_FULL, E = lc.BOX_EMPTY;
  eq("an encoder holds its reading before it is touched", r.d.text[13], ["S1 OB-Xd: Filter", "Cutoff", B.repeat(4) + E.repeat(4) + " 0.50"]);
  eq("row 2 is the next page, and a choice reads as a word", r.d.text[21], ["S1 OB-Xd: Osc", "Wave", "Saw"]);
  ok("a bipolar value has no bar", !/[\x1B\x1C]/.test(r.d.text[22][2]));
  eq("an encoder with nothing never raises a display", r.d.config[15], lc.DISPLAY_QUIET);
  eq("...and is dark", r.d.led[15], [0, 0, 0]);
  eq("rows have their colours", [r.d.led[13], r.d.led[21], r.d.led[29]], S.ROW_RGB.map((c) => [c.r, c.g, c.b]));

  /* ---- turning ---- */
  r.turn(0, 1); r.run(32);
  eq("a turn edits the parameter", r.ctl.state.values.cutoff, "0.51");
  ok("...and the new value is on the device within two ticks", r.d.text[13][2].endsWith("0.51"));
  r.turn(9, 2); r.run(1000);
  eq("row 2 turns page 2s parameter, not page 1s", r.ctl.turns.at(-1), "pan");
  eq("the idle names follow the row last touched", r.d.text[0x35].slice(0, 3), ["S1 OB-Xd: Osc", "WAVE", "PAN"]);
  const n = r.ctl.turns.length;
  r.turn(8, 5); eq("a choice does not move on part of a step", r.ctl.turns.length, n);
  r.midi(0xB6, 63, 127); r.turn(0, 1); r.run(100);
  eq("Shift+turn changes nothing", r.ctl.state.values.cutoff, "0.51");
  eq("...and shows the reading", [r.d.text[0x36][1], r.d.shows.at(-1)], ["Cutoff", 0x36]);
  r.midi(0xB6, 63, 0);
  r.midi(0xB6, 63, 127); r.run(S.SHIFT_MAX_MS + 100); r.turn(0, 1);
  eq("a lost Shift release does not leave the knobs dead", r.ctl.state.values.cutoff, "0.52");
  r.d.rel = {}; r.midi(0xBF, 13, 40); r.run(100);
  eq("an absolute encoder is told to be relative again", r.d.rel[69], 127);

  /* ---- paging, slots, modules ---- */
  r.press(lc.CC_PAGE_DOWN);
  eq("Page goes on by three", [r.s.pageIndex, r.d.text[13][0], r.d.text[21][0]], [3, "S1 OB-Xd: LFO", "S1 OB-Xd: Amp"]);
  r.press(lc.CC_PAGE_DOWN); eq("...and stops at the end", r.s.pageIndex, 3);
  r.press(lc.CC_PAGE_UP); eq("...and back", r.s.pageIndex, 0);
  r.press(38); eq("a module button goes to that module", r.s.component, "fx1");
  r.press(39); eq("an empty module button does nothing", r.s.component, "fx1");
  r.press(lc.CC_TRACK_RIGHT); eq("Track: the next slot", [r.s.slot, r.s.component], [1, "synth"]);
  r.press(lc.CC_TRACK_RIGHT);
  eq("an empty slot says so", [r.s.slot, r.d.text[0x35][0], r.d.led[13]], [2, "S3 Empty", [0, 0, 0]]);
  r.turn(0, 1); eq("...and its knobs edit nothing", r.ctl.state.values.cutoff, "0.52");
  r.press(lc.CC_TRACK_LEFT); r.press(lc.CC_TRACK_LEFT);

  /* ---- mixer ---- */
  r.press(46); eq("mute slot 2", r.params["1slot:muted"], "1");
  eq("...lit, and named", [r.d.led[46][0] > 50, r.d.text[0x36].slice(1)], [true, ["Slot 2", "Muted"]]);
  r.press(49); r.press(50);
  eq("two slots can be soloed together, and both stay lit", [r.params["0slot:soloed"], r.params["1slot:soloed"], r.d.led[49][0] > 50, r.d.led[50][0] > 50], ["1", "1", true, true]);

  /* ---- faders ---- */
  r.fader(0, 10);
  eq("a fader away from the value does not jump it", r.params["0slot:volume"], undefined);
  eq("...and says which way to go", r.d.text[5], ["Move fader up", "Slot 1 Volume", "0.0 dB"]);
  r.fader(0, 120);
  ok("crossing the value picks it up", Number(r.params["0slot:volume"]) > 1);
  eq("...and the title is the plain one", r.d.text[5][0], "Mixer");
  r.fader(0, 0); eq("the bottom is silence", [Number(r.params["0slot:volume"]), r.d.text[5][2]], [0, "-inf dB"]);
  r.params["0slot:volume"] = "1"; r.run(5000); r.fader(0, 3);
  eq("a value changed elsewhere lets go of the fader", r.params["0slot:volume"], "1");
  /* ...at once, not when the Mixer next comes round to that value (~3.4 s).
   * On hardware a fader moved 1 s after the change took the level from -2.3 to
   * -25.7 dB. Every kind of value a fader drives. */
  r.fader(0, 0); r.fader(0, 127); r.fader(0, 60); r.params["0slot:volume"] = "1"; r.run(500); r.fader(0, 62);
  eq("...straight after the change: volume", r.params["0slot:volume"], "1");
  r.fader(4, 0); r.fader(4, 127); r.fader(4, 20); r.params["0buses:main_send1"] = "100"; r.run(500); r.fader(4, 22);
  eq("...a send", r.params["0buses:main_send1"], "100");
  r.fader(5, 0); r.fader(5, 127); r.fader(5, 20); r.params["0buses:main_send2"] = "100"; r.run(500); r.fader(5, 22);
  eq("...the other send", r.params["0buses:main_send2"], "100");
  r.fader(6, 0); r.fader(6, 127); r.fader(6, 20); r.params["0slot:pan"] = "0.80"; r.run(500); r.fader(6, 22);
  eq("...pan", r.params["0slot:pan"], "0.80");
  r.fader(7, 0); r.fader(7, 127); r.fader(7, 20); r.globals["master_fx:filter"] = "0.800"; r.run(500); r.fader(7, 22);
  eq("...the master filter", r.globals["master_fx:filter"], "0.800");
  r.midi(0xB6, 63, 127); r.fader(5, 0); r.fader(5, 127); r.fader(5, 20); r.globals["send2:return"] = "100"; r.run(500); r.fader(5, 22); r.midi(0xB6, 63, 0);
  eq("...a return", r.globals["send2:return"], "100");
  r.params["0slot:pan"] = "0"; r.run(5000);
  r.fader(6, 0); r.fader(6, 64); eq("pan rests on its centre", Number(r.params["0slot:pan"]), 0);
  r.fader(4, 0); r.fader(4, 127); eq("fader 5: the slots Send A", r.params["0buses:main_send1"], "127");
  r.midi(0xB6, 63, 127); r.fader(4, 0); r.fader(4, 127); r.midi(0xB6, 63, 0);
  eq("Shift: Return A", r.globals["send1:return"], "127");
  r.press(lc.CC_TRACK_RIGHT); r.fader(4, 126);
  eq("a slot change does not carry the fader to the new slot", r.params["1buses:main_send1"], undefined);
  r.press(lc.CC_TRACK_LEFT);

  /* ---- the users own custom modes ---- */
  r.d.mode = 7; r.midi(0xB6, 30, 7); r.run(300);
  const at = r.d.cables.length, texts = JSON.stringify(r.d.text), before = r.ctl.state.values.cutoff;
  r.ctl.state.values.cutoff = "0.9"; r.turn(0, 1); r.run(8000);
  eq("custom mode: nothing written, nothing read", [JSON.stringify(r.d.text) === texts, r.ctl.state.values.cutoff], [true, "0.9"]);
  eq("custom mode: never switched away from", r.d.mode, 7);
  r.d.text = {}; r.d.mode = 2; r.midi(0xB6, 30, 2); r.run(3000);
  ok("back on the DAW page: the whole screen again", r.d.text[13] && r.d.text[13][2].endsWith("0.90"));

  /* ---- power cycle, and off ---- */
  r.d.daw = false; r.d.mode = 6; r.d.text = {}; r.d.rel = {}; r.run(12000);
  ok("a power cycle heals by itself", r.s.present && r.d.text[13] && r.d.rel[69] === 127);
  r.d.refuse = true; r.s.setEnabled(false); r.run(100); r.d.refuse = false; r.run(100);
  eq("off: DAW mode is left, even if the first try was refused", r.d.daw, false);
  const end = r.d.cables.length; r.run(5000); eq("...then silence", r.d.cables.length, end);
}

/* ---- the connection ---- */
{
  const r = rig({ cable: 3 }); r.s.setEnabled(true); r.run(5000);
  eq("a device on cable 3 is found and kept", [r.s.present, r.s.cable, new Set(r.d.cables.slice(-20)).size], [true, 3, 1]);
  const q = rig({ sysex: false }); q.s.setEnabled(true); q.run(8000); q.turn(0, 1);
  eq("no SysEx: reported, and the knobs still work", [q.s.present, q.s.sysexOk, q.ctl.state.values.cutoff], [true, false, "0.51"]);
  ok("...in the log", q.logs.some((l) => l.includes("NO SysEx")));
  const f = rig(); f.s.setEnabled(true); f.run(3000);
  f.follow = { slot: 1, component: "synth" }; f.s.setFollow(true); f.run(500);
  f.press(lc.CC_TRACK_LEFT);
  eq("Follow Focus: one way", f.s.slot, 1);
  f.s.setFollow(false); eq("...and back to its own place", f.s.slot, 0);
}

/* ---- the module is swapped IN PLACE: same slot, same position ---- */
/* On hardware (2026-12-13) OB-Xd was replaced by Osirus and the knobs went on
 * writing OB-Xd parameters into it. */
{
  const dev = device(2, true), chain = { slots: [{ synth: "obxd" }, {}, {}, {}] }, made = [], writes = [];
  let t = 1000, contract = true;
  const s = S.createLcxl3Surface({ now: () => t, send: dev.send, chainOf: () => chain, pulsesPerDetentOf: () => 1,
    makeController: () => {
      const id = chain.slots[0].synth, c = controller(), turn = c.onKnobTurn;
      if (id === "osirus") { c.pages = contract ? [page("Virus", ["cutoff", "drive"])] : []; c.state.values = { cutoff: "0.1", drive: "0.7" }; }
      c.onKnobTurn = function (slot, dir) { writes.push(id + ":" + this.pages[this.pageIndex].keys[slot]); turn.call(this, slot, dir); };
      made.push(c); return c; } });
  const run = (ms) => { for (let i = 0; i < ms / 16; i++) { t += 16; s.tick(); const q = dev.out; dev.out = []; for (const m of q) for (let k = 0; k < m.length; k += 3) s.feedMidi(m.slice(k, k + 3)); } };
  s.setEnabled(true); run(3000);
  s.feedMidi([0xB0, lc.CC_PAGE_DOWN, 127]); run(1000);
  eq("before the swap: OB-Xd, second bank", [s.pageIndex, dev.text[13][0]], [3, "S1 obxd: LFO"]);
  contract = false; chain.slots[0].synth = "osirus"; run(1000);
  s.feedMidi([0xBF, 77, 65]); run(100);
  eq("a swap whose contract has not arrived: Loading, and no knob writes", [dev.text[0x35][0], writes], ["S1 osir: Loading.", []]);
  made.at(-1).pages = [page("Virus", ["cutoff", "drive"])]; run(1500);
  eq("then the new module, from its first page", [s.pageIndex, dev.text[13][0], dev.text[14][1]], [0, "S1 osirus: Virus", "drive"]);
  ok("...with its own value, not the old module value under the same key", dev.text[13][2].endsWith("0.10"));
  eq("...and controls the old module had are dark", dev.led[21], [0, 0, 0]);
  s.feedMidi([0xBF, 78, 65]); run(100);
  eq("...and a knob writes to the new module only", writes, ["osirus:drive"]);
  const n = made.length; run(3000); eq("one new controller per swap, not one per tick", made.length, n);
}

/* ---- text ---- */
eq("15 ordinary characters fit", S.fitName("Envelope Amount"), "Envelope Amount");
eq("13 W fit, 14 do not", [S.fitName("W".repeat(13)).length, S.textCost(S.fitName("W".repeat(14))) <= 15.001], [13, true]);
ok("names differing at either end stay apart", S.fitName("Osc 1 Filter Env Amt") !== S.fitName("Osc 2 Filter Env Amt")
  && S.fitName("Modulation Env Attack") !== S.fitName("Modulation Env Decay"));
eq("a long module gives way to the page", S.fitTitle(0, "Super Long Module Name", "Filter"), "S1 Super: Filter");
eq("accents fold", lc.ascii("Für Élise ♥"), "Fur Elise ");
console.log(fails ? "FAILED " + fails : "PASS"); process.exit(fails ? 1 : 0);
'
