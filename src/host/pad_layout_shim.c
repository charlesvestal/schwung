/*
 * pad_layout_shim.c -- finger-drumming layouts, applied. The layouts and the
 * press rules are pad_layout.h; this file knows WHEN they apply and carries
 * Move's pad lights to where its sounds went.
 *
 * WHEN. Only where the pads are a Drum Rack: no overtake tool, Move in Note
 * view (its own announcement, shadow_control_t.move_ui_mode), and the live
 * song model saying the selected track holds a Drum Rack. Unknown counts as
 * no: an unmapped drum pad is a surprise, a remapped clip or Set is a wrong
 * launch. So on a firmware the model cannot read, this feature is simply off.
 *
 * 16 PITCHES (Shift + Step 8) gives the right half to Move. Nothing announces
 * it, but Move lights the right half then and leaves it dark otherwise, so a
 * right pad lit by Move hands that half back. The left half stays laid out.
 *
 * THE LIGHTS. Everything Schwung caches about Move's LEDs stays in MOVE'S pad
 * numbers, which is what its readers want (the step menu finds the selected
 * sound that way). Only the hardware sees the layout: Move's pad writes are
 * taken out of MIDI_OUT, and each pad is painted from the Move pad it plays.
 * Each light carries a generation, so a pad is written when its source changed
 * or when it got another source, and never otherwise.
 *
 * Realtime: callback code only touches its own statics; the model thread
 * writes one atomic.
 */
#include <stdatomic.h>
#include <string.h>
#include "pad_layout.h"
#include "pad_layout_shim.h"
#include "move_ui_mode_label.h"

#define NOTE(p)    ((uint8_t)(PAD_LAYOUT_NOTE_FIRST + (p)))
#define RGB_BYTES  24          /* F0 00 21 1D 01 01 3B 00 <note> <6> F7 */
/* Same ceiling as shadow_led_queue.h: leave Move room in a shared frame. */
#define SAFE_BYTES 76

typedef struct {
    uint8_t  rgb;              /* 1: pkt is the six-packet SysEx; 0: a note */
    uint8_t  status, value;
    uint8_t  pkt[RGB_BYTES];
    uint32_t gen;              /* bumps with every write Move makes */
} light_t;

static const light_t DARK = { 0, 0x90, 0, { 0 }, 0 };

static atomic_int g_drum_track = -1;
static uint32_t g_down;                         /* fingers, bit = pad */
static pad_layout_state_t g_state = { { 0 }, { 0 } };
static int g_state_ready;
static light_t g_move[PAD_LAYOUT_PADS];         /* what Move last drew, its pads */
static struct { int8_t src; uint32_t gen; } g_shown[PAD_LAYOUT_PADS];
static int g_was_on, g_next;

static int pad_of(uint8_t note)
{
    return note >= PAD_LAYOUT_NOTE_FIRST && note < PAD_LAYOUT_NOTE_FIRST + PAD_LAYOUT_PADS
           ? note - PAD_LAYOUT_NOTE_FIRST : -1;
}

void pad_layout_set_drum_track(int is_drum_rack)
{
    atomic_store_explicit(&g_drum_track, is_drum_rack, memory_order_relaxed);
}

void pad_layout_reset(void)
{
    atomic_store(&g_drum_track, -1);
    g_down = 0; g_state_ready = 0; g_was_on = g_next = 0;
    memset(g_move, 0, sizeof g_move);
    memset(g_shown, 0, sizeof g_shown);
}

static int lit(const light_t *l) { return l->rgb || l->value > 0; }

/* The map in force this frame, or NULL for Move's own pads. Rebuilt every
 * time: 32 table reads cost less than keeping a cached copy honest. */
static const uint8_t *map_now(const shadow_control_t *c, uint8_t map[PAD_LAYOUT_PADS])
{
    if (!c || c->overtake_mode || c->move_ui_mode != MOVE_UI_MODE_NOTE) return NULL;
    if (atomic_load_explicit(&g_drum_track, memory_order_relaxed) != 1) return NULL;
    uint8_t flags = c->pad_layout_flags;
    for (int p = 0; p < PAD_LAYOUT_PADS; p++)
        if (p % 8 > 3 && lit(&g_move[p])) { flags &= (uint8_t)~PAD_LAYOUT_F_BOTH_HANDS; break; }
    return pad_layout_build(map, c->pad_layout_id, flags, c->pad_layout_custom) ? map : NULL;
}

void pad_layout_scan_raw(const uint8_t *in, int bytes)
{
    for (int i = 0; i + 8 <= bytes; i += 8) {
        if (in[i] != 0x09 && in[i] != 0x08) continue;
        const int p = pad_of(in[i + 2]);
        if (p < 0) continue;
        if ((in[i + 1] & 0xF0) == 0x90 && in[i + 3] > 0) g_down |= 1u << p;
        else g_down &= ~(1u << p);
    }
}

void pad_layout_rewrite_in(const shadow_control_t *ctrl, uint8_t *midi_in, int bytes)
{
    uint8_t map[PAD_LAYOUT_PADS];
    if (!g_state_ready) { pad_layout_state_init(&g_state); g_state_ready = 1; }
    pad_layout_rewrite(&g_state, map_now(ctrl, map), g_down, midi_in, bytes);
}

