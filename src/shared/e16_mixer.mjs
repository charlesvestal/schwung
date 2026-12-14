/*
 * e16_mixer.mjs -- the E16's MIXER view: four tracks, four rows.
 *
 *            Track 1   Track 2   Track 3   Track 4
 *   row 1    level     level     level     level      push: mute   shift+push: solo
 *   row 2    send A    send A    send A    send A     push: 0 <-> back   shift+push: 100%
 *   row 3    send B    send B    send B    send B     push: 0 <-> back   shift+push: 100%
 *   row 4    return A  return B  capture   filter
 *
 * ONE PUSH RULE ACROSS THE ROWS: a push takes the control to its "off" and a
 * second push brings the setting back (level -> mute, send / return -> 0),
 * so a quick kill never loses the mix. SWITCHED OFF IS A STATE, like MUTE,
 * not a value: the cell is inverted and still shows the level, a turn while
 * off sets the level it comes back at (dial a send to 100% silently, then
 * push it in), and Move sees 0 until it is switched on. The FILTER is the
 * exception: a sweep, not a switch -- a push resets it to centre. Shift+push is the row's
 * hard set (solo; a send or return to 100%). Row 4's third knob saves the
 * Skipback buffer on a push; the fourth is the master filter
 * (master_filter.h): turn left low-pass, right high-pass; a push resets it
 * to centre (off), ready for the next sweep.
 *
 * The LEVEL is the slot volume, the same value Move's own track volume
 * drives (shadow_dbus.c writes it on a track-volume announcement), so the
 * E16 and Move's Track+Volume gesture move one number.
 *
 * Pure and injected like the rest of the E16 code: every read and write goes
 * through `io`, so tests drive it with a fake. Reads are an IPC round trip
 * each (~2.8 ms), so the model is read ONCE on entry and then kept by our own
 * writes, with one value re-read per `refreshNext()` to notice changes made
 * elsewhere (Move's track volume, the Slot Settings page).
 */

import { RING_MAX, ENCODERS, WIDTH, HEADER_BAR_H } from "./e16_view.mjs";

export const TRACKS = 4;
export const SEND_MAX = 127;              /* buses:main_send<N> and send<N>:return */
export const VOLUME_MAX = 2;              /* slot:volume is linear 0..2 (+6 dB) */
export const LEVEL_DB_STEP = 0.5;         /* per detent */
export const LEVEL_DB_FLOOR = -60;        /* below this, the level is -inf (0) */
export const SEND_STEP = 2;               /* per detent, of 127 */
export const FILTER_STEP = 0.02;          /* per detent, of -1..1 */
export const PAN_STEP = 0.02;             /* per detent, of -1..1 */
export const FILTER_DEADBAND = 0.02;      /* must match master_filter.h */

/*
 * THE TRAVEL OF EACH CONTROL, for the knob engine that drives the Mixer
 * (surface_core createKnobFeel): the whole range in the Mixer's own units, and
 * the size of one of its ticks. Row 1 is the level (alt: pan), rows 2-3 the
 * sends, row 4 the returns, capture (no travel) and the filter.
 */
const LEVEL_RANGE = { span: 20 * Math.log10(VOLUME_MAX) - LEVEL_DB_FLOOR, tick: LEVEL_DB_STEP };
const SEND_RANGE = { span: SEND_MAX, tick: SEND_STEP };
const PAN_RANGE = { span: 2, tick: PAN_STEP };
const FILTER_RANGE = { span: 2, tick: FILTER_STEP };

export function mixerRange(enc, alt) {
    const row = Math.floor(enc / 4), col = enc % 4;
    if (row === 0) return alt ? PAN_RANGE : LEVEL_RANGE;
    if (row === 1 || row === 2) return SEND_RANGE;
    if (col < 2) return SEND_RANGE;
    return col === 3 ? FILTER_RANGE : null;
}

/* One colour per ROW, so the four functions read apart at a glance. Green is
 * the slots' elsewhere; none of these are green. */
export const MIXER_ROW_RGB = [
    { r: 80, g: 80, b: 80 },    /* level   -- white  */
    { r: 100, g: 30, b: 0 },    /* send A  -- orange */
    { r: 0, g: 34, b: 100 },    /* send B  -- blue   */
    { r: 90, g: 0, b: 70 },     /* returns / master -- magenta */
];

