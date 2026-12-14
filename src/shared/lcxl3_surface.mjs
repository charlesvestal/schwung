/*
 * lcxl3_surface.mjs -- a Novation Launch Control XL 3 as Schwung's external
 * control surface.
 *
 *   encoders   three rows of eight = three of the module's pages, each the
 *              page Move shows on its own eight knobs
 *   Page       the previous / next three pages
 *   Track      the previous / next slot
 *   top row    the slot's modules in chain order (Shift: the 9th on)
 *   bottom row mute slots 1-4, solo slots 1-4
 *   faders     1-4 slot volume | 5, 6 the slot's Send A / B (Shift: Return A /
 *              B) | 7 the slot's pan | 8 the master filter
 *   Shift+turn shows a parameter without changing it
 *
 * What it drives -- focus, pages, knob feel, presence, Mixer -- is every
 * surface's (surface_core.mjs, e16_mixer.mjs). Its LAYOUT is its own: the
 * shared Map / Knobs / Custom layouts are sixteen push encoders in a 4x4, and
 * this is 24 that do not push, plus faders and buttons.
 *
 * What the device forces:
 *   - ONE SMALL SCREEN. It raises a control's reading itself when that control
 *     moves, from text it already holds, so every control's title / name /
 *     value is sent AHEAD and only differences go out after that. At rest it
 *     shows one row's eight names: the row last touched.
 *   - FADERS ARE NOT MOTORISED, so each one is dead until it reaches the value
 *     it is about to drive (pickup), and says which way to go.
 *   - THE USER'S CUSTOM MODES ARE THE USER'S: while one is selected nothing is
 *     written and nothing is read.
 *   - WHICH CABLE the DAW port arrives on was 2 on the one device tried, but
 *     nothing promises it, so seeking tries 2 and 3 and keeps the one that
 *     answers.
 *
 * Pure: every host call is injected, so tests/host drives the whole path.
 */
import * as lc from "./lcxl3_protocol.mjs";
import { createSysexAssembler, createPresence, createFocus, createBinding, createKnobFeel } from "./surface_core.mjs";
import { abbrev4, applyTurn, moduleRgb, RING_MAX, ringAmount } from "./e16_view.mjs";
import { setOrdinal, shapeSignature } from "./e16_map.mjs";
import { createMixer } from "./e16_mixer.mjs";
import { isChoice, moduleNameFor, panLabel, controlsText } from "./layout_common.mjs";
import { displayValue } from "./param_pages/render_page_movy.mjs";
import { ENUM_DELTA_DIV } from "./knob_engine.mjs";

export const PROBE_MS = 1000;
export const KEEPALIVE_MS = 2000;
export const LOSS_MS = 5000;
/* No identity reply this long after connecting: SysEx does not get through. */
export const SYSEX_WAIT_MS = 3000;
/* USB-MIDI packets per tick: the outbound carry drains ~3 per SPI frame, ~17
 * a tick, and a queue built past that is latency under the hand. */
export const PACKETS_PER_TICK = 16;
/* With nothing owed, one message is repeated this often: a damaged or lost
 * one heals, and nothing on this port reports a loss. */
export const RESTATE_MS = 250;
/* How often values are compared with what was last sent, for changes made
 * elsewhere. Only what differs is redrawn: building all 24 readings is far too
 * dear to repeat on Move (QuickJS), so a full redraw happens on a change of
 * module, page or shape, and even then one part a tick (see JOBS). */
export const POLL_MS = 100;
export const MIXER_REFRESH_MS = 125;
/* A fader that has rested this long re-reads the value it drives before it
 * moves it: the Mixer's own round of re-reads takes ~3.4 s, and a level changed
 * elsewhere inside that time was overwritten with the fader's position. */
export const FADER_REST_MS = 300;
/* The controller re-reads only ITS page, so at rest it visits each row. */
export const ROW_VISIT_MS = 500;
/* A Shift whose release was lost would leave every knob dead. */
export const SHIFT_MAX_MS = 10000;

/*
 * KNOB FEEL. NOT MEASURED: how many ticks one rotation sends is unknown, so
 * this is a starting point with a file override (lcxl3_knob_scale). The device
 * accelerates (one message carries several ticks on a fast turn, measured), and
 * the knob engine accelerates again, so big messages are compressed.
 */