uint8_t pad_layout_observed(const shadow_control_t *ctrl, uint8_t note, int press)
{
    uint8_t buf[PAD_LAYOUT_PADS];
    const int p = pad_of(note);
    if (p < 0) return note;
    int t;
    if (press) {
        const uint8_t *map = map_now(ctrl, buf);
        t = map ? pad_layout_target(map, p) : p;
    } else {
        t = g_state_ready && g_state.target[p] < PAD_LAYOUT_PADS ? g_state.target[p] : p;
    }
    return t < 0 ? note : NOTE(t);
}

/* ---- lights ------------------------------------------------------------- */

static int is_rgb(const uint8_t *m)
{
    return m[0] == 0x04 && m[1] == 0xF0 && m[8] == 0x04 && m[9] == 0x3B && m[10] == 0x00;
}

/* Cache Move's pad writes; with `take`, remove them from the frame too. */
static void collect(uint8_t *out, int bytes, int take)
{
    for (int i = 0; i + 4 <= bytes; i += 4) {
        uint8_t *m = &out[i];
        if (i + RGB_BYTES <= bytes && is_rgb(m)) {
            const int p = pad_of(m[11]);
            if (p >= 0) {
                g_move[p].rgb = 1;
                memcpy(g_move[p].pkt, m, RGB_BYTES);
                g_move[p].gen++;
                if (take) memset(m, 0, RGB_BYTES);
                else { g_shown[p].src = (int8_t)p; g_shown[p].gen = g_move[p].gen; }
            }
            i += RGB_BYTES - 4;
            continue;
        }
        const uint8_t type = m[1] & 0xF0;
        if ((m[0] >> 4) != 0 || (type != 0x90 && type != 0x80)) continue;
        const int p = pad_of(m[2]);
        if (p < 0) continue;
        g_move[p].rgb = 0;
        g_move[p].status = type == 0x80 ? 0x90 : m[1];   /* off is a note-off */
        g_move[p].value = type == 0x80 ? 0 : m[3];
        g_move[p].gen++;
        if (take) memset(m, 0, 4);
        else { g_shown[p].src = (int8_t)p; g_shown[p].gen = g_move[p].gen; }
    }
}

static int free_run(const uint8_t *out, int bytes, int need)
{
    int run = 0;
    for (int i = 0; i + 4 <= bytes; i += 4) {
        run = (out[i] | out[i + 1] | out[i + 2] | out[i + 3]) ? 0 : run + 4;
        if (run == need) return i + 4 - need;
    }
    return -1;
}

void pad_layout_leds_out(const shadow_control_t *ctrl, uint8_t *out, int bytes, int taken)
{
    uint8_t buf[PAD_LAYOUT_PADS];
    if (!ctrl || !out) return;
    if (ctrl->overtake_mode >= 2) {
        /* The tool owns every light. Move's reach us only where the tool lets
         * them through, which is also the only time Schwung caches them. */
        if (ctrl->skip_led_clear) collect(out, bytes, 0);
        return;
    }
    const uint8_t *map = map_now(ctrl, buf);
    collect(out, bytes, map != NULL);
    /* A screen has the pads (Scenes, the on-screen keyboard): keep up with
     * Move, paint nothing. pad_layout_leds_final notices what it leaves. */
    if (taken || ctrl->pad_block) return;
    if (!map && !g_was_on) return;                /* never in the way when off */

    int used = 0, pending = 0;
    for (int i = 0; i + 4 <= bytes; i += 4)
        if (out[i] | out[i + 1] | out[i + 2] | out[i + 3]) used += 4;
    for (int k = 0; k < PAD_LAYOUT_PADS; k++) {
        const int p = (g_next + k) % PAD_LAYOUT_PADS;
        const int src = pad_layout_led_source(map, p);
        const light_t *l = src < 0 ? &DARK : &g_move[src];
        if (g_shown[p].src == src && g_shown[p].gen == l->gen) continue;
        const int need = l->rgb ? RGB_BYTES : 4;
        const int at = used + need <= SAFE_BYTES ? free_run(out, bytes, need) : -1;
        if (at < 0) { if (!pending) { pending = 1; g_next = p; } continue; }
        if (l->rgb) {
            memcpy(&out[at], l->pkt, RGB_BYTES);
            out[at + 11] = NOTE(p);
        } else {
            out[at] = 0x09;
            out[at + 1] = l->status ? l->status : 0x90;
            out[at + 2] = NOTE(p);
            out[at + 3] = l->value;
        }
        used += need;
        g_shown[p].src = (int8_t)src;
        g_shown[p].gen = l->gen;
    }
    g_was_on = map != NULL || pending;
}

void pad_layout_leds_final(const uint8_t *out, int bytes)
{
    if (!g_was_on) return;
    for (int i = 0; i + 4 <= bytes; i += 4) {
        const uint8_t type = out[i + 1] & 0xF0;
        const int rgb = i + RGB_BYTES <= bytes && is_rgb(&out[i]);
        if (!rgb && ((out[i] >> 4) != 0 || (type != 0x90 && type != 0x80))) continue;
        const int p = pad_of(rgb ? out[i + 11] : out[i + 2]);
        const int src = p < 0 ? -2 : g_shown[p].src;
        if (src != -2) {
            const light_t *l = src < 0 ? &DARK : &g_move[src];
            const int ours = rgb ? l->rgb && !memcmp(&out[i + 12], &l->pkt[12], RGB_BYTES - 12)
                                 : !l->rgb && out[i + 1] == (l->status ? l->status : 0x90) &&
                                   out[i + 3] == l->value;
            if (!ours) g_shown[p].src = -2;
        }
        if (rgb) i += RGB_BYTES - 4;
    }
}