/* A switched-off send, return or filter: GREY, at the level it keeps. */
export const MIXER_OFF_RGB = { r: 24, g: 24, b: 24 };

const rowOf = (enc) => Math.floor(enc / TRACKS);
const colOf = (enc) => enc % TRACKS;

function volToDb(v) { return v > 0 ? 20 * Math.log10(v) : -Infinity; }
function dbToVol(db) { return db <= LEVEL_DB_FLOOR ? 0 : Math.min(VOLUME_MAX, Math.pow(10, db / 20)); }

export function createMixer(io) {
    const o = io || {};
    const getSlot = o.getSlot || (() => null);
    const setSlot = o.setSlot || (() => false);
    const getGlobal = o.getGlobal || (() => null);
    const setGlobal = o.setGlobal || (() => false);
    const skipback = o.skipback || (() => false);
    const nameOf = o.nameOf || ((s) => "Track " + (s + 1));

    /* null = not read (or the read failed): drawn as blank, never as zero --
     * a failed read must not become a picture (CLAUDE.md, the tri-state). */
    const tracks = [];
    for (let s = 0; s < TRACKS; s++) tracks.push({ vol: null, muted: null, soloed: null, pan: null, send: [null, null] });
    const returns = [null, null];
    let filter = null;
    /* What a push-to-off remembers, so the second push restores it. */
    const sendMem = [[null, null], [null, null], [null, null], [null, null]];
    const returnMem = [null, null];

    const num = (raw) => {
        if (raw === null || raw === undefined || raw === "") return null;
        const n = parseFloat(raw);
        return isFinite(n) ? n : null;
    };

    /* The reads, as a list, so load() and refreshNext() share one order. */
    const READS = [];
    /* Where each track's level, sends and pan sit in its own run of reads. */
    const READ_VOL = 0, READ_SEND = 3, READ_PAN = 5, READS_PER_TRACK = 6;
    for (let s = 0; s < TRACKS; s++) {
        READS.push(() => { tracks[s].vol = num(getSlot(s, "slot:volume")); });
        READS.push(() => { const v = num(getSlot(s, "slot:muted")); tracks[s].muted = v === null ? null : v > 0; });
        READS.push(() => { const v = num(getSlot(s, "slot:soloed")); tracks[s].soloed = v === null ? null : v > 0; });
        /* A send switched off here but found above 0 was turned on
         * elsewhere (Move, Slot Settings): it is on again. */
        READS.push(() => { tracks[s].send[0] = num(getSlot(s, "buses:main_send1")); if (tracks[s].send[0] > 0) sendMem[s][0] = null; });
        READS.push(() => { tracks[s].send[1] = num(getSlot(s, "buses:main_send2")); if (tracks[s].send[1] > 0) sendMem[s][1] = null; });
        READS.push(() => { tracks[s].pan = num(getSlot(s, "slot:pan")); });
    }
    READS.push(() => { returns[0] = num(getGlobal("send1:return")); if (returns[0] > 0) returnMem[0] = null; });
    READS.push(() => { returns[1] = num(getGlobal("send2:return")); if (returns[1] > 0) returnMem[1] = null; });
    READS.push(() => { filter = num(getGlobal("master_fx:filter")); });
    let readAt = 0;

    const clampSend = (v) => Math.max(0, Math.min(SEND_MAX, Math.round(v)));

    function writeSend(s, i, v) {
        v = clampSend(v);
        if (setSlot(s, "buses:main_send" + (i + 1), String(v)) !== false) tracks[s].send[i] = v;
    }
    function writeFilter(v) {
        v = Math.max(-1, Math.min(1, Math.round(v * 1000) / 1000));
        if (setGlobal("master_fx:filter", v.toFixed(3)) !== false) filter = v;
    }
    function writeReturn(i, v) {
        v = clampSend(v);
        if (setGlobal("send" + (i + 1) + ":return", String(v)) !== false) returns[i] = v;
    }

    const mixer = {
        /** Read everything once -- on entering the view. */
        load() { for (const r of READS) r(); readAt = 0; },
        /** Re-read ONE value, round robin (changes made elsewhere). */
        refreshNext() { READS[readAt](); readAt = (readAt + 1) % READS.length; },
        /** Re-read ONE control now: refreshNext takes seconds to come round. */
        refresh(enc, shift) {
            const row = rowOf(enc), s = colOf(enc), returnsAt = TRACKS * READS_PER_TRACK;
            if (row === 0) READS[s * READS_PER_TRACK + (shift ? READ_PAN : READ_VOL)]();
            else if (row === 1 || row === 2) READS[s * READS_PER_TRACK + READ_SEND + row - 1]();
            else if (s < 2) READS[returnsAt + s]();
            else if (s === 3) READS[returnsAt + 2]();
        },

        /* A track's pan back to the centre (the knobs layout's PAN push). */
        centrePan(s) {
            if (setSlot(s, "slot:pan", "0.00") === false) return false;
            tracks[s].pan = 0;
            return true;
        },

        /** A turn. `shift` is Shift held: pan, on the level row. Returns true
         *  when something changed. */
        turn(enc, ticks, shift) {
            const row = rowOf(enc), s = colOf(enc);
            if (!ticks) return false;
            if (row === 0) {
                const t = tracks[s];
                if (shift) {
                    /* PAN: Shift+turn the level knob. */
                    if (t.pan === null) return false;
                    const next = Math.max(-1, Math.min(1, Math.round((t.pan + ticks * PAN_STEP) * 100) / 100));
                    if (next === t.pan) return false;
                    if (setSlot(s, "slot:pan", next.toFixed(2)) !== false) t.pan = next;
                    return true;
                }
                if (t.vol === null) return false;
                const db = volToDb(t.vol);
                const from = isFinite(db) ? db : LEVEL_DB_FLOOR;
                const next = dbToVol(from + ticks * LEVEL_DB_STEP);
                if (next === t.vol) return false;
                if (setSlot(s, "slot:volume", next.toFixed(4)) !== false) t.vol = next;
                return true;
            }
            if (row === 1 || row === 2) {
                const i = row - 1, cur = tracks[s].send[i];
                /* SWITCHED OFF: the turn sets the value it comes back at, and
                 * has no effect until a push switches it on. */
                if (sendMem[s][i] !== null) { sendMem[s][i] = clampSend(sendMem[s][i] + ticks * SEND_STEP); return true; }
                if (cur === null) return false;
                writeSend(s, i, cur + ticks * SEND_STEP);
                return true;
            }
            if (s < 2) {                                  /* row 4: returns */
                if (returnMem[s] !== null) { returnMem[s] = clampSend(returnMem[s] + ticks * SEND_STEP); return true; }
                if (returns[s] === null) return false;
                writeReturn(s, returns[s] + ticks * SEND_STEP);
                return true;
            }
            if (s === 3) {                                /* the master filter */
                if (filter === null) return false;
                writeFilter(filter + ticks * FILTER_STEP);
                return true;
            }
            return false;                                 /* capture: push only */
        },

        /** A push. Returns true when something changed. */
        push(enc, shift) {
            const row = rowOf(enc), s = colOf(enc);
            if (row === 0) {
                const t = tracks[s];
                if (shift) {
                    const on = !t.soloed;
                    if (setSlot(s, "slot:soloed", on ? "1" : "0") !== false) t.soloed = on;
                } else {
                    const on = !t.muted;
                    if (setSlot(s, "slot:muted", on ? "1" : "0") !== false) t.muted = on;
                }
                return true;
            }
            if (row === 1 || row === 2) {
                const i = row - 1, cur = tracks[s].send[i];
                if (shift) { sendMem[s][i] = null; writeSend(s, i, SEND_MAX); return true; }
                if (sendMem[s][i] !== null) {                /* off -> on, at its value */
                    const v = sendMem[s][i]; sendMem[s][i] = null; writeSend(s, i, v); return true;
                }
                if (cur === null) return false;
                sendMem[s][i] = cur; writeSend(s, i, 0);      /* on -> off, keeping it */
                return true;
            }
            if (s < 2) {
                const cur = returns[s];
                if (shift) { returnMem[s] = null; writeReturn(s, SEND_MAX); return true; }
                if (returnMem[s] !== null) {
                    const v = returnMem[s]; returnMem[s] = null; writeReturn(s, v); return true;
                }
                if (cur === null) return false;
                returnMem[s] = cur; writeReturn(s, 0);
                return true;
            }
            if (s === 2 && !shift) { skipback(); return true; }
            if (s === 3) {
                /* THE FILTER IS A SWEEP, not a switch: a push (or Shift+push)
                 * resets it to centre, so the next sweep starts from off.
                 * Nothing is kept -- there is no "disabled" filter. */
                if (filter === null || Math.abs(filter) <= FILTER_DEADBAND) return false;
                writeFilter(0);
                return true;
            }
            return false;
        },

        /*
         * ABSOLUTE POSITION, for a surface with FADERS (the LCXL3): where a
         * control sits along its travel, 0..1, and the write that puts it
         * there. The travel is mixerRange's -- the level linear in dB -- so a
         * fader and a knob agree on where "half" is. null = not read.
         */
        fraction(enc, shift) {
            const row = rowOf(enc), s = colOf(enc);
            if (row === 0 && shift) return tracks[s].pan === null ? null : (tracks[s].pan + 1) / 2;
            if (row === 0) {
                if (tracks[s].vol === null) return null;
                const db = volToDb(tracks[s].vol);
                return isFinite(db) ? Math.max(0, Math.min(1, (db - LEVEL_DB_FLOOR) / LEVEL_RANGE.span)) : 0;
            }
            if (row === 1 || row === 2) return tracks[s].send[row - 1] === null ? null : tracks[s].send[row - 1] / SEND_MAX;
            if (s < 2) return returns[s] === null ? null : returns[s] / SEND_MAX;
            return s === 3 && filter !== null ? (filter + 1) / 2 : null;
        },
        setFraction(enc, f, shift) {
            if (mixer.fraction(enc, shift) === null) return false;
            f = Math.max(0, Math.min(1, f));
            const row = rowOf(enc), s = colOf(enc);
            /* A bipolar control rests on its centre: no fader step is exactly
             * one half, so the three nearest count as it. */
            const bi = Math.abs(f - 0.5) < 0.012 ? 0 : f * 2 - 1;
            if (row === 0 && shift) {
                const p = Math.round(bi * 100) / 100;
                if (setSlot(s, "slot:pan", p.toFixed(2)) === false) return false;
                tracks[s].pan = p;
            } else if (row === 0) {
                const v = dbToVol(LEVEL_DB_FLOOR + f * LEVEL_RANGE.span);
                if (setSlot(s, "slot:volume", v.toFixed(4)) === false) return false;
                tracks[s].vol = v;
            } else if (row === 1 || row === 2) {
                sendMem[s][row - 1] = null;
                writeSend(s, row - 1, f * SEND_MAX);
            } else if (s < 2) {
                returnMem[s] = null;
                writeReturn(s, f * SEND_MAX);
            } else writeFilter(bi);
            return true;
        },

        /** The cell for an encoder: { label, value } for the screen. */
        cell(enc) {
            const row = rowOf(enc), s = colOf(enc);
            if (row === 0) {
                const t = tracks[s];
                /* Solo and mute name the cell; otherwise an off-centre pan
                 * does ("L 30"), and a centred track just says Vol. */
                const panned = t.pan !== null && Math.abs(t.pan) >= 0.01;
                const label = t.soloed ? "SOLO" : (t.muted ? "MUTE"
                    : panned ? (t.pan < 0 ? "L " : "R ") + Math.round(Math.abs(t.pan) * 100) : "Vol");
                if (t.vol === null) return { label, value: "" };
                const db = volToDb(t.vol);
                return { label, value: isFinite(db) ? (db > 0 ? "+" : "") + db.toFixed(1) : "-inf" };
            }
            const pct = (v) => (v === null ? "" : Math.round(v / SEND_MAX * 100) + "%");
            /* SWITCHED OFF by a push is drawn inverted, like MUTE, and shows
             * the value it keeps -- the level it comes back at, which a turn
             * sets while it is off. */
            if (row === 1 || row === 2) {
                const i = row - 1, mem = sendMem[s][i];
                if (mem !== null) return { label: row === 1 ? "SndA" : "SndB", value: pct(mem), off: true };
                /* Inverted means SWITCHED OFF and nothing else: a send can be
                 * on at 0%, or off at 0% or 30%. */
                return { label: row === 1 ? "SndA" : "SndB", value: pct(tracks[s].send[i]) };
            }
            if (s < 2) {
                if (returnMem[s] !== null) return { label: s === 0 ? "RtnA" : "RtnB", value: pct(returnMem[s]), off: true };
                return { label: s === 0 ? "RtnA" : "RtnB", value: pct(returns[s]) };
            }
            if (s === 2) return { label: "Capt", value: "push" };
            if (filter === null) return { label: "Filt", value: "" };
            if (filter < -FILTER_DEADBAND) return { label: "Filt", value: "LP " + Math.round(-filter * 100) };
            if (filter > FILTER_DEADBAND) return { label: "Filt", value: "HP " + Math.round(filter * 100) };
            return { label: "Filt", value: "off" };
        },

        /** One ring descriptor for `ringMsg`. */
        ringFor(enc) {
            const row = rowOf(enc), s = colOf(enc);
            let c = MIXER_ROW_RGB[row], amount = 0;
            if (row === 0) {
                const t = tracks[s];
                if (t.vol !== null) {
                    const db = volToDb(t.vol);
                    const top = volToDb(VOLUME_MAX);
                    amount = isFinite(db) ? Math.max(0, (db - LEVEL_DB_FLOOR) / (top - LEVEL_DB_FLOOR)) : 0;
                }
                /* A muted track's ring goes dim -- the level is kept, the
                 * track is silent -- unless solo overrides the mute. */
                if (t.muted && !t.soloed) c = { r: 16, g: 16, b: 16 };
            } else if (row === 1 || row === 2) {
                const mem = sendMem[s][row - 1];
                const v = mem !== null ? mem : tracks[s].send[row - 1];
                amount = v === null ? 0 : v / SEND_MAX;
                if (mem !== null) c = MIXER_OFF_RGB;
            } else if (s < 2) {
                const v = returnMem[s] !== null ? returnMem[s] : returns[s];
                amount = v === null ? 0 : v / SEND_MAX;
                if (returnMem[s] !== null) c = MIXER_OFF_RGB;
            } else if (s === 2) {
                c = { r: 40, g: 0, b: 0 };               /* capture: a dim red button */
                amount = 1;
            } else {
                /* The filter: bipolar, centred when off. */
                const x = filter === null ? 0 : filter;
                return { enc, r: c.r, g: c.g, b: c.b,
                         amount: Math.max(0, Math.min(RING_MAX, Math.round((x + 1) / 2 * RING_MAX))),
                         bipolar: true };
            }
            return { enc, r: c.r, g: c.g, b: c.b,
                     amount: Math.max(0, Math.min(RING_MAX, Math.round(amount * RING_MAX))),
                     bipolar: false };
        },

        rings() { const out = []; for (let e = 0; e < ENCODERS; e++) out.push(mixer.ringFor(e)); return out; },

        nameOf,
        /* Test seams. */
        get tracks() { return tracks; },
        get returns() { return returns; },
        get filter() { return filter; },
    };
    return mixer;
}