export const DEFAULT_PULSES_PER_DETENT = 0.5;
export const CHOICE_PULSES = 6;
export const pulseCurve = (n) => (Math.abs(n) <= 1 ? n : Math.sign(n) * (1 + Math.log2(Math.abs(n)) * 0.5));

/* ---- fitting text (measured on the device: 15 ordinary characters, 13 W) ---- */
export const LINE_COST = 15;
/* The longest title tried, not the limit, which was not reached. */
export const TITLE_COST = 17;
const costOf = (ch) => ("WM@".includes(ch) ? 15 / 13 : 1);
export const textCost = (s) => { let n = 0; for (const ch of s) n += costOf(ch); return n; };
const fits = (s, max) => textCost(s) <= max + 1e-6;
function cut(s, max) { while (s.length && !fits(s, max)) s = s.slice(0, -1); return s; }

/* Trimmed from the MIDDLE: "Osc 1 Filter Env" and "Osc 2 Filter Env" differ at
 * one end and "Filter Attack" / "Filter Decay" at the other. */
export function fitName(name, max) {
    const s = lc.ascii(name).trim(), w = max || LINE_COST;
    if (fits(s, w)) return s;
    for (let keep = s.length - 1; keep > 2; keep--) {
        const head = Math.ceil(keep / 2);
        const out = s.slice(0, head).trimEnd() + ".." + s.slice(s.length - (keep - head)).trimStart();
        if (fits(out, w)) return out;
    }
    return cut(s, w);
}

/* "S1 OB-Xd: Filter". The module gives way first: the page is what changes. */
export function fitTitle(slot, module, page) {
    const pre = "S" + (slot + 1) + " ", pg = lc.ascii(page).trim();
    let mod = lc.ascii(module).trim();
    const join = () => pre + mod + (pg ? (mod ? ": " : "") + pg : "");
    while (mod.length > 4 && !fits(join(), TITLE_COST)) mod = mod.slice(0, -1).trimEnd();
    return cut(join(), TITLE_COST);
}

/* An amount from zero gets a bar; a choice, a unit or a bipolar value is
 * clearer as words. */
export function valueText(cell, meta) {
    const v = lc.ascii(displayValue(cell.value, meta || cell.meta || {}));
    if (isChoice(cell.meta) || cell.bipolar || !/^\d+(\.\d+)?%?$/.test(v)) return fitName(v);
    const n = Math.round(ringAmount(cell) / RING_MAX * 8);
    const bar = lc.BOX_FULL.repeat(n) + lc.BOX_EMPTY.repeat(8 - n) + " " + v;
    return fits(bar, LINE_COST) ? bar : fitName(v);
}

/* ---- colours (0-127) ---- */
export const ROW_RGB = [{ r: 127, g: 50, b: 0 }, { r: 0, g: 80, b: 127 }, { r: 90, g: 0, b: 127 }];
const OFF = { r: 0, g: 0, b: 0 }, WHITE = { r: 60, g: 60, b: 60 };
const MUTE_ON = { r: 110, g: 0, b: 0 }, MUTE_OFF = { r: 10, g: 0, b: 0 };
const SOLO_ON = { r: 110, g: 70, b: 0 }, SOLO_OFF = { r: 10, g: 6, b: 0 };
const dim = (c) => ({ r: Math.round(c.r / 6), g: Math.round(c.g / 6), b: Math.round(c.b / 6) });

/* ------------------------------------------------------------------------ */

/*
 * THE WRITER: what the device should hold, what it was last told, and the
 * messages that close the gap. `shown` is a belief; forget() drops it for a
 * device that may hold anything (just connected, or back from a custom mode).
 * A target's `show` goes out only once all its text has.
 */
