/* pad_layout.h: layouts, presses, releases and the MIDI_IN rewrite. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pad_layout.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d ", __func__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
#define BYTES 248
#define BOTH PAD_LAYOUT_F_BOTH_HANDS
#define MIRR PAD_LAYOUT_F_MIRROR

static uint8_t buf[BYTES]; static int len;
static void clear(void) { memset(buf, 0, sizeof buf); len = 0; }
static void put(uint8_t st, uint8_t d1, uint8_t d2, uint32_t ts)
{
    buf[len] = st >> 4; buf[len + 1] = st; buf[len + 2] = d1; buf[len + 3] = d2;
    memcpy(&buf[len + 4], &ts, 4); len += 8;
}
static int count(void) { int n = 0; while (n * 8 < BYTES && buf[n * 8]) n++; return n; }
static int is(int i, uint8_t st, uint8_t d1, uint8_t d2)
{ return buf[i*8] == st >> 4 && buf[i*8+1] == st && buf[i*8+2] == d1 && buf[i*8+3] == d2; }

static void test_every_preset_keeps_every_sound(void)
{
    for (int id = 0; id < PAD_LAYOUT_CUSTOM; id++)
        for (int f = 0; f < 4; f++) {
            uint8_t m[32]; int l[17] = {0}, r[17] = {0};
            pad_layout_build(m, id, (uint8_t)f, NULL);
            for (int p = 0; p < 32; p++) if (m[p] <= 16) (p % 8 < 4 ? l : r)[m[p]]++;
            for (int c = 1; c <= 16; c++) {
                CHECK(l[c] == 1, "layout %d left cell %d", id, c);
                CHECK(r[c] == ((f & BOTH) ? 1 : 0), "layout %d right cell %d", id, c);
            }
        }
}
static void test_default_is_moves_own(void)
{
    uint8_t m[32];
    CHECK(!pad_layout_build(m, PAD_LAYOUT_MOVE, 0, NULL), "off must be off");
    CHECK(!pad_layout_build(m, PAD_LAYOUT_MOVE, MIRR, NULL), "mirror alone does nothing");
    for (int p = 0; p < 32; p++) CHECK(pad_layout_target(m, p) == p, "pad %d", p);
    CHECK(!pad_layout_build(m, 99, 0, NULL) && !pad_layout_build(m, PAD_LAYOUT_CUSTOM, 0, NULL), "bad input");
}
static void test_halves(void)
{
    uint8_t m[32];
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH, NULL);
    CHECK(m[0] == 1 && m[1] == 3 && m[2] == 7 && m[3] == 11, "mpc bottom row");
    for (int p = 0; p < 32; p++) if (p % 8 > 3) CHECK(m[p] == m[p - 4], "copy %d", p);
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH | MIRR, NULL);
    for (int r = 0; r < 4; r++) for (int c = 0; c < 8; c++) CHECK(m[r*8+c] == m[r*8+7-c], "mirror %d,%d", r, c);
}
static void test_custom(void)
{
    uint8_t m[32], c[32];
    memset(c, PAD_CELL_FOLLOW, sizeof c);
    c[0] = 5; c[1] = PAD_CELL_SILENT; c[2] = 200; c[4] = 9;
    pad_layout_build(m, PAD_LAYOUT_CUSTOM, BOTH, c);
    CHECK(m[0] == 5 && m[1] == 0 && m[2] == 3 && m[3] == 4, "left, junk falls back");
    CHECK(m[4] == 9 && m[5] == 0 && m[6] == 3, "right: its own, then follows");
    pad_layout_build(m, PAD_LAYOUT_CUSTOM, 0, c);
    CHECK(m[4] == PAD_CELL_NATIVE, "right is Move's without Both Hands");
}
static void test_two_hands_on_one_sound(void)
{
    uint8_t m[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH, NULL);
    clear(); put(0x90, 69, 90, 1); put(0x90, 73, 80, 2);          /* snare L, snare R */
    pad_layout_rewrite(&s, m, 1u << 1 | 1u << 5, buf, BYTES);
    CHECK(count() == 3 && is(0, 0x90, 70, 90) && is(1, 0x80, 70, 0) && is(2, 0x90, 70, 80), "release between");
    clear(); put(0xA0, 69, 50, 3); put(0xA0, 73, 60, 3);
    pad_layout_rewrite(&s, m, 1u << 1 | 1u << 5, buf, BYTES);
    CHECK(count() == 1 && is(0, 0xA0, 70, 60), "pressure from the last finger");
    clear(); put(0x80, 69, 0, 4);
    pad_layout_rewrite(&s, m, 1u << 5, buf, BYTES);
    CHECK(count() == 0, "first finger up: still held");
    clear(); put(0x80, 73, 0, 5);
    pad_layout_rewrite(&s, m, 0, buf, BYTES);
    CHECK(count() == 1 && is(0, 0x80, 70, 0), "last finger up");
}
static void test_release_follows_the_press(void)
{
    uint8_t m[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH, NULL);
    clear(); put(0x90, 69, 90, 1); pad_layout_rewrite(&s, m, 2, buf, BYTES);
    clear(); put(0x80, 69, 0, 2); pad_layout_rewrite(&s, NULL, 0, buf, BYTES);
    CHECK(count() == 1 && is(0, 0x80, 70, 0), "layout gone mid-hold");
    clear(); put(0x90, 69, 90, 3); pad_layout_rewrite(&s, NULL, 2, buf, BYTES);
    CHECK(count() == 1 && is(0, 0x90, 69, 90), "plain press");
    clear(); put(0x80, 69, 0, 4); pad_layout_rewrite(&s, m, 0, buf, BYTES);
    CHECK(count() == 1 && is(0, 0x80, 69, 0), "layout arrived mid-hold");
}
static void test_withheld_release(void)
{
    uint8_t m[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH, NULL);
    clear(); put(0x90, 69, 90, 1); pad_layout_rewrite(&s, m, 2, buf, BYTES);
    clear(); put(0xB0, 71, 1, 2); pad_layout_rewrite(&s, m, 0, buf, BYTES);
    CHECK(count() == 2 && is(0, 0xB0, 71, 1) && is(1, 0x80, 70, 0), "released by the surface");
}
static void test_untouched(void)
{
    uint8_t m[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    pad_layout_build(m, PAD_LAYOUT_MPC, BOTH, NULL);
    clear(); put(0x90, 69, 90, 0); put(0x90, 20, 90, 1); put(0xB0, 69, 1, 1);
    buf[len] = 0x29; buf[len+1] = 0x90; buf[len+2] = 69; buf[len+3] = 9; buf[len+4] = 1; len += 8;
    uint8_t was[BYTES]; memcpy(was, buf, BYTES);
    pad_layout_rewrite(&s, m, 0, buf, BYTES);
    CHECK(!memcmp(was, buf, BYTES), "injected, step, CC and external events");
}
static void test_silent_pad(void)
{
    uint8_t m[32], c[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    memset(c, PAD_CELL_FOLLOW, sizeof c); c[0] = 0;
    pad_layout_build(m, PAD_LAYOUT_CUSTOM, 0, c);
    clear(); put(0x90, 68, 90, 1); put(0xA0, 68, 9, 1); put(0x80, 68, 0, 1); put(0x90, 69, 7, 1);
    pad_layout_rewrite(&s, m, 2, buf, BYTES);
    CHECK(count() == 1 && is(0, 0x90, 69, 7), "silent, and no hole left in the list");
}
/* Random playing with layout changes: every Move pad alternates press and
 * release, and everything is up once every finger is. */
static void test_random_playing_never_sticks(void)
{
    srand(7);
    uint8_t m[32]; pad_layout_state_t s; pad_layout_state_init(&s);
    uint32_t down = 0; int sounding[128] = {0}; const uint8_t *map = NULL;
    for (int f = 0; f < 200000; f++) {
        const int last = f >= 199000;
        if (rand() % 50 == 0) {
            map = pad_layout_build(m, rand() % PAD_LAYOUT_CUSTOM, (uint8_t)(rand() % 4), NULL) ? m : NULL;
        }
        clear();
        for (int k = rand() % 6; k > 0; k--) {
            const int p = rand() % 32;
            if (down >> p & 1) { down &= ~(1u << p); if (rand() % 20) put(0x80, (uint8_t)(68 + p), 0, 1); }
            else if (!last) { down |= 1u << p; put(0x90, (uint8_t)(68 + p), 64, 1); }
        }
        pad_layout_rewrite(&s, map, down, buf, BYTES);
        for (int i = 0; i < count(); i++) {
            const uint8_t st = buf[i*8+1] & 0xF0, n = buf[i*8+2];
            if (st == 0x90) { CHECK(!sounding[n], "frame %d: %d pressed twice", f, n); sounding[n] = 1; }
            if (st == 0x80) { CHECK(sounding[n], "frame %d: %d released twice", f, n); sounding[n] = 0; }
        }
        if (fails > 5) return;
    }
    CHECK(down == 0, "test did not lift every finger");
    for (int n = 0; n < 128; n++) CHECK(!sounding[n], "%d hangs", n);
}
int main(void)
{
    test_every_preset_keeps_every_sound(); test_default_is_moves_own(); test_halves(); test_custom();
    test_two_hands_on_one_sound(); test_release_follows_the_press(); test_withheld_release();
    test_untouched(); test_silent_pad(); test_random_playing_never_sticks();
    if (fails) { printf("%d failed\n", fails); return 1; }
    puts("PASS test_pad_layout"); return 0;
}
