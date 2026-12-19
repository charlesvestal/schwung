/* la_extra_tracks.h -- Move's tracks 5-8 in the Move->Schwung rebuild.
 *
 * Under rebuild_from_la the shim zeroes Move's mailbox and rebuilds it from
 * per-track Link Audio. Tracks 1-4 go through the four shadow slots. A Move
 * set can have more than 4 tracks, and tracks 5 and up belong to no slot: they are summed
 * into the rebuild DRY, at unity -- Link Audio is already post-fader and
 * post-mute on Move's side, exactly like the Move part of a slot track.
 *
 * Before this they had no ring at all, so tracks past 4 were lost
 * in Move->Schwung with nothing logged.
 *
 * On a 4-track set no ring 4-7 is ever written, every `valid` is 0, and this
 * adds nothing: the rebuild is byte-identical to the 4-track one.
 *
 * Pure C, no allocation, so tests/host can drive it. Runs on the SPI callback.
 */
#ifndef LA_EXTRA_TRACKS_H
#define LA_EXTRA_TRACKS_H

#include <stdint.h>

#define LA_EXTRA_TRACKS_MAX 8

/* Add every valid track to `acc` (the int32 rebuild sum) in one pass over the
 * block. When `dry_out` is non-NULL it receives the same sum clamped to int16:
 * the Move stem, which under Move->Schwung holds exactly these tracks. Returns
 * how many tracks were summed; 0 means `acc` and `dry_out` were not touched. */
static inline int la_sum_extra_tracks(int32_t *acc, int16_t *dry_out,
                                      const int16_t *const *tracks,
                                      const int *valid, int n, int samples)
{
    const int16_t *live[LA_EXTRA_TRACKS_MAX];
    int m = 0;
    for (int t = 0; t < n && m < LA_EXTRA_TRACKS_MAX; t++)
        if (valid[t] && tracks[t]) live[m++] = tracks[t];
    if (m == 0) return 0;

    for (int i = 0; i < samples; i++) {
        int32_t v = 0;
        for (int k = 0; k < m; k++) v += live[k][i];
        acc[i] += v;
        if (dry_out)
            dry_out[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }
    return m;
}

#endif /* LA_EXTRA_TRACKS_H */