function createWriter() {
    const want = new Map();       /* key -> { sig, bytes, target } */
    const shown = new Map();
    const dirty = new Set();
    const shows = new Set();
    let restateAt = 0;

    function set(key, target, sig, make) {
        const cur = want.get(key);
        if (cur && cur.sig === sig) return false;
        want.set(key, { sig, bytes: make(), target });
        if (shown.get(key) === sig) dirty.delete(key); else dirty.add(key);
        return true;
    }
    const pendingOf = (target) => { for (const k of dirty) if (want.get(k).target === target) return k; return null; };

    return {
        config: (t, c) => set("c" + t, t, "" + c, () => lc.configMsg(t, c)),
        text: (t, f, s) => set("t" + t + ":" + f, t, s, () => lc.textMsg(t, f, s)),
        led: (cc, c) => set("l" + cc, "led", c.r + "," + c.g + "," + c.b, () => lc.rgbMsg(cc, c)),
        raw: (key, bytes) => set("r" + key, "raw", bytes.join(), () => bytes),
        show(t) { shows.add(t); },
        /* Say one setting again although we believe it arrived. */
        resend(key) { if (want.has("r" + key)) { shown.delete("r" + key); dirty.add("r" + key); } },
        forget() { shown.clear(); dirty.clear(); for (const k of want.keys()) dirty.add(k); },
        get synced() { return dirty.size === 0 && shows.size === 0; },

        /* The next message: settings first, then the target under the hand,
         * then the order things were asked for. `sent` confirms it. */
        next(hot) {
            let k = pendingOf("raw");
            if (k === null && hot !== null) k = pendingOf(hot);
            if (k === null) for (const t of shows) {
                if (pendingOf(t) === null) return { bytes: lc.configMsg(t, lc.DISPLAY_SHOW), sent() { shows.delete(t); } };
            }
            if (k === null) k = dirty.values().next().value;
            if (k === undefined) return null;
            const w = want.get(k);
            return { bytes: w.bytes, sent() { shown.set(k, w.sig); dirty.delete(k); } };
        },
        /* One text, LED or setting again. Never a display config or a show:
         * those could raise a display nobody asked for. */
        restate() {
            const keys = [...want.keys()].filter((k) => k[0] !== "c" && want.get(k).target !== lc.TARGET_OVERLAY);
            if (!keys.length) return null;
            restateAt = (restateAt + 1) % keys.length;
            return want.get(keys[restateAt]).bytes;
        },
    };
}

/* ------------------------------------------------------------------------ */

