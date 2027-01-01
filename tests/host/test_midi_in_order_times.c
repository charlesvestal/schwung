/* Regression test: Move aborts when an event in MIDI_IN is earlier than the one
 * before it. Seen on hardware 2027-01-01: ASSERT '!maybeNewTime ||
 * maybeNewTime > moTime', ProcessEventsStepper.hpp:200, exit code 134.
 * Events of equal time are one group to it, so only a step back is fatal. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "shadow_midi_filter.h"
#include "pad_layout.h"

static int fails;
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", m); fails++; } } while (0)

static uint8_t b[SHADOW_MIDI_IN_BYTES];

static void put(int slot, uint8_t status, uint8_t note, uint8_t value, uint32_t t)
{
    uint8_t *e = &b[slot * 8];
    e[0] = status >> 4; e[1] = status; e[2] = note; e[3] = value;
    memcpy(&e[4], &t, 4);
}
static uint32_t at(int slot) { uint32_t t; memcpy(&t, &b[slot * 8 + 4], 4); return t; }

static int move_survives(void)
{
    for (int i = 1; i < SHADOW_MIDI_IN_SLOTS && b[i * 8]; i++)
        if ((int32_t)(at(i) - at(i - 1)) < 0) return 0;
    return 1;
}

int main(void)
{
    /* Two pads held on a layout; a screen takes one release, the other pad
     * reports pressure in the same frame. */
    uint8_t map[PAD_LAYOUT_PADS];
    pad_layout_state_t s;
    pad_layout_state_init(&s);
    pad_layout_build(map, PAD_LAYOUT_MPC, PAD_LAYOUT_F_BOTH_HANDS, NULL);
    put(0, 0x90, 68, 100, 5000); put(1, 0x90, 69, 100, 5001);
    pad_layout_rewrite(&s, map, 3u, b, sizeof b);
    memset(b, 0, sizeof b);
    put(0, 0xA0, 69, 40, 6000);
    pad_layout_rewrite(&s, map, 2u, b, sizeof b);
    CHECK(b[8] == 0x08 && at(1) == 0, "the withheld release is appended, untimed");
    CHECK(!move_survives(), "which is what Move aborts on");
    CHECK(shadow_midi_in_order_times(b) == 1 && at(1) == 6000 && move_survives(), "it takes the time before it");

    /* Equal times, and frames of untimed events only, are left alone. */
    memset(b, 0, sizeof b);
    put(0, 0x80, 68, 0, 7000); put(1, 0x90, 68, 90, 7000);
    CHECK(shadow_midi_in_order_times(b) == 0, "equal times stay");
    put(0, 0x90, 68, 90, 0); put(1, 0x90, 69, 90, 0);
    CHECK(shadow_midi_in_order_times(b) == 0 && at(0) == 0 && at(1) == 0, "untimed events stay");

    /* An untimed event first does not touch a timed one, however large. */
    put(0, 0x90, 68, 90, 0); put(1, 0x90, 69, 90, 0xF0000000u);
    CHECK(shadow_midi_in_order_times(b) == 0 && at(1) == 0xF0000000u, "a large first time stays");

    /* The hardware clock wrapping is not a step back. */
    put(0, 0x90, 68, 90, 0xFFFFFFF0u); put(1, 0x90, 69, 90, 8);
    CHECK(shadow_midi_in_order_times(b) == 0 && at(1) == 8, "a wrapped time stays");

    /* A late event and a whole run of untimed ones. */
    put(0, 0x90, 68, 90, 9000); put(1, 0x90, 69, 90, 8999);
    put(2, 0x80, 0, 0, 0); put(3, 0x80, 7, 0, 0); put(4, 0x90, 70, 90, 9001);
    CHECK(shadow_midi_in_order_times(b) == 3 && at(3) == 9000 && at(4) == 9001, "each takes the last good time");

    /* A full buffer is bounded; the status word behind it is not ours. */
    for (int i = 0; i < SHADOW_MIDI_IN_SLOTS; i++) put(i, 0x90, 68, 1, (uint32_t)(100 - i));
    CHECK(shadow_midi_in_order_times(b) == SHADOW_MIDI_IN_SLOTS - 1 && move_survives(), "a full buffer");
    CHECK(shadow_midi_in_order_times(NULL) == 0, "no buffer");

    if (fails) { fprintf(stderr, "%d check(s) failed\n", fails); return 1; }
    printf("PASS test_midi_in_order_times\n");
    return 0;
}
