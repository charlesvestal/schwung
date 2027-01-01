/*
 * EDIT PADS: the Custom finger-drumming layout (Global Settings -> Drum Pads).
 *
 * Move's 32 pads as they lie under the hands. Press a pad, turn the jog to the
 * sound it should play. Sounds are numbered as the Drum Rack's own pads are:
 * 1 is bottom left, 16 top right of its 4x4. Click steps to the next pad, so
 * the screen can be worked from the jog alone.
 *
 * PURE: the host hands in the pads and is told of every change. Layouts and
 * the meaning of the values are src/host/pad_layout.h.
 */

/* Stored by name; the order is the PAD_LAYOUT_* order of pad_layout.h. */
export const PAD_LAYOUT_IDS = ["move", "mpc", "families", "centre", "two_hands", "custom"];
export const PAD_LAYOUT_CUSTOM = 5;
export const PAD_SILENT = 0;
export const PAD_FOLLOW = 255;

const PADS = 32, FIRST_NOTE = 68;
const isRight = (p) => p % 8 > 3;

/** 32 stored values from anything; what is not a sound becomes the default. */
export function normalizePads(list) {
    const out = [];
    for (let p = 0; p < PADS; p++) {
        const v = Array.isArray(list) ? list[p] : undefined;
        const ok = Number.isInteger(v) && ((v >= 0 && v <= 16) || (v === PAD_FOLLOW && isRight(p)));
        out.push(ok ? v : (isRight(p) ? PAD_FOLLOW : Math.floor(p / 8) * 4 + (p % 8) + 1));
    }
    return out;
}

/** A Custom layout that starts as another one: its left 4x4, right following. */
export function padsFromLeft(left) {
    const list = new Array(PADS).fill(PAD_FOLLOW);
    for (let i = 0; i < 16; i++) list[Math.floor(i / 4) * 8 + (i % 4)] = left ? left[i] : i + 1;
    return normalizePads(list);
}

/**
 * @param {object} host
 *   pads() -> 32 values, mirror() -> bool, bothHands() -> bool,
 *   changed(list32), announce(text)
 */
export function createPadLayoutScreen(host) {
    let sel = 0;

    /* What the pad plays in the end: a following pad answers its partner's. */
    function sound(list, p) {
        if (list[p] !== PAD_FOLLOW) return list[p];
        const row = Math.floor(p / 8), col = p % 8;
        return list[row * 8 + (host.mirror() ? 7 - col : col - 4)];
    }
    const nameOf = (v) => (v === PAD_SILENT ? "silent" : "sound " + v);
    function valueText(list, p) {
        if (list[p] === PAD_FOLLOW) return "as left hand (" + (sound(list, p) || "-") + ")";
        return nameOf(list[p]);
    }
    const spoken = (list) => "Row " + (Math.floor(sel / 8) + 1) + ", pad " + (sel % 8 + 1) +
                             ", " + valueText(list, sel);

    function turn(delta) {
        const list = normalizePads(host.pads());
        const steps = isRight(sel) ? [PAD_FOLLOW] : [];
        for (let v = 1; v <= 16; v++) steps.push(v);
        steps.push(PAD_SILENT);
        const at = steps.indexOf(list[sel]);
        const next = Math.max(0, Math.min(steps.length - 1, at + delta));
        if (next === at) return;
        list[sel] = steps[next];
        host.changed(list);
        host.announce(valueText(list, sel));
    }

    return {
        enter() { sel = 0; host.announce("Edit Pads. Press a pad, then turn the jog. " + spoken(normalizePads(host.pads()))); },
        selected: () => sel,
        turn,
        click() { sel = (sel + 1) % PADS; host.announce(spoken(normalizePads(host.pads()))); },
        /** True when the event was a pad. */
        onMidi(status, d1, d2) {
            const type = status & 0xF0;
            if ((type !== 0x90 && type !== 0x80 && type !== 0xA0) || d1 < FIRST_NOTE || d1 >= FIRST_NOTE + PADS) return false;
            if (type === 0x90 && d2 > 0 && sel !== d1 - FIRST_NOTE) {
                sel = d1 - FIRST_NOTE;
                host.announce(spoken(normalizePads(host.pads())));
            }
            return true;
        },
        draw(g) {
            const list = normalizePads(host.pads());
            g.print(2, 1, "EDIT PADS", 1);
            g.fillRect(0, 9, 128, 1, 1);
            for (let p = 0; p < PADS; p++) {
                const x = (p % 8) * 16 + (isRight(p) ? 1 : 0), y = 12 + (3 - Math.floor(p / 8)) * 10;
                const v = sound(list, p), on = p === sel;
                const text = v === PAD_SILENT ? "-" : String(v);
                if (on) g.fillRect(x, y - 1, 15, 9, 1);
                g.print(x + Math.floor((15 - g.textWidth(text)) / 2), y, text, on ? 0 : 1);
            }
            g.fillRect(63, 11, 1, 40, 1);
            const note = isRight(sel) && !host.bothHands() ? "Both Hands is off" : "Jog: " + valueText(list, sel);
            g.drawFooter([note]);
        },
    };
}
