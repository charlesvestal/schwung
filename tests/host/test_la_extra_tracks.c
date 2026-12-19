/*
 * Move->Schwung on a set with 8 tracks: tracks 5-8 have no shadow slot, and before
 * this they had no Link Audio ring either, so the rebuild (which zeroes Move's
 * mix and refills it from per-track Link Audio) silently dropped them.
 *
 * la_sum_extra_tracks() adds them to the rebuild sum dry, at unity. Pinned:
 *   - a 4-track set (no ring 4-7 ever written) leaves the sum UNTOUCHED, so the
 *     rebuild is byte-identical to before;
 *   - each present track is summed exactly, unclamped into the int32 sum and
 *     clamped into the Move stem.
 * The shim wiring (gate counts tracks 1-4 only) is pinned by
 * test_la_extra_tracks_wiring.sh.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "link_audio.h"
#include "la_extra_tracks.h"

static int fails = 0;
static void check(int cond, const char *what) {
    printf("  %-4s %s\n", cond ? "ok:" : "FAIL", what);
    if (!cond) fails++;
}

#define S 256                                   /* 128 stereo frames */
#define NX (LINK_AUDIO_IN_TRACK_COUNT - 4)      /* tracks 5-8 */

static int16_t trk[NX][S];
static const int16_t *ptrs[NX];

static void fill(void) {
    for (int t = 0; t < NX; t++) {
        ptrs[t] = trk[t];
        for (int i = 0; i < S; i++) trk[t][i] = (int16_t)((t + 1) * 100 + (i % 17) - 8);
    }
}

int main(void) {
    printf("link audio tracks 5-8\n");
    fill();
    check(NX == 4, "four tracks sit past the four slots (rings 4-7)");

    /* --- 4-track set: nothing valid, nothing touched ------------------------ */
    {
        int32_t acc[S], ref[S];
        int16_t dry[S];
        for (int i = 0; i < S; i++) acc[i] = ref[i] = i * 37 - 4000;
        memset(dry, 0x5A, sizeof(dry));
        int valid[NX] = {0, 0, 0, 0};
        int n = la_sum_extra_tracks(acc, dry, ptrs, valid, NX, S);
        check(n == 0, "4-track set: no track summed");
        check(memcmp(acc, ref, sizeof(acc)) == 0, "4-track set: rebuild sum byte-identical");
        int untouched = 1;
        for (int i = 0; i < S; i++) if (dry[i] != (int16_t)0x5A5A) untouched = 0;
        check(untouched, "4-track set: Move stem buffer not written (stem stays INVALID)");
    }

    /* --- a set with 8 tracks: all four summed ------------------------------- */
    {
        int32_t acc[S];
        int16_t dry[S];
        for (int i = 0; i < S; i++) acc[i] = 1000;
        int valid[NX] = {1, 1, 1, 1};
        int n = la_sum_extra_tracks(acc, dry, ptrs, valid, NX, S);
        int ok_acc = 1, ok_dry = 1;
        for (int i = 0; i < S; i++) {
            int32_t want = trk[0][i] + trk[1][i] + trk[2][i] + trk[3][i];
            if (acc[i] != 1000 + want) ok_acc = 0;
            if (dry[i] != want) ok_dry = 0;
        }
        check(n == 4, "8 tracks: four tracks summed");
        check(ok_acc, "tracks 5-8 added to the rebuild sum at unity");
        check(ok_dry, "Move stem holds exactly tracks 5-8");
    }

    /* --- only some present (e.g. one track's ring not yet active) ----------- */
    {
        int32_t acc[S] = {0};
        int valid[NX] = {0, 1, 0, 1};
        int n = la_sum_extra_tracks(acc, NULL, ptrs, valid, NX, S);
        int ok = 1;
        for (int i = 0; i < S; i++) if (acc[i] != trk[1][i] + trk[3][i]) ok = 0;
        check(n == 2 && ok, "only valid tracks are summed; NULL stem buffer is allowed");
    }

    /* --- headroom: the int32 sum is not clamped, the stem is ---------------- */
    {
        static int16_t loud[NX][S];
        const int16_t *lp[NX];
        for (int t = 0; t < NX; t++) {
            lp[t] = loud[t];
            for (int i = 0; i < S; i++) loud[t][i] = (i & 1) ? -30000 : 30000;
        }
        int32_t acc[S] = {0};
        int16_t dry[S];
        int valid[NX] = {1, 1, 1, 1};
        la_sum_extra_tracks(acc, dry, lp, valid, NX, S);
        check(acc[0] == 120000 && acc[1] == -120000,
              "rebuild sum keeps headroom (soft clip happens once, later)");
        check(dry[0] == 32767 && dry[1] == -32768, "stem is clamped to int16");
    }

    if (fails) { printf("FAIL: %d\n", fails); return 1; }
    printf("PASS\n");
    return 0;
}
