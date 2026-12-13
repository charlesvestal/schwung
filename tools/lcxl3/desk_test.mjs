/*
 * desk_test.mjs -- run Schwung's LCXL3 surface against a REAL LCXL3 plugged
 * into this Mac, with no Move. The surface and the page controller are the
 * shipped code; the modules are captured contracts with made-up values.
 *
 *   swiftc -O -o /tmp/lcxl3_midi tools/lcxl3/lcxl3_midi.swift
 *   node tools/lcxl3/desk_test.mjs /tmp/lcxl3_midi [seconds]
 *
 * Logs every parameter written. Ctrl-C (or the time running out) hands the
 * LCXL3 back.
 */
import { spawn } from "node:child_process";
import { createInterface } from "node:readline";
import { readFileSync } from "node:fs";
import { createLcxl3Surface } from "../../src/shared/lcxl3_surface.mjs";
import { createController } from "../../src/shared/param_pages/page_controller.mjs";

const [bin, secs] = process.argv.slice(2);
if (!bin) { console.error("usage: node desk_test.mjs <lcxl3_midi binary> [seconds]"); process.exit(2); }
const fixtures = JSON.parse(readFileSync(new URL("../../tests/fixtures/module-contracts.json", import.meta.url)));
const mods = fixtures.modules || fixtures;
const contract = (id) => (Array.isArray(mods) ? mods.find((m) => m.id === id) : mods[id]);
const chain = { slots: [{ synth: "obxd", fx: ["freeverb"] }, { synth: "braids" }, {}, {}] };
const idAt = (slot, comp) => { const s = chain.slots[slot]; return comp === "synth" ? s.synth : (s.fx || [])[Number(comp.slice(2)) - 1]; };

const values = new Map();
const text = (v) => (v === null || v === undefined ? "" : typeof v === "string" ? v : JSON.stringify(v));
function getParam(slot, full) {
    const [comp, ...rest] = String(full).split(":"), key = rest.join(":");
    const c = contract(idAt(slot, comp));
    if (!c) return "";
    if (key === "ui_hierarchy" || key === "chain_params") return text(c[key]);
    if (key.includes(":")) return "";
    const k = slot + ":" + full;
    if (!values.has(k)) {
        let list = c.chain_params;
        if (typeof list === "string") { try { list = JSON.parse(list); } catch (e) { list = []; } }
        const p = (Array.isArray(list) ? list : []).find((x) => x.key === key);
        if (!p) return "";
        const lo = p.min ?? 0, hi = p.max ?? 1;
        values.set(k, String(p.default ?? (p.type === "enum" ? 0 : p.type === "int" ? Math.round((lo + hi) / 2) : (lo + hi) / 2)));
    }
    return values.get(k);
}
const mix = new Map();
const stamp = () => new Date().toISOString().slice(14, 23);

const midi = spawn(bin, ["bridge"], { stdio: ["pipe", "pipe", "inherit"], detached: true });
let packets = 0, worst = 0, ticks = 0, spent = 0;
const surface = createLcxl3Surface({
    log: (l) => console.log(stamp(), l),
    chainOf: () => chain,
    moduleNameOf: (id) => (contract(id) || {}).name || id,
    cablesOf: () => [2],
    send(pk) {
        packets += pk.length / 4;
        const bytes = [];
        for (let i = 0; i < pk.length; i += 4) {
            const n = { 5: 1, 6: 2 }[pk[i] & 15] || 3;
            for (let k = 1; k <= n; k++) bytes.push(pk[i + k].toString(16).padStart(2, "0"));
        }
        /* One message a line: short ones are three bytes each. */
        if (bytes[0] === "f0") midi.stdin.write(bytes.join(" ") + "\n");
        else for (let i = 0; i < bytes.length; i += 3) midi.stdin.write(bytes.slice(i, i + 3).join(" ") + "\n");
        return true;
    },
    makeController: (focus) => createController({
        getParam: (k) => getParam(focus.slot, k),
        setParam: (k, v) => { values.set(focus.slot + ":" + k, String(v)); console.log(stamp(), "write slot " + (focus.slot + 1), k, v); return true; },
    }),
    mixer: {
        getSlot: (s, k) => mix.get(s + k) ?? (k === "slot:volume" ? "1" : "0"),
        setSlot: (s, k, v) => { mix.set(s + k, v); console.log(stamp(), "mixer slot " + (s + 1), k, v); return true; },
        getGlobal: (k) => mix.get(k) ?? "0",
        setGlobal: (k, v) => { mix.set(k, v); console.log(stamp(), "mixer", k, v); return true; },
    },
});

let sysex = false, msg = [];
createInterface({ input: midi.stdout }).on("line", (line) => {
    if (line === "ready") { surface.setEnabled(true); return; }
    for (const h of line.split(" ")) {
        const b = parseInt(h, 16);
        if (isNaN(b) || b >= 0xF8) continue;
        if (b === 0xF0) sysex = true;
        if (sysex) { surface.feedMidi([b]); if (b === 0xF7) sysex = false; continue; }
        if (b >= 0x80) msg = [b]; else msg.push(b);
        if (msg.length === 3) { surface.feedMidi(msg); msg = [msg[0]]; }
    }
});
let synced = false;
const timer = setInterval(() => {
    const t0 = performance.now();
    surface.tick();
    const ms = performance.now() - t0;
    ticks++; spent += ms; if (ticks > 60) worst = Math.max(worst, ms);
    if (surface.synced && surface.present && !synced) { synced = true; console.log(stamp(), "screen fully sent after " + packets + " packets"); }
}, 16);
function stop() {
    clearInterval(timer);
    surface.setEnabled(false);
    console.log("present " + wasPresent() + ", SysEx " + surface.sysexOk + ", " + packets + " packets, tick " +
                (spent / Math.max(1, ticks)).toFixed(3) + " ms mean / " + worst.toFixed(2) + " ms worst");
    midi.stdin.end();
    midi.on("exit", () => process.exit(0));
}
let seen = false;
setInterval(() => { if (surface.present) seen = true; }, 100).unref();
const wasPresent = () => seen;
process.on("SIGINT", stop); process.on("SIGTERM", stop);
setTimeout(stop, (Number(secs) || 600) * 1000);
