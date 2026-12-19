#!/usr/bin/env bash
# Slot mute/solo follows Move's tracks at set load: src/shared/song_mix.mjs.
# Fixtures are shaped from real Song.abl files (firmware 2.1.x).
set -euo pipefail
cd "$(dirname "$0")/../.."

node --input-type=module -e '
import { songMixState, songMixParamValue, songOutsideSolo } from "./src/shared/song_mix.mjs";
let fails = 0;
const eq = (got, want, what) => {
    if (JSON.stringify(got) !== JSON.stringify(want)) {
        console.log("FAIL:", what, JSON.stringify(got), "want", JSON.stringify(want));
        fails++;
    }
};
const mixer = (speakerOn, solo) => ({ pan: 0, "solo-cue": solo, speakerOn, volume: 0, sends: [] });
const song = (...m) => ({ tracks: m.map(x => ({ name: "", mixer: x, devices: [] })) });

eq(songMixState(song(mixer(false, false), mixer(true, false), mixer(true, false), mixer(true, false))),
   { muted: [1,0,0,0], soloed: [0,0,0,0] }, "track 1 muted (Set 5)");
eq(songMixState(song(mixer(true, true), mixer(true, false), mixer(true, false), mixer(true, false))),
   { muted: [0,0,0,0], soloed: [1,0,0,0] }, "track 1 soloed (Set 3)");
eq(songMixState(song(mixer(true, false), mixer(true, true), mixer(true, true), mixer(true, false))),
   { muted: [0,0,0,0], soloed: [0,1,1,0] }, "two solos kept, not made exclusive");

/* the object form a truthiness test reads as unmuted */
eq(songMixState(song(mixer(true, false), mixer(true, false),
                     mixer({ value: false, presetValue: true }, false), mixer(true, false))),
   { muted: [0,0,1,0], soloed: [0,0,0,0] }, "speakerOn object form is muted");

/* a drum cell muted deeper in track 0 is not the track */
const s = song(mixer(true, false), mixer(true, false), mixer(true, false), mixer(true, false));
s.tracks[0].devices = [{ chains: [{ devices: [{ chains: [{ mixer: mixer({ value: false, presetValue: true }, false) }] }] }] }];
eq(songMixState(s), { muted: [0,0,0,0], soloed: [0,0,0,0] }, "drum-cell mute is not a track mute");

/* no whole answer -> no answer */
eq(songMixState(null), null, "null");
eq(songMixState({}), null, "no tracks");
eq(songMixState(song(mixer(true, false), mixer(true, false), mixer(true, false))), null, "three tracks");
eq(songMixState(song(mixer(true, false), mixer(true, false), mixer(undefined, false), mixer(true, false))),
   null, "a track without speakerOn");

/* Sets with 8 tracks: tracks 1-4 feed the slots, a solo on 5-8 is
 * the outside-solo flag. */
const on = mixer(true, false);
const s8 = song(mixer(false, false), on, mixer(true, true), on, mixer(true, true), on, mixer(false, false), on);
eq(songMixState(s8), { muted: [1,0,0,0], soloed: [0,0,1,0] }, "8 tracks: slots from tracks 1-4");
eq(songOutsideSolo(s8), 1, "8 tracks: track 5 soloed");
eq(songOutsideSolo(song(on, on, on, on, on, on, on, mixer({ value: true, presetValue: false }, true))), 1,
   "8 tracks: track 8 soloed");
eq(songOutsideSolo(song(on, on, on, mixer(true, true), on, on, on, on)), 0, "8 tracks: only a slot track soloed");
eq(songOutsideSolo(song(on, on, on, on, on, mixer(true, true))), 1, "6 tracks: track 6 soloed");
eq(songOutsideSolo(song(on, on, on, mixer(true, true))), 0, "4 tracks: never");
eq(songOutsideSolo(song(on, on, on, on, on, on, on, on, mixer(true, true))), 0, "a ninth track is not read");
eq(songOutsideSolo(null), 0, "null");
eq(songOutsideSolo({ tracks: [on, on, on, on, null] }), 0, "a missing track");

eq(songMixParamValue({ muted: [1,0,0,1], soloed: [0,1,0,0] }), "1 0 0 1 0 1 0 0", "wire form");

if (fails) { console.log(fails + " failure(s)"); process.exit(1); }
console.log("test_song_mix: all passed");
'