export function createLcxl3Surface(io) {
    const o = io || {};
    const now = o.now || (() => Date.now());
    /* (packets, cable) -> false when refused: retry. */
    const send = o.send || (() => false);
    const cablesOf = o.cablesOf || (() => [2, 3]);
    const chainOf = o.chainOf || (() => ({ slots: [] }));
    const log = o.log || (() => {});

    const focus = createFocus({ chainOf, followFocusOf: o.followFocusOf, onChange: () => redraw() });
    const binding = createBinding({ makeController: o.makeController || null, focus,
                                    moduleOf: () => moduleNameFor(chainOf(), focus.slot, focus.component) });
    const feel = createKnobFeel({ encoders: lc.ENC_COUNT, pulseCurve,
                                  pulsesPerDetentOf: o.pulsesPerDetentOf || (() => DEFAULT_PULSES_PER_DETENT) });
    const mixer = o.mixer ? createMixer(o.mixer) : null;
    const writer = createWriter();

    const jobs = new Set();       /* parts of the screen owed a redraw */
    const views = [null, null, null];   /* what each row was last drawn from */
    let shape = "", mixSig = "";  /* ...and the module, and the Mixer */
    let polledAt = -Infinity;
    let mode = null;              /* the device's report; null until it answers */
    let wasActive = false;
    let cableAt = 0;              /* index into cablesOf() */
    let sysex = null;             /* null = waiting, then true / false */
    let connectedAt = 0;
    let row = 0;                  /* the row the idle screen names */
    let hot = null;               /* display target under the hand */
    let turnedAt = -Infinity, visitedAt = -Infinity, restatedAt = -Infinity, mixedAt = -Infinity;
    let mixerLoaded = false;
    let shiftAt = null;           /* when Shift was last heard of while down */

    const cable = () => { const c = cablesOf(); return c[cableAt % c.length]; };
    const presence = createPresence({
        probeMs: PROBE_MS, keepaliveMs: KEEPALIVE_MS, lossMs: LOSS_MS,
        /* Seeking, the device is put INTO the DAW page: entering DAW mode alone
         * can come back on a custom mode (measured). Once present it is only
         * asked, so a custom mode the user picks is left alone. */
        probeMsg: () => (presence.present ? [lc.modeQueryMsg()]
                                          : [lc.enterMsg(), lc.modeMsg(lc.MODE_CONTROL), lc.modeQueryMsg()]),
        isReply: () => true,
        exitMsg: () => [lc.exitMsg()],
        packetize: (msgs) => [].concat(...msgs.map(lc.packetize)),
    });
    const heard = (t) => presence.onSysex([], t);
    const active = () => presence.enabled && presence.present && lc.isDawMode(mode);

    /* ---- pages: three at a time, so a page always lands on the same row ---- */
    const pageCount = () => binding.knobPages().length;
    const bank = () => focus.pageIndex - focus.pageIndex % lc.ROWS;
    const lastBank = () => Math.max(0, pageCount() - 1 - (pageCount() - 1) % lc.ROWS);
    const rowView = (r) => binding.pageView(bank() + r);
    /* The chain holds module IDS ("obxd"); the title has room for the name. */
    const nameOf = o.moduleNameOf || ((id) => id);
    const moduleName = () => { const id = moduleNameFor(chainOf(), focus.slot, focus.component); return id ? nameOf(id) : ""; };

    /* ---- what the device should show ---- */

    function encoder(r, c, view, title) {
        const cell = view.cells[c], t = lc.ENC_CC + r * lc.ENC_PER_ROW + c;
        writer.config(t, cell ? lc.DISPLAY_READING : lc.DISPLAY_QUIET);
        if (cell) {
            writer.text(t, 2, valueText(cell, binding.metaOf(cell.key)));
            writer.text(t, 1, fitName((cell.meta && cell.meta.label) || cell.label || cell.key));
            writer.text(t, 0, title);
        }
        writer.led(t, !cell ? OFF : cell.readOnly ? dim(ROW_RGB[r]) : ROW_RGB[r]);
    }

    function idle() {
        const t = lc.TARGET_IDLE;
        const empty = focus.components().length === 0;
        const state = empty ? "ok" : binding.controls();
        let view = state === "ok" && !empty ? rowView(row) : null;
        if (view && row > 0 && !view.headers[0]) { row = 0; view = rowView(0); }
        const header = view && view.headers[0];
        const title = empty ? fitTitle(focus.slot, "", "Empty")
                    : fitTitle(focus.slot, moduleName(), state === "ok" ? (header ? header.name : "") : controlsText(state));
        let changed = writer.config(t, lc.DISPLAY_NAMES);
        changed = writer.text(t, 0, title) || changed;
        for (let c = 0; c < lc.ENC_PER_ROW; c++) {
            const cell = view && view.cells[c];
            changed = writer.text(t, c + 1, cell ? abbrev4(cell.label) : "") || changed;
        }
        if (changed) writer.show(t);
    }

    function buttons() {
        const comps = focus.components(), chain = chainOf(), from = shiftAt !== null ? 8 : 0;
        for (let i = 0; i < 8; i++) {
            const c = comps[from + i];
            const rgb = c ? moduleRgb(setOrdinal(chain, focus.slot, c.component)) : OFF;
            writer.led(lc.BTN_TOP_CC + i, c && c.component !== focus.component ? dim(rgb) : rgb);
        }
        for (let s = 0; s < 4; s++) {
            const tr = mixer ? mixer.tracks[s] : null;
            writer.led(lc.BTN_BOTTOM_CC + s, !tr ? OFF : tr.muted ? MUTE_ON : MUTE_OFF);
            writer.led(lc.BTN_BOTTOM_CC + 4 + s, !tr ? OFF : tr.soloed ? SOLO_ON : SOLO_OFF);
        }
        writer.led(lc.CC_PAGE_UP, bank() > 0 ? WHITE : OFF);
        writer.led(lc.CC_PAGE_DOWN, bank() < lastBank() ? WHITE : OFF);
        writer.led(lc.CC_TRACK_LEFT, !focus.follow && focus.slot > 0 ? WHITE : OFF);
        writer.led(lc.CC_TRACK_RIGHT, !focus.follow && focus.slot < 3 ? WHITE : OFF);
    }

    const titleOf = (v) => fitTitle(focus.slot, moduleName(), v.headers[0] ? v.headers[0].name : "");

    function drawRow(r) {
        const v = focus.components().length ? rowView(r) : { cells: [], headers: [] };
        const title = titleOf(v);
        views[r] = v;
        for (let c = 0; c < lc.ENC_PER_ROW; c++) encoder(r, c, v, title);
    }

    /* JOBS: one a tick, so a redraw never holds a frame of Move's screen. */
    const JOBS = {
        idle,
        row0: () => drawRow(0), row1: () => drawRow(1), row2: () => drawRow(2),
        buttons,
        faders: () => { for (let i = 0; i < lc.FADERS; i++) faderText(i); },
    };
    function redraw(...which) { for (const j of which.length ? which : Object.keys(JOBS)) jobs.add(j); }

    /* What changed that no hand here caused: the chain, the plan (a visible_if
     * page, a contract that arrived), a value, the Mixer. */
    function poll() {
        const ctl = binding.controller;
        const n = pageCount();
        /* A page that stopped existing must not strand the knobs. */
        if (n && focus.pageIndex > lastBank()) focus.setPage(lastBank());
        const sig = shapeSignature(chainOf()) + "|" + moduleName() + "|" + binding.controls() + "|" +
            (ctl && ctl.pages ? ctl.pages.map((p) => p.name + (p.keys || []).join()).join(";") : "");
        if (sig !== shape) { shape = sig; redraw(); return; }
        for (let r = 0; r < lc.ROWS; r++) {
            const v = views[r];
            if (!v || jobs.has("row" + r)) continue;
            for (let c = 0; c < lc.ENC_PER_ROW; c++) {
                const cell = v.cells[c];
                if (!cell) continue;
                const val = binding.valueOf(cell.key);
                if (val !== cell.value) { cell.value = val; encoder(r, c, v, titleOf(v)); }
            }
        }
        if (!mixer) return;
        const m = JSON.stringify([mixer.tracks, mixer.returns, mixer.filter]);
        if (m !== mixSig) { mixSig = m; redraw("buttons", "faders"); }
    }

    function overlay(title, name, value) {
        const t = lc.TARGET_OVERLAY;
        writer.config(t, lc.DISPLAY_OVERLAY);
        writer.text(t, 0, title); writer.text(t, 1, name); writer.text(t, 2, value);
        writer.show(t);
        hot = t;
    }

    /* ---- encoders ---- */

    function turn(enc, ticks, t) {
        if (!ticks) return;
        const r = Math.floor(enc / lc.ENC_PER_ROW), c = enc % lc.ENC_PER_ROW;
        const view = rowView(r), cell = view.cells[c], ctl = binding.controller;
        if (!cell || !ctl || focus.components().length === 0) return;
        turnedAt = t;
        const title = fitTitle(focus.slot, moduleName(), view.headers[0].name);
        if (shiftAt !== null) {
            shiftAt = t;
            overlay(title, fitName((cell.meta && cell.meta.label) || cell.label), valueText(cell, binding.metaOf(cell.key)));
            return;
        }
        /* Only a real turn moves the idle screen: raising it behind a peek
         * could cover the reading just asked for. */
        if (r !== row) { row = r; redraw("idle"); }
        hot = lc.ENC_CC + enc;
        feel.begin(enc, t);
        const d = isChoice(cell.meta) ? feel.steps(enc, ticks, CHOICE_PULSES) * ENUM_DELTA_DIV : feel.detents(enc, ticks);
        if (d && applyTurn(view, ctl, c, d, t)) {
            cell.value = binding.valueOf(cell.key);
            encoder(r, c, view, title);
        }
    }

    /* ---- faders: pickup ---- */

    /* prev: where the fader physically is. written: what it last set, so a
     * value moved by anything else lets go of it. readAt: when it last moved
     * with its value known. */
    const faders = [];
    for (let i = 0; i < lc.FADERS; i++) faders.push({ id: "", live: false, prev: null, written: null, pending: null, readAt: -Infinity });

    function faderTarget(i) {
        const s = focus.slot, S = "S" + (s + 1) + " ";
        if (i < 4) return { enc: i, alt: false, name: "Slot " + (i + 1) + " Volume" };
        if (i < 6 && shiftAt !== null) return { enc: 12 + i - 4, alt: false, name: i === 4 ? "Return A" : "Return B" };
        if (i < 6) return { enc: (i - 3) * 4 + s, alt: false, name: S + (i === 4 ? "Send A" : "Send B") };
        if (i === 6) return { enc: s, alt: true, name: S + "Pan" };
        return { enc: 15, alt: false, name: "Master Filter" };
    }
    const idOf = (tg) => tg.enc + (tg.alt ? "p" : "");

    function faderText(i) {
        if (!mixer) return;
        const f = faders[i], tg = faderTarget(i), cc = lc.FADER_CC + i, at = mixer.fraction(tg.enc, tg.alt);
        const waiting = f.prev !== null && at !== null && !(f.live && f.id === idOf(tg));
        const v = tg.alt ? (at === null ? "" : panLabel(at * 2 - 1)) : mixer.cell(tg.enc).value;
        writer.config(cc, lc.DISPLAY_READING);
        writer.text(cc, 2, at === null ? "--" : i < 4 ? v + " dB" : v);
        writer.text(cc, 1, tg.name);
        writer.text(cc, 0, !waiting ? "Mixer" : f.prev < at ? "Move fader up" : "Move fader down");
    }

    function moveFader(i, value, t) {
        const f = faders[i], tg = faderTarget(i), pos = value / 127;
        if (f.id !== idOf(tg) || t - f.readAt >= FADER_REST_MS) mixer.refresh(tg.enc, tg.alt);
        const at = mixer.fraction(tg.enc, tg.alt), prev = f.prev;
        if (at !== null) f.readAt = t;      /* a failed read is asked again */
        f.prev = pos;
        hot = lc.FADER_CC + i;
        if (at !== null) {
            if (f.id !== idOf(tg)) { f.id = idOf(tg); f.live = false; }
            else if (f.live && Math.abs(at - f.written) > 0.02) f.live = false;
            if (!f.live) f.live = Math.abs(pos - at) <= 0.016 || (prev !== null && (prev - at) * (pos - at) <= 0);
            if (f.live && mixer.setFraction(tg.enc, pos, tg.alt)) f.written = mixer.fraction(tg.enc, tg.alt);
        }
        faderText(i);
    }

    /* ---- buttons ---- */

    function button(cc, t) {
        const comps = focus.components();
        if (cc === lc.CC_PAGE_UP || cc === lc.CC_PAGE_DOWN) {
            const to = Math.max(0, Math.min(lastBank(), bank() + (cc === lc.CC_PAGE_UP ? -lc.ROWS : lc.ROWS)));
            if (pageCount() && focus.setPage(to)) row = 0;
        } else if (cc === lc.CC_TRACK_LEFT || cc === lc.CC_TRACK_RIGHT) {
            const s = Math.max(0, Math.min(3, focus.slot + (cc === lc.CC_TRACK_LEFT ? -1 : 1)));
            if (!focus.follow && s !== focus.slot) { focus.enterSlot(s); row = 0; }
        } else if (cc >= lc.BTN_TOP_CC && cc < lc.BTN_TOP_CC + 8) {
            const c = comps[cc - lc.BTN_TOP_CC + (shiftAt !== null ? 8 : 0)];
            if (c && !focus.follow && focus.set(focus.slot, c.component)) row = 0;
        } else if (mixer && cc >= lc.BTN_BOTTOM_CC && cc < lc.BTN_BOTTOM_CC + 8) {
            const i = cc - lc.BTN_BOTTOM_CC, s = i % 4, solo = i >= 4;
            mixer.push(s, solo);
            /* Solos add up: slot:soloed leaves the other slots' alone. */
            const tr = mixer.tracks[s];
            overlay("Mixer", "Slot " + (s + 1), solo ? (tr.soloed ? "Solo on" : "Solo off") : tr.muted ? "Muted" : "Unmuted");
            redraw("buttons");
        }
    }

    /* ---- input ---- */

    const asm = createSysexAssembler({
        onMessage: (body) => {
            if (!presence.enabled || !lc.isIdentityReply(body)) return;
            if (sysex !== true) log("lcxl3: SysEx works on cable " + cable() + ": names and values will show");
            sysex = true;
        },
    });

    function onMode(m, t) {
        heard(t);
        if (m !== mode) log("lcxl3: mode " + m + (lc.isDawMode(m) ? "" : " (the user's own: left alone)"));
        mode = m;
    }

    function feedMidi(data) {
        asm.feed(data);
        if (!presence.enabled) return null;
        const ev = lc.decode(data);
        if (!ev) return null;
        const t = now();
        if (ev.type === "mode") { onMode(ev.mode, t); return ev; }
        if (!presence.present) return null;
        heard(t);
        if (!active()) return null;
        if (ev.type === "turn") turn(ev.enc, ev.ticks, t);
        /* An encoder in absolute mode: the "relative" setting was lost. */
        else if (ev.type === "absolute") writer.resend("rel" + Math.floor(ev.enc / lc.ENC_PER_ROW));
        /* Applied on the tick: a fast fader sends more values than the param
         * channel can take, and only the last one matters. */
        else if (ev.type === "fader") faders[ev.fader].pending = ev.value;
        else if (ev.type === "shift") { shiftAt = ev.down ? t : null; redraw("buttons", "faders"); }
        else if (ev.type === "button" && ev.down) button(ev.cc, t);
        return ev;
    }

    /* ---- the wire ---- */

    function drain(t) {
        let room = PACKETS_PER_TICK;
        let m, sentAny = false;
        while ((m = writer.next(hot))) {
            const pk = lc.packetize(m.bytes);
            if (pk.length / 4 > room) return;
            if (send(pk, cable()) === false) return;      /* refused: the same one next tick */
            m.sent();
            room -= pk.length / 4;
            sentAny = true;
        }
        if (sentAny || t - restatedAt < RESTATE_MS) return;
        restatedAt = t;
        const again = writer.restate();
        if (again) send(lc.packetize(again), cable());
    }

    function connected(t) {
        for (let r = 0; r < lc.ROWS; r++) writer.raw("rel" + r, lc.relativeMsg(r));
        writer.raw("pickup", lc.pickupOffMsg());
        writer.raw("touch", lc.touchOffMsg());
        writer.raw("identity", lc.identityMsg());
        writer.forget();
        shiftAt = null;
        hot = null;
        for (const f of faders) { f.live = false; f.prev = null; f.pending = null; }
        sysex = null;
        connectedAt = t;
        redraw();
    }

    function tick() {
        const t = now();
        const wasPresent = presence.present;
        presence.tick(t, (packets) => {
            /* Seeking: a different cable each time, so the reply names its own. */
            if (presence.enabled && !presence.present && !wasPresent) cableAt++;
            return send(packets, cable());
        });
        if (wasPresent && !presence.present) { mode = null; log("lcxl3: gone"); }
        const on = active();
        if (on !== wasActive) {
            wasActive = on;
            if (on) { log("lcxl3: connected on cable " + cable()); connected(t); }
        }
        if (!on) return;

        if (sysex === null && t - connectedAt >= SYSEX_WAIT_MS) {
            sysex = false;
            log("lcxl3: NO SysEx reply on cable " + cable() + ": controls work, but names, values and colours will not show");
        }
        if (shiftAt !== null && t - shiftAt >= SHIFT_MAX_MS) { shiftAt = null; redraw("buttons", "faders"); }
        if (focus.poll()) row = 0;
        binding.sync(lc.ROWS);
        const ctl = binding.controller;
        if (ctl && t - turnedAt >= ROW_VISIT_MS && t - visitedAt >= ROW_VISIT_MS && pageCount() > 1) {
            visitedAt = t;
            const shown = Math.min(lc.ROWS, pageCount() - bank());
            let at = 0;
            for (let r = 0; r < shown; r++) if (binding.controllerPageOf(bank() + r) === ctl.pageIndex) at = r;
            if (shown > 1) ctl.goToPage(binding.controllerPageOf(bank() + (at + 1) % shown), { remember: false });
        }
        binding.tick();
        if (mixer) {
            if (!mixerLoaded) { mixer.load(); mixerLoaded = true; }
            else if (t - mixedAt >= MIXER_REFRESH_MS) { mixedAt = t; mixer.refreshNext(); }
            faders.forEach((f, i) => { if (f.pending !== null) { const v = f.pending; f.pending = null; moveFader(i, v, t); } });
        }
        if (t - polledAt >= POLL_MS) { polledAt = t; poll(); }
        for (const j of jobs) { jobs.delete(j); JOBS[j](); break; }
        drain(t);
    }

    return {
        setEnabled(on) {
            presence.setEnabled(!!on, now(), (packets) => send(packets, cable()));
            if (!on) { mode = null; wasActive = false; mixerLoaded = false; }
        },
        setFollow(on) { if (focus.setFollow(!!on)) row = 0; },
        noteParamWrite(s, key, value) {
            if (!active()) return;
            /* Into the controller's cache; the next poll() redraws it. */
            for (const v of views) if (v) binding.noteWrite(s, key, value, v);
        },
        /* The Custom layout's document: this surface has no Custom layout. */
        reloadControls() {},
        feedMidi,
        tick,
        get enabled() { return presence.enabled; },
        get present() { return active(); },
        get sysexOk() { return sysex; },
        get cable() { return cable(); },
        get slot() { return focus.slot; },
        get component() { return focus.component; },
        get pageIndex() { return focus.pageIndex; },
        get synced() { return writer.synced && jobs.size === 0; },
        get mixer() { return mixer; },
    };
}
