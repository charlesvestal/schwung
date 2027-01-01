/*
 * pad_layout.h -- finger-drumming layouts for Move's Drum Rack pads.
 *
 * Move plays a Drum Rack from the left 4x4 of its pads, in the rack's own
 * order, and leaves the right 4x4 dark (or plays 16 Pitches there). This file
 * puts the sounds where a finger drummer wants them and, with Both Hands,
 * under the right hand as well.
 *
 * WORDS. A PAD is a place on the surface: 0..31, note - 68, bottom-left
 * first. A CELL is a sound: 1..16, the rack's own pads, also bottom-left
 * first (Move's notes 36..51). A layout says which cell each pad plays. Move
 * itself only ever sees its own sixteen pads being pressed.
 *
 * Pure: no globals, no I/O, no allocation. tests/host/test_pad_layout.c.
 */
#ifndef PAD_LAYOUT_H
#define PAD_LAYOUT_H

#include <stdint.h>
#include <string.h>

#define PAD_LAYOUT_NOTE_FIRST 68
#define PAD_LAYOUT_PADS       32
#define PAD_LAYOUT_CELLS      16

/* What a pad plays, besides a cell 1..16. */
#define PAD_CELL_SILENT 0      /* nothing: the press never reaches Move */
#define PAD_CELL_NATIVE 0xFE   /* left to Move: the press passes unchanged */
#define PAD_CELL_FOLLOW 0xFF   /* custom only: as Both Hands / Mirror say */

/* Stored by NAME in features.json, so this order may change; the names
 * may not. */
enum {
    PAD_LAYOUT_MOVE = 0,       /* the rack's own order */
    PAD_LAYOUT_MPC,
    PAD_LAYOUT_FAMILIES,
    PAD_LAYOUT_CENTRE,
    PAD_LAYOUT_TWO_HANDS,
    PAD_LAYOUT_CUSTOM,
    PAD_LAYOUT_COUNT
};

#define PAD_LAYOUT_F_BOTH_HANDS 0x01   /* the right 4x4 plays the drums too */
#define PAD_LAYOUT_F_MIRROR     0x02   /* ...as the mirror image of the left */

/* The left 4x4 of each layout, BOTTOM row first. Every one holds all sixteen
 * cells once, so no sound is ever lost by choosing one. The comments name the
 * sounds of a kit in the usual General MIDI order (cell 1 = note 36). */
static const uint8_t PAD_LAYOUT_LEFT[PAD_LAYOUT_CUSTOM][PAD_LAYOUT_CELLS] = {
    [PAD_LAYOUT_MOVE] = { 1, 2, 3, 4,  5, 6, 7, 8,  9, 10, 11, 12,  13, 14, 15, 16 },
    /* kick, snare and hats along the bottom row, from the corner */
    [PAD_LAYOUT_MPC] = {
        1,  3,  7,  11,        /* kick   snare   hat      open hat */
        6,  4,  2,  9,         /* low fl clap    rim      hat foot */
        10, 12, 15, 13,        /* low t  mid tom high tom hi-mid   */
        14, 16, 5,  8 },       /* crash  ride    snare 2  floor t  */
    /* one family a row: kick and toms, snares, hats, cymbals */
    [PAD_LAYOUT_FAMILIES] = {
        1,  6,  10, 15,
        3,  5,  4,  2,
        7,  11, 9,  8,
        14, 16, 12, 13 },
    /* kick and snare in the middle, everything else round them */
    [PAD_LAYOUT_CENTRE] = {
        10, 2,  4,  15,
        6,  1,  3,  5,
        8,  7,  11, 9,
        14, 12, 13, 16 },
    /* made for Mirror: kick, snare and hats on the inner columns, where the
     * two hands meet, toms and the rest outside */
    [PAD_LAYOUT_TWO_HANDS] = {
        9,  8,  1,  3,
        12, 2,  10, 4,
        13, 15, 7,  11,
        5,  6,  14, 16 },
};

static inline int pad_layout_valid_cell(uint8_t v)
{
    return v <= PAD_LAYOUT_CELLS || v == PAD_CELL_FOLLOW;
}

/* The pad on the left half that pad `p` of the right half repeats. */
static inline int pad_layout_partner(int p, int mirror)
{
    const int row = p / 8, col = p % 8;
    return row * 8 + (mirror ? 7 - col : col - 4);
}

/* Fill map[32]. `custom` is read only for PAD_LAYOUT_CUSTOM (NULL = Move's
 * order) and is 32 entries, pad order. Returns 1 if the map changes anything,
 * 0 if it is exactly Move's own behaviour. */
