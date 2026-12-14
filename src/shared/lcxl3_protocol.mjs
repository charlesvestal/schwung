/*
 * lcxl3_protocol.mjs -- the Novation Launch Control XL 3's DAW mode.
 *
 * Source: Novation's "Launch Control XL 3 programmer's reference guide" v1.0.
 * Lines marked (measured) were checked on a device over USB, 2026-12-13; see
 * docs/LCXL3_SURFACE.md.
 *
 *   9F 0C 7F / 00      enter / leave DAW mode
 *   B6 1E mm           select a mode, and the device's report of one
 *                      (1 = DAW Mixer, 2 = DAW Control, others = the user's
 *                      custom modes)
 *   B7 1E 00           ask for the mode. Answered only in DAW mode, so silence
 *                      means gone, or power-cycled out of it (measured)
 *   B6 45/48/49 7F     encoder rows 1-3 relative
 *   F0 HDR 04 t c F7   configure display target t
 *   F0 HDR 06 t f text F7   set text field f of target t
 *   F0 HDR 01 53 cc r g b F7   colour the LED of control cc
 *
 * Everything the surface sends in use fits 12 USB-MIDI packets, the most one
 * SPI frame places whole (surface_core ATOMIC_MAX_PACKETS).
 */
export const HEADER = [0xF0, 0x00, 0x20, 0x29, 0x02, 0x15];

export const ENC_COUNT = 24;
export const ENC_PER_ROW = 8;
export const ROWS = 3;
export const FADERS = 8;

/* LED and display indices: one number per control, whatever it sends. */
export const FADER_CC = 5;          /* 5-12, channel 16 */
export const ENC_CC = 13;           /* 13-36: LED, display, absolute output */
export const ENC_REL_CC = 77;       /* 77-100, channel 16: relative output */
export const BTN_TOP_CC = 37;       /* 37-44, channel 1 */
export const BTN_BOTTOM_CC = 45;    /* 45-52 */
export const CC_PAGE_UP = 106, CC_PAGE_DOWN = 107;
export const CC_TRACK_LEFT = 103, CC_TRACK_RIGHT = 102;
export const CC_SHIFT = 63;         /* channel 7 */
export const CC_MODE = 30;          /* channel 7 */

export const TARGET_IDLE = 0x35;
export const TARGET_OVERLAY = 0x36;
/* Arrangement 2 = title / name / value, 3 = title + 2x4 names. Bits 6 and 5
 * let the device raise a control's display itself, on change and on touch. */
export const DISPLAY_READING = 0x62;
export const DISPLAY_QUIET = 0x02;
export const DISPLAY_OVERLAY = 0x02;
export const DISPLAY_NAMES = 0x03;
export const DISPLAY_SHOW = 0x7F;

export const MODE_MIXER = 1, MODE_CONTROL = 2;
export const isDawMode = (m) => m === MODE_MIXER || m === MODE_CONTROL;

const FEATURE = 0xB6, QUERY = 0xB7;

export const enterMsg = () => [0x9F, 0x0C, 0x7F];
export const exitMsg = () => [0x9F, 0x0C, 0x00];
export const modeMsg = (m) => [FEATURE, CC_MODE, m];
export const modeQueryMsg = () => [QUERY, CC_MODE, 0];
export const relativeMsg = (row) => [FEATURE, [0x45, 0x48, 0x49][row], 0x7F];
export const pickupOffMsg = () => [FEATURE, 0x46, 0x00];
export const touchOffMsg = () => [FEATURE, 0x47, 0x00];
/* The standard MIDI identity request: answered in any mode (measured), which
 * makes it the test of whether SysEx crosses a given connection at all. */
export const identityMsg = () => [0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7];
export function isIdentityReply(body) {
    return body[0] === 0x7E && body[2] === 0x06 && body[3] === 0x02 &&
           body[4] === 0x00 && body[5] === 0x20 && body[6] === 0x29 && body[7] === 0x48;
}

export const configMsg = (target, config) => HEADER.concat([0x04, target, config, 0xF7]);
export const rgbMsg = (cc, rgb) => HEADER.concat([0x01, 0x53, cc, rgb.r & 0x7F, rgb.g & 0x7F, rgb.b & 0x7F, 0xF7]);

/* The device's own glyphs for a value bar. */
export const BOX_EMPTY = "\x1B", BOX_FULL = "\x1C";
/* 12 packets = 36 bytes, less header, command, target, field and F7. */
export const MAX_TEXT = 26;

/* Accents folded, anything else the screen has no glyph for dropped. */
export function ascii(s) {
    return String(s === undefined || s === null ? "" : s)
        .normalize("NFD").replace(/[^\x1B\x1C\x20-\x7E]/g, "");
}
export function textMsg(target, field, text) {
    const t = ascii(text).slice(0, MAX_TEXT);
    const out = HEADER.concat([0x06, target, field]);
    for (let i = 0; i < t.length; i++) out.push(t.charCodeAt(i));
    out.push(0xF7);
    return out;
}

/* One MIDI message -> USB-MIDI packets for move_midi_external_send. */
export function packetize(bytes) {
    if (bytes[0] !== 0xF0) return [bytes[0] >> 4, bytes[0], bytes[1] || 0, bytes[2] || 0];
    const out = [];
    let i = 0;
    while (bytes.length - i > 3) { out.push(0x04, bytes[i], bytes[i + 1], bytes[i + 2]); i += 3; }
    out.push(0x04 + bytes.length - i, bytes[i], bytes[i + 1] || 0, bytes[i + 2] || 0);
    return out;
}

/*
 * WHAT IS THE LCXL3'S ON THE WIRE. The same predicate as src/host/
 * lcxl3_claim.h, which the shim runs; tests/host/test_lcxl3_claim.sh compares
 * the two over every status and data byte.
 */
export function claims(status, d1) {
    if (status === 0xBF) {
        return (d1 >= FADER_CC && d1 < FADER_CC + FADERS) ||
               (d1 >= ENC_CC && d1 < ENC_CC + ENC_COUNT) ||
               (d1 >= ENC_REL_CC && d1 < ENC_REL_CC + ENC_COUNT);
    }
    if (status === 0xB0) {
        return (d1 >= BTN_TOP_CC && d1 < BTN_BOTTOM_CC + 8) || d1 === 65 || d1 === 66 ||
               (d1 >= 102 && d1 <= 104) || d1 === 106 || d1 === 107 || d1 === 116 || d1 === 118;
    }
    if (status === 0xB6) return d1 === CC_MODE || d1 === 31 || d1 === CC_SHIFT || (d1 >= 69 && d1 <= 73);
    return (status === 0x9F || status === 0x8F) && (d1 === 11 || d1 === 12);
}

/* A claimed message -> an event, or null. */
export function decode(data) {
    const st = data[0], d1 = data[1], d2 = data[2];
    if (data.length < 3 || !claims(st, d1)) return null;
    if (st === 0xBF) {
        if (d1 >= ENC_REL_CC) return { type: "turn", enc: d1 - ENC_REL_CC, ticks: d2 - 64 };
        if (d1 >= ENC_CC) return { type: "absolute", enc: d1 - ENC_CC };
        return { type: "fader", fader: d1 - FADER_CC, value: d2 };
    }
    if (st === 0xB0) return { type: "button", cc: d1, down: d2 > 0 };
    if (st === 0xB6 && d1 === CC_MODE) return { type: "mode", mode: d2 };
    if (st === 0xB6 && d1 === CC_SHIFT) return { type: "shift", down: d2 > 0 };
    return { type: "echo" };
}
