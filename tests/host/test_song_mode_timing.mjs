/* Song Mode must get every track's next clip to Move before the bar line.
 *
 * Runs the real ui.js against a model of Move: the transport starts on the
 * third Play press and sends 24 PPQN clock at Move's actual tempo, which need
 * not match the tempo stored in Song.abl. A press that misses the bar line
 * starts its clip a whole bar late, which is what was reported: track 4 late
 * after a 4x2 step. */
import fs from "node:fs";
import vm from "node:vm";

const root = new URL("../../", import.meta.url);
const uiPath = process.argv[2] || new URL("src/modules/tools/song-mode/ui.js", root);
const ui = fs.readFileSync(uiPath, "utf8")
    .replace(/import\s*\{[^}]*\}\s*from\s*'[^']+';/g, "");
const constants = fs.readFileSync(new URL("src/shared/constants.mjs", root), "utf8")
    .replace(/export\s+(const|let|function)/g, "$1")
    .replace(/export\s*\{[^}]*\};?/g, "");

const PLAY_CC = 85;
let failures = 0;
function check(ok, msg) { if (!ok) { failures++; console.log("FAIL: " + msg); } }

function makeSong(steps, repeats) {
    return Array.from({ length: steps }, (_, i) => {
        const c = i % 8;
        return { pads: [c, c, c, c], repeats, barLengthMode: "longest", customBars: 1 };
    });
}

/* Returns, per step after the first, how many ms before its bar line each
 * track's press reached Move. clock:false = Move's transport is never seen.
 * startDelayMs: Move waits for a Link bar line before its transport starts. */
function run({ fileBpm, moveBpm, entries, clock = true, restartAtMs = 0, startDelayMs = 0, tickHz = 60 }) {
    let now = 1e6, startAt = null, startedAt = null, plays = 0;
    const presses = [];
    const pulseMs = 60000 / moveBpm / 24;
    const clip = { clip: { region: { loop: { isEnabled: true, start: 0, end: 16 } } } };
    const song = { tempo: fileBpm, tracks: Array(4).fill({ clipSlots: Array(8).fill(clip) }) };
    const nop = () => {};
    const g = {
        console: { log: nop },
        Date: { now: () => Math.floor(now) },
        host_read_file: (p) =>
            p.endsWith("active_set.txt") ? "uuid\nSet\n" :
            p.endsWith("Song.abl") ? JSON.stringify(song) :
            p.endsWith("song_mode.json") ? JSON.stringify({ entries, tailBars: 2 }) : null,
        host_file_exists: () => true,
        host_write_file: nop,
        shadow_get_move_ui_mode: () => 1,
        shadow_get_overlay_state: () => ({
            transportPlaying: clock && startedAt !== null ? 1 : 0,
            /* The first clock is the downbeat, so the count is 1 there. */
            transportPulses: clock && startedAt !== null
                ? Math.floor((now - startedAt) / pulseMs) + 1 : 0
        }),
        move_midi_inject_to_move: (bytes) => {
            for (let i = 0; i < bytes.length; i += 4) {
                const [, status, d1, d2] = bytes.slice(i, i + 4);
                if (status === 0xB0 && d1 === PLAY_CC && d2 === 127 && ++plays === 3) startAt = now + startDelayMs;
                if (status === 0x90 && d2 > 0) presses.push({ at: now, note: d1 });
            }
        }
    };
    for (const f of ["clear_screen", "print", "fill_rect", "drawMessageOverlay", "announce",
        "announceMenuItem", "announceParameter", "announceView", "announceOverlay",
        "isCapacitiveTouchMessage", "decodeDelta", "move_midi_internal_send",
        "host_mute_move_audio", "host_wake_all_slots"]) g[f] = nop;
    g.globalThis = g;
    vm.createContext(g);
    vm.runInContext(constants + "\n" + ui +
        "\n;globalThis.__start = () => startPlayback(true);" +
        "\n;globalThis.__state = () => playbackState;", g);
    g.init();
    g.__start();

    const barMs = 240000 / moveBpm;
    const bars = entries.map((e) => 4 * e.repeats);
    const limit = now + 10000 + bars.reduce((a, b) => a + b, 0) * barMs * 1.2;
    let restarted = false;
    while (now < limit && g.__state() === "playing") {
        if (restartAtMs && !restarted && startedAt !== null && now - startedAt >= restartAtMs) {
            startedAt = now;
            restarted = true;
        }
        if (startedAt === null && startAt !== null && now >= startAt) startedAt = now;
        g.tick();
        now += 1000 / tickHz;
    }
    check(g.__state() === "stopped", "song did not end");

    const later = presses.slice(4);
    check(later.length === 4 * (entries.length - 1), "expected one press per track per step, got " + later.length);
    const leads = [];
    let bar = 0;
    for (let s = 1; s < entries.length; s++) {
        bar += bars[s - 1];
        leads.push(later.slice((s - 1) * 4, s * 4).map((p) => startedAt + bar * barMs - p.at));
    }
    return leads;
}

/* One beat of lead, give or take a UI tick, a clock pulse and the inject throttle. */
function checkLeads(name, leads, moveBpm) {
    const beat = 60000 / moveBpm;
    leads.forEach((step, i) => {
        step.forEach((lead, t) => check(lead > beat * 0.6 && lead <= beat + 1,
            `${name}: step ${i + 2} track ${t + 1} pressed ${lead.toFixed(0)} ms before the bar line (beat = ${beat.toFixed(0)} ms)`));
        check(new Set(step).size === 1, `${name}: step ${i + 2} tracks were not pressed together`);
    });
}

for (const bpm of [60, 90, 120, 140, 174, 200]) {
    checkLeads(`${bpm} BPM, 24 x 4x2`, run({ fileBpm: bpm, moveBpm: bpm, entries: makeSong(24, 2) }), bpm);
}
for (const [fileBpm, moveBpm] of [[120, 122], [120, 90], [120, 174], [90, 120]]) {
    checkLeads(`file ${fileBpm}, Move ${moveBpm}`, run({ fileBpm, moveBpm, entries: makeSong(6, 2) }), moveBpm);
}
/* Transport restarted 3 s into the first step: that step starts over. */
checkLeads("restart", run({ fileBpm: 120, moveBpm: 120, entries: makeSong(3, 2), restartAtMs: 3000 }), 120);

/* Move starts up to a bar late, and the tick can run far above 60 Hz. Giving up
 * on the transport too early drops back to the drifting wall clock. */
for (const [fileBpm, moveBpm, startDelayMs] of [[116, 120, 1900], [60, 60, 3900], [30, 30, 7900]]) {
    checkLeads(`Move ${moveBpm}, start ${startDelayMs} ms late`,
        run({ fileBpm, moveBpm, entries: makeSong(4, 2), startDelayMs, tickHz: 240 }), moveBpm);
}

/* No transport seen: the wall clock still plays the song to its end. */
run({ fileBpm: 120, moveBpm: 120, entries: makeSong(3, 1), clock: false });

if (failures) { console.log(failures + " failure(s)"); process.exit(1); }
console.log("PASS: Song Mode presses all four tracks together, one beat before each bar line");