static inline int pad_layout_build(uint8_t map[PAD_LAYOUT_PADS], int id, uint8_t flags,
                                   const volatile uint8_t *custom)
{
    if (id < 0 || id >= PAD_LAYOUT_COUNT || (id == PAD_LAYOUT_CUSTOM && !custom))
        id = PAD_LAYOUT_MOVE;
    int changed = 0;
    for (int p = 0; p < PAD_LAYOUT_PADS; p++) {
        const int row = p / 8, col = p % 8;
        if (col > 3) continue;
        uint8_t c;
        if (id == PAD_LAYOUT_CUSTOM) {
            c = custom[p];
            if (c > PAD_LAYOUT_CELLS) c = (uint8_t)(row * 4 + col + 1);
        } else {
            c = PAD_LAYOUT_LEFT[id][row * 4 + col];
        }
        map[p] = c;
        if (c != row * 4 + col + 1) changed = 1;
    }
    for (int p = 0; p < PAD_LAYOUT_PADS; p++) {
        if (p % 8 < 4) continue;
        uint8_t c = PAD_CELL_FOLLOW;
        if (id == PAD_LAYOUT_CUSTOM && pad_layout_valid_cell(custom[p])) c = custom[p];
        if (!(flags & PAD_LAYOUT_F_BOTH_HANDS)) c = PAD_CELL_NATIVE;
        else if (c == PAD_CELL_FOLLOW)
            c = map[pad_layout_partner(p, flags & PAD_LAYOUT_F_MIRROR)];
        map[p] = c;
        if (c != PAD_CELL_NATIVE) changed = 1;
    }
    return changed;
}

/* The Move pad (0..31) that holds a cell. */
static inline int pad_layout_cell_pad(uint8_t cell)
{
    return ((cell - 1) / 4) * 8 + (cell - 1) % 4;
}

/* The Move pad a press of `p` becomes: itself, another, or -1 for none. */
static inline int pad_layout_target(const uint8_t map[PAD_LAYOUT_PADS], int p)
{
    const uint8_t c = map[p];
    if (c == PAD_CELL_NATIVE) return p;
    if (c == PAD_CELL_SILENT || c > PAD_LAYOUT_CELLS) return -1;
    return pad_layout_cell_pad(c);
}

/* ---- presses ------------------------------------------------------------
 *
 * A press decides, once, which Move pad it plays; its pressure and its
 * release go to the same one whatever has happened to the layout, the track
 * or Move's view in between. Anything else is a stuck note.
 *
 * TWO FINGERS ON ONE SOUND is the normal case with Both Hands and a thing
 * Move's hardware cannot do: the same pad pressed twice with no release
 * between. So the second press is preceded by a release of the first, and
 * Move's pad is released when the LAST finger leaves. Pressure comes from the
 * finger that struck last.
 */
#define PAD_TARGET_NONE 0xFF   /* the pad is up */
#define PAD_TARGET_MUTE 0xFE   /* down, and Move was not told */

typedef struct {
    uint8_t target[PAD_LAYOUT_PADS];   /* per pad: the Move pad it plays */
    uint8_t newest[PAD_LAYOUT_PADS];   /* per Move pad: the pad struck last */
} pad_layout_state_t;

static inline void pad_layout_state_init(pad_layout_state_t *s)
{
    memset(s, PAD_TARGET_NONE, sizeof *s);
}

static inline int pad_layout_others(const pad_layout_state_t *s, int p, uint8_t target)
{
    for (int i = 0; i < PAD_LAYOUT_PADS; i++)
        if (i != p && s->target[i] == target) return 1;
    return 0;
}

/* One event of Move's own surface. `map` is NULL while no layout applies.
 * `type` is the status high nibble. Writes 0..3 events to out as
 * { type, note, value } and returns how many. Call for pad notes only. */
static inline int pad_layout_event(pad_layout_state_t *s, const uint8_t *map,
                                   uint8_t type, uint8_t note, uint8_t value,
                                   uint8_t out[3][3])
{
    const int p = note - PAD_LAYOUT_NOTE_FIRST;
    int n = 0;
    if (type == 0x90 && value > 0) {
        const int t = map ? pad_layout_target(map, p) : p;
        /* A press of a pad still down here: its release was lost. */
        const uint8_t old = s->target[p];
        s->target[p] = PAD_TARGET_NONE;
        if (old < PAD_LAYOUT_PADS && old != t && !pad_layout_others(s, p, old)) {
            out[n][0] = 0x80; out[n][1] = (uint8_t)(PAD_LAYOUT_NOTE_FIRST + old); out[n][2] = 0; n++;
        }
        if (t < 0) { s->target[p] = PAD_TARGET_MUTE; return n; }
        if (old == t || pad_layout_others(s, p, (uint8_t)t)) {
            out[n][0] = 0x80; out[n][1] = (uint8_t)(PAD_LAYOUT_NOTE_FIRST + t); out[n][2] = 0; n++;
        }
        s->target[p] = (uint8_t)t;
        s->newest[t] = (uint8_t)p;
        out[n][0] = 0x90; out[n][1] = (uint8_t)(PAD_LAYOUT_NOTE_FIRST + t); out[n][2] = value; n++;
        return n;
    }
    const uint8_t t = s->target[p];
    if (type == 0xA0) {
        if (t == PAD_TARGET_MUTE) return 0;
        if (t < PAD_LAYOUT_PADS && s->newest[t] != p) return 0;
        out[0][0] = 0xA0; out[0][1] = t < PAD_LAYOUT_PADS ? (uint8_t)(PAD_LAYOUT_NOTE_FIRST + t) : note;
        out[0][2] = value;
        return 1;
    }
    /* A release. */
    s->target[p] = PAD_TARGET_NONE;
    if (t == PAD_TARGET_MUTE) return 0;
    if (t < PAD_LAYOUT_PADS && pad_layout_others(s, p, t)) return 0;
    out[0][0] = 0x80;
    out[0][1] = t < PAD_LAYOUT_PADS ? (uint8_t)(PAD_LAYOUT_NOTE_FIRST + t) : note;
    out[0][2] = value;
    return 1;
}

