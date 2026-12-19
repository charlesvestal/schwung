/* track_window.h: Move's Session track window on a set with more than 4
 * tracks, and which slot (if any) each Track button addresses. */
#include <stdio.h>
#include "track_window.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define UP   TW_CC_UP
#define DOWN TW_CC_DOWN

static unsigned ts_next = 100;
static void press(track_window_t *s, int cc, int session) { tw_on_arrow(s, (uint8_t)cc, ts_next++, session); }

int main(void)
{
    track_window_t s;
    tw_init(&s);

    /* Unknown track count: behaves as 4 tracks. */
    press(&s, DOWN, 1);
    CHECK(s.w == 0);
    CHECK(tw_slot_for_button(&s, 0, 4) == 0 && tw_slot_for_button(&s, 3, 4) == 3);

    /* 8 tracks: Down scrolls one per press, clamped at n-4. */
    tw_on_model(&s, 8, 1);
    CHECK(s.w == 0);
    press(&s, DOWN, 1); CHECK(s.w == 1);
    press(&s, DOWN, 1); CHECK(s.w == 2);
    press(&s, DOWN, 1); press(&s, DOWN, 1); press(&s, DOWN, 1);
    CHECK(s.w == 4);
    press(&s, UP, 1); CHECK(s.w == 3);
    for (int i = 0; i < 6; i++) press(&s, UP, 1);
    CHECK(s.w == 0);

    /* Outside Session view the arrows shift octaves: no scroll. */
    press(&s, DOWN, 0); CHECK(s.w == 0);

    /* The same event seen twice (same timestamp) counts once; injected
     * events (timestamp 0) always count. */
    tw_on_arrow(&s, DOWN, 555, 1);
    tw_on_arrow(&s, DOWN, 555, 1);
    CHECK(s.w == 1);
    tw_on_arrow(&s, DOWN, 0, 1);
    tw_on_arrow(&s, DOWN, 0, 1);
    CHECK(s.w == 3);
    tw_on_arrow(&s, 49, 9, 1);           /* not an arrow */
    CHECK(s.w == 3);

    /* LED re-anchor. Up LED 0 = top, Down LED 0 = bottom. */
    tw_on_led(&s, UP, 0, 1);   CHECK(s.w == 0);
    tw_on_led(&s, DOWN, 0, 1); CHECK(s.w == 4);
    /* 127 is "held": says nothing. */
    s.w = 2; tw_on_led(&s, UP, 127, 1); tw_on_led(&s, DOWN, 127, 1); CHECK(s.w == 2);
    /* 24 = not at that end: moves an end value one step in. */
    s.w = 0; tw_on_led(&s, UP, 24, 1);   CHECK(s.w == 1);
    s.w = 4; tw_on_led(&s, DOWN, 24, 1); CHECK(s.w == 3);
    s.w = 2; tw_on_led(&s, UP, 24, 1); tw_on_led(&s, DOWN, 24, 1); CHECK(s.w == 2);
    /* Not in Session view: the LEDs show octaves, ignored. */
    s.w = 2; tw_on_led(&s, UP, 0, 0); tw_on_led(&s, DOWN, 0, 0); CHECK(s.w == 2);
    /* Other CCs ignored. */
    tw_on_led(&s, 43, 0, 1); CHECK(s.w == 2);

    /* Model re-anchor after a Track press: once the selection changes,
     * w = selected - k. */
    s.w = 0;
    tw_on_track_press(&s, 1, 10, 1000);
    tw_on_selected(&s, 0, 10, 1010);     /* the old selection, counter unchanged */
    CHECK(s.w == 0 && s.pend_k == 1);
    tw_on_selected(&s, 5, 11, 1020);     /* track 6 at button 2 -> w = 4 */
    CHECK(s.w == 4 && s.pend_k == -1);
    tw_on_selected(&s, 1, 12, 1030);     /* no pending press: nothing */
    CHECK(s.w == 4);
    /* Out of range (sel - k < 0 or > n-4) leaves w. */
    tw_on_track_press(&s, 3, 12, 2000);
    tw_on_selected(&s, 1, 13, 2010);
    CHECK(s.w == 4 && s.pend_k == -1);
    /* A stale press (> TW_PEND_MS) re-anchors nothing. */
    tw_on_track_press(&s, 0, 13, 3000);
    tw_on_selected(&s, 2, 14, 3000 + TW_PEND_MS + 1);
    CHECK(s.w == 4 && s.pend_k == -1);
    /* No selection (-1) waits. */
    tw_on_track_press(&s, 0, 14, 4000);
    tw_on_selected(&s, -1, 15, 4010);
    CHECK(s.pend_k == 0);
    tw_on_selected(&s, 2, 16, 4020);
    CHECK(s.w == 2);

    /* Set load (new doc_gen) resets to 0 and drops a pending press. */
    s.w = 3;
    tw_on_track_press(&s, 2, 16, 5000);
    tw_on_model(&s, 8, 2);
    CHECK(s.w == 0 && s.pend_k == -1);
    /* Same generation keeps it. */
    s.w = 3; tw_on_model(&s, 8, 2); CHECK(s.w == 3);
    /* Fewer tracks clamps; 4 tracks or none pins 0 and stops scrolling. */
    tw_on_model(&s, 6, 2); CHECK(s.w == 2);
    tw_on_model(&s, 4, 2); CHECK(s.w == 0);
    press(&s, DOWN, 1); CHECK(s.w == 0);
    tw_on_led(&s, DOWN, 0, 1); CHECK(s.w == 0);
    tw_on_led(&s, UP, 24, 1); CHECK(s.w == 0);
    tw_on_model(&s, 0, 2); CHECK(s.w == 0);
    tw_on_track_press(&s, 1, 20, 6000);
    tw_on_selected(&s, 3, 21, 6010);     /* 3 - 1 = 2 > max 0 */
    CHECK(s.w == 0);

    /* Mapping. 4-track set: the old identity, CC 43 = slot 0 .. CC 40 = slot 3. */
    tw_on_model(&s, 4, 3);
    for (int k = 0; k < 4; k++) {
        CHECK(tw_track(&s, k) == k);
        CHECK(tw_slot_for_button(&s, k, 4) == k);
        CHECK(tw_cc_for_slot(&s, k) == 43 - k);
    }
    CHECK(tw_slot_for_button(&s, 4, 4) == -1 && tw_slot_for_button(&s, -1, 4) == -1);
    /* 8 tracks, window 2: button 1 is track 4 -> slot 3; button 2 is track 5
     * -> no slot. */
    tw_on_model(&s, 8, 3); s.w = 2;
    CHECK(tw_track(&s, 1) == 3 && tw_slot_for_button(&s, 1, 4) == 3);
    CHECK(tw_track(&s, 0) == 2 && tw_slot_for_button(&s, 0, 4) == 2);
    CHECK(tw_track(&s, 2) == 4 && tw_slot_for_button(&s, 2, 4) == -1);
    CHECK(tw_slot_for_button(&s, 3, 4) == -1);
    /* Window 4: every button is track 5-8 -> no slot. */
    s.w = 4;
    for (int k = 0; k < 4; k++) CHECK(tw_slot_for_button(&s, k, 4) == -1);
    /* Window 1: button 0 is track 2 (slot 1). */
    s.w = 1; CHECK(tw_slot_for_button(&s, 0, 4) == 1 && tw_slot_for_button(&s, 3, 4) == -1);

    /* Re-tap CC: the slot's button inside the current window, else none. */
    s.w = 2;
    CHECK(tw_cc_for_slot(&s, 3) == 42);  /* track 4 at button 1 */
    CHECK(tw_cc_for_slot(&s, 2) == 43);
    CHECK(tw_cc_for_slot(&s, 1) == -1);  /* scrolled above the window */
    CHECK(tw_cc_for_slot(&s, 0) == -1);
    CHECK(tw_cc_for_slot(&s, -1) == -1);
    s.w = 4;
    for (int sl = 0; sl < 4; sl++) CHECK(tw_cc_for_slot(&s, sl) == -1);
    s.w = 1;
    CHECK(tw_cc_for_slot(&s, 3) == 41 && tw_cc_for_slot(&s, 0) == -1);

    if (fails) { printf("test_track_window: %d FAILED\n", fails); return 1; }
    printf("test_track_window: PASS\n");
    return 0;
}
