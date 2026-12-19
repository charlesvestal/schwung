/*
 * track_window.h -- which Move track each Track button selects.
 *
 * On a set with more than 4 tracks, Move's Session view shows a 4-row window.
 * Up (CC 55) / Down (CC 54) scroll it one track per press, offset w in
 * 0..n-4, and Track button k (CC 43 - k, k = 0 at the top) selects Move track
 * w + k. Move keeps w to itself: no model member holds it. So we track it:
 *
 *   - count Up/Down presses Move got while in Session view, clamped;
 *   - Move's Up/Down LEDs (cable 0 MIDI_OUT) re-anchor it: Up LED 0 means the
 *     top (w = 0), Down LED 0 the bottom (w = n - 4), any other value except
 *     127 (held) means "not at that end";
 *   - after a Track press, the model's selected track re-anchors it
 *     (w = selected - k), once the selection has changed since the press;
 *   - a set load resets it to 0, and with 4 tracks or fewer it is always 0.
 *
 * Only Move tracks below the slot count have a Schwung slot. Pure: no I/O, no
 * allocation, safe on the SPI callback. tests/host/test_track_window.c.
 */
#ifndef TRACK_WINDOW_H
#define TRACK_WINDOW_H

#include <stdint.h>

#define TW_ROWS        4
#define TW_CC_TRACK1   43      /* top Track button */
#define TW_CC_TRACK4   40
#define TW_CC_UP       55
#define TW_CC_DOWN     54
#define TW_PEND_MS     1000    /* a Track press older than this no longer re-anchors */

typedef struct {
    int      w;          /* window offset, 0..tw_max() */
    int      n;          /* Move's track count; 0 = unknown (treated as 4) */
    uint32_t doc_gen;    /* the model's set-load generation last seen */
    int      pend_k;     /* Track button waiting for the model's selection, -1 none */
    uint32_t pend_seq;   /* the model's selection counter at that press */
    uint64_t pend_ms;
    uint32_t last_ts;    /* the last arrow event counted: its MIDI_IN timestamp */
    uint8_t  last_d1;    /* ...and CC; 0 = none */
} track_window_t;

static inline void tw_init(track_window_t *s)
{
    s->w = 0; s->n = 0; s->doc_gen = 0;
    s->pend_k = -1; s->pend_seq = 0; s->pend_ms = 0;
    s->last_ts = 0; s->last_d1 = 0;
}

static inline int tw_max(const track_window_t *s)
{
    return s->n > TW_ROWS ? s->n - TW_ROWS : 0;
}

static inline void tw_clamp(track_window_t *s)
{
    const int m = tw_max(s);
    if (s->w > m) s->w = m;
    if (s->w < 0) s->w = 0;
}

/* The model's track count and set-load generation (n 0 when it is not live).
 * A new generation is a set load: Move starts the new set at the top. */
static inline void tw_on_model(track_window_t *s, int n, uint32_t doc_gen)
{
    if (doc_gen != s->doc_gen) {
        s->doc_gen = doc_gen;
        s->w = 0;
        s->pend_k = -1;
    }
    s->n = n;
    tw_clamp(s);
}

/* One Up/Down press that reached Move. `session` is Move in Session view;
 * elsewhere the arrows shift octaves. Call it for presses only (d2 > 0).
 * `ts` is the event's MIDI_IN timestamp, so the same event seen in two frames
 * counts once. */
static inline void tw_on_arrow(track_window_t *s, uint8_t cc, uint32_t ts, int session)
{
    if (cc != TW_CC_UP && cc != TW_CC_DOWN) return;
    /* Injected events carry timestamp 0, so 0 never dedups. */
    if (ts != 0 && s->last_d1 == cc && s->last_ts == ts) return;
    s->last_d1 = cc;
    s->last_ts = ts;
    if (!session || tw_max(s) == 0) return;
    s->w += (cc == TW_CC_DOWN) ? 1 : -1;
    tw_clamp(s);
}

/* One of Move's LED writes (cable 0 MIDI_OUT CC). Only read in Session view:
 * in Note view the same LEDs show the octave range. */
static inline void tw_on_led(track_window_t *s, uint8_t cc, uint8_t value, int session)
{
    if (!session || value == 127) return;
    const int m = tw_max(s);
    if (m == 0) return;
    if (cc == TW_CC_UP) {
        if (value == 0) s->w = 0;
        else if (s->w == 0) s->w = 1;
    } else if (cc == TW_CC_DOWN) {
        if (value == 0) s->w = m;
        else if (s->w == m) s->w = m - 1;
    }
}

/* A Track button press (k 0..3) Move got. `sel_seq` is the model's selection
 * counter now; the re-anchor waits for it to move. */
static inline void tw_on_track_press(track_window_t *s, int k, uint32_t sel_seq, uint64_t now_ms)
{
    if (k < 0 || k >= TW_ROWS) return;
    s->pend_k = k;
    s->pend_seq = sel_seq;
    s->pend_ms = now_ms;
}

/* The model's selected track (0..n-1, or -1) and its change counter. */
static inline void tw_on_selected(track_window_t *s, int sel, uint32_t sel_seq, uint64_t now_ms)
{
    if (s->pend_k < 0) return;
    if (now_ms - s->pend_ms > TW_PEND_MS) { s->pend_k = -1; return; }
    if (sel_seq == s->pend_seq || sel < 0) return;
    const int w = sel - s->pend_k;
    if (w >= 0 && w <= tw_max(s)) s->w = w;
    s->pend_k = -1;
}

/* The Move track Track button k selects. */
static inline int tw_track(const track_window_t *s, int k)
{
    return s->w + k;
}

/* The slot Track button k addresses, or -1 when its track has no slot. */
static inline int tw_slot_for_button(const track_window_t *s, int k, int n_slots)
{
    if (k < 0 || k >= TW_ROWS) return -1;
    const int t = s->w + k;
    return t < n_slots ? t : -1;
}

/* The Track button CC that selects `slot`'s track in the current window, or
 * -1 when that track is scrolled out of view. */
static inline int tw_cc_for_slot(const track_window_t *s, int slot)
{
    const int k = slot - s->w;
    if (slot < 0 || k < 0 || k >= TW_ROWS) return -1;
    return TW_CC_TRACK1 - k;
}

#endif /* TRACK_WINDOW_H */