/* Rewrite a COMPACTED MIDI_IN (8-byte slots: USB-MIDI packet + timestamp, the
 * events a dense prefix) in place.
 *
 * `down` is the surface as the hardware reports it, bit p = pad p held, read
 * before anything swallowed an event. A pad that is up there but down here
 * had its release withheld from Move (a screen took the pads mid-hold): it is
 * released now, or its sound would hang.
 *
 * Events with a zero timestamp are Schwung's own injections, which already
 * speak Move's pads, and pass untouched. */
static inline void pad_layout_rewrite(pad_layout_state_t *s, const uint8_t *map,
                                      uint32_t down, uint8_t *midi_in, int bytes)
{
    uint8_t res[256];
    int w = 0, seen = 0;
    if (bytes > (int)sizeof res) bytes = (int)sizeof res;
    bytes &= ~7;

    int held = 0;
    for (int p = 0; p < PAD_LAYOUT_PADS; p++) held |= s->target[p] != PAD_TARGET_NONE;
    if (!held && !map) {
        /* Nothing to do but remember presses, so a layout that arrives while
         * a pad is down still releases the right one. */
        int any = 0;
        for (int i = 0; i < bytes && midi_in[i]; i += 8)
            any |= (midi_in[i] == 0x09 && midi_in[i + 2] >= 68 && midi_in[i + 2] <= 99);
        if (!any) return;
    }

    for (int i = 0; i < bytes; i += 8) {
        const uint8_t *e = &midi_in[i];
        if (!(e[0] | e[1] | e[2] | e[3])) break;
        const uint8_t cin = e[0] & 0x0F, type = e[1] & 0xF0;
        const int stamped = (e[4] | e[5] | e[6] | e[7]) != 0;
        const int pad = (e[0] >> 4) == 0 && stamped &&
                        ((cin == 0x09 && type == 0x90) || (cin == 0x08 && type == 0x80) ||
                         (cin == 0x0A && type == 0xA0)) &&
                        e[2] >= PAD_LAYOUT_NOTE_FIRST &&
                        e[2] < PAD_LAYOUT_NOTE_FIRST + PAD_LAYOUT_PADS;
        if (!pad) {
            if (w + 8 <= bytes) { memcpy(&res[w], e, 8); w += 8; }
            continue;
        }
        uint8_t out[3][3];
        const int n = pad_layout_event(s, map, type, e[2], e[3], out);
        for (int k = 0; k < n && w + 8 <= bytes; k++) {
            res[w] = (uint8_t)(out[k][0] >> 4);
            res[w + 1] = (uint8_t)(out[k][0] | (e[1] & 0x0F));
            res[w + 2] = out[k][1];
            res[w + 3] = out[k][2];
            memcpy(&res[w + 4], &e[4], 4);
            w += 8;
        }
        seen = 1;
    }
    for (int p = 0; p < PAD_LAYOUT_PADS; p++) {
        if (s->target[p] == PAD_TARGET_NONE || (down >> p & 1u)) continue;
        uint8_t out[3][3];
        if (pad_layout_event(s, map, 0x80, (uint8_t)(PAD_LAYOUT_NOTE_FIRST + p), 0, out) &&
            w + 8 <= bytes) {
            res[w] = 0x08; res[w + 1] = 0x80; res[w + 2] = out[0][1]; res[w + 3] = 0;
            memset(&res[w + 4], 0, 4);
            w += 8;
        }
        seen = 1;
    }
    if (!seen) return;
    memcpy(midi_in, res, (size_t)w);
    memset(midi_in + w, 0, (size_t)(bytes - w));
}

/* Which Move pad's light belongs on pad `p`; -1 = dark. */
static inline int pad_layout_led_source(const uint8_t *map, int p)
{
    return map ? pad_layout_target(map, p) : p;
}

#endif /* PAD_LAYOUT_H */