/* ---- the screen ---------------------------------------------------------
 * An inverted bar naming the four tracks over their columns, then four rows
 * of 32 x 14 cells, each a label over a value -- the knob view's cell, on the
 * knob it belongs to. */
const MIXER_ROW_H = 14;
function clipTo(ctx, text, w) {
    let s = String(text === undefined || text === null ? "" : text);
    if (ctx.textWidth(s) <= w) return s;
    while (s.length && ctx.textWidth(s + ".") > w) s = s.slice(0, -1);
    return s + ".";
}

export function renderMixer(ctx, mixer) {
    ctx.clear();
    const colW = WIDTH / TRACKS;
    ctx.fillRect(0, 0, WIDTH, HEADER_BAR_H - 1, 1);
    for (let s = 0; s < TRACKS; s++) {
        ctx.print(s * colW + 1, 1, clipTo(ctx, mixer.nameOf(s), colW - 2), 0);
        if (s) ctx.fillRect(s * colW - 1, 0, 1, HEADER_BAR_H - 1, 0);
    }
    for (let e = 0; e < ENCODERS; e++) {
        const x = colOf(e) * colW, y = HEADER_BAR_H + rowOf(e) * MIXER_ROW_H;
        const c = mixer.cell(e);
        const inv = c.off || (rowOf(e) === 0 && (c.label === "MUTE" || c.label === "SOLO"));
        if (inv) ctx.fillRect(x, y, colW - 1, MIXER_ROW_H - 1, 1);
        ctx.print(x + 1, y + 1, clipTo(ctx, c.label, colW - 2), inv ? 0 : 1);
        if (c.value) ctx.print(x + 1, y + 7, clipTo(ctx, c.value, colW - 2), inv ? 0 : 1);
    }
}
