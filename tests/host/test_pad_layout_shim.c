/* pad_layout_shim.c: when a layout applies, and where Move's lights go. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pad_layout.h"
#include "pad_layout_shim.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d ", __func__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
static shadow_control_t c;
static uint8_t out[80]; static int len;
static int hw[32][2];                       /* the surface: status, value */

static void start(int id, int flags)
{
    pad_layout_reset(); memset(&c, 0, sizeof c); memset(hw, 0, sizeof hw);
    c.move_ui_mode = 2; c.pad_layout_id = (uint8_t)id; c.pad_layout_flags = (uint8_t)flags;
    pad_layout_set_drum_track(1); memset(out, 0, sizeof out); len = 0;
}
static void move_lights(int note, int st, int v) { out[len] = (uint8_t)(st >> 4); out[len+1] = (uint8_t)st; out[len+2] = (uint8_t)note; out[len+3] = (uint8_t)v; len += 4; }
static void schwung_lights(int note, int v) { for (int i = 0; i < 80; i += 4) if (!out[i]) { out[i]=9; out[i+1]=0x90; out[i+2]=(uint8_t)note; out[i+3]=(uint8_t)v; return; } }
static void finish(void)
{
    int used = 0;
    pad_layout_leds_final(out, 80);
    for (int i = 0; i < 80; i += 4) if (out[i]) {
        used++;
        if (out[i+2] >= 68 && out[i+2] <= 99) { hw[out[i+2]-68][0] = out[i+1]; hw[out[i+2]-68][1] = (out[i+1] & 0xF0) == 0x80 ? 0 : out[i+3]; }
    }
    CHECK(used <= 20, "frame overfull"); memset(out, 0, sizeof out); len = 0;
}
static void frame(void) { pad_layout_leds_out(&c, out, 80, 0); finish(); }
static void settle(void) { for (int i = 0; i < 6; i++) frame(); }
/* Move paints its sixteen pads, colour 10 + cell. */
static void move_paints(void) { for (int cell = 1; cell <= 16; cell++) { move_lights(68 + pad_layout_cell_pad((uint8_t)cell), 0x90, 10 + cell); if (cell % 8 == 0) frame(); } }
static int laid_out(int id, int flags)
{
    uint8_t m[32]; pad_layout_build(m, id, (uint8_t)flags, NULL);
    for (int p = 0; p < 32; p++) { const int want = m[p] <= 16 ? 10 + m[p] : 0; if (p % 8 > 3 && m[p] > 16) continue; if (hw[p][1] != want) return 0; }
    return 1;
}
static int press(int note)                  /* the note Move gets, 0 = none */
{
    uint8_t in[248] = { 9, 0x90, (uint8_t)note, 99, 1, 0, 0, 0 };
    pad_layout_scan_raw(in, 248); pad_layout_rewrite_in(&c, in, 248);
    const int got = in[0] ? in[2] : 0;
    uint8_t up[248] = { 8, 0x80, (uint8_t)note, 0, 1, 0, 0, 0 };
    pad_layout_scan_raw(up, 248); pad_layout_rewrite_in(&c, up, 248);
    CHECK((up[0] ? up[2] : 0) == got, "release of %d", note);
    return got;
}
static void test_only_on_a_drum_rack_in_note_view(void)
{
    start(PAD_LAYOUT_MPC, 1);
    CHECK(press(69) == 70 && press(73) == 70, "laid out");
    c.move_ui_mode = 1; CHECK(press(69) == 69, "session: clips");
    c.move_ui_mode = 3; CHECK(press(69) == 69, "set overview: sets");
    c.move_ui_mode = 0; CHECK(press(69) == 69, "unknown view");
    c.move_ui_mode = 2; pad_layout_set_drum_track(0); CHECK(press(69) == 69, "melodic track");
    pad_layout_set_drum_track(-1); CHECK(press(69) == 69, "unknown track");
    pad_layout_set_drum_track(1); c.overtake_mode = 2; CHECK(press(69) == 69, "a tool");
}
static void test_lights_follow_the_sounds(void)
{
    start(PAD_LAYOUT_MPC, 3); move_paints(); settle(); CHECK(laid_out(PAD_LAYOUT_MPC, 3), "painted");
    move_lights(70, 0x99, 122); frame();           /* the snare pulses, both hands */
    CHECK(hw[1][0] == 0x99 && hw[1][1] == 122 && hw[6][0] == 0x99 && hw[6][1] == 122, "animation, same frame");
    move_lights(70, 0x80, 0); frame(); CHECK(!hw[1][1] && !hw[6][1], "off");
    frame(); pad_layout_leds_out(&c, out, 80, 0); int n = 0; for (int i = 0; i < 80; i++) n |= out[i]; CHECK(!n, "silent when nothing changes");
}
static void test_switching_repaints(void)
{
    start(PAD_LAYOUT_MPC, 1); move_paints(); settle();
    c.pad_layout_id = PAD_LAYOUT_FAMILIES; settle(); CHECK(laid_out(PAD_LAYOUT_FAMILIES, 1), "other layout");
    c.pad_layout_id = 0; c.pad_layout_flags = 0; settle();
    for (int p = 0; p < 32; p++) CHECK(hw[p][1] == (p % 8 < 4 ? 10 + p / 8 * 4 + p % 8 + 1 : 0), "off again, pad %d", p);
}
/* Seen on hardware: a track with 16 Pitches on kept the right half melodic. */
static void test_both_hands_wins_over_sixteen_pitches(void)
{
    start(PAD_LAYOUT_MPC, 1); move_paints();
    for (int p = 4; p < 8; p++) move_lights(68 + p, 0x90, 123);
    frame(); settle();
    CHECK(laid_out(PAD_LAYOUT_MPC, 1), "drums lit on both halves");
    CHECK(press(73) == 70, "the right snare is the snare");
    c.pad_layout_flags = 0; settle();
    CHECK(hw[4][1] == 123 && press(73) == 73 && press(69) == 70, "Both Hands off: Move's pitches are back");
}
static void test_a_screen_puts_moves_picture_back(void)
{
    start(PAD_LAYOUT_MPC, 1); move_paints(); settle();
    c.pad_block = 1; pad_layout_leds_out(&c, out, 80, 0);
    for (int p = 0; p < 8; p++) schwung_lights(68 + p, 3);
    finish();
    move_lights(70, 0x90, 77); frame(); CHECK(hw[1][1] == 3, "the keyboard keeps its pads");
    c.pad_block = 0; pad_layout_leds_out(&c, out, 80, 0);
    for (int p = 0; p < 8; p++) schwung_lights(68 + p, 10 + p);
    finish(); settle();
    CHECK(hw[1][1] == 77 && hw[5][1] == 77 && hw[0][1] == 11, "ours again");
}
static void test_a_module_learns_the_sound_not_the_finger(void)
{
    start(PAD_LAYOUT_MPC, 1);
    CHECK(pad_layout_observed(&c, 69, 1) == 70 && pad_layout_observed(&c, 73, 1) == 70, "press");
    uint8_t in[248] = { 9, 0x90, 69, 99, 1 };
    pad_layout_scan_raw(in, 248); pad_layout_rewrite_in(&c, in, 248);
    c.move_ui_mode = 1;
    CHECK(pad_layout_observed(&c, 69, 0) == 70, "its release, the layout gone");
    CHECK(pad_layout_observed(&c, 71, 1) == 71, "no layout, no change");
}
static void test_off_changes_nothing(void)
{
    start(0, 0); srand(3);
    for (int f = 0; f < 5000; f++) {
        uint8_t was[80], in[248] = {0}, w2[248];
        for (int i = 0; i < 80; i++) out[i] = (uint8_t)(rand() % 3 ? 0 : rand());
        for (int i = 0; i < 5; i++) { in[i*8] = 9; in[i*8+1] = 0x90; in[i*8+2] = (uint8_t)(f % 2 ? 100 + i : 20 + i); in[i*8+3] = 1; in[i*8+4] = 1; }
        memcpy(was, out, 80); memcpy(w2, in, 248);
        pad_layout_leds_out(&c, out, 80, 0); pad_layout_leds_final(out, 80); pad_layout_rewrite_in(&c, in, 248);
        CHECK(!memcmp(was, out, 80) && !memcmp(w2, in, 248), "frame %d", f); if (fails) return;
    }
}
static void test_rgb(void)
{
    start(PAD_LAYOUT_MPC, 1);
    const uint8_t x[24] = { 4,0xF0,0,0x21, 4,0x1D,1,1, 4,0x3B,0,70, 4,1,0,2, 4,0,3,0, 5,0xF7,0,0 };
    memcpy(out, x, 24); pad_layout_leds_out(&c, out, 80, 0);
    int seen = 0; for (int i = 0; i + 24 <= 80; i += 4) if (out[i+1] == 0xF0) seen |= out[i+11] == 69 ? 1 : out[i+11] == 73 ? 2 : 4;
    CHECK(seen == 3, "both snares, %d", seen);
}
int main(void)
{
    test_only_on_a_drum_rack_in_note_view(); test_lights_follow_the_sounds(); test_switching_repaints();
    test_both_hands_wins_over_sixteen_pitches(); test_a_screen_puts_moves_picture_back(); test_a_module_learns_the_sound_not_the_finger();
    test_off_changes_nothing(); test_rgb();
    if (fails) { printf("%d failed\n", fails); return 1; }
    puts("PASS test_pad_layout_shim"); return 0;
}
