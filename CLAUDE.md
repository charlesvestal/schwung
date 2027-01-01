# CLAUDE.md

Instructions for Claude Code when working with this repository.

Schwung is a framework for custom JavaScript and native DSP modules on Ableton Move hardware (pads, encoders, buttons, 128x64 1-bit display, audio I/O, MIDI via USB-A).

Keep this file, `docs/API.md`, `docs/MODULES.md`, and the user manual in `../schwung-catalog-site/manual.html` in sync with code changes (see Release Checklist).

**Four subsystems live in their own files and are NOT summarised here** — the knob
grid (`docs/PARAM_PAGES.md`), the shadow UI (`docs/SHADOW_UI.md`), the chain
contract (`docs/CHAIN.md`) and device measurement (`docs/DIAGNOSTICS.md`). What is
left behind for each is a short list of its most surprising rules, so that you know
to go and read the file **before** touching that code, not after. See Documentation
Index.

## Code Style

**C**: snake_case. Prefix module manager fns `mm_`, JS host bindings `js_`. Log with `mm:`, `host:`, `shim:` prefixes.
**JavaScript**: `.mjs` = shared ES modules, `.js` = UI modules. Host fns are `snake_case` (`host_load_module`).
**Naming**: Module IDs lowercase-hyphenated (`song-mode`). Param keys lowercase_underscored (`tail_bars`). LED colors PascalCase (`BrightRed`).

## Set Pages in Schwung Manager

See `docs/SET_PAGES.md` for the editor's lock and file contract with `set_pages/`.

- **A page switch moves folders only after Move has EXITED.** Move saves its
  open song on SIGTERM and ~10 s after a load, to whatever folder holds that
  slot; swapping first wrote the old page's song into the new page's Set
  (#764, three Sets lost). The thread records `pending_switch.txt` and the
  shim's CONSTRUCTOR does the swap, so that path may not call `host.*`.

## Build / Deploy

```bash
./scripts/build.sh           # Build with Docker
./scripts/package.sh         # Create schwung.tar.gz
./scripts/install.sh         # Deploy from GitHub release
./scripts/install.sh local   # Deploy from local build
./scripts/uninstall.sh       # Restore stock Move
```

**Deploy shortcut**: `./scripts/install.sh local --skip-modules --skip-confirmation` — **never scp individual files**. The install script handles setuid, symlinks, feature config, and service restart.

### install.sh REWRITES features.json, and a key it does not list was reset

Not merged — rewritten from a literal in the script, so **a key absent from that
literal reverted to its default on every single deploy.** Seven did:
`set_pages_enabled`, `midi_indicator_enabled`, `skipback_require_volume`,
`skipback_seconds`, `recall_quantize`, `metronome_mode`, `metronome_level` —
every one of them written to this file by `features_json_set()` in
`shadow_ui.c`, none of them listed. The symptom is a settings page that has
quietly gone back to its defaults after an update, which reads as *"the update
reset my settings"* rather than as an installer bug, and so was never filed as
one.

Enumerating the missing keys fixes it once and re-breaks it the next time
somebody adds a setting — which is exactly how it reached seven. **The rule is
inverted instead**: the script owns the six keys the INSTALLER decides (a CLI
flag can override them, or they migrate from a legacy name) and carries every
other line across verbatim, so a new setting is preserved from the day it is
first written. `tests/host/test_features_json_preserved.sh` lifts the merge out
of `install.sh` and runs it, and derives its key list from `shadow_ui.c` rather
than restating one.

Cross-compile via `${CROSS_PREFIX}gcc` for Move's ARM. See `BUILDING.md`.

### install.sh could skip the manager build in SILENCE

Its rebuild was guarded on `command -v go`, so on a machine with Docker but no
local Go the whole block evaluated to false and was skipped without a word --
the only warning sat on the build-FAILED branch, inside an `if` that never ran.
`install.sh local` then uploaded whatever `schwung-manager` was already in the
tarball and reported success, so a manager fix could be deployed, confirmed
deployed, and still not be running.

`scripts/build-manager.sh` is the single builder for all THREE callers (local
`go`, else a golang container, else a hard failure), and install.sh now FAILS
rather than warns: shipping a stale manager takes `SCHWUNG_ALLOW_STALE_MANAGER=1`,
which says so on the way past. Same defect class as the link sidecar's silent
skip -- a build step that can be skipped silently defeats every bisect after it.

**The third caller is `release.yml`, and it is the one that ships.** Fixing the
two local scripts and leaving the workflow's own `go build` in place would have
kept the copies free to disagree on exactly the path users take. Its tarball
check was `grep schwung-manager || echo "WARNING: ..."` — the same non-check
ci.yml condemns for link-subscriber — and now fails the release.

**CI could not have caught any of this**, which is why it went unnoticed: the
`cross-compile` job builds through Docker, where build.sh's manager block is
skipped by `/.dockerenv`, so the CI tarball never carried a manager for
anything to check. That job now builds one on the runner exactly as release.yml
does, checks it is aarch64 with the other artifacts, and verifies it reached the
tarball. `tests/host/test_manager_build_single_source.sh` pins the shape.

## Testing

Static/regression suite: `for t in tests/{host,shadow,store,build}/*.sh; do bash "$t"; done`
(~95 shell tests: source-invariant pins, compiled C units, node-run .mjs units).
**CI gates the `tests/host/` subset** — `.github/workflows/ci.yml` runs `host-tests`
(`make -C tests/host test` + all `tests/host/*.sh`, all green), `go`
(`schwung-manager`), and `cross-compile` (ARM64 Docker build) on every PR and push
to `main`. `main` is branch-protected: **all three checks are required and direct
pushes are blocked** — work on a branch and open a PR (see `CONTRIBUTING.md`;
install the fast local checks with `./scripts/install-hooks.sh`). The broader
`tests/{shadow,store,build}` suites are **not** run by CI — ~20 stale failures pin
since-moved code (see the cleanup review doc). On-hardware behavior is verified
manually.

**`gh pr merge` reports a failure it did not have when `main` is checked out in
a worktree.** The merge lands on GitHub, then `gh` tries to update the local
checkout and dies with `fatal: 'main' is already used by worktree at ...` —
which also skips `--delete-branch`, leaving the remote branch behind. Confirm
with `gh pr view <n> --json state,mergeCommit` rather than the exit status, and
delete the branch yourself. Re-running the merge on the strength of that error
is the actual hazard.

Enable the unified logger:

```bash
ssh ableton@move.local "touch /data/UserData/schwung/debug_log_on"
ssh ableton@move.local "tail -f /data/UserData/schwung/debug.log"
```

JS: `console.log()` (auto-routed) or import `shared/logger.mjs`. C: `LOG_DEBUG("source", "msg")` from `host/unified_log.h`. See `docs/LOGGING.md`.
**Device diagnostics — `docs/DIAGNOSTICS.md`.** On-device E2E
(`tools/pytest-schwung/`), OTLP span tracing, the param tally and the SPI frame
tally, each with its arming file. Read it before measuring anything on hardware:

- A late SPI frame is **never a gap — it is a BURST.** ablspi's IRQ is a counting
  semaphore, so an overrun queues and the next waits return immediately, replaying
  back-to-back. That shape gets attributed to somebody else's producer misbehaving.
- **`total_us` is not a load signal** — our work shrinks the driver's wait by the
  same amount. The old overrun counter fired on *every* frame: 43,986 in two
  minutes on an idle device.
- The tally stays **silent for ~20 s after arming**, which looks like a broken build.
- **`param-slow` is the OTHER always-on diagnostic, and it needs no flag.** A
  serve past 1000 us is logged with its KEY (`param-slow: set slot 0
  synth:module took 124.825 ms`). A module blocking in `set_param` is the
  steady state, not an anomaly, so the question is which key rather than
  whether to look — and twice the same defect cost a session for want of a
  name. **A single blown frame is invisible to the frame tally** (1 Hz
  aggregates, zero `LATE` lines for a 20 ms serve); `spi_timing`'s
  `param=avg/max` is what sees it.
- The **CPU usage page** (`/system/cpu`, schwung-manager, `/schwung-perf`) is the
  one diagnostic that is **always on** — its timing was already being collected
  unconditionally, so only its 1 Hz polling is armed, by a button, not a file.
  It shows two numbers (frame budget vs process CPU) that must never be added —
  modules are not processes, so a module's cost already sits inside
  `MoveOriginal`'s `/proc` percentage. MIDI FX are not separable and land in
  `proc_midi`.
- A **fork-parallel module** (JP-8000) hides from the frame budget — its DSP
  runs in child processes the CPU page can't find by name (`comm` is
  inherited; one child reported as `Audio Main/SPI`, same as six of
  MoveOriginal's own threads). Attribution walks the process **tree** minus
  the four shim helpers; ownership is `capabilities.forks_processes`, else a
  marked inference, else unattributed. Module identity is read from disk
  (`active_set.txt` → `chain.synth.module`), not the param channel.
- **`/mirror` draws the whole DEVICE under the screen** — LEDs from the FINAL
  MIDI_OUT (not `move_note_led_state[]`, which is Move's writes only), presses
  from the RAW MIDI_IN (`surface_live_shm.h`). A page that froze for good was a
  half-open link the old comment-ping could not reveal plus `EventSource`
  closing permanently on a 502; the heartbeat is a real event now and the page
  reconnects itself. The byte after `3B` in the RGB LED SysEx is a CHANNEL (00
  = note, 10 = CC). Sound streams with it and is always recorded (Mute is
  playback only); the PICTURE is delayed to match the sound's jitter buffer.
  The browser encodes; the Move only copies PCM. See DIAGNOSTICS.md.
**When the UI feels slow, check the tick rate FIRST.** The shadow UI loop is
paced to an absolute deadline (60 Hz); it previously slept a fixed 16 ms
*after* the work, making the real rate `1/(work + 16ms)` — so every parameter
read added anywhere lowered the frame rate of the whole view, and reducing
work moved the ceiling instead of steadying it. A parameter round-trip is
~2.8 ms (one SPI frame; the shim itself takes ~10 µs) while a whole page
render is 1.68 ms, so **an IPC read costs more than redrawing the entire
screen**. Spend reads like frames.

## Device Constraints

**Never write to `/tmp` on the Move device.** Root FS (`/`) is ~463MB and usually 100% full; `/tmp` lives there. **Always** use `/data/UserData/` (~49GB free) for logs, recordings, temp files, everything. The unified logger already writes to `/data/UserData/schwung/debug.log`.

## Architecture

```
Host (schwung):
  - Owns /dev/ablspi0.0 for hardware I/O
  - Embeds QuickJS for JS execution
  - Manages module discovery and lifecycle
  - Routes MIDI to JS UI and DSP plugin

Modules (src/modules/<id>/):
  module.json       # Required - metadata and capabilities
  ui.js             # JavaScript UI
  ui_chain.js       # Optional Signal Chain UI shim
  dsp.so            # Optional native DSP plugin
```

Key sources: `src/schwung_host.c` (host runtime), `src/schwung_shim.c` (LD_PRELOAD shim), `src/host/module_manager.c`, `src/host/menu_ui.js`, `src/host/plugin_api_v1.h`.

**Built-in modules — the NINE the tarball actually carries**, which this line
named four of for a long while: `chain`, `file-browser`, `song-mode`,
`wav-player`, `freeverb`, `linein`, `chord`, `arp`, `rnbo-runner`. CI pins the
list in both directions now (`.github/workflows/ci.yml`) — what must be built
AND what must not ship — because the half that rots quietly is the second one.

Freeverb is the only bundled audio FX and stays for that reason: without it a
fresh device opens an empty FX picker and has nothing to demonstrate a chain
with. All nine together are 1.2 MB.

Source-only (not shipped): `store` (on-device store retired — see Module Install/Update below).
Source-only (not in release tarball): `controller` (superseded by catalog `control`), `tools/{ui,seq,config,splash}-test`, `text-test`, `voice-poc` and `midi_fx/sysex_probe` (both SCRUBBED after building — a gated build is not a gated module).
`velocity_scale` left the tree entirely: it is a catalog module now (`charlesvestal/schwung-velocity-scale`, 0.3.0, deliberately above the 0.2.0 that shipped in the bundle so a device carrying that copy sees an update rather than a downgrade).

### JS Module Lifecycle

Every UI module exports four globals:

```javascript
globalThis.init = function() { }                        // Once on load
globalThis.tick = function() { }                        // ~44x/sec (128 frames @ 44.1kHz)
globalThis.onMidiMessageInternal = function(data) { }   // Move hardware MIDI
globalThis.onMidiMessageExternal = function(data) { }   // External USB MIDI (overtake only)
```

`data` is a Uint8Array `[status, cc/note, value]`. Filter noise with `shouldFilterMessage()` from `input_filter.mjs`.

Loading styles:
- `host_load_module(id)` — full load (DSP + UI), auto-calls `init()`
- `host_load_ui_module(path)` — UI-only; caller captures globals and calls `init()` (used by Chain)
- `shadow_load_ui_module(path)` — Overtake modules; deferred `init()` after LED clearing

See `docs/API.md` for full display, LED, MIDI API.

### Module Categorization

`component_type` in module.json determines menu placement: `featured`, `sound_generator`, `audio_fx`, `midi_fx`, `utility`, `overtake`, `tool`, `system`.

### Plugin API

**v2 (recommended, multi-instance, required for Signal Chain)** — see `src/host/plugin_api_v1.h`:

```c
typedef struct plugin_api_v2 {
    uint32_t api_version;              // Must be 2
    void* (*create_instance)(const char *module_dir, const char *json_defaults);
    void (*destroy_instance)(void *instance);
    void (*on_midi)(void *instance, const uint8_t *msg, int len, int source);
    void (*set_param)(void *instance, const char *key, const char *val);
    int (*get_param)(void *instance, const char *key, char *buf, int buf_len);
    void (*render_block)(void *instance, int16_t *out_lr, int frames);
} plugin_api_v2_t;
extern "C" plugin_api_v2_t* move_plugin_init_v2(const host_api_v1_t *host);
```

**v1 (deprecated, singleton)** — kept for legacy modules. Audio: 44100 Hz, 128 frames/block, stereo interleaved int16.

### `host_api_v1_t` ends in a run of NULLs, and that is not padding

Every module guards its host calls as `if (host->fn) host->fn()`. That is only
sound while a read *inside* the struct is the only read that can happen — and
it isn't. **A module's copy of `plugin_api_v1.h` can declare a field we do not
have**, and the guard then tests memory belonging to somebody else.

breakbeat is the case. Its header appends `float (*get_project_bpm)(void)`
after `get_beat_position` — a callback **no Schwung has ever provided** — so it
resolves to **+120**, one past our last field, while the same binary calls the
real `get_bpm()` at **+88**. Its own comment reads *"Appended host callbacks.
Keep these at the end for ABI compatibility"*, which is the right instinct in
the wrong direction: appending lets a module be **older** than the host, never
newer. A module cannot extend this struct from its side. The fix is upstream
([mestela/schwung-breakbeat#3](https://github.com/mestela/schwung-breakbeat/pull/3));
this is the backstop. The struct a chain sub-plugin receives is
`chain_instance_t::subplugin_host_api`, so +120 read **the next member of that
heap instance** — non-NULL, so the module's own guard passed, and the `blr`
jumped into a `rw-p` page. SIGSEGV on the SPI callback at load, which takes
MoveOriginal with it and **boot-loops the device**, because the slot is restored
every boot and crashes before the UI can be used to remove it.

`void *reserved[8]` at the end absorbs 64 bytes of that drift, so an over-read
finds NULL and the caller's existing guard does what it was written to do. Every
instance is zeroed by construction (`mm_init` memsets, `shadow_host_api` is BSS,
`overtake_host_api` is a static, `chain_host` memcpy's `sizeof()`).

**It does not make the ABI extensible** — appending a real field still requires
rebuilds. It buys a safe failure instead of a crash.

**So do NOT consume the run — not from the front, and not from the back.** This
file said "from the front" for a while and that advice is the crash: `reserved`
begins at **exactly +120** (measured; `sizeof(host_api_v1_t)` is 184 and
`get_beat_position` sits at +112), which is the offset breakbeat reads. A real
field there is a **live pointer at the crash site** — breakbeat's own
`if (host->fn)` guard passes and the device boot-loops again. Taking from the
back shortens the run instead, and old binaries start reaching past it.
**A new host capability goes in as a dlsym'd export** — `chain_set_clip_phase`,
`chain_take_midi_tick_wake`, `move_plugin_render_split` — which is what that
precedent is for.

`tests/host/test_host_api_reserved_tail.c` fails on a shrunken tail, on a field
appended *after* `reserved`, and (now) on a field inserted *before* it, which
moves the run to +128. It could not see that on its own: it inspects a
`memset`-zeroed struct, so a real field at +120 reads NULL there and passes. The
enforcement is the geometry check plus a `_Static_assert(offsetof(host_api_v1_t,
reserved) == 120)` beside the field.

**The diagnosis needed the load base.** The shim's SIGSEGV handler prints `pc`,
`lr` and `sp` plus a `/proc/self/maps` dump to
`/data/UserData/schwung/crash_maps.txt` (async-signal-safe `open`/`read`/`write`
— the unified logger buffers, so a line logged *before* the crash is lost with
it). `v2_load_synth` logs the dlopen'd module's `dlinfo` base, which is what
turns a raw `lr` into `lr - base` and an `addr2line` offset. Without both halves
the address is unattributable under ASLR.

### `get_bpm()` must be STEADY -- `docs/MODULES.md`

A tempo-synced delay resizes its line from `get_bpm()` every block, so a value
that moves when the tempo did not is a pitch bend. It used to time each beat on
the wall clock (a steady 120 read 120.19, 119.49 ...). Now it is Move's tempo
from the live model, else a clock **fitted over 16 beats in sample time and
held**. **Never report a tempo from one tick interval, an EMA, or one beat on
the wall clock**; the tests assert "does not move", not "is near"
(`test_shadow_transport.sh`, `test_sampler_get_bpm.sh`).

### JS Host Functions

Module management: `host_list_modules`, `host_load_module`, `host_load_ui_module`, `host_unload_module`, `host_return_to_menu`, `host_module_set_param/get_param/send_midi`, `host_is_module_loaded`, `host_get_current_module`, `host_rescan_modules`, `host_get_module_metadata(id)`.

Volume / settings: `host_get_volume`, `host_set_volume`, `host_get_setting/set_setting/save_settings/reload_settings` (keys: `velocity_curve`, `aftertouch_enabled`, `aftertouch_deadzone`).

Jack state (for feedback gate): `host_speaker_active()` (true = speakers, false = headphones), `host_line_in_connected()`.

Display: `host_flush_display`, `host_set_refresh_rate(hz)`, `host_get_refresh_rate`.

Filesystem: `host_file_exists`, `host_read_file`, `host_write_file`, `host_http_download`, `host_extract_tar(_strip)`, `host_ensure_dir`, `host_remove_dir`.

**Move's set for modules**: `move_info.h` (copy it; `move_info_read()` — in-process a dlsym'd `schwung_move_info` seqlock copy, RT-safe; elsewhere the `/schwung-move-info` segment) and JS `host_get_move_info()`: tempo, time signature, root/scale, launch quantization, groove, metronome, clock sync, input monitoring, track names/colours. Size-versioned, explicit unknowns, members OPTIONAL in the reader. See docs/MODULES.md, docs/MOVE_MODEL.md.

Tool lifecycle: `host_exit_module()`. MIDI injection: `move_midi_inject_to_move([type, status, d1, d2])`. **Three producers inject into Move's MIDI_IN and each owns its own queue, because ownership follows WHO PUSHED and never what mode the surface is in** — the overtake test bus keeps `/schwung-midi-inject` (during overtake the shim pops it *onto the module*, as if a control had been pressed), an overtake DSP's `midi_inject_to_move` has an in-shim ring (`shadow_overtake_move_inject_active()` detects it), and the shadow UI's JS binding has `/schwung-midi-inject-ui`. Sharing the first of those with JS is what broke song-mode for a month: its injected Play CC never reached Move and came back into its own `onMidiMessageInternal`, toggling playback and re-injecting, so it fired pads as fast as the queue drained. See `docs/ADDRESSING_MOVE_SYNTHS.md`. Sampler: `host_sampler_start(path)`, `host_sampler_stop()`, `host_sampler_is_recording()`.

CC 79 is the host volume knob by default. Modules can claim it via `capabilities.claims_master_knob: true`.

### Shared JS Utilities (`src/shared/`)

`constants.mjs` (MIDI/LED), `input_filter.mjs` (touch filtering, delta decoding, LED helpers), `menu_layout/render/nav/items/stack.mjs`, `screen_reader.mjs`, `store_utils.mjs`, `filepath_browser.mjs`, `text_entry.mjs`, `sampler_overlay.mjs`, `feedback_gate.mjs`.

## Move Hardware MIDI

Pads notes 68–99. Steps notes 16–31. Tracks CCs 40–43 (**reversed**: CC43=Track1, CC40=Track4). Key CCs: 3 (jog click), 14 (jog turn), 49 (shift), 50 (menu), 51 (back), 71–78 (knobs). Notes 0–9: capacitive knob touch (filter if unused).

**CC 50 is ALSO Move's Note/Session toggle**, which is worth knowing because
"menu" reads as ours. Pressed while Move owns the screen it puts up *Session
Mode*, and **in Session Mode the PADS LAUNCH CLIPS**: rows descend by eight
(92–99 = Track 1, 84 = Track 2, 76 = Track 3, 68 = Track 4) and the column is
the clip slot, so note 76 launches Track 3 clip 1. Pressing a playing clip
RETRIGGERS it rather than stopping it. Measured 2026-09-13 by injection —
and only after scanning every other CC and note in 0–127 for it, because the
one already named in this line was the one not tried.

## Sets with more than 4 tracks

- **A Song.abl edited to add tracks must give each parameter a unique `id`**,
  or Move refuses the set ("Duplicate object id" in `/var/log/messages`) while
  still logging "About to load".
- Session Up/Down (CC 55/54) scroll a 4-row track window **one track per
  press**, 0..n-4. Track button k selects track `window + k`, and pad row r
  shows track `window + r`. No model member holds the window, so the shim
  tracks it (`track_window.h`, `shadow_control_t.track_window`,
  `shadow_get_track_window()`).
- **Slots stay on tracks 1-4.** A track button, mute, volume or selection on
  tracks past 4 has no slot effect. A solo there silences the slots, as Move's
  global solo does (`shadow_apply_outside_solo`, never saved).
- Link Audio is post-mute/post-fader, so processing any Move track needs the
  Move→Schwung rebuild, which now sums tracks 5 and up in dry.
- The live model reader costs ~5% of a core on a set with 8 tracks, against ~3% on a 4-track set (it reads more clips).
- `tools/pytest-schwung/tests/test_track_count.py` checks all of this on a
  device and skips on a set that is not 8 (or 4) tracks.

## SPI Protocol

`/dev/ablspi0.0`, 768-byte transfers at 20 MHz, mmap'd to 4096.

```
TX (offset 0):                       RX (offset 2048):
  0     MIDI OUT: 20 × 4 bytes        2048  MIDI IN: 31 × 8 bytes
  80    Display status + data         2296  Display status
  256   Audio OUT: 128 stereo int16   2304  Audio IN: 128 stereo int16
```

**Critical:** MIDI_IN events are **8 bytes** (4-byte USB-MIDI + 4-byte timestamp), MIDI_OUT events are 4 bytes. Injecting 4-byte events into MIDI_IN → misalignment → SIGABRT.

Cable numbers: 0 = internal hw, 2 = external USB, 14 = system, 15 = SPI protocol. See `docs/SPI_PROTOCOL.md`.

### A zeroed MIDI_IN slot is a TERMINATOR, not a hole

MIDI_IN is **31 × 8 = 248 bytes** — not `MIDI_BUFFER_SIZE` (256), which runs one
slot into the RX display-status word at +248. Bound every 8-stride walk with
`SHADOW_MIDI_IN_BYTES`.

Move's firmware reads MIDI_IN **until the first empty slot** (cable, CIN and all
three payload bytes zero — `schwung_usb_midi_msg_is_empty`; `schwung_jack_bridge.c`
breaks on it too). So suppressing an event by zeroing its slot in place does not
punch a hole, it plants an end-of-list marker and **everything behind it is
invisible to Move for that frame**.

That is a real stuck-note bug, not a theoretical one. Knob CCs 71-78, knob-touch
notes 0-9, jog, Back and Menu are filtered on every event while the shadow UI is
up; spin a knob with pads held and the pad note-off lands behind a terminator.
Move keeps the pad lit and its instrument sounding — **and so does the slot
synth, because chain slots are fed from Move's MIDI_OUT echo, not from MIDI_IN.**
One drop, two stuck consumers, with the note-off sitting present and correctly
ordered in the raw hardware mailbox the whole time. That last part is what makes
this look like it must be somewhere else; it isn't.

### An SHM buffer sized to `sizeof` reads as FULL, and is not

`CONTROL_BUFFER_SIZE` was 84 with a `sizeof(...) == BUFFER` assert — not a
designed size, just wherever the struct happened to end after the corun masks
were widened. Adding a byte failed the build, which looks like a hard limit,
and is why Recall Quantize was first squeezed into two spare bits of
`ui_flags_ext` — costing a mask, a shift and one real bug (a flat mask applied
to ext space, which reads zero always).

**It costs nothing.** `/dev/shm` is tmpfs and allocates by page: measured on the
device, an 84-byte segment occupied 4096 — the same 8 blocks as a 512-byte one.
Both buffers are containers with headroom now (256 / 512) under a `<=` assert
plus a floor, so adding a field is free and only SHRINKING fails the build.

**And a resize is not a SIGBUS.** `shadow_shm_map()` fstats on attach and
refuses a segment shorter than requested, logging "restart the shim so it is
recreated" — the feature goes quiet rather than crashing. Two earlier resizes
(#358, #361) used exactly that procedure. Deploy the shim and shadow_ui
together, as `install.sh` does; growing is also safe for an old consumer, which
asks for less than the segment holds.

### Blocking an event means silencing TWO buffers, and eleven sites silenced one

`shadow` (`= global_mmap_addr`) is **what Move sees**. `hardware_mmap_addr` is
the real mailbox, which **Move never reads** — Schwung's own post-ioctl scans
do. Twelve sites in `shim_post_transfer` meant "block this from reaching Move"
and **eleven zeroed only the hardware mailbox**: no block at all, and worse than
a no-op, because a zeroed slot is a terminator, so they hid every event *behind*
them from our own readers. Exactly backwards, at every one.

It surfaced only when **Shift+Delete reached Move and deleted a clip**. The
other ten leaked into Capture, Sample, Back, Jog Click and the arrows — none
destructive, which is why they went unnoticed and why the broken form read as
the house style. `midi_in_swallow(shadow + MIDI_IN_OFFSET, src, j)` is now the
only sanctioned way; `tests/host/test_midi_in_swallow_pairs_buffers.sh` fails on
any hand-rolled hardware-mailbox zeroing.

**Swallowing a button needs BOTH EDGES, latched.** Press-only leaves Move a lone
button-up for a key it never saw go down, and Move acts on it. The release
cannot be gated on `shadow_shift_held` either — Shift is usually let go *before*
the button. **Nor on the screen still being up:** `capabilities.claims_ccs`
withholds a claimed press inside the `shadow_display_mode` block, so dropping
the latch when the display closes hands Move the orphan release directly — hold
Copy on a claiming module's grid, dismiss, let go. The latch is a TRI-state
(`CLAIM_LATCH_HELD` vs `RELEASED`) precisely because it deliberately outlives
the release, so "non-zero" cannot answer "is a release still owed?"; a held
button keeps its latch across the close and a drain in the unconditional
post-ioctl scan swallows what is owed.

`shadow_midi_in_compact()` (`src/host/shadow_midi_filter.c`) closes the gaps and
runs **last** in `shim_post_transfer` — the blocking sites above it pair `sh[j]`
with `hw[j]` by index, so nothing may move while they run. Zero a slot after it
and the bug is back; `tests/host/test_midi_in_compact_call_site.sh` fails on
exactly that.

`shadow_midi_in_order_times()` runs after the writers that follow it. Schwung's
own events have a zero timestamp, and behind a timed event that is a step back
in time, on which Move ABORTS. Put a new MIDI_IN writer above that call.

Compaction is safe because events already shift between slots across frames —
which is why the dedup rings key on content + timestamp rather than position.
The old "never compact MIDI_IN (SIGABRT)" note came from the RTP-MIDI WIP
(`271bcd0b`), which walked MIDI_IN at a **4-byte stride**, i.e. shifted events by
half an event, and never stabilised for reasons it recorded as unknown.

**Nothing may walk MIDI_IN at a 4-byte stride.** Two places still do
(`shadow_forward_external_cc_to_out` and `shadow_forward_midi`, both in
`shadow_midi.c`); they read timestamps as packets and are unfixed.

## Realtime Safety

SPI callback runs on core 3. Slack ~2370µs/frame — the transfer is 389µs, not the ~2ms long assumed; the rest of the ioctl is idle IRQ wait (measured 2026-08-26, `spi_tally_on`).

**Priority: FIFO 70, not 90.** Measured 2026-08-22 with the RT-thread audit —
nothing anywhere in the MoveOriginal process is above 70. This file said 90
here and "the shim runs in MoveOriginal's FIFO 70 threads" two lines down; the
second one is right. What the hardware runs, with no module loaded, is 23
threads of which 11 are realtime: `MoveOriginal` at 10, **`Link Main` at 35**,
three `Audio Worker` at 70, and six threads named `Audio Main/SPI` at 70 (one
at 45). Arm it and look before reasoning about priorities:
`touch /data/UserData/schwung/rt_thread_audit_on`.

**Never in the SPI callback path:** `unified_log()`, `fprintf()`, `fopen()`, any file I/O; allocation; locks held by non-RT threads.

**FIFO inheritance:** Shim runs in MoveOriginal's FIFO 70 threads. Any child process (`shadow_ui`, `host_system_cmd`) must reset to SCHED_OTHER before exec — handled by `shadow_process.c` and `shadow_ui.c`, don't bypass.

**CPU pinning:** Keep core 3 free for SPI. Pin compute-heavy procs (RNBO) to cores 0–2 (`taskset 0x7`). See `docs/REALTIME_SAFETY.md`.

**Module entry points ARE the SPI callback — and the ecosystem does not know
it.** `create_instance`, `destroy_instance`, `set_param`, `get_param`,
`on_midi`/`process_midi` and `render_block`/`tick` all run there. A 2026-08
audit of all 113 catalogued modules found ~150 confirmed violations, several
carrying comments asserting the opposite in so many words ("control-thread
only", "NEVER from process_block — so this malloc is realtime-safe"). Authors
infer a control thread because nothing contradicted them. The contract now
lives at the top of `src/host/plugin_api_v1.h`, in `docs/MODULES.md`, and as
rule 4 of `docs/REALTIME_SAFETY.md` — **keep all three in sync.**

**One exception now exists, and it is in all three: LOADING.** A module's
`dlopen`, `create_instance`, `destroy_instance` and state-restoring `set_param`
run on a SCHED_OTHER thread — the bus worker for a **bus** insert, and the
shim's **slot loader** (`src/host/slot_load_job.h`) for a chain **slot**'s
`synth:module` / `fxN:module` / `midi_fxN:module` / `load_file` / `load_patch`
/ `clear`. The slot loads were the HICCUP heard on every module pick: param-slow
measured `load_file` at **432 ms on the callback**, i.e. the whole device —
every slot and Move — stopped for that long. Now a **one-module write is
STAGED** (`synth:module` / `fxN:module` / `midi_fxN:module`;
`chain_synth_load.c`, `chain_fx_load.c`: built on the loader while the slot
plays on, ONLY the outgoing module faded — the synth's output, or that FX
position wet -> dry — swapped on the callback, destroyed back on the loader;
nothing else in the slot leaves the signal), and a whole-patch load
(`load_file` / `load_patch` / `clear`) **PARKS** the slot: faded out, its instance pointer taken out of
`shadow_chain_slots[]` (every chain entry point already answers NULL with
silence), handed over, put back, faded in. The param request is held unanswered
until the load lands, so the client's wait is unchanged. Consequences: a module can be constructed while
another instance of it renders, a thread spawned in `create_instance` inherits
SCHED_OTHER rather than 70, and any `dlopen`/`dlclose` LEFT on the callback can
wait on the loader's `_dl_load_lock` (no inheritance) — so the fade/patch paths
wait while `shadow_slot_load_busy()`. `tests/host/test_slot_load_off_callback.sh`
pins park-before-post and reinstall-before-answer; `test_chain_synth_swap.sh`
runs the real stage / fade / commit / retire against fixture synths.

Two consequences worth remembering: `pthread_create` from those entry points
inherits the callback's priority — **FIFO 70** (Move's own `Link Main` is FIFO
35, so it starves). A source audit put this at seven modules; measuring it
found five, and not the same five — see
`docs/plans/2026-08-22-rt-thread-audit-findings.md`. **Existence is not the
harm**: a worker that parks on a condvar starves nobody, so the number that
matters is CPU burned at realtime priority, which is what the audit reports, and a **`get_param` that scans a directory is served
once per repaint**, which makes it worse than the equivalent `set_param`.

## Deployment Layout

```
/data/UserData/schwung/
  schwung                # Host binary
  schwung-shim.so        # Shim (also /usr/lib/)
  host/menu_ui.js
  shared/
  modules/
    chain/                          # Built-in
    sound_generators/<id>/          # External (by component_type)
    audio_fx/<id>/, midi_fx/<id>/, tools/<id>/
```

Device: `ssh ableton@move.local`. Stock firmware preserved at `/opt/move/MoveOriginal`.

**Boot selector**: `/opt/move/Move` IS `shim-entrypoint.sh`, and it is a
SELECTOR now, not the launcher — services live in `schwung-entry.sh`, targets
in `/data/UserData/boot-targets/` (`docs/BOOT_TARGETS.md`). Read that file
before touching boot; every selector failure path must end in an exec of
MoveOriginal.

**Standalone tools pause Move's supervisor.** `launch-standalone.sh` stops
`move-launcher.service` (Restart=on-failure) through `schwung-heal
--pause-launcher` before killing the stack, and resumes it on exit — else
systemd revived stock alongside the tool on one SPI device. Heal's argv is a
closed set in `host/heal_args.h`; a launcher verb does nothing else.

## Gain Staging (MFX ME-Only Bus)

Master FX processes only Schwung's internal audio (slot synths, slot FX, overtake DSP) — never Move's. Shim builds:
- `mailbox` (DAC out) = Move audio at `mv` + `me_bus × mv`
- `unity_view` (captures) = Move reconstructed at unity + `me_bus` post-MFX

Skipback, quantized sampler, and the native resample bridge read `unity_view` → captures independent of master volume. Clean-idle leaves Move's mailbox untouched (no round-trip).

Master volume (`shadow_master_volume`) is READ from Move's live model — `OutputMixerParameters.mVolume`, exact, every frame (#567, `docs/MOVE_MODEL.md`). The on-screen volume-bar scan it replaced is only the FALLBACK, when the model is not live (±2 dB at the extremes, and only while the overlay shows). Capture degrades below ~15% either way (amplification clamps at `mv < 0.02`).

Under Link Audio rebuild mode (`rebuild_from_la`), mailbox is composited from per-track routed audio at unity via `shadow_chain_process_fx`, MFX runs on the mailbox, then master volume is applied for DAC out.

**The rebuild is summed in int32 and soft-clipped ONCE** (`la_acc` → `mix_soft_clip.h`, before Master FX). It used to add into the int16 mailbox and clamp after every add, at unity and before master volume — so the knob could not buy headroom, and a busy set (a 100%-wet reverb return on top of four tracks) hard-clipped several times a second: 3272 clipped samples in 30 s on hardware, every stage feeding the sum clean, heard as pops "in the reverb". The curve is the identity below −1 dBFS, so anything that fit before is bit-for-bit unchanged. `tests/host/test_mix_soft_clip.sh` pins the curve and the call site.

## Link Audio

Move's firmware publishes per-track + master audio over Ableton Link Audio (UDP/IPv6, `chnnlsv` framing). Schwung consumes this so shadow FX can process Move's tracks. Per-track audio is **post-mute and post-fader**.

```
Move firmware → link-subscriber sidecar (C++, libs/link)
              → SHM /schwung-link-in (9 SPSC rings: one per track '<n>-MIDI', up to 8, plus Main)
              → schwung_shim.c link_audio_read_channel_shm → shadow mixer
```

Sidecar: `src/host/link_subscriber.cpp`. SHM layout: `link_audio_in_shm_t` in `src/host/link_audio.h`. Tracks 1-4 feed the slots; on a set with more than 4 tracks, tracks 5 and up are summed into the rebuild dry (`la_extra_tracks.h`). A 4-track set never publishes 5-8, and their empty rings are not starvation. Sidecar also writes shadow-slot output back as `ME-N` Link Audio channels via `/schwung-pub-audio` → `LinkAudioSink`s.

The old `sendto()`-hook reception path was deleted when the public `abl_link` audio API landed (2026-03-30). Sidecar is now the only reception path; `src/host/shadow_link_audio.c` is just the SHM reader + capture buffer. See `docs/plans/2026-04-17-link-audio-official-api-migration.md`.

### Move's Link peer is named after its HOSTNAME, not "Move"

`move` announces as `Move`, `move3` as `Move3`, and a Move Avahi renamed to
`move-2` (two Moves on one network) as something else again. The sidecar
accepted only a peer named exactly `"Move"`, so every other Move was
subscribed to and dropped: no slot, nothing in `/schwung-link-in`, and the
shim fell back to Move's own mix in SILENCE -- Move->Schwung on, slot FX and
Master FX never touching Move. `link_move_peer.h` matches the peer against
`gethostname()`, normalised (lowercase alnum) on both sides and re-read per
channels event because a rename is live; with no match, a single peer
publishing `N-` track channels is taken, and two are refused. The discovery
log line names the peer and host it chose.

### Latency Comp

Move's per-track audio round-trips with ~5–14 ms unpredictable drift. Slot synths render locally at ~0 ms → fire ahead of Move audio on the same beat. **Latency Comp** (Global Settings → Audio, default OFF) only runs when `rebuild_from_la = 1`:

1. **Link Audio nudge** (`link_audio_read_channel_shm`): drops/dups one stereo frame every 16 reads outside a ±256-sample dead band around `LATENCY_COMP_TARGET_SAMPLES` = 1400 stereo samples (~15.9 ms). Burst mode (8 frames/period) when error > 512. Effective rate change <0.3%. The target sits at Move's *organic* ring-fill floor under load — an earlier 800-sample (~9 ms) target was below what Move actually delivers, so the nudge drained the ring continuously and underran → dropouts (and the dead band was mistakenly 32, not 256, so it nudged almost every cycle).
2. **Schwung-side delay buffer** (`shadow_latency_delay_apply`): per-slot 2048-sample ring delays `shadow_slot_deferred[s]` by `LATENCY_COMP_TARGET_SAMPLES` (1400) before combining with `move_track`. Bypassed when `rebuild_from_la = 0`. (Target must stay ≤ ring size − one block = 1792.)

Toggle mid-playback → ~16 ms artifact (audio hole on OFF→ON, dup on ON→OFF) as ring resets.

Telemetry: `touch /data/UserData/schwung/link_audio_avail_log_on` for 5 s slot avail logs. For raw audio, `echo 30 > /data/UserData/schwung/align_dump_trigger` writes that many seconds of s16le stereo to `slot0_move_track.pcm` (Move's Link Audio) and `slot0_synth_src.pcm` (the module's own output) — the two summands of a slot's mix, captured separately at the point they are combined — plus `slot0_post_fx.pcm`, `mailbox_out.pcm` (the DAC output) and `send_a_in.pcm` / `send_a_out.pcm`. An optional second number picks the slot (`echo "30 1"` → `slot1_*.pcm`). Six 5.3 MB files per 30 s: to capture repeatedly without eMMC writes, symlink those paths into `/dev/shm` first. Score them with `tools/link-audio/analyze_capture.py`.

**The capture is RT-safe and the dump length is not cosmetic.** It used to `fopen`/`fwrite` on the SPI callback for the whole capture, so the instrument could perturb the timing fault it was measuring; `src/host/align_capture.{c,h}` now memcpys into a preallocated buffer and the worker writes it. And 2.9 s was too short to tell signal from variance — the same configuration measured 5.61x, 1.84x, 1.01x, 2.58x and 2.94x across five consecutive snapshots.

**A starved frame is captured as SILENCE, not skipped.** Skipping spliced the file across the gap, so a starve read as a waveform discontinuity indistinguishable from a real one.

### A starved Link Audio block is CONCEALED, and depth is aligned, never added

A track holds only what startup left it (~16 ms), and Move stalls ~15 ms now and
then, so a track runs dry for one block. That block used to mix as silence — a
click. Now it is the last block, time-mirrored so it joins without a step, faded
out, with the next real block faded in (`src/host/link_audio_conceal.h`). It gives
up after 4 blocks so a real outage still reaches the all-starve fallback. A track
sitting >1 block deeper than the shallowest for 1 s is skipped forward to it,
crossfaded — measured, the 29 ms trim target had left track 2 13 ms LATE against
the others. **Do not answer starves with a deeper reserve**: +13 ms was rejected as
latency. Measured settle under 4 playing synths: ~17 ms, 0 starves in 11 minutes.
Log: `concealed=` / `aligns=` on the `link_audio path:` line.

### The IN ring is sized for Move's jitter, not for symmetry

`LINK_AUDIO_IN_RING_BLOCKS` was `LINK_AUDIO_PUB_SHM_BLOCKS` (16 blocks = 4096 stereo samples = **46 ms**), inherited from the publish side because the two sit next to each other in `link_audio.h`. The directions do not have the same problem: we write the pub ring on a metronome, one block per SPI frame; **Move writes this one in bursts.**

Measured 2026-08-27 with the sidecar's `cb slot=N max_gap=... max_burst_run=...` telemetry, under a load that provoked it:

```
max_gap       = 92 ms       Move publishes nothing at all
max_burst_run = 30 blocks   then 30 callbacks back-to-back (~85 ms)
avail max     = 13128 stereo samples = 149 ms
```

All four channels stalled within 5 ms of each other — one shared stall in Move's publisher, not per-channel jitter. A 46 ms ring is empty less than halfway through a 92 ms stall and cannot hold the burst that follows, so the producer lapped the consumer. **~16% of frames had no Move audio at all.**

Worse, catch-up was **fighting** the burst: the threshold was a bare `need * 12` at the call site (3072 samples ≈ 35 ms), chosen when "observed bursts were consistently <30 ms". Every refill that could have covered the next stall was discarded — ~76,000 stereo samples per 5 s window, ~17% of the audio — guaranteeing the next stall starved too. Starve, burst, discard, starve.

Now 64 blocks (**186 ms**), with `LINK_AUDIO_IN_CATCHUP_SAMPLES` **derived** from the ring (3/4 of it) rather than written beside it, so a resize cannot leave the two disagreeing. This adds no steady-state latency — the consumer sets the pace, taking one block per SPI frame whatever the ring holds, so mean `avail` stays where Move's delivery puts it (~16 ms). It only changes what happens during a burst: absorbed instead of discarded. After: starve, catchup, would_overrun and la_starve_fallback all **zero**, and Move's own `max_gap` fell to 14–32 ms.

**`LINK_AUDIO_IN_SHM_VERSION` must be bumped with any resize** (now 4: 9 rings for 8 tracks + Main, 295,604 bytes, up from 164,228 at v3). Each resize grows the struct, so a segment left by an older sidecar is not merely stale, it is *too short* for the new mapping — and touching the tail of an undersized mapping is SIGBUS. `magic` and `version` must stay the **first two fields** so the version check itself can be read safely off a short segment. `tests/host/test_link_audio_ring_sizing.sh` pins the margins against the measured numbers, not the constants.

### Link Audio packets arrive OUT OF ORDER, and are put back by sequence number

Move and the sidecar are on the SAME device, so this is not a network: the
buffers reach the sidecar's callback out of order (most likely threading in
Link's send/receive path), and the sequence numbers prove it. The sidecar wrote buffers in ARRIVAL order and ignored
`BufferHandle::Info::count`, so two packets swapped in flight played swapped —
2.8 ms early, 2.8 ms late, a hard edge at each seam: a click on one Move track,
only with Move→Schwung on. Found from a Skipback stem (the click block matched
the loop shifted −125 samples, its neighbour +125, against three passes).
`src/host/link_audio_reorder.h` holds ONE packet that arrives one ahead and
releases both in order; in-order delivery passes straight through (no latency).
On the measuring network it repaired 5 swaps in 40 s. The sidecar reports
`order slot=N reordered= lost= late=`, and its continuity probe now runs AFTER
reordering. Open: at startup the shim's catch-up jumps each track
independently, which can leave one track ~150 ms behind until it settles.

### build.sh used to skip the sidecar silently

`libs/link` is a submodule. Uninitialised, `build.sh` printed a warning, **exited 0**, `package.sh` added the sidecar only "if it was built", and `install.sh` only ever *kills* `link-subscriber` — it never installs one. So the copy on the device never changed, and rode through weeks of deploys and a three-host-version bisect of a Link Audio bug as the one component nobody was varying. It is a hard build failure now (`SCHWUNG_ALLOW_NO_LINK_SDK=1` to opt out), CI verifies the binary and the tarball entry rather than warning, and the moral is general: **a build step that can be skipped silently defeats every bisect that follows.**

## Signal Chain Module

```
[Input or MIDI Source] → [MIDI FX] → [Sound Generator] → [Audio FX] → [Output]
```

Modules declare chainability in module.json: `capabilities.chainable: true` + `component_type: sound_generator|audio_fx|midi_fx`.
### Chain contract and architecture — `docs/CHAIN.md`

The `ui_hierarchy` and `chain_params` declarations (what a module must publish for
the shadow UI to know its steps, ranges and enum options), the chain host's file
layout, and the shape-edit verbs. Read it before touching `modules/chain/dsp/`.

- **AUTOMATION FOLLOWS MOVE'S EDITS** -- step/page paste, Double Loop, Undo,
  Redo, clip delete/undo/duplicate (`edit_gesture.c` → `edit_follow.c` →
  `lane_edit.c`). Buttons give the INTENT, the model's per-note ids PROVE Move
  did it; nothing is mirrored Move did not do. Rules were measured against
  Move's OWN automation envelopes -- a paste REPLACES the destination step's
  automation, Delete+step KEEPS it. See `docs/MOVE_MODEL.md`.
  **A drum paste is VOICE-scoped**: the pitches that appeared name the voices,
  the module's declared hierarchy names their keys (`lane_voice_map.mjs`,
  keyed to the synth by NAME in the chain), and no map means whole-step.
  **ONE UNDO**: Move's undo stack is READ (flip `History`, last-undo/first-redo
  node + tx number); each Schwung take/p-lock/clear is journaled by the chain
  and anchored to Move's top when made. Undo is swallowed and routed to ours
  only when our latest edit sits on Move's CURRENT top; an unreadable stack
  claims nothing (`undo_timeline.h`, `docs/MOVE_MODEL.md`). A p-lock GESTURE
  (writes on one held step) is one step; a module that claimed Undo keeps it;
  nothing is claimed while Record is armed; Move's Undo of a mirrored paste is
  matched document-wide, not against the clip on screen.
- **AUTOMATION LANES RESOLVE FROM MOVE'S LIVE MODEL** (`docs/MOVE_MODEL.md`).
  Clip, loop, launch beat, step page and grid are READ; deletions and copies
  are diffs of it. Several bullets below describe the LED / step-strip /
  Song.abl resolver it replaced (blind takes, adoption, the strip's
  bar count, `edit_unconfirmed`) -- they are history now, kept for the
  measurements. **The host half of that resolver is DELETED** (the Song.abl
  re-parse `clip_regions`, the "Bar N" capture, `step_strip.c`, the
  `lanes:new_row` / `edit_unconfirmed` / `double` pushes and the phase-check
  scoring): retired, the model answers all of it. The chain's adoption
  machinery (`LANE_SLOT_PENDING`, `origin_pending`) stays, inert, because saved
  lane files can hold pending rows. Orphans are not written to disk; Undo
  re-attaches in memory. **Lanes are ON by default; `touch
  /data/UserData/schwung/lanes_off` is the kill switch** (#564) — disarmed, the
  chain RELEASES what it drives, never just stops ticking.
- **A rack's templated keys (`pad7_transpose`) are typed by the CHAIN**, from
  the level's `child_key_template`/`child_prefix` -- the same rule as
  `child_key.mjs`, at every position; without it every dr32 pad param was
  `unknown_param`. (A key on several levels also stopped being a fatal
  "duplicate" -- that fixed kr106/pivot, not dr32.)
- **Use `key`, not `param`**, for editable `params` entries — metadata comes from
  `chain_params`, and a module missing it gets an invented `float 0..1 step 0.01`
  knob writing `0.058750` into an enum.
- **A plain read of a modulated key answers the BASE**, never the plugin's value
  — the plugin holds the effective value the overlay keeps writing into it. The
  driven value is asked for as `<key>:effective` (#276).
- **A metadata miss re-reads `chain_params`, but parses it only if it CHANGED**
  (#711). A key past the 256-entry table never hits, and re-parsing an
  unchanged answer cost ~23 ms on the SPI callback, 4x/s while a lane drove
  it. The hash sits in `chain_param_refresh_t` with the throttle stamp, so a
  table reset clears both — never zero one field alone.
- **A chain shape edit is a PERMUTATION, never a reload.** `fx:insert` /
  `fx:remove` / `fx:move` keep instances running; a run of `<id>:module` writes
  rebuilds every position behind it, losing arp phase and reverb tails.
- Per-position arrays split into VALUE and **OWNED-BUFFER**. Zeroing an owned
  pointer instead of rotating it is a SIGSEGV on the SPI callback.
- **A P-LOCK IS DECIDED BELOW THE UI, and a RECORDING PASS is never converted.**
  Hold a step, turn a knob. Both halves used to live in the host's param-pages
  io, so a module drawing its own screen from `ui_chain.js` could RECORD
  automation and never p-lock — `lane_on_set_param` intercepts every component
  write, which is what made it read as a module bug. A component write made
  while exactly ONE step is held is now also a p-lock
  (`shadow_lanes_plock_from_write`). The guard is what this took two attempts
  to get: a p-lock writes a RECTANGLE, recording writes a SLOPE, into the same
  lane — so a stale held step made ordinary recording WORSE, not merely
  useless. It asks the chain `lanes:recording`, the record branch's own
  condition, never a copy of it. And `no_bar` on a module's own screen was a
  STATE artifact (the strip names one track, and only that track's slot),
  measured, not a structural blocker.
- **A SLOT MAY NOT CLEAR ITS LANE FILE UNTIL A RESTORE IS CONFIRMED.**
  `restoreSlotLanes` pushed the document with `setSlotParam` and never checked
  it landed, while setting the write cache as though it had — and the param
  channel is busiest exactly there, at boot, behind a chain still
  instantiating. The autosave then asked the slot, got `""` (served-and-empty,
  a perfectly good answer for an empty DSP), saw the cache disagree and
  DELETED the file. Two sets of automation lost on one device, recovered only
  from a hand-taken copy. The restore now READS BACK what it pushed, and the
  delete branch refuses an unconfirmed slot — an absent or empty FILE still
  confirms, because that is positive knowledge that the slot owns nothing.
- **A LOCK IS DRAWN AS MODULATION IS**: pointer on the BASE, mark at the
  step's value, and the mark is what moves as you turn. Replacing the pointer
  made the cell mean one thing while held and another during playback — two
  grammars for one picture. "An LFO drives this to 0.1" and "this step plays
  0.1" now render pixel-identically in the knob; the corner mark and the
  inverted band are what say *which step*.
- **A P-LOCK OWNS ONE STEP, via `lane_point_t.span`** — `[phase, phase+span)`
  and nothing else; outside it the lane answers as if the spanned points were
  absent, so a sweep underneath keeps playing and a lane of only locks goes
  SILENT between them. A held point with **span 0 keeps the legacy meaning**
  (hold until the next point), so lanes on disk are unchanged. The step LENGTH
  is the HOST's to supply. Before this, one lock meant the whole bar and the
  part of it BEFORE the lock too.
- **The edit buttons are claimed as a ROW while a step is held.** Claiming
  only Delete (which deletes clips) left Copy reaching Move, which DUPLICATES
  the clip and selects the copy — so later p-locks addressed a different clip
  than the lane being edited. Undo reached Move too and undid a NOTE edit.
- **REMOVE ONE STEP'S AUTOMATION: hold DELETE, then PICK** — a knob touch
  takes that parameter, releasing without a pick takes the whole step
  (`lanes:clear_point`, host-translated from the held step). The grain did not
  exist: every other clear verb takes a whole lane or more. Move has no
  encoder press, so Elektron's verb is re-mapped onto the grid's own
  copy/clear idiom. **Delete must be claimed even with no child levels**, or
  it reaches Move and deletes the CLIP. A lane emptied this way is FREED and
  its override released, or the parameter stays stuck where the lane left it.
- **A STEP IS TWO GESTURES: a TAP toggles Move's note, a HOLD locks the
  parameter** (`step_note_withhold`, `STEP_TAP_MS` 250). The press is DEFERRED,
  not swallowed — swallowing it outright removed Move's own step editing for as
  long as the grid was up. A tap is replayed to Move **after**
  `shadow_midi_in_compact()`, on/off in consecutive frames; a hold is never
  replayed, which is what makes a **lock trig** (automation on a step with no
  note) possible. **`step_observe` is armed for a module-drawn grid as well as
  `PARAM_PAGES`** — gating it on the host's view alone meant that on 9W9 no
  step reached the UI and none was withheld from Move, failing silently in both
  directions.
- **HOLD A STEP TO SEE AND EDIT WHAT IS LOCKED ON IT.** `<key>:held` (shim
  answers; chain evaluates via `lanes:probe`) returns `"<value> <exact>"` —
  `exact` meaning a point SITS there, not that the curve passes through. The
  window must be passed IN: `lane_eval` says nothing for a zero `loop_len`,
  and the live geometry is zero whenever the transport is stopped, which is
  when step editing happens. Every "no" is the empty string, never 0. The
  gesture follows Elektron: the turn continues from the LOCK, and a landed
  p-lock REPLACES the live write instead of accompanying it — a refusal still
  falls through, so a knob never goes dead. Which step is held comes from the
  SHIM (`shadow_control_t.held_step`), so the value shown and the value a turn
  replaces cannot disagree.
- **THE GESTURE IS SILENT, so it draws a MARK** — the knob grid's mod-dot plus,
  top right, 600 ms, from the overlay block AFTER the view switch so it lands
  over a module's own frame. Eight p-locks that landed correctly were reported
  as the feature not working, because nothing on the panel says so and the
  value only speaks a loop later. `shadow_control_t.plock_seq` counts ACCEPTED
  ones — asked of `lanes:plocked`, never assumed from "we forwarded it", and
  bumped at all THREE write paths or the gesture reports itself on some screens
  and not others.
- **`synth:last_note` is recorded at BOTH synth-feed paths**, via
  `chain_record_synth_note`. `v2_tick_midi_fx` is the one that looks optional
  and is not: an ARPEGGIATOR emits from `tick()`, not `process_midi()`, so
  instrumenting only `v2_on_midi` means it never updates with an arp in the
  slot. It reports a NOTE, not a voice index — the canonical voice order lives
  in `voices.mjs` and a C copy of it would fail silently as "the grid follows
  the wrong pad".
- **A module declares which voices it can render APART, and the grouping is
  ours.** `split_voices` is a FLAT ORDERED list whose index IS the buffer
  index — the map resolves in C on the callback and `chain_json.c` cannot walk
  `levels` in order, the same constraint behind `synth:last_note`. A rejected
  id is a HOLE at its own index, never a compaction: compacting re-points every
  voice behind it, invisibly. Render is a **dlsym'd
  `move_plugin_render_split`, never a field on `plugin_api_v2_t`** (breakbeat's
  header drift boot-looped a device). It **ACCUMULATES**, and its `voice_out[]`
  entries **ALIAS**: two voices in one bus get one pointer, so the summing is
  free and the sparse case costs nothing — and the host flips between it and
  `render_block` **per frame**, so the two must share voice/envelope state.
- **Per-voice sends are a SUPERSET over the bus send, and the partition rule is
  one line**: a voice is solo-buffered *iff* any of its per-voice levels is
  above zero. The coarseness they fix is inherent, not an oversight — two
  voices in one bus share a pointer and are summed inside the module, so 4
  buses × 2 sends is **8** levels where the reference rack (dr32) carries
  **64**. A voice's send is taken from its OWN audio **pre-insert**; the bus
  send stays **post-insert**, both post-fader, and they SUM. The sparse case
  must stay **pointer-for-pointer identical** — `test_bus_mix.c` asserts that
  and that no pool slot is touched. The 16 KB pool is **inline on the instance
  and deliberately not through the bus worker**: nothing is allocated, so there
  is no publish gate and no lifetime question. The tap is CHAIN-side; the
  module is never told sends exist.
- **A voice's send LEVEL belongs to the MODULE, and the three tiers are owned
  where the thing they send lives**: voice → the module's own pages, bus → the
  Send Mixer row, slot → Slot Settings. The host owned the first tier too for a
  while, with faders on the same mixer, and dr32 already published per-pad
  `send1`/`send2` beside pan and cutoff — **the same concept twice, meaning two
  things.** A module declares `voice_send_params` (`["{id}_send1", …]`, ARRAY
  POSITION IS THE SEND INDEX; one entry too many is an ERROR, not a
  truncation), substitution is VERBATIM, and the range is read from the
  module's own `chain_params` — dB or linear, and **not found means REFUSED,
  never a guessed scale.** The levels are a CACHE, never saved: they ride in
  the synth's `state` blob. `src/host/voice_send_source.h`.
- **A bus's realisation is a WORKER, not the callback** (`chain_bus.c`,
  SCHED_OTHER on cores 0-2): every `dlopen`, `create_instance` and megabyte
  calloc happens there, joined to the RT side by `buf` and a **sequence
  number** — the boolean it replaced could be resurrected by a preempted
  worker, racing `process_block` against the next reconcile's `dlclose`.
- **A MIDI FX `tick()` runs on IDLE frames too, and what wakes the slot is
  DELIVERY, not emission.** The shim skips `render_block` on a silent slot
  (one frame in 172), which used to freeze every time-driven MIDI FX with it —
  the generator stopped, then replayed. `mod:tick` now runs the MIDI FX tick
  beside the LFOs, and a message that reaches the synth un-parks that same
  block. Waking on "a MIDI FX emitted" instead would switch the idle gate off
  permanently for a slot with **no synth** (Pre mode driving Move's own
  instrument): silent by construction, so idle forever, so woken on every
  generating frame to render nothing. The handshake is order-dependent —
  tick, then ONE `chain_take_midi_tick_wake`, then the render — because `take`
  is one-shot and a "no" is what clears the double-tick guard. Transitions in
  `chain_idle_tick.h` so `tests/host` can drive them.
- **An automation lane is ABSOLUTE and TIME-ADDRESSED, and it has no length of
  its own.** Breakpoints are beats from the clip's `loop_start`; playback wraps
  at whatever `loop_len` the clip has *now*, considering only points below it,
  so extending a clip reveals what was recorded there and shrinking it makes
  the tail dormant — nothing is rescaled and nothing is deleted. It drains
  through an **override** source class in `chain_mod` (`effective = (override ?
  override : base) + Σ offsets`), so LFOs still sum on top and clearing returns
  the parameter to the knob. **Move's clips carry no identity** — no id, no
  uuid — so a lane is keyed to a grid POSITION plus a fingerprint of the clip's
  notes, and a mismatch makes it STALE: retained, silent, never guessed at.
  **Unknown phase refuses** both playback and recording, and is never phase 0.
  The arm is Move's own Record button, read off its LED. See `docs/CHAIN.md`.
  **Only the CONTENT half of the fingerprint is compared** — neither loop field
  is, because a clip that grew and a clip whose loop was dragged are both the
  same clip, and going stale on either is silent. **And a content mismatch
  while NOT orphaned is an EDIT**: the lane re-stamps and plays on. Identity is
  CONTINUITY — a replaced clip went through a deletion, which the worker
  reports as `orphaned`. Before that, `note_count` + `first_note` meant adding
  or deleting ONE note silenced the clip's automation (measured on hardware),
  which is most of what anyone does to a clip.
- **A breakpoint is CLIP TIME in QUARTERS, and the loop is a WINDOW over it.**
  Move's notes are absolute from the clip's start (a clip whose loop is 8..20
  carries a note at 0.0, which does not play), so a lane in the same coordinate
  keeps automation on its notes when the loop moves or grows — loop-relative
  storage slid a sweep two bars and made a step p-lock unaddressable. The unit
  is the quarter: changing a set to **11/8** changed not one number in
  `Song.abl`, so only converting BARS needs the signature. Points outside the
  window are dormant at EITHER end, a pass wraps at the window (never at 0),
  and the dlsym'd seam did not grow an argument — the window's start rides in
  `fp[0]`. Documents are `V 2` and a `V 1` one is REFUSED, loudly: the format
  never shipped, and the two coordinates are indistinguishable per point.
- **A p-lock is a RECTANGLE, and a held step's phase is settled arithmetic.**
  `lane_point_t.hold` (free — the struct was padded) holds a value to the next
  point instead of ramping, the LEFT point of a segment deciding, and a rewrite
  replaces the shape with the value. `step_plock.h` inverts the verified
  mapping — but **Move NAMES the displayed page itself**, so the mapping is
  just `phase = stepEditorScrollPosition + step * res`: no bar, no signature,
  no page count, and 4/4 and 11/8 are one path. The bar-and-page form it
  replaced could only REFUSE a bar wider than the 16 buttons, which is every
  bar of an 11/8 set at 1/16 (22 steps) — p-locks did not work there at all.
  The scroll is read LIVE from the model now (it was file-aged, with a
  step-strip cross-check; both are deleted). Three more that each cost a
  hardware session:
  a **TRIPLET grid deactivates every fourth BUTTON** (12 steps per page, so
  `button != step`, and the duration cannot reveal triplet-ness — 1/16t and a
  straight 1/24 are both 1/6); a **p-lock edits the SELECTED clip**, which the
  file calls `isPlaying`, never the playing one (the model's `PlayingState`
  names it, stopped or not — stopped is how step editing is done).
  `lanes:plock_reason` names the refusal, because this runs on the SPI
  callback and several causes otherwise share one bit.
  **The GESTURE works** — `step_observe` forwards Move's steps to the UI, which
  writes `lanes:plock_step` on a knob COMMIT (a turn's write is DEBOUNCED, so
  the hook wraps `setParam` rather than sitting on one of six call sites).
  Verified on hardware, driven entirely by injection. The forward is PASSIVE,
  so a p-lock also toggles a note until the swallow lands.
- **CLEARING HAS FOUR GRAINS and undo is a SWAP.** `lanes:clear` was the only
  one and empties the whole SLOT — every clip, every parameter. Beside it now:
  `clear_clip` (the bound clip), `clear_param` (one knob on it), and
  `clear_target` (one component, which is what the module's own page offers,
  because that is where the knobs you automated are). `lanes:undo` is one
  level and SWAPS its buffer, so the same verb is redo — the right shape when
  the mistake is HEARD rather than seen. **The store cannot clear anything by
  itself**: a driving lane holds a modulation override, and dropping it
  without releasing leaves the parameter pinned where automation last wrote
  it. On the grid this is its own **Automation** section (the words matter:
  "Clear Clip Automation" truncates to "Clear Clip...", which beside Move's
  own clip deletion reads as *delete this clip*), each row naming its clip as
  `C1` — never `T3C1`, since `lane_track` IS the slot index. **Undo is slot
  level only**, one buffer per slot.
- **(RETIRED — deleted in #569; the model answers both.)** Recording on a clip
  Move had not saved yet (a length from the OLED step strip, then **adoption**
  once `Song.abl` caught up) and the strip decoder itself (`step_strip.c`, the
  `clip_state.json` / `/clip-state` readout). The measurements — a segment is a
  bar ROUNDED UP, a one-bar loop draws thin with no thickening, a TRIPLET
  suffix must parse (`1/8t`) — are kept in `docs/CHAIN.md`. **Never build a
  parallel model of Move's sequencer UI: read its answer.**

- **STEP CHANCE: hold ONE step, press Menu** -- in Move's NOTE view (not
  Session / Set Overview, by Move's own "Note Mode" / "Session Mode" / "Set
  Overview" announcements), over Move's screen OR the shadow UI; on a p-lock grid the withheld step is HANDED to Move when the
  menu opens, or Length/Velocity would act on nothing (`docs/CHAIN.md`). Chance
  (Elektron % ladder + A:B) is ours; Length and Velocity are MOVE's -- the jog
  passes through, or is rewritten in place to a Volume detent. Menu is
  swallowed on BOTH edges (with a step held Move still flips Note/Session).
  **Chance only reaches Schwung's instruments**: the gate is in `v2_on_midi`,
  after Move has already played the note. Matched by pitch + phase, so the
  shim relocates/prunes entries as Move's notes are edited on the shown page.
  **On Move 2.2+ Move rolls the percentage itself** and a note it drops never
  reaches the slot, so the walk is Always + A:B only and the bars show Move's
  %. Detected by `native_chance.h` -- never by the note format, because 2.1.1
  has `hasProbability()` and no Chance UI (`docs/CHAIN.md`).

### The knob grid / param pages — `docs/PARAM_PAGES.md`

~1000 lines on the page planner, every widget and the rule that selects it, the
peek / flip / dive gestures, animation, and the read budget. **Read it before
touching `src/shared/param_pages/`, `shadow_ui_param_pages.mjs`, or any draw path
in `src/shadow/shadow_ui.js`.** The load-bearing claims, so you know when to look:

- **An IPC read is ~2.8 ms; a whole page render is 1.68 ms.** Nothing reads on the
  draw path — values arrive on touch-down, on the rotation, or in the entry warm.
- **A read that did not answer must never become a picture.** Placeholder frames
  animated the first page of 46 of 95 fleet modules in.
- **`render()` is not the whole draw.** Nothing in `src/shared/param_pages/`
  clears the screen — that is what lets `render(ctx, {rect, bands})` place a
  page inside a caller's chrome — so anything full-screen is the frame owner's
  second call: `controller.renderOverlays(ctx, { clearScreen })`. Today that is
  the enum peek. It lived in `shadow_ui_param_pages.mjs`, where it was
  invisible to every module binding the controller from its own `ui_chain.js`:
  the peek was tracked on each detent, `applyInput` swallowed the Back that
  dismissed it, and it was painted nowhere. CW-78 and 6W6 both shipped that
  way.
- **A LIST never peeks, and the peek must OUTLIVE the turn claim.** The enum
  peek exists because a 30px grid CELL cannot show a word; a list row prints
  the option in full, so the panel covered a legible answer with the same
  answer and hid four rows doing it — worst on Global Settings, which is pinned
  to the list (`Skipback` blanking the screen to spell `Cap / Vol+Cap`). And
  `ENUM_PEEK_MS` was 700 against `TURN_CLAIM_MS` 1200 — matched to the chain
  card's decay, a constant that never shares a screen with it — so the list
  went while the header was still claiming the cell. 1500 now, pinned as an
  ORDERING between the two.
- **Two-option enums: the GRID flips on click, a LIST focuses instead** — and on
  the KNOB they split BY WIDGET, not by semantics: a **switch** has a track, so
  its form names a direction and it is direction-absolute (clockwise on,
  idempotent, no latch); the **boxed** enum square shows a state and no
  direction, so it TOGGLES either way, latched to one flick. The turn partition
  must EQUAL the draw partition or a shape promises what the knob won't do.
  `flipsOnClick` defines "is a two-way", not "flip".
- **Four opt-ins for a host that owns its pages, all inert when absent** —
  `turn: "absolute"` (a two-way steps by direction), `display: "big"` (read,
  not aimed; must FIT, else the old widget), `io.allowEnumPeek` (can only
  DECLINE) and `activity()` beside `settled()` (per-key durations; a stream is
  REPORTED, never aged out). `tests/host/test_fleet_render_baseline.sh` pins
  what every fleet cell draws and where a gesture lands it — the proof that
  "opt-in" moved nothing.
- **Two per-param declarations, inert when absent** — `peek: false` (the
  contract declines its own peek; allowEnumPeek is the host's) and `commit:
  "release"` (the turn is shown, the write waits for the hand to let go — an
  enum whose values are consequences, like movy's flat LFO Target, would
  otherwise drive every param it scrolls past).
- **Corner brackets and the chevron box do NOT both mean divable.** 967 divable
  cells on knob pages, 953 of them wearing no mark. Divability is a FOOTER fact.
- **`access: "read"` is a STROKE, not a widget** — dotted, ONCE per cell,
  wherever that cell's stroke already lives: a frameless dial gains a frame, the
  enum square dots the one it has, the opaque box is left alone. The input layer
  honoured readOnly for a long time while the DRAW layer did not, so a readout
  was pixel-identical to a control.
- A momentary fires from the knob too, **latched per gesture** — a rate limit
  still fires eight times across a two-second spin.
- **A widget can NAME a value that has no cell** — `viz.extra_keys`, capped at
  four, one read stop each. Before it, the only way to get a fact to a widget
  was to give it a knob, which is how a module shipped a read-only cell whose
  whole job was carrying a number to the cell beside it.
- **A widget's extra key can be `"live": true`** — also read every tick, taking
  turns on the one-live-read-per-tick budget (it keeps its rotation stop too); a
  canvas page's own `extra_keys` cannot (they stay on the rotation).
- **A module can own a PAGE (`as_page`), and it is a PAGE_KNOBS page with a
  drawer, NOT a new kind.** That is what makes the encoders work with no input
  code and the reads happen at all: 22 controller branches test PAGE_KNOBS, and
  threading a new kind through every one is how you get a page that looks right
  and does not respond. Three gates now ask `pageHasKnobs` — "does it have
  keys" — instead. `preset_browser` makes such a page the level's BROWSER, so a
  picture replaces a row of text; it must tick BOTH lanes, because a preset page
  returns early after its own. **The branch belongs in BOTH renderers** —
  `render_page_movy` is the one the device uses, and a version only in
  `render_page.mjs` is correct everywhere except on hardware.
- **`"live": true` says the MODULE drives this param**, so `:effective` is
  re-read every tick instead of on the rotation (which comes round ~4x/sec — an
  animation drawn from that is a slideshow). Two traps behind it: the chain host
  OWNED `:effective` and, for a key it was not modulating, asked the plugin for
  the PLAIN key, so a module serving its own driven value was never asked; and
  **the shim skips `render_block` on a silent slot** (one probe frame in 172),
  so an effective value computed there looks frozen until something plays.
- **A module may declare SEVERAL widgets, and for a long time exactly one
  registered.** The registry was always a Map; the single call site read
  `ov.widgetKind`, one *string*, so a second declared kind was dropped — and a
  dropped kind is not an error, it falls through to a built-in dial. Correct
  page, no log line. `widgetKinds` takes an ARRAY (several names, one
  `drawCell`, told apart by `group.keys[0]`) or an OBJECT (a drawer and a
  nominal each); the rule lives in `registerOverlayWidgets`, beside the
  registry, so `tests/host/` can run it, and an unusable declaration is LOGGED
  rather than dropped.
- **The widget registry is PROCESS-GLOBAL, and "already resolved" was asked
  about the process rather than about the component.** `tickComponentWidgets`
  opened `if (widgetModuleLoaded) return;` — the latch is a module id, so any
  truthy value stopped the retry, and `ensureComponentWidgets` sets it from
  EITHER call site. Open a module declaring no custom kind and the registry is
  emptied and the latch set to it; every component after that returned on the
  first line and registered nothing, so a module that HAS a widget drew the
  detector's dials until reboot — silent, because an unregistered kind simply
  does not claim its keys. The guard cannot be deleted (every frame would pay
  the 2.8 ms `_module` read it exists to avoid) and the component alone is not
  enough (the list editor relatches without this tick running), so it closes on
  a SIGNATURE of component + latched id — **stamped with the world the attempt
  LEAVES, not the one it found**, or a signature that recurs is mistaken for a
  repeat and throttled. The old source pin asserted the buggy line verbatim,
  which is how a defect gets defended rather than merely missed. Authors: a
  redeployed `canvas.js` is not re-read until you leave the component and
  return.
- **The widget latch is set BEFORE the load can fail, so it could not be the
  whole answer.** `ensureComponentWidgets` writes `widgetModuleLoaded = id` and
  only then resolves the module dir, reads `canvas.js` and registers — so a
  module whose script failed once was byte-identical in state to one that had
  succeeded: latched, empty registry, `id === widgetModuleLoaded` refusing every
  later attempt, the tick stamping it RESOLVED, and the cells falling through to
  ordinary dials in silence. Visiting a DIFFERENT module was the only escape,
  which is why the report is *"the waveform sometimes appears, and later they are
  plain dials"* and why switching away and back fixes it. It carries
  `widgetLoadOk` now, and **a module declaring no custom kind is SETTLED, not
  failed** — forgetting that half turns the fix into a permanent retry loop on
  most of the fleet. A failure is scoped to the VISIT (a second attempt on the
  same page reads the same bytes; not recording it re-parses a broken script
  ~4x/sec), and the boundary must reset the THROTTLE too or the retry resumes
  mid-count and a short visit ends before it lands. A script that loaded and
  registered nothing usable is settled — only failing to reach an overlay is
  retried — and the **one-strike disable survives**, structurally: a throw can
  only follow a registration, which settles.
- **A card is handed the PAGE's values, not only its own.** The payload is
  `{w, h, name, value, raw, values, nowMs}`. A card whose meaning depends on a
  sibling — the vowel of *which* character — otherwise had no route to it at
  all: no `getParam` on that path, and the card script is its own closure, so it
  cannot see what the module's `drawCell` set. The first module to need it used
  `globalThis` and a staleness stamp, which worked and was a side channel.
- **A module's OTHER draw surface is a CARD, and it FLOATS.** `drawCell` gives it
  one cell; `card_script` gives it the page — a bordered picture raised while a
  knob is held, gone on release. It is centred in the page's **FRAME**, not on
  the panel (`render()` takes a `rect`, so a full-screen centre painted over an
  embedded host's own chrome), and it blanks only its own rect, which is why it
  needs no `clearScreen` while the enum peek does. Same `frameCtx` contract as a
  widget, for a second reason: `card_w`/`card_h` are declared **per parameter**,
  so coordinates authored against one card are wrong on the next.
- **The sample CELL and the fullscreen EDITOR share one format table** —
  `wav_format.mjs`. They stream and sweep respectively, but "which bytes are
  the samples" was answered twice and drifted four ways, each reading as a
  broken file: the editor knowing only 8/16-bit RIFF (a Core Library kit drew
  in the cell and then said "unsupported" in the editor), the cell missing
  `WAVE_FORMAT_EXTENSIBLE` — which is **every** 24-bit WAV ffmpeg or sox
  writes — the cell reading signed AIFF 8-bit as unsigned, and both rejecting
  AIFC `twos`, the tag macOS's own `afconvert` emits for plain big-endian PCM.
- **A graphic must sit inside ONE ROW**; `alignGroupsToRows` reflows 24 fleet
  pages to keep it there, as a permutation *within* a page.
- Every scrolling list draws a scrollbar, and no list draws arrows.
- **A module-supplied widget draws into a FRAME and cannot name a screen pixel** —
  the rect varies sixteen ways (`cellW` is caller-dependent, `rowH` is dynamic and
  picks the render mode, a right-edge span is clamped). An unknown `custom:` kind
  falls through by **not claiming its keys**, one branch covering a typo, a failed
  load, an older host and a one-strike disable. Guarding in the shared walk
  instead of the singles branch silently yields a THREE-cell envelope with a key
  orphaned.
- **`visible_if` FAILED OPEN on the whole knob grid**, and had since the grid
  shipped. The evaluator resolved every condition against `hierEditorSlot` —
  the LIST editor's slot, which `enterParamPages` never sets — so from the grid
  it read slot -1, got `null`, and took the fail-open branch: a send meant to
  collapse to the armed type's cells showed all twenty, three pages deep, with
  nothing logged. The three synthesised contracts were already immune by
  overriding `io.visible`; only real modules were exposed. On `PARAM_PAGES` the
  grid's own identity is the context now, read **cache-first** — a re-plan
  follows every detent of a gating knob, and a blocking read per condition
  froze the OLED. And the cache is asked with the **TEMPLATE** key, never the
  resolved one: the controller files a child level under what it *lists*
  (`partlevel`), so asking with `sram_part_2_partlevel` missed every time and
  paid the read anyway — silent, because *a miss still answers correctly, only
  slowly.*
- **A write that leaves a condition key where the plan found it plans
  NOTHING** (`plannedGates`). Every write used to re-plan, and the 4-detent
  enum gate makes most writes repeats: on the Move `planPages` is ~10 ms
  (QuickJS, ~50x node), so turning a gating enum dropped the grid from ~56 to
  ~36 fps. A visibility re-plan also reuses the last trailing menus rather than
  calling `io.trailingMenus()`, whose host side is a blocking `:state` read.
  The jumbled VALUES in that report were a worn KNOB 1 — ask which physical
  knob first.
- **`level_walk.mjs` is the walk, and the LFO target picker is its second
  consumer.** Names must not be copied — nothing shows a grid page title beside
  the picker's row for the same level.
- **A module DECLARES whether it is a rack or a keyboard; it is never
  inferred.** `pad_layout` at the top of `ui_hierarchy` is `drums` | `chromatic`,
  and **absent is a third state** — all 100 captured fleet modules are in it.
  The tempting shortcut, "it has notes on its pages so it is drums", is wrong:
  key zones, multitimbral parts and chord modules all carry notes on melodic
  pages. Voices are described separately, and the two axes never imply each
  other. **ROOT ITSELF CAN BE THE RACK** — mrdrums declares its 16 pads *on*
  `root`, not in a sibling level, and skipping root made an earlier build a
  complete no-op for the flagship drum module while every fixture passed.
- **THE MODULE OWNS THE FOCUS; nothing infers it from what is PLAYED.**
  `child_index_param`, else `focus_param`, else the grid does not follow — and
  declaring neither is a valid choice, not a gap. A `synth:last_note` fallback
  was tried and deleted: **a sequencer plays notes**, so a running pattern
  changed the page on every hit in the bar, and a pad press cannot be told from
  a clip anyway (both arrive through the same MIDI_OUT echo). `last_note` is
  still served as a diagnostic and the test asserts it is never READ, because a
  read is what someone later starts navigating on again.
- **The one thing the grid DOES report about what is played is a VOUCH: a
  finger hit a pad.** `child_press_param` (sibling shape: `focus_press_param`)
  — while a declaring component is on the grid the shim ALSO forwards pad
  notes to the UI, passively, and the UI writes `"1"`. Never WHICH pad: the
  pad-to-note map is Move's, so the module pairs the vouch with the note it
  receives and still owns `child_index_param`. It exists because Move turns a
  press into an ordinary note *before* playing it, so downstream a hit and a
  sequenced note are the same bytes — which is why the rule above holds and
  this is not a hole in it. **The `pad_observe` flag is RESTATED every tick,
  never memoised**: the shim drops it unilaterally from four SPI-callback
  sites that never tell JS, so a mirror latches and the feature dies silently
  after the first Menu dismiss.
- **A focus answer may carry a CHANGE TOKEN — `"<count>:<level>"`.** The follow
  acts on a change, so a repeat does nothing — correct while a value is
  re-reported, wrong when it marks a second hit on the pad you are already
  editing. Hit kick, jog to Reverb, hit kick: a bare name leaves you on Reverb.
  9W9 published a counter for this before the contract existed; reading the
  fleet before designing at it is the whole lesson. `focusToken`, `voices.mjs`.
- **The header pad minimap is a PHYSICAL map**, gated on `pad_layout: "drums"`:
  the lit cell is the voice's note minus 36, so it shows where the pad is under
  your hand. A map matching the page order would be a second bank bar. Move's
  rack counts up from the BOTTOM-LEFT; off-rack draws the empty box rather than
  the nearest cell.
- **Hold Copy or Delete, then pick an instance** — copy, clear and one-level
  undo for any child level, opted into by `capabilities.claims_edit_ccs`. It
  is the one thing on the grid that reads `child_index_param` **itself, every
  tick, while a button is held**: the rotation refreshes that focus once every
  `keys.length + 1` ticks, which made the SOURCE the pad before the one you
  hit and made a second tap inside the window invisible — four pads tapped,
  one pasted, silently. And a failed read voids the whole snapshot rather than
  dropping a key, or a pad is copied without its sample and still reported as
  `PASTED`.
- **A worn encoder reports counts BACKWARDS, in bursts of up to ~14** — check
  WHICH physical knob before blaming a contract. `knob_direction_filter.mjs` is
  an opt-in per-knob majority filter (`/data/UserData/schwung/knob_direction_filter`,
  empty = all, or `1,4`), OFF by default because it swallows a healthy knob's
  small reversals. Grid input only; Move's own screens see the raw knob.
- **The voice-follow path writes no pad LEDs.** Move owns the pads while the
  shadow UI is up; `tests/host/test_voice_follow_no_leds.sh` fails on a MIDI or
  LED write in `syncVoiceFromModule` or `voices.mjs`.
### Slot buses open from the slot's SETTINGS — `docs/SHADOW_UI.md`

A `Buses` action row opens the slot's bus list; a bus's own menu opens its
8-position insert chain (`src/shared/bus_model.mjs` + `shadow_ui_buses.mjs`).

- **It was briefly the DOWN arrow, and that broke Move's octave PAIR.** Up and
  down are Move's octave shift and only Down was ever claimed, so on a
  splittable synth you could shift up and not come back — at the chain editor's
  default resting cursor position. `nav_down_claim`, the JS binding and the
  latched both-edge swallow are all gone; removing the byte restored
  `sizeof(shadow_control_t)` and `stay_in_shadow`'s raw offset 85, which
  schwung-manager reads (`shmconfig.go`).
- **THREE surfaces carry the row, because a slot's settings take three forms** —
  `CHAIN_SETTINGS_ITEMS`, `SLOT_SETTINGS` and `SLOT_GRID_ACTIONS`. The knob grid
  is the DEFAULT one (`enterChainSettings` gates on `paramPagesEnabled`), so a
  row only on the two lists is unreachable for most users.
- **Back from the bus list is a THUNK resolved once at entry**, not a view id:
  both destinations are re-ENTERED (only `enterChainSettings` knows grid-vs-list)
  and the thunk announces itself, so the announcement cannot disagree with the
  destination the way `hierEditorIsMasterFx` did.
- **A synth that publishes no `split_voices` shows NOTHING**, and that is a
  PIXEL fact: `chain/len2/synth-splits` is byte-identical to
  `chain/len2/sel-synth` and declared so, so a returning affordance breaks an
  equality rather than a hash. `null` from that read is a channel failure, not
  "cannot split" — chain_host.c clamps a plugin's -1 to `""` so the two cannot
  collide.
- **`Buses` is CONTAINERS, `Sends` is LEVELS, and they are two rows.** One
  screen held both, so `New Bus` sat beside a mixer, while the slot's own two
  send levels lived two screens away under a third name — and the mixer that
  called itself the sends view omitted `Main`, the source most slots use and the
  only one a busless slot has. The mixer carries Main now; the keys did not
  move. **In LIST view the two plain rows come back** (a grid has nothing for a
  screen reader to read out), and exactly one of the two forms is ever present.
- **A send level knob did ~17 flash writes per DETENT.** `saveSendFxChainConfig`
  walks both buses, reads a `:bypassed` per position and writes up to sixteen
  state files; the jog got away with calling it per detent because it steps by
  four and a hand is slow. `saveSendLevels()` is split out and the grid write
  marks a flag the tick flushes — a level change is not a chain change.
- **An LFO can target the slot send amounts** (`buses` / `main_send<N>`), and it
  is an OFFSET applied at the drain, never a write to `main_send_level`. That
  level is read back by `saveSendLevels()`, so driving it directly would persist
  a modulated value as the user's setting. The offset is zeroed every block —
  otherwise a disabled LFO leaves it stuck with no gesture that puts it back —
  and ADDED, so two LFOs on one send sum.
- **Orphaned voice ids are shown and are the only thing that can clear them**;
  every `bus<N>:voices` write is a whole-list replace, so the write CARRIES them.
- **A bus insert is a THIRD CHAIN TARGET.** Its parameters were unreachable —
  Click was the picker unconditionally and the encoders answered `null` — while
  the DSP had served `bus<N>:fx<K>:<param>` all along. Click EDITS now and
  Shift+Click swaps. Read `chain_params` and the entry gate's hierarchy through
  the BUS target: `slotChainTarget` answers null for "bus1:fx2", and an empty
  `chain_params` is what invents a `float 0..1` knob for every parameter.
- **The send mixer is ONE PAGE PER SEND PER KIND** (the `Send Mixer` row on the
  bus list — `Sends` under a menu called *Buses* read as "this slot's sends" and
  meant "a mixer for the buses' sends"): Send A/B are the buses, Voices A/B the per-voice sends, and a level
  with no keys is OMITTED rather than emitted empty. Its ROOT level carries no
  knobs on purpose — the planner names a walk root's page "Main" whatever it
  declares, and "Main / Send B" is not a mixer. **`paginate` is a whole-CONTRACT
  switch, not per-level**, so the pin to one page is dropped exactly when there
  are voice faders — 32 cells against 8 knobs leaves 24 undrawable, worse than
  the split the pin prevents. The `Send Mixer` door opens for a bus OR a voice; on a
  bus alone it was unreachable for the 32-pad rack the feature is for. A voice
  key is **`buses:voice<V>:send<M>`** — the prefix is load-bearing, since
  `bus<N>:` routes to a bus and a bare `voice7:send1` reaches the synth
  plugin.
- **The SLOT SEND is the only send that needs nothing of the module, and it has
  its own drain point.** A bus send and a voice send both require
  `split_voices`, which one module in the fleet publishes, so without this the
  two global send buses have no feed on an ordinary synth. It could not exist
  while `chain_drain_sends` was the only tap: that runs right after
  `render_block`, which under same-frame FX returns the RAW SYNTH (the
  `external_fx_mode` early return) while the slot's 8 FX run later in the shim —
  so it shipped once as a knob that read back its own value and moved no audio.
  `chain_drain_main_send` is taken in the shim's MIX pass instead, at the three
  sites where the slot's finished audio exists, and `send_accum[]` is cleared in
  the RENDER pass (which runs after the mix), so both taps describe one block
  and neither is consumed twice. Post-fader via `shadow_effective_volume`, so
  mute and solo silence it. Key `buses:main_send<N>`; edited in **Slot
  Settings** (a `Sends` grid page plus a row on both lists), never on the bus
  Send Mixer, which a slot with no buses never sees.
- **`SLOT_BUSES` is 8, and raising it is NOT free.** Everything takes the cap as
  a parameter (`bus_route.h`, `bus_mix.h`), but `bus_config_t` is 9844 bytes and
  sits `SLOT_BUSES` deep in `patch_info_t`, which is a STACK LOCAL on the SPI
  callback (`v2_set_param`'s `load_file`) and `MAX_PATCHES` deep in
  `chain_instance_t`. 4 → 8 took that frame from 194 KB to 232 KB and the
  instance from 7.19 MB to 8.44 MB. The JS copy in `bus_model.mjs` must move
  with it; `test_bus_model.sh` fails on drift and `test_bus_route.sh` reads the
  cap out of the header.
- **The bus file format had a READER AND NO WRITER, and every load WIPED it.**
  `patch_info_t` is zeroed, so a document with no `"buses"` reached
  `chain_bus_apply_patch` as four absent buses and it reset all four —
  loading any preset destroyed a live kit in silence. `busPatchFields`
  (`bus_model.mjs`) is the producer; key ORDER is load-bearing (`bus_field`
  takes the first hit in the object's span, and an insert's opaque `state` is
  inside it), and a failed `buses:config` read bails the save rather than
  writing a document that deletes the buses.
- **Close the FX gate BEFORE posting the worker.** `chain_bus_request_alloc`
  posts; it ran one statement ahead of the `fx_req_seq` bump in
  `chain_bus_apply_patch`, so a reconcile could `dlclose` an instance the RT
  side still saw the gate open over. `bus_close_fx_gate` is split out from
  `bus_post_work` for that, and `tests/host/test_bus_gate_ordering.sh` fails on
  a post that precedes its close.
- **Sends are GLOBAL, and that is a cost decision.** Per-slot sends mean four
  reverbs when four slots want one. Two device-wide buses instead, hosted as
  `master_fx_slot_t` like Master FX, **post-insert and post-fader**, with A→B
  applied between A's chain and B's so **B can never reach A** — feedback-safe
  by construction, with no loop detection to go wrong. Shift+Vol+Menu opens a
  PICKER over all three FX buses now, and the editor is parameterised by key
  prefix (`master_fx:` / `send1:` / `send2:`) rather than triplicated. A send
  return belongs to no slot, so it lands in **stems 6 and 7** — without them the
  four slot stems stop summing to the master the moment a send carries signal.
  **Design credit: PR #121 (legsmechanical)**, re-implemented on current `main`
  because that branch's merge-base is 2026-03-04.

### Recording / capture

Audio capture is shim-side: the Quantized Sampler (Shift+Sample) and Skipback
(Shift+Capture) — see Shadow Mode below. (The old chain-host CC 118 recording
was deleted in the 2026-06 cleanup; it was only reachable through the
unreachable v1 plugin path.)

**Save Stems — `docs/SHADOW_UI.md`.** Global Settings → Audio → **Save**
(Master / Stems / Both), honoured by all three recorders — the sampler,
Skipback and **Song Mode's Record button, which needed no new recording code
because it already went through the same sampler**.

- **A stem is a SLOT, and that is forced, not chosen.** Under Move→Schwung the
  shim builds a slot as `move_track[s] + synth[s]` and *then* runs the slot FX
  on the SUM, so Move's track and Schwung's synth are inseparable after that
  point — the four slot stems ARE the four tracks, and they sum to the master
  exactly **until a global send carries signal**. A fifth **Move** stem carries
  the mailbox mix for the case Move→Schwung is OFF and there is no split to be
  had. Under Move→Schwung it carries Move's tracks past 4 on a set that has them (no
  slot owns them) and is INVALID otherwise, or a stem sum would double every
  instrument. Stems **6 and 7 are the two send returns**, tapped
  post-send-chain at the return level — the identical block `bus_mix_send()`
  adds to the master — because a shared return belongs to no slot and would
  otherwise be in the master file and in none of the stems, silently.
- **Stems are PRE-Master-FX.** MFX runs on the summed bus, so with a chain
  loaded the stems do not add up to the master file.
- **The capture gate opens on the RT ARM, not in the worker** — `sampler_state`
  is RECORDING the moment the arm returns and the worker runs ~200 ms later, so
  opening it there put a few hundred ms in the master and not the stems, offset
  for the whole take by the master's preroll trim. The mode is latched there
  too. **And stems are captured BEFORE the master**, because both apply the
  fade-in ramp and the master is what consumes the counter.
- **A silent stem's file is DELETED at finalize, never opened lazily** — a lazy
  open would start the file at the first sound rather than at t=0.
- Skipback stems are capped at **60 s** against the master's 5 minutes (seven
  rings at the maximum is ~370 MB; 60 s × 7 is ~71 MB) and are a SUFFIX of it.
  The cap was NOT shortened to restore the old "same as one master buffer"
  anchor — that would silently truncate the stems of anyone already running a
  60 s Skipback.

## Shadow Mode

Shim intercepts hardware I/O to mix shadow audio with Move's output.
### A param read has THREE answers, not two

`shadow_get_param` (`js_shadow_get_param`, `src/shadow/shadow_ui.c`) returns:

```
JSON / text   the component answered
""            the channel served us, the key produced nothing
null          the read did not complete — claim refused, response timed out,
              or the answer belonged to somebody else
```

`null` is **not news about the module.** Collapsing it into `""` cost three
separate bugs in one day: `impressive-chords` reporting a literal `"[]"` for
`chain_params` and being believed; missing metadata making the grid invent a
`float 0..1 step 0.01` knob and write `0.058750` into an enum; and granny's
knobs reordering with `sample_path` on knob 1, because a timed-out
`ui_hierarchy` read was read as "this module has no hierarchy", paginated
`chain_params` instead — and then **latched**, because the invented metadata
looked complete enough to settle.

**Never let a failed read produce a plan, a default, or a cached verdict.**
Branch on the RAW value before parsing: `parse(null)` and `parse("")` both give
`null`, so by the time it is parsed the distinction is gone and only the caller
that saw the wire can report it. In `page_controller.mjs` that is
`contractUnresolved` — plan nothing, keep the previous page set if it is the
same component, retry on `CONTRACT_RETRY_INTERVAL_TICKS` up to
`CONTRACT_RETRY_LIMIT`, and refuse to `metaSettled` while unresolved.
`planPages({ unresolved: true })` returns no pages for any other consumer.

Wrinkle: `tests/fixtures/module-contracts.json` records `ui_hierarchy: null` for
the four modules that genuinely declare none, so at PLANNER level `null` still
means absent. The tri-state exists only where the wire is visible.

(granny's read fails because it loads a WAV synchronously inside `set_param`, on
the SPI thread that serves param requests. That realtime violation lives in its
own repo and is not fixed here.)
### Shadow UI internals — `docs/SHADOW_UI.md`

The synthesised contracts (Global Settings, Slot Settings, Master FX Settings), the
component load gate, and the input-dispatch order. Read it before editing
`src/shadow/shadow_ui.js` or its `.mjs` siblings.

- **Component/tool UI loads must restore host callbacks, including on failure.**
  Use `shared/ui_module_load.mjs`; see `docs/SHADOW_UI.md` for MIDI ownership.
- **Whatever is drawn LAST must be fed FIRST.** The draw path is a switch with the
  overlays painted after it; the input path is a run of early-outs *before* it. The
  two orders are the reverse of each other, and nothing at either site says so.
- **A module that takes the PADS is released by an INVARIANT, never by an exit
  list.** `pad_block` is raised by a component's own `ui_chain.js` (9W9) and
  lowered by that module's `tick()`, which runs from ONE place — `case
  VIEWS.COMPONENT_EDIT` in the draw switch. Since the shim enforces it inside
  the `shadow_display_mode` branch, a stranded flag is **pads dead in the
  Schwung UI and fine on a Move track**, with knobs, jog and Back all working.
  One field device had it stuck for 13 hours across two shim inits (`/dev/shm`
  outlives `restart-move.sh`). Enumerating exits failed TWICE on hardware:
  `unloadModuleUi` misses a jump that keeps the module loaded, `setView` misses
  co-run, and a Track tap means dismiss *or* switch-slot depending on Keep
  Schwung. `reconcilePadBlock()` restates it every frame beside
  `reconcileCcClaim()`; `js_host_pad_block` is idempotent **against the SHM**,
  which is what makes a per-frame restate free AND is why the caller must never
  memoise — the shim drops the flag unilaterally, so a mirror latches. **The
  on-screen KEYBOARD is the second claimant and no longer lowers it either**:
  `closeTextEntry`'s `host_pad_block(0)` was correct only while a keyboard
  could not be open over `COMPONENT_EDIT`, which a module-owned grid's `Save
  As` row ends — it wrote 0 over a running module's claim. Same answer as the
  exits: the close hands the decision back to the reconcile.
- **A requested exit is not a crash.** While `should_exit` is up the shim's
  watchdog does not respawn shadow_ui (it used to, within ~750 ms, reloading
  every slot un-faded), and SIGTERM now saves through that same path. A
  teardown must signal shadow_ui BEFORE killing the shim that serves its reads.
- **Duplicating a set copies EVERYTHING but an exclude list**
  (`set_state_copy.mjs`). It was a list of what to copy, and chance, lanes,
  scenes and the send FX were silently dropped from every duplicate.
- **A timed-out read empties NOTHING, and latches nothing.** A `null` recorded as
  "this position is empty" made a filled chain position open the module picker —
  and the *correct* read milliseconds later is what made it permanent, by matching.
- **A component editor WAITS; it does not decide from one read.** Everything that
  knows how to wait sits behind the entry, and the fallback is irreversible.
- Global Settings is six sections = six PAGES. **One section, one page** is
  load-bearing — but the rule is "never SPLIT", not "never exceed eight".
  **A `menu` on a level costs that section a SECOND page**: the planner emits
  it after the level's grids and nothing merges menu entries into a knobs
  page. That is why Connect and Help are write-only PARAMS on System rather
  than a menu — `access: "write"` makes a two-option enum a trigger, so a
  click fires it and a knob cannot edit it, and three rows fit one screen.
  The contract test pins the exact page LIST, so folding a menu back in fails
  with the shape rather than with a count.
  **Eight is the number of physical KNOBS**, and this screen is pinned to the
  LIST (`layout: LAYOUT_LIST`), which draws five rows and scrolls the rest.
  The planner was chunking it as a grid anyway, so a ninth param silently
  became a `<Section> - 2` page holding one row; it is handed `paginate: false`
  now and a section is one list however long. Audio currently holds eight. The flag is a
  property of the CONTRACT, never inferred from the layout — the layout is
  also `LAYOUT_LIST` with the screen reader on or Param View set to List, and
  a module's pages are authored groupings that must keep their shape.
- **The LFO target picker groups by level, and the grouping is LOSSLESS** — an
  orphan sweep into "Other", asserted over all 95 modules. It was one flat list
  of 418 rows for minijv. The group step is SKIPPED, not emptied, and Back
  branches on that. **A child level lists TEMPLATES** — resolve them through
  `child_key.mjs` or a drum module files 200+ keys under "Other".
- **`[Check Updates]`, `[Module Store]` and Services → File Browser are GONE,
  and one of the three could not simply be deleted.** Detection listed what
  was outdated and then sent you to the manager to install it — which shows
  that list beside the button that acts on it. The store pointer printed
  `move.local:7700`. Both are replaced by **Connect** (Global Settings →
  System → **Web Manager**, a row beside Analytics and Help, and every
  `[Get more...]` row),
  which draws the device's own IP and a QR of `http://<ip>:7700` —
  `src/shared/{qr,connect_screen}.mjs`, `host_get_device_ip()`. The File
  Browser toggle started a bundled binary serving all of `/data/UserData`
  with `--noauth` on :404 **from a flag file read by `shim-entrypoint.sh`**,
  so removing the toggle alone would have left a device that had it switched
  on serving :404 at every boot with nothing left to turn it off:
  `retireFilebrowserService()` deletes the flag and kills the process, once.
- **`shadow_config.json` has TWO writers.** schwung-manager writes four audio
  keys there and nothing else; the autosave wrote the shadow UI's boot-time
  cache over them every ~5 s, so the web's Move Resample "switched back". A
  value differing from what the UI last PERSISTED is adopted
  (`web_settings_adopt.mjs`) — compared against the cache, on-device changes
  would revert instead.
  The schema test (`test_manager_settings_reach_device.sh`) requires every
  web setting to have a route the DEVICE reads; Param View and Open With had
  none, and the manager's control-segment mapping was nil on every boot until
  `control()` made it lazy.
- **A Track tap switches SLOT (`Keep Schwung`, default ON — a reversal); off it
  dismisses** — enforced in the SHIM, on the PRESS, *outside* the long-press block
  (that block is gated on the trigger mode, so a jump inside it works on
  `Both`/`Hold` and silently not on `Shift+Vol`). Shift+Track still exits. It is
  a **bool**, not a two-option enum: same click path, but only `off|on|…` words
  draw the SWITCH — anything else is the enum square, i.e. a menu.
- **Module lists file a module into Favorites or your own lists, and
  `drawFooter` DROPS a hint pair that does not fit** — silently, with every
  pair after it, so the membership screen's PRIMARY action was the one word
  missing from its own footer. A footer names the verb of the row under the
  CURSOR. The swap picker's row 0 filters by list; the filter persists across
  pickers but is re-resolved per picker, and its cursor SCANS rather than
  counting, because the move rows sit under the loaded module.
- **A TURN on a door LISTS; a JOG CLICK NAVIGATES.** Turning an LFO Target
  cell opens every target as ONE flat list (module dividers with the POSITION,
  "SYN Mini-JV" / "FX1 Freeverb", sections indented under them); turning a file
  cell lists the files in its CURRENT folder only. Release commits, Back
  cancels, nothing is written while scrolling -- a module may load a sample in
  `set_param`, so per-detent writes would be per-detent loads. Hold + click
  still opens the hierarchy. The grid hands the turn over via `io.turnDoor`,
  with `held`, because the host's touch tracking is off while the grid owns
  input.
### Shortcuts

Shadow UI access gated by **Global Settings → Shortcuts → Shadow UI Trigger** (`shadow_ui_trigger` in `features.json`): `Both` (default) / `Long Press` / `Shift+Vol`.

**Shift+Vol combos** (modes Both / Shift+Vol):
- **Shift+Vol+Track 1–4** — open shadow / jump to slot settings
- **Shift+Vol+Menu** — Master FX
- **Shift+Vol+Step2** — Global Settings
- **Shift+Vol+Step3** — Scenes (see Scenes below)
- **Shift+Vol+Step13** / **Shift+Vol+Jog Click** — Tools menu (overtake modules below the divider). Jog-click also exits an active overtake module.
- **Shift+Sample** — Quantized Sampler
- **Shift+Capture** — Skipback (last 30 s)

Both write the mixed master by default, or per-track stems, or both — Global
Settings → Audio → **Save** (see Recording / capture).

**Anywhere** (independent of the trigger mode, and whether or not the shadow UI
is on screen):
- **Shift+Copy** — snapshot every slot + Master FX
- **Shift+Delete** — put the snapshot back
- **Shift+Volume** — the scene fader (Global Settings → Shortcuts → **Scene
  Fader**, default ON — it takes Shift+Volume away from Move; turns AND touch
  are withheld)
- **Program Change on Scene PC Ch** (default **16**, external USB) — PC 0-15
  selects scene 1-16, 126 takes the snapshot, 127 recalls it; those PCs are
  swallowed from both buffers, so they no longer reach a slot or Move track

**Long-press** (modes Both / Long Press):
- **Hold Track 1–4 (500ms) → TOGGLE between the two worlds.** From Move it opens
  that slot's editor; from the shadow UI it dismisses and leaves you on that
  Move track. Its own inverse, so you long-press back and forth. The Move-track
  tap is injected on BOTH directions — it is what made Move's selected track
  follow the slot, and it is why the dismiss lands somewhere useful rather than
  on whatever track Move was on.
- Hold Menu (500ms) → Master FX
- Shift + hold Step 2 (500ms) → Global Settings
- Shift + hold Step 3 (500ms) → Scenes
- Shift + Step 13 (immediate) → Tools menu
- **Not inside a tool.** While `overtake_mode` is set the module owns the step
  buttons, so the Shift+Step 2/3/13 shortcuts (plain and Shift+Vol) and their
  hint LEDs are off — Song Mode uses Shift+Step N for step N's settings. Same
  rule as the CC shortcuts: only Shift+Vol+Jog Click (exit), Shift+Vol+Back
  (suspend) and Shift+Capture get through.
- Tap Menu while shadow UI shown → dismiss. **Tap Track → switch to that slot**
  (**Global Settings → Display → Keep Schwung**, default ON; off restores the
  old dismiss). Shift+Track dismisses either way.

Long-press is suppressed once the volume knob is touched during a track press (so Track-hold + knob adjusts track volume without opening shadow UI). See `track_vol_touched_during_press[]` in `schwung_shim.c`.

**While shadow UI shown** (any mode):
- **Mute + Jog Click** on focused chain/MFX module — toggle bypass. Audio passes through; MIDI FX become passthrough; synth render silenced while MIDI flows (state advances, tails ring out, clean unbypass). 4-row 'B' glyph above the module box.
- **Delete + Jog Click** on a focused, populated chain/MFX module — remove it, through the same commit as the "Remove Module" row / picker "None". Held state is the shim's `delete_held` byte, **never a forwarded CC 119** (a JS flag never sees a release made while the UI is hidden). See `docs/SHADOW_UI.md`.
- **Mute + Track 1–4** — slot mute. **Shift + Mute + Track 1–4** — slot solo.
- **Shift+- / Shift++** — latch (tap) or hold the active scene's A / B snapshot for editing.

Mute (CC 88) is passed through to Move firmware (even while shadow UI is shown) so Move-native **Mute + Pad** (per-drum mute) works. `shadow_mute_held` is tracked from the hardware buffer independently, so the shadow combos above still work. Consequences: a plain Mute tap also toggles Move's selected-track mute, and Mute + Track double-mutes (shadow slot + Move track). **The slot FOLLOWS Move's track mute, solo AND volume rather than toggling beside them** — a blind toggle stays opposite forever once the two drift (a plain Mute tap mutes only Move). **Primary source: Move's LIVE MODEL** (#552/#567, `move_model_sync.c`, `docs/MOVE_MODEL.md`): the mixer's `mSpeakerOn` / `mSolo` (LEVELS on a new document — set load, first snapshot after boot — EDGES after) and `mVolume` (EDGES only, so a set load keeps the set's saved slot levels), applied on the SPI thread through a ring — so Schwung's own slot controls hold between Move gestures. The selected track is read from the model too (`move_model_sync_take_selected`). A Move track-volume edge goes through the scene hooks like any `slot:volume` write (a lock while a snapshot is armed, a takeover otherwise). **Fallback only when the model is not live** (`move_model_sync_active()`): the D-Bus `"<instrument> muted/unmuted/soloed/unsoloed"` text paired with the gesture (`src/host/mute_follow.h`) and, at BOOT and SET LOAD, the set's `Song.abl` (`song_abl_mix.h`, `song_mix.mjs` → `slot:move_mix`) — **`speakerOn` has an OBJECT form** (`{"value": false, "presetValue": true}`) that a truthiness test reads as unmuted. This REVERSES fa6b97509 (2026-03), which removed the Song.abl sync on the view that slot and track mute are independent; they are not — Mute passes through. A consequence: a slot cannot keep a mute its Move track does not have past a set load. Solo is EXCLUSIVE on both sides (Move's confirmed 2026-09-26), so the live follow unsolos the other slots; a set load copies the file as-is. (A former `shadow_dbus.c` auto-correct matched any announcement ending in " muted"/" soloed" and applied it to the selected slot; Move utters drum kit/pad names with those suffixes — e.g. "Lay Down Kit muted" — and Schwung's own TTS loops back through the same handler, so it spuriously muted slots and persisted the state, silencing audio across all projects. Removed; a version-stamped one-time heal in `shadow_state.c` clears any already-stuck persisted mute/solo on upgrade.) Bypass persists via per-slot autosave (`slot_N.json`, `master_fx_N.json`); patch-library reloads start with bypass=0.

### A master-bus metronome is gone under Move→Schwung by CONSTRUCTION

- Not by a bug: `rebuild_from_la` composites only the four per-track Link Audio
  slots, and Move mixes its click at master. Schwung plays its own, following
  `Transport.mIsMetronomeOn` in Move's live model (#567); only when the model
  is not live does it fall back to Move's `"Metronome On"` / `"Metronome Off"`
  announcement — **exact equality on the whole normalised string**, which is
  what separates it from the removed mute auto-correct that matched a suffix
  and fired on Move's own drum-kit names. **Never persisted, because Move does not persist it either**
  — that is what makes off-at-boot the truth rather than a guess. The click
  mixes **between the `unity_view` snapshot and the master-volume scaling**, so
  it is on the DAC and in no recording. `Main − Σ(tracks)` is NOT the
  metronome (`returnTracks`, `masterTrack`).
- **A click that is "early, worse at low tempo" is a PHASE error, not a
  latency.** `shadow_transport_pulses` is zeroed on MIDI Start and incremented
  by the first clock — which IS the downbeat — so beats sit at **24N+1**, and
  firing at 24N was one pulse early (125 ms at 20 BPM, 20.8 at 120). Measured
  at two tempos to separate it from the 19.6 ms Link Audio transit stacked on
  top; **one tempo cannot separate two terms.** `recall_quantize` had the
  identical off-by-one and is fixed with it — the grid now lives once, in
  `src/host/transport_grid.h`, because one fact with two consumers written
  down nowhere is how both got it wrong. See `docs/SHADOW_UI.md`.
- **The speaker EQ has the same shape, and Auto is only its DEFAULT.**
  `rebuild_from_la` also bypasses Move's MoveSpeakerEnhancer, so the shim runs
  an emulation of it — jack-following, and biased hard toward OFF because a
  stray CC 115 "speaker" while headphones are plugged is the hollow-audio bug
  and less bass on the speaker is the better failure. That bias leaves a device
  whose jack reads wrong in either direction with no way out, so **Global
  Settings → Audio → Spkr EQ** is Auto / Off / On
  (`shadow_control_t.speaker_eq_mode`, persisted as `speaker_eq` in
  features.json). **On does NOT escape `rebuild_from_la`** — outside
  Move→Schwung Move's own enhancer is in the path, so forcing it on would run
  it twice.

### Quantized Sampler

Shift+Sample. Source: resample (incl. Schwung synths) or Move Input. Duration in bars (or until stopped); uses MIDI clock, falls back to project tempo. Starts on note event or play. Saved to `Samples/Schwung/Resampler/YYYY-MM-DD/`.

**The take is recorded THROUGH the preroll and trimmed afterwards** — starting
on the count-in is what makes it sample-accurate to the downbeat. That trim was
a no-op from 2026-04 to 1.2: the WAV was opened `"wb"`, so its `fread` returned
0, the copy broke on the first pass and the `ftruncate` ran anyway — leaving the
COUNT-IN on the card at exactly the right duration with the tail cut, which
reads as a sampler that ignores preroll rather than as a file never rewritten.
It logged success. **A short read must never become a truncation, and a length
assertion would have passed the whole time** — see `docs/SHADOW_UI.md`.

### Feedback Protection

Loading a chain module / tool that consumes line-in shows "Speaker Feedback Risk" warning if speakers active AND no line-in cable. Jog-click proceeds, Back aborts.

Gate fires when: module's `capabilities.audio_in == true` AND `component_type` is NOT `audio_fx`/`midi_fx` AND the speaker is active (`speaker_eq.speaker_active`, mirrored to `shadow_control->speaker_active`) AND NOT `shadow_line_in_connected`.

**Continuous feedback guard (bypass-on-risk, auto-clear when safe).** The interactive gate only runs on *user* selection, so a restored line-input slot would activate hot at cold boot (jack state is unknown to the shim there) and feed back. Now there's a continuous guard:
- **Shim, at boot:** any restored line-input slot is brought up **BYPASSED** (real `synth:bypassed=1` — the visible "B" glyph) with `feedback_hold = 1` as the guard's marker (`shadow_slot_apply_boot_feedback_hold` in `shadow_chain_mgmt.c`, both boot-restore paths). Bypass is set *after* `load_file`, so it survives the per-set mute-state load (which only touches `muted`). Chain host exposes `synth:consumes_line_input` (parsed from `capabilities.audio_in` via the new `json_get_bool_in_section`, since `audio_in` is a JSON boolean) and `synth:bypassed` get/set.
- **JS, continuously** (`reconcileFeedbackHolds` in `shadow_ui.js`, throttled ~4×/sec): for each Line In slot — **risk present** (`host_speaker_active() && !host_line_in_connected()`) → bypass + announce + raise the **"Feedback Risk"** modal when the shadow UI is on screen (gated on `shadow_get_display_mode() === 1` so it can't hijack Move's jog/back while hidden); **safe** → un-bypass + auto-dismiss the modal; **manual un-bypass (Mute+JogClick) or modal "Override"** → treated as a session override (no re-bypass until safe again or reboot). This re-bypasses on mid-session headphone *unplug*, not just at boot. Param plumbing: `slot:feedback_hold` get/set on the slot struct's new `feedback_hold` field. The modal (title/lines/footer/announce) is customizable via `confirmLineInput(label, cb, opts)` in `feedback_gate.mjs` + `drawConfirmOverlay(title, lines, footer)`; `feedbackGateCancel()` dismisses it programmatically when risk clears.

**Global default always empty.** The one-time per-set migration (`shadow_batch_migrate_sets`, `shadow_set_pages.c`) no longer copies the global `slot_state` into each set — it seeds **empty** `{}` slot/master_fx files + a default chain config (`seed_empty_set_state`, mirroring the JS new-set path). A stale global slot (e.g. an old line-in + reverb autosave) can no longer propagate into every set and reload on boot. (This is migration-only and gated by `set_state/.migrated`; it does **not** scrub sets already migrated — those rely on the boot bypass or manual cleanup.)

Impl: `src/shared/feedback_gate.mjs` (predicate + modal), `src/shadow/shadow_ui.js` (call sites + continuous guard), `src/schwung_shim.c` (XMOS CC 114 line-in, CC 115 line-out). Out of scope: Move firmware's autosample / line-in monitoring; Quantized Sampler "Move Input" toggle (fullscreen menu makes JS modal inert). See `docs/plans/2026-04-30-feedback-protection-design.md` and `docs/plans/2026-06-25-boot-feedback-fix.md`.

### Skipback

Shift+Capture saves last 30 s. Same source as sampler. Output: `Samples/Schwung/Skipback/YYYY-MM-DD/`.
### A set switch CONFIRMS each slot — `docs/SHADOW_UI.md`

- **A restore write that timed out may still be LANDING**, so it is never
  re-sent on a timeout: since #605 each one holds the param channel for a fade
  plus the module's create/destroy. Re-sending started a second load of a
  module still being built, left the OUTGOING set's module in the slot, and
  autosave then wrote it into the NEW set's file. Every slot is read back
  against its file; one that is not confirmed is held from autosave while it
  still carries the outgoing modules (`slotRestoreHolds`).

### Drum Pads (finger-drumming layouts) — `docs/SHADOW_UI.md`

- **The layout rewrites the pad number in Move's mailbox**, after the
  compaction and before the synthetic presses. Move only ever sees its own
  sixteen Drum Rack pads; Schwung's readers above it see the finger.
- **Only on a Drum Rack in Note view**, and unknown counts as no.
- **A release goes where its press went**, whatever changed in between.
- **The LED caches stay in Move's pad numbers**; only the hardware frame is laid
  out. Do not "fix" a cache reader to the new positions.

### Snapshot / recall — `docs/SHADOW_UI.md`

Shift+Copy snapshots all 4 slots + 8 Master FX, Shift+Delete puts it back.

- **A recall writes STATE, never SHAPE.** `load_file` is what restores module
  identity and it REINSTANTIATES — cutting reverb tails, resetting arp phase,
  which is the opposite of an A/B. A position whose module was swapped since is
  skipped and **counted**; the count is the whole feature, because a partial
  restore that reports nothing is indistinguishable from a working one.
- **Recall Quantize** (Global Settings → Shortcuts, default Off) makes
  Shift+Delete wait for the next beat / bar / 2 bars. A SETTING, not a second
  gesture. Ignored while the transport is stopped — a queue with no clock never
  fires. The division is a field in `shadow_control_t`;
  `load_feature_config()` runs once at init, so a setting parsed there would
  need a reboot. `sampler_clock_count` is NOT a beat
  counter — it only advances while the sampler is RECORDING — so the queue uses
  `shadow_transport_pulses`. The boundary maths is in `recall_quantize.h` so
  `tests/host/` can run it: the next boundary is never the current one, and the
  lead is clamped below the division or a fast tempo degrades it to instant.
- **The snapshot is re-seeded from the set on every set load**, so it means one
  sentence and is never older than the session. It lives in
  `set_state/<uuid>/snapshot/` — a global dir would be the one piece of chain
  state that does not travel with the set.
- **There is no second serializer.** A take is `autosaveAllSlots()` +
  `saveMasterFxChainConfig()` and a file copy; those writers already carry every
  guard (bail-if-empty, skip-if-unchanged, shim-reports-empty).
- **`ui_flags` is FULL and cannot be widened** — `ui_patch_index` sits at +8
  with no padding, so a uint16 moves every field behind it and `sizeof` is a
  contract between two binaries. Flags 0x0100+ live in `ui_flags_ext` (was
  `reserved16`); the JS binding presents one flat word.
### Scenes (Octatrack-style morphing) — `docs/SHADOW_UI.md`, `docs/CHAIN.md`

32 SNAPSHOTS of locks (A1-16, B1-16, on the pads) and 16 SCENES (steps), each
a pairing of one A and one B, across the slots, Master FX, both sends and the
host's own settings; one crossfader (Shift+Vol+Step3 opens the Scenes screen).

- **The DSP morphs; the UI moves ONE byte.** Slots through a MORPH contribution
  in `chain_mod` that stores the two ENDS and resolves them against the LIVE
  base; buses in `shadow_scene_bus.c`. The formula exists once, in
  `src/host/scene_morph.h`. A JS morph would cost ~2.8 ms per locked param per
  detent.
- **The edit ARM is decided below the UI** (chain host + shim), for the p-lock
  reason: a module-drawn screen's writes never pass the host wrapper. Delete
  held while armed UNLOCKS (also below the UI) and is CLAIMED, or it deletes a
  clip on Move.
- **A `<comp>:state` read saves the KNOB, not the morph.** Every save path reads
  the state blob, and a module serialises what it holds now. Measured on
  hardware before the fix: a reboot restored the fader's value as the knob.
- **`scenes.json` is never written for a set before its bank is CONFIRMED
  loaded** (read back per scope), a save needs every scope's answer, and a
  shadow_ui restart ADOPTS the live bank rather than reloading the file.
- **Snapshots are on the PADS and scenes on the STEPS, only while the Scenes
  screen is up**; Shift+steps always reach Move. `scene_surface` strips Move's
  LED repaints and restores them on release.
- **The user's value is never overwritten** -- module params morph through
  `chain_mod`, sends / volume / pan / returns through an override the mix reads,
  LFO fields keep a base -- so every read and save sees the knob. The one read
  that shows the morph is the `scenes:driven` diagnostic.
- **A knob turned on a driven param is HEARD** (the live takeover): anchored at
  the fader, morphing from there toward whichever end the fader heads for,
  released at an end. Applied as a CHANGE to what is heard, because the UI's
  knob works from the knob's own value.
- **Program Change on Scene PC Ch (default 16)**: 0-15 select a scene -- applied
  by the SHIM from a mirrored pairing table, on the frame it arrives -- 126 / 127
  take / recall the snapshot (never a toggle).

### USB-C Audio-Out Source

Move's Settings menu picks what a connected computer receives over USB-C (Mic or
Main Out), and Move's firmware does not persist it. **Schwung no longer persists
or replays it as of 1.3.2.** The feature could leave XMOS's separate source and
monitoring fields inconsistent: one field reported Main Out while USB-C still
carried the microphone, while restoring the monitoring field muted the built-in
speaker. Move owns this setting again; the Global Settings row is removed.

Compatibility is deliberately non-destructive: `usbc_out_state` and the old
`shadow_config.json` key are left on disk, but config loading cannot enable the
feature and `master_fx:usbc_out_persist` accepts old SETs only as no-ops while
GET reports `0`. The dormant wire codec and investigation history remain in
`docs/SPI_PROTOCOL.md`.
### Shadow Architecture

`src/schwung_shim.c` (LD_PRELOAD, intercepts ioctl, mixes audio), `src/shadow/shadow_ui.js` (slot/patch UI), `src/host/shadow_constants.h` (SHM structs).

SHM segments: `/schwung-audio` (mixed shadow output), `/schwung-control` (`shadow_control_t`), `/schwung-param` (param requests, `shadow_param_t`), `/schwung-ui` (`shadow_ui_state_t`).

`shadow_control_t.ui_flags`: `JUMP_TO_SLOT (0x01)`, `JUMP_TO_MASTER_FX (0x02)`, `JUMP_TO_OVERTAKE (0x04)`. **Flags 0x0100+ live in `ui_flags_ext`, not here** — the 8-bit field is full and widening it moves every field behind it.

### Shadow Slot Features

Each of the 4 slots has:
- **Receive channel**: 1–4 (default) or All (−1)
- **Forward channel**: 1–16 or −1 (auto: remap to receive ch, or passthrough if receive=All) or −2 (THRU: preserve original ch). Modules can declare `default_forward_channel` in capabilities.
- **Volume**, **state persistence** (synth + FX + MIDI FX).

**MPE controllers** (LinnStrument, Roli, Sensel): set Receive=All, Forward=THRU, enable MPE in the synth. Otherwise channel remap destroys per-note bend/pressure/slide.
### User Presets, and the two trailing pages — `docs/SHADOW_UI.md`

Per-component preset snapshots (the opaque `<prefix>:state` blob, saved under
`/data/UserData/schwung/presets/<module-id>/`, keyed by **module id** so they are
offered wherever that module is loaded), plus the **My Presets** and **Module**
pages the PLANNER appends to the end of every component's knob grid.

- The browser is exactly ONE thing: **choose a preset.** Picking a row loads it;
  Save / Save As / Delete live on the My Presets grid page.
- Auditioning is gated by `browser_preview`, **default OFF** — it applies state to
  the live slot, and autosave is suppressed while it is active.
- The trailing pages are appended **after the whole walk**, never injected into a
  level: 11 of 95 fleet modules publish no `levels` at all and minijv has no
  `root`, so there is no level an injection could target.
- Scope is the 4 chain slots' real components **and every FX-bus position**:
  the 8 Master FX positions (issue #305) and the 8 of each send bus (Send A /
  Send B). An FX bus gets **My Presets only** (no Module page), through the
  same code, decided in one helper (`componentParamPagesIo`), with the
  bus-specific half in the `fxBus*` helpers (a bus index into `FX_BUSES`, not
  one copy per bus). Bus inserts stay excluded. The record persists as
  `user_preset` **after `state`** in `master_fx_N.json` /
  `send_fx_<send>_<i>.json` (the shim's shared boot parser,
  `fx_boot_restore_one`, takes the first `"state"`). See docs/SHADOW_UI.md.
- **`drawScrollbar` is EXPORTED from `menu_layout.mjs`** — a list is not the only
  thing that scrolls, and `scrollable_text.mjs` kept drawing the arrows it
  replaced, so the help list wore a bar and the help text wore arrows on the same
  jog. The help footer now names where Back *actually* goes (`helpBackTarget`):
  a detail returns to the list it was opened from, not that list's parent, and
  the **module name is reserved for the Back that LEAVES** — one level in reads
  `Back: List`, because frame 0 is titled with the module and the two adjacent
  screens meant different destinations by the same word. That frame's header is
  **`Help: <module>`**, and its 18-char cap is gone — `drawHeader` fits in
  PIXELS, and the cap cut 12 of 133 fleet names that all fit. The
  help text also had its **own 10px row pitch** against the list's 9 in the same
  rect — four lines where the list drew five — so it uses `LIST_LINE_HEIGHT` and
  `visibleLinesFor(topY, bottomY)` now, never a counted row total.
- The Module page's **`Module Help`** is the ONE component action that does not
  come back through `VIEWS.CHAIN_EDIT` — the help viewer is hosted by
  `VIEWS.GLOBAL_SETTINGS` — so it carries its own return pair and reconciler.
  It seeds **exactly one** help frame so Back lands on the MODULE rather than
  climbing the Help tree, and the row is hidden when the module ships no
  `help.json`.
### MIDI Cable Filtering

MIDI_IN (offset 2048): cable 0 = Move hw controls, cable 2 = external USB MIDI.
MIDI_OUT (offset 0): cable 0 = Move internal out, cable 2 = external USB out.

Normal shadow: only cable 0 processed. Overtake: all cables forwarded; cable 2 → `onMidiMessageExternal`. If Move tracks listen+output on same channel as external device, MIDI echoes back — use different channels.

### Cable-2 Channel Remap (Overtake)

Overtake modules can rewrite cable-2 MIDI_IN channel before Move firmware sees it (solves live-external ↔ Move-native routing without the JS-reinject cascade in `docs/MIDI_INJECTION.md`).

JS API: `host_ext_midi_remap_set(in_ch, out_ch)` (0–15; out_ch >= 16 or < 0 = passthrough), `host_ext_midi_remap_clear()`, `host_ext_midi_remap_enable(on)`.

Shim reads the table every SPI frame (post-transfer), rewrites channel byte in-place in both hw mailbox and shadow buffer. System messages (`0xF*`) skipped. **Bypassed globally** if any chain slot is forward=THRU (MPE preservation). **Force-reset** to all-passthrough + disabled on overtake exit. Gated by `ext_midi_remap_enabled` in `features.json` (default `true`).

SHM: `/schwung-ext-midi-remap`, 64 bytes, `schwung_ext_midi_remap_t` in `src/host/shadow_constants.h`. v1.

### Co-run Input Ownership

Co-run lets an **overtake tool share Move's control surface with a second UI** for one user-driven session — e.g. a sequencer keeps the pads/steps/transport while the Schwung chain editor (`CORUN_TARGET_CHAIN_EDIT`) takes the OLED + jog, or Move's native preset/synth editor (`CORUN_TARGET_MOVE_NATIVE`) takes its knobs. **Cede-by-default**: the tool keeps the whole surface and lists only the groups it *cedes* to the peer. Cedeable surface: pads, encoders, transport (Play/Rec/Sample/Loop), edit (Copy/Delete/Undo/Capture), and the 4 nav arrows, with an optional separate LED-keep mask and a canvas sub-view. JS API: `shadow_corun_begin_cede(target, id, cede_mask, flags)`, `shadow_corun_set_cede_mask`, `shadow_corun_set_led_cede_mask`, `shadow_corun_event_owner`; masks use `CORUN_GRP_*` bits (see `src/host/shadow_constants.h`). Full ownership model, group bits, and the cede↔keep complement in `docs/CORUN.md`.

### Master FX Chain

8-slot Master FX processes mixed shadow output. Access: Shift+Vol+Menu, which
lands on the MASTER bus — Send A and Send B are the first two BOXES of its row,
not a picker in front of it.

- **The row heads with DOORS, and that is topology rather than menu design.**
  Sends land BEFORE Master FX (`schwung_shim.c` sums the returns into
  `fx_target`; the MFX loop processes that same buffer), so the leftmost boxes
  ARE what arrives ahead of position 1. A send row heads with the way back —
  same place, opposite direction. `isBusDoor()` is the shared test, so the
  grouping gap is written once against the ROLE.
- **ROW INDEX and FX POSITION are different numbers now.** They were equal only
  because the row began at fx1, so nine call sites passed one where the other
  was wanted and were right by coincidence — both small in-range integers, so a
  mismatch is a click on fx1 that edits fx3, with no error. `masterFxPositionOf`
  / `masterFxRowOf` convert; `enterMasterFxModuleSelect` was the one of four
  master entry points taking a ROW and returned SILENTLY when handed a position.
- **The landing is resolved AFTER the chain is loaded**, in
  `enterMasterFxSettings` and nowhere else. `enterFxBus` computes nothing: it
  invalidates the mirror, whose reload is LAZY, and its last statement used to
  assign `selectedMasterFxComponent = 0` — harmless while row 0 was fx1, and
  "opening MFX jumps to Send A" once row 0 was a door.
  `resolveFxBusLanding()` is where this bus was left, else the first module,
  else the first non-door row (the `+`). Falling back to 0 is the bug in its
  quietest form.
- **Every box is NOTCHED** (`notchCorners`, imported from the knob grid rather
  than copied). The diagram was the one surface not wearing the idiom every
  filled or framed box on the grid already does.

The cap lives in **two** places that must move together — `MASTER_FX_SLOTS` in
`src/host/shadow_chain_mgmt.h` and in `src/shadow/shadow_ui.js` —, and
`tests/host/test_master_fx_slots_js.sh` fails on drift between them. Key routing
is cap-derived through `src/host/master_fx_key.h`
(`master_fx_route_param_key` / `master_fx_route_target`), pinned by
`test_master_fx_slot_routing`, which widens with the cap rather than quietly
covering half the range.

**The diagram is `chain_diagram.mjs`, the same one the slot editor uses.** It
replaced a fixed `TOTAL_W = 5 * BOX_W + 4 * GAP` row that filled 118 of 128
pixels: nine boxes would have been 214px, drawn off-screen with no clipping and
no error, taking the bypass `B` and the LFO `~` marks with them. A fixed row
cannot report that it overflowed, which is why
`tests/host/test_master_fx_diagram_fit.sh` asserts `clipped() === 0` at the cap
and one past it. Per-box reads are bounded by the ~5 boxes DRAWN, not by the
cap, so raising 4 → 8 cost one read per frame rather than four.

**Loading an FX module is OFF the callback, and the editor can see it.** Both
`module` writes went to `fx_slot_load_impl` — a `dlopen`, a `create_instance`
and a `module.json` read — from `shim_pre_transfer`. Bus FX had already been
moved to a worker for exactly this; the sends were left behind only because
Master FX was. The symptom is not a stutter: the param deadline is **100 ms**,
a 7.7 MB bundle is not, so the write and every read behind it timed out and the
screen sat on "Loading". RT records the intent, the **shim's existing worker**
does the dlopen (never a `pthread_create` from an entry point — it inherits
FIFO 70 and starves `Link Main` at 35), and **RT installs**, which is what
keeps it the only WRITER of the position structs and is why not one of the
dozens of unguarded readers had to change. The gate is a **sequence number**
(`fx_load_gate.h`) and the close comes **before** the publish, both for
`chain_bus.c`'s reasons. `is_loading` / `load_error` give the entry gate an
ENDING — **a failed load leaves the position empty, which is byte-identical to
one still arriving**, and the hold never gives up. A loading position names the
module it is **becoming**; naming the outgoing one opens the wrong editor,
naming nothing makes the autosave erase the state file. Restores WAIT
(`waitForFxPositionSettled`); an interactive pick does not.

**A SEND REORDERS NOW**, through the same `chain_permute` machinery, and the
permutation is genuinely simpler rather than a trimmed copy: no LFOs to re-aim,
no published length, and `chain_params_cache` is a field of the shared
`master_fx_slot_t` so it rotates with the array. `send_fx_key.h` names the three
verbs explicitly — its guard rejects anything fx-shaped that names no position,
which swallowed `send1:fx:move` whole, so the editor reordered its own model
against a shim that dropped the verb: the picture moved and the audio did not.
`hasShapeVerbs` has now cost a hardware bug in BOTH directions, so the test pins
the AGREEMENT between the flag and what the shim serves, not either value.

Master FX still has **no insert, remove or move** — removal is picking `None`,
which unloads in place and leaves a hole. Adding those (and the permutation
that must come with them) is residual 2.2 Step 4, and it is a new feature, not
a port of `chain_reorder.c`.
### Master FX persistence, and what audio FX are fed — `docs/SHADOW_UI.md`

- **The SHIM says what is loaded, and it says it ONCE.** `master_fx:modules` is one
  GET returning the whole chain, positional and never compacted. The in-file mirror
  never saw anything written straight to the shim (an overtake tool, a Remote UI
  client) and wrote `{}` over it — the whole master chain gone on the next boot.
- **A STEP button is not a note, and audio FX were told it was.** The only guard was
  `d1 >= 10`, which exists solely to drop knob-touch notes 0–9, so steps (16–31) and
  tracks (40–43) reached every loaded audio FX as played notes. `fx_midi_filter.h`
  splits the cable-0 pad-range guard from the channel guard — **never apply the
  note-range guard to the external sites**, where a note number is a pitch.
- Master FX → Settings → **MIDI Ch** defaults to All, deliberately: any other
  default silently kills every sidechain in the field.
- **Send-bus FX hear MIDI through the Master FX chokepoint, on Master FX's
  channel.** `shadow_master_fx_forward_midi` walked Master FX only, so an
  `on_midi` FX on Send A/B (a ducker on a reverb return) heard nothing (#680).
  Feed new FX buses from inside that function, never from its callers.
### Overtake Modules

Take full UI control in shadow mode. Listed in Tools menu below "Overtake" divider. Set `component_type: "overtake"` to keep the overtake lifecycle (LED clear, ~500 ms init delay, Shift+Vol+Jog-Click exit).

Requirements: handle all MIDI via `onMidiMessageInternal/External`; use progressive LED init (the shadow-UI MIDI-out buffer holds **128 packets per flush**, and a write past that is refused rather than silently wrapped):

```javascript
let ledInitPending = true;
let ledInitIndex = 0;
globalThis.tick = function() {
    if (ledInitPending) setupLedBatch();  // 8 LEDs/frame
    drawUI();
};
```

Lifecycle: host clears LEDs ("Loading...") → ~500 ms → `init()` → run → Shift+Vol+Jog Click → host clears LEDs ("Exiting...") → return to Move.

**The old figure here was "~64 packets, >60/frame overflows", and it was a
symptom, not a limit.** `shadow_midi_out_t.write_idx` is a byte offset into a
512-byte buffer and was declared `uint8_t`, so it saturated at 255: only the
first 63 packets were addressable, `write_idx = write_offset + 4` wrapped
252 -> 0 and silently rewound the buffer mid-flush, and the
`write_offset + 4 <= SHADOW_MIDI_OUT_BUFFER_SIZE` bounds check could never fire
because a `uint8_t` cannot reach 512 — it read as a working overflow guard and
was dead code.

Widening it to `uint16_t` costs nothing (it takes a reserved byte, `sizeof` is
unchanged, and both mappers use `sizeof`). A `_Static_assert` beside the field
now requires it to be able to address its own buffer.

Two consequences worth holding on to. **A dropped LED was permanent, not a
flicker**: `input_filter`'s `setLED` recorded the colour it believed it had
sent and suppressed the next identical repaint, so a lost packet was never
retried. It now caches only on a successful send. And **`move_midi_internal_send`
returned true either way** — the write discarded and reported success, which is
the same defect class as the tri-state read rule above. It now returns false and
the drop is counted and logged (rate-limited, from `shadow_ui`, which is
SCHED_OTHER and may log). Pinned by `tests/host/test_shadow_midi_out_capacity.c`.

Reference: `src/modules/controller/ui.js`.

**External device handshakes** (e.g. M8 Launchpad Pro): be proactive — send your init in `init()` immediately; device may have sent its request during the ~500 ms delay. Optionally retry in `tick()` until any valid response confirms connection.

## Module Install / Update

**schwung-manager (web UI at `http://move.local:7700`) is the single
install/update path** for the host and all modules. On-device, the shadow UI
keeps NO store surface at all: browsing went first, then the pointer screens,
then update detection. `[Get more...]` and Global Settings → System →
`[Connect...]` open the **Connect** screen instead, which draws this device's
IP and a QR of `http://<ip>:7700`. The old on-device store module is retired
(source kept for the standalone/sim host; not shipped).

**schwung-manager requires Move Manager's sign-in** for every request from the
network. It accepts Move's own cookie, `Ableton-Challenge-Response-Token` (30
days, `SameSite=Strict`, host-only, so a sign-in at `move.local` also covers
`move.local:7700`), checks it against `GET 127.0.0.1/api/v1/system/version`,
and remembers a yes for 5 minutes. It also checks a random token at start and
then at most every 5 minutes; while Move answers 200 to that, sign-in counts
as uncheckable and is refused. `/login` runs Move's code-on-screen flow
and sets that cookie. **A GET of `/login` asks Move for nothing** (an `<img>`
could send it): the page posts to `/login/challenge` from its own script,
which takes only a same-origin POST. At most one code every 10 s; per client,
three wrong codes, then 30 s doubling to 15 min; at most 30 wrong codes an
hour in all (`auth_throttle.go`). Once Move has shown a code, the manager tells the
shadow UI to step aside (`open_tool_cmd = 2`, at most every 30 s, because
`/login/challenge` needs no sign-in): a running Tool is parked, Schwung's
screen is dismissed, so Move's own code is visible; the shim raises the shadow
UI only for `open_tool_cmd == 1`. Requests from the device itself (127.0.0.1)
skip both sign-in and CSRF: Pung Sync, `install.sh` over SSH and the shadow UI
rely on that. A tool on the network sends the token as an
`Ableton-Challenge-Response-Token` header and gets 401 JSON without it. **The
token is not enough for a POST**: CSRF applies too, so a script also sends a
`csrf_token` cookie and an `X-CSRF-Token` header with the same value (any
value; the manager compares the two). A browser POST must also carry an
`Origin` (or, without one, a `Referer`) of exactly `http://<Host>`: other
ports on the Move are same-site and can read `csrf_token`. Sign-in runs
before CSRF, so no body is read before sign-in; bodies are capped at 1 MB,
except uploads (`body_limits.go`). **display-server listens on 127.0.0.1
only**: with Mirror on it shows Move's screen, sign-in code included, so the
network reaches it only through the manager's gated `/mirror`, `/stream-auto`
and `/stream-e16`. The chain is `buildHandler` in `main.go`, tested end to end
in `auth_wiring_test.go`.
**Escape hatch:** `touch /data/UserData/schwung/manager_auth_off` over SSH
switches sign-in off (every page then shows a banner). While it is on, the
manager answers only its own names (`move.local`, `<hostname>.local`, its own
IPs), against DNS rebinding. Design:
`docs/plans/2026-12-10-manager-login-design.md`.

**Security model: `ableton` is root, and the sign-in is the boundary.**
Move, the shadow UI, schwung-manager and every module run as `ableton`, and
anything running as `ableton` can become root by design: `schwung-heal`
installs a staged `bin/schwung-heal.new`, the `/data` shim, and a tool's
`bin/heal.new` as setuid root, because web updates and standalone tools need
that. So a module you install can reach root, and so can anyone who can write
`/data/UserData`. A Move sign-in token is full control too: it can add an SSH
key through Move Manager's `/api/v1/ssh`. Don't add per-path write blocks to
the manager as a defense: a signed-in user can reach the same paths by
installing a module or adding a key. Narrowing this for real means signing
what `schwung-heal` installs, which is a separate decision.

**A module can run a background process: `"service": {"exec": "service.sh"}`
in `module.json`**, started and supervised by schwung-manager
(`service_*.go`), as `ableton`, nice 10, cores 0-2, idle I/O, own session, so
it survives a manager restart and is adopted from `services/<id>.pid` (pid +
start time, never the command line). The limits are set by the manager
binary's own launcher mode on itself before it execs the service, never on a
manager thread (Go parks the main thread with them). A service is keyed by
its FOLDER, and its record binds that folder and exec. Only a
FIRST install through the manager switches it on; an update that adds one
records it off, and a module copied in by hand is "found, not enabled", never
started: anyone who can write files must not get an always-on process from
it. The switch is `services.json`; an installer enables its service from the
device with `POST 127.0.0.1:7700/api/services/<id>/enable`. A service, not a
boot target, is the answer for a background process. Docs:
`docs/MODULES.md`; design: `docs/plans/2026-12-10-module-services-design.md`.

Catalog: `https://raw.githubusercontent.com/charlesvestal/schwung/main/module-catalog.json`.

**The catalog is served from an UNTIMED disk cache when the fetch fails, and
the host check was not a version comparison.** `manager-cache/catalog.json` is
last-known-good with no TTL — deliberately, so a device with no network can
still repair and remove modules — but `/modules` rendered it with nothing
saying so. Meanwhile both host checks were `offered != installed`, so a device
that had cached the catalog before 2026-08-31, when host `latest_version` was
still **1.0.0**, showed *"1.0.0 available"* against an installed 1.4.0 with an
Upgrade button pointing at the v1.0.0 tarball: an offered DOWNGRADE, on
month-old data, one click away. Modules never had it — they resolve through
`updateAvailable()`, which dates the releases and falls back to
`versionNewer`; `hostOfferIsUpdate` is the host arriving at the same rule. A
stale render now says **Offline** and how old the copy is, because the silence
is what made it read as a real release rather than as a device that cannot
reach GitHub. `"unknown"` installed still gets offered (nothing to compare,
and refusing strands a device that cannot name what it runs).
`schwung-manager/host_update_test.go` renders the page against a backdated
cache — the comparison alone passes either way, since the defect was in what
the handler COMPOSED.

Two things found while reading that, fixed after: **`Check for Update` shared
the 5-minute TTL**, so within five minutes of any page's fetch it reported the
cached answer as though it had looked — including the "up to date" a user who
had just fixed their network was pressing it to disprove (`Refresh()` forces
past the TTL; `Fetch()` still honours it, since a page render must not hit the
network every time). And **`CatalogService` had no lock** while every handler
runs on its own goroutine — `mu` is held across the fetch, not just the
assignment, so concurrent misses collapse into one request. `loadFromDisk`
deliberately takes no lock (it runs before publication, and `fetch` holds `mu`
across its whole body, so a reload from there would deadlock), and
`GetReleaseMeta` hands out the map by reference, which is safe only while a
refresh REPLACES it rather than writing into the copy a caller holds.

**Shim mirror + stuck-shim repair (web update).** The manager runs as `ableton`
and can't write `/usr/lib`, so a web update mirrors the new shim via the
setuid-root `schwung-heal` helper (synchronously in `post-update.sh` + the
manager), then **verifies `/data` shim == `/usr/lib` shim before stamping
`version.txt`** — a failed mirror leaves the version old so it stays retryable
instead of self-concealing ("already up to date"). This auto-fixes the shim only
for devices whose `heal` is **blessed** (root-owned + setuid — i.e. they ran
`install.sh`/GUI installer since heal landed in v0.9.10). Never-blessed devices
(old pre-heal installs, web-only) can't be fixed over the web (no root foothold)
— they need one `install.sh`/GUI installer, after which it self-maintains.
`repair_status.go` detects the stuck state (`shimStale` md5 mismatch OR
`healUnblessed` OR non-heal-aware entrypoint) and shows a **repair banner** +
`/system/repair` page (SSH `chown root + chmod 4755 + heal --reboot`, or the GUI
installer). See memory `web-update-shim-bootstrap-gap`.

The manager also serves a **file browser** (`/files`, under `/data/UserData/`) and per-slot module **Remote UIs** (auto-discovers `web_ui.html` per module, served in a sandboxed iframe). The file browser is keyboard- and screen-reader-accessible: rows are `tabindex=0` with spoken `aria-label`s, **Enter opens** (dir → in, file → download), **Space selects**, with a checkbox column for multi-select. Source: `schwung-manager/templates/files.html`, `remote_ui.go`.

**A manager-installed payload can register a BOOT TARGET, and the registry is
OWNER-KEYED.** `boot_target: {name, exec}` in `module.json` (or a platform's
`platform.json`) — `exec` relative, because a payload never states where it is
installed. The manager writes `boot-targets/<id>/boot.json` with an `owner`
field and touches **only** entries whose owner it recognises, so a
hand-installed target and Schwung's self-registered entry survive reconcile. A
name carrying `"` or `\` is REFUSED, not escaped — measured, not assumed: both
`boot.json` readers truncate a quoted value at its first `"` and neither can
unescape. The picker holds 14 targets beside Stock and Schwung, dropping the
overflow **silently in id order**, so registration past the cap is refused
instead. Installing never changes `default`. See `docs/BOOT_TARGETS.md`.

### Catalog Format (v2)

```json
{
  "catalog_version": 2,
  "host": {"name": "Schwung", "github_repo": "charlesvestal/schwung",
           "asset_name": "schwung.tar.gz", "latest_version": "0.3.11",
           "download_url": "https://.../schwung.tar.gz", "min_host_version": "0.1.0"},
  "modules": [{
    "id": "mymodule", "name": "My Module", "description": "...", "author": "...",
    "component_type": "sound_generator",
    "github_repo": "username/move-anything-mymodule", "default_branch": "main",
    "asset_name": "mymodule-module.tar.gz", "min_host_version": "0.1.0",
    "requires": "Optional: external assets (ROM, .sf2, etc.)"
  }]
}
```

### Flow

1. Fetch `module-catalog.json` → `modules[]`
2. For each module, fetch `release.json` from its repo on `default_branch`
3. Compare version to installed
4. Download tarball from `release.json.download_url`
5. Extract to category subdir (`modules/<component_type>s/<id>/`)

### release.json (on module's main branch)

```json
{"version": "0.2.0",
 "download_url": "https://github.com/user/move-anything-mymodule/releases/download/v0.2.0/mymodule-module.tar.gz"}
```

An optional `channels` block adds beta/stable channels — see
`docs/MODULE_CHANNELS.md`. **The manager hides the whole feature unless
`manager-config.json` sets `"beta_channel_enabled": true`** (default off,
read at startup); off, everyone resolves as Stable. Old release.json without it keeps working
unchanged; the channel feature is strictly additive.

Repositories that publish multiple catalog modules may key each release by
catalog ID. Schwung Manager and the shared store utilities select the matching
entry before downloading:

```json
{"modules": {
  "module-a": {"version": "0.2.0", "download_url": "https://.../module-a-module.tar.gz"},
  "module-b": {"version": "0.2.0", "download_url": "https://.../module-b-module.tar.gz"}
}}
```

**Custom installs read it too**: Install Custom Module → From GitHub URL on a
multi-module `release.json` shows a chooser of the ids, then installs the
picked one through `forModule` + `resolveReleaseForChannel`, like a catalog
install (one entry installs without asking; `modules` alone counts as found).
Before, it read only the top-level `download_url`, so only the first module
was ever installable by URL.

Optional: `install_path`, `name`, `description`, `requires`, `post_install`, `repo_url`. Release workflow should auto-update this file on each tagged release.

### Catalog Entry

Required: `id`, `name`, `description`, `author`, `component_type`, `github_repo`, `default_branch`, `asset_name`, `min_host_version`. Optional: `requires` (user-facing note about external assets like ROMs), `requires_modules`.

**`requires` is PROSE, `requires_modules` is a LIST THE MANAGER ACTS ON**, and
keeping them apart is the whole point of the second name: a module naming a ROM
in `requires` must not have the manager go looking for a module called that.

`requires_modules: ["clap"]` installs those ids first, depth first, and REFUSES
to uninstall one while something on disk still declares it. A dependency
failure fails the install and the message names the DEPENDENCY — a module whose
effects silently do nothing because a dependency is absent is the outcome this
exists to prevent, and it is undiagnosable from the device.

Three rules that are not obvious:

- **Already-installed dependencies are SKIPPED, never reinstalled.** A
  dependency is a floor, not a version pin; reinstalling would quietly
  downgrade a module the user updated on purpose.
- **Only what is ON DISK pins anything.** The relationship comes from the
  catalog, the dependents from the filesystem, so a module the user never
  installed cannot make another un-removable by proxy.
- **An unreachable (or absent) catalog answers "nobody depends on it"**, so
  uninstall keeps working offline. That is the deliberate direction to fail in
  — the alternative is a device that cannot remove a module because it cannot
  reach the network.

## External Module Development

External modules live in separate repos (e.g. `move-anything-sf2`, `move-anything-obxd`). Each has:

```
src/{module.json, ui.js, dsp/}
scripts/{build.sh, install.sh, Dockerfile}
.github/workflows/release.yml   # Triggers on v* tags, runs build.sh in Docker, attaches dist/<id>-module.tar.gz
```

`build.sh` must cross-compile DSP for ARM64 (Docker), package to `dist/<id>/`, and produce `dist/<id>-module.tar.gz`.

Release: bump `src/module.json` version → commit → `git tag v0.2.0 && git push --tags`. schwung-manager sees it within minutes. See `BUILDING.md`.

## Documentation Index

**`CLAUDE.md` is an INDEX for the four files below, not a summary of them.** Each
was split out because it is ~1000 lines of subsystem detail that matters on the
sessions touching that subsystem and costs context on every other one. The bullets
left behind in this file are deliberately the *surprising* claims rather than the
topics — enough that you know a rule exists and go read it before you break it. A
new war story goes in the subsystem file with one bullet added here; adding it
inline is how this file got to 151 KB.

- `docs/PARAM_PAGES.md` — **The knob grid.** Page planner, every widget and the
  rule that selects it, peek / flip / dive gestures, animation, the read budget.
  Read before touching `src/shared/param_pages/` or any draw path.
- `docs/SHADOW_UI.md` — **Shadow UI internals.** Input dispatch order, the
  synthesised contracts, the component load gate, User Presets and the trailing
  pages, Master FX persistence, what audio FX are fed.
- `docs/CHAIN.md` — **The chain contract.** `ui_hierarchy`, `chain_params`, the
  chain host's file layout, and the shape-edit permutation verbs.
- `docs/DIAGNOSTICS.md` — **Measuring the device.** On-device E2E, OTLP tracing,
  the param tally, the SPI frame tally. Every switch is off by default.
- `docs/SET_PAGES.md` — **Set Pages editor.** The manager's lock and file
  contract with the device's `set_pages/` stashes, metadata tolerance and
  rollback rules.

- `docs/CANVAS_PAGES.md` — **Enterable canvases.** A module-drawn screen you
  navigate: `enterable` hands it the click, `handleBack` is the exit contract
  (a way UP, never a way out), an `as_page` canvas becomes a door, and Shift+jog
  always leaves. `ctx.close()` records a wish the host acts on after the hook.
- `docs/MOVE_MODEL.md` — **Move's live song model, read from its own memory.**
  Move's set is a flip document in MoveOriginal's heap; the shim reads it by
  NAME (flip's class registry + decoded accessor stubs), fault-safe via
  `process_vm_readv`, ~1.6% of a core. Selected track, the playing/selected
  clip, region/loop, step-editor page, step grid and the exact launch beat are
  all current to the edit — `Song.abl` is ~10 s stale and has no new clips.
  It also drives master volume, the metronome, slot mute / solo / volume and
  modules' `get_bpm()` (every older inference is the fallback when the model
  is not live).
  Only the transport run-flag/beat clock is build-pinned. Read it before
  building anything that needs clip state again.
- `docs/API.md` — JS API reference (display, MIDI, host fns, LED colors)
- `docs/MODULES.md` — Module development guide (module.json, capabilities, tool_config, DSP API, Signal Chain integration, Remote UI `web_ui.html` + `schwungRemote` postMessage). Its **widget reference** — every widget's picture beside the rule that selects it, plus chrome and motion — is GENERATED between markers by `node tools/param-pages/widget_sheet.mjs --manual` and pinned by `tests/host/test_widget_sheet.sh` (which also fails on an ORPHANED image). There is no separate WIDGETS.md: a second user-facing widget page in the same voice as the manual's was one document too many, and the pictures belong next to the rules. `--manual` additionally writes a 14-image subset into `../schwung-catalog-site/manual.html`, sized from each image's own natural width — `width: 100%` rendered a one-cell switch four times the size of a cell. Not the SCH-50 catalog (`tools/param-pages/catalog.mjs`), which renders ten *alternatives* per widget and is gitignored.
- `docs/LOGGING.md` — Unified logging
- `docs/SPI_PROTOCOL.md` — Full SPI reference
- `docs/REALTIME_SAFETY.md` — RT rules and JACK glitch root causes
- `docs/USB_C.md` — **What the USB-C port presents**: two devices, the Linux Ethernet gadget (ours to change) and the XMOS audio/MIDI (closed). SSH and schwung-manager work over a plain cable at **`172.16.254.1`**, no Wi-Fi. No ALSA in the kernel, and the XMOS shows **zero interfaces to a full-speed host**.
- `docs/SYSEX.md` — **SysEx, both directions**, and they fail for unrelated reasons. Test rig is a Mac on USB-C (Standalone Port = cable 2, no external gear). **A chain slot is WRITE-ONLY for SysEx** — an editor built as one waits forever. **The inbound ceiling is the sender's BURST RATE, not the message size**: 400/512/632 B all truncate at 381 B, yet two 316 B messages 100 ms apart both arrive whole.
- `docs/MOVE_UI_MAP.md` (**not on `main`** — branch `docs/move-ui-map`, unmerged; the facts below are its summary) — **Move's own UI, measured by driving it** on firmware
  **2.1.0**: the known-state reset, how to tell which pad mode you are in (three
  modes, not two — **Set Overview swaps the loaded SET from both its pads AND its
  steps**), the LED language, every control per mode, and a machine-readable
  action table. Two hazards a driver must respect: an **armed Copy source is a
  landmine** that persists across screens and the reset until the next step press
  pastes, and **Menu is not idempotent on an overlay** (the first tap dismisses).
  **Move already owns hold-step + encoder as per-step automation**, which is the
  gesture Schwung's own p-lock is built on — and its feedback is the encoder
  RING turning red, never the step, which stays `122`. The step-content LED is
  decoded there too: test **`== 122`**, never `122` against a fixed "empty"
  value, because empty is a PER-TRACK colour index (98/112/124 seen) and `122`
  follows the selected drum voice. Holding **Mute** publishes a per-track
  automation mask on CCs 71-78 — the cheapest "does this parameter have
  per-step automation?" query on the device, straight off the CC stream.
  **Two reading channels beat every probe and were found late**: Move Manager
  ships a 6.4 MB SOURCE MAP with `sourcesContent` (Ableton's own TypeScript API
  client, so endpoints are read rather than guessed), and `strings
  /opt/move/MoveOriginal` yields **675 `ableton::move` RTTI class names** plus a
  single mangled symbol carrying Move's whole VIEW TREE in construction order.
  Both are read-only, cost the device nothing, and answer questions no amount of
  button-pressing can. Reach for them FIRST.
  **`com.ableton.update` exposes `factoryReset` as a plain D-Bus method on the
  SYSTEM bus.** Introspecting that tree is safe; anyone enumerating it is one
  method call from wiping the instrument. (`…/auth`'s `setSecret` is the Manager
  PIN flow seen from the other side -- the thing `pin_check_and_speak()` watches
  for.) Move ships **no shared libraries at all** -- everything is statically
  linked into the 29.7 MB `MoveOriginal`, so the DSP image and the UI image are
  one file, and `/opt/move/Dsp/` is 194 wavetable WAVs with no code in it.
- `docs/MOVE_CONTROL_SCHEME_OFFICIAL.md` (**not on `main`** — branch `docs/move-control-scheme-official`, unmerged) — what ABLETON says, and where that stops
  being true: the manual describes ~**1.5.x** against a **2.1.0** device, so where
  the two disagree the DEVICE is the authority. Carries the reconciliation table.
- `docs/MOVE_COPY_GESTURES.md` — **Move's own copy/paste**, for steps, pages and
  clips, measured by driving each gesture and diffing `Song.abl`. Read it before
  mirroring automation locks onto a copy. Copy is HELD and step presses **PAIR
  UP** (source, destination, new source, …); **Loop + Copy** makes the pair
  PAGES; re-tapping the source pastes onto itself and CONSUMES the pair rather
  than cancelling; an EMPTY source is a no-op and does **not** clear the
  destination. Its "Not known" section is load-bearing — a mirror built on the
  untested half desyncs locks from notes silently.
- `docs/MIDI_INJECTION.md` — Cable-2 injection / echo filter history
- `docs/E16_REMOTE.md` — **OXI E16 remote mode**, and the fixed input map it forces. The spec sheet is not private; it exports as CSV. Payloads are 8-to-7 packed, and the MSB byte is always zero for LABELS and RING — so a packer that emits a constant zero works on everything except the FRAMEBUFFER, which is the one that matters. **SysEx does not reach a MULTI-JACK USB device on USB-A** (three ports on an E16); one jack fixes both directions. **Partial OLED updates (SCANLINE/RECTANGLE/CLEAR/ACK/NACK) are built against a DRAFT spec OXI has not shipped** — the diff engine clusters by ROW RUN, not one bounding box, because two far-apart changes (e.g. opposite map corners) otherwise degrade into one screen-spanning rectangle; a RECTANGLE's width/height are DIMENSIONS (1-128, 1-64), not coordinates, and masking them like coordinates truncates the ordinary values 128 and 64 to zero — caught only by a holistic review after all five per-piece tasks passed their own tests. A NACK must pair `invalidateBuf()` with `invalidate()`, same as the self-heal heartbeat; the first call alone only clears what the surface *believes* is shown; it never marks a repaint owed.
- `docs/LCXL3_SURFACE.md` — **Novation Launch Control XL 3 surface.** Its own layout (24 encoders that do not push, faders, buttons), not the shared 4x4 ones. Works on Move's USB-A, SysEx included: DAW mode is on the device's SECOND port, so seeking tries cables 2 and 3 and then tests SysEx by identity request. **A binding keyed on slot + position misses a module swapped in place** — pass `moduleOf`. **shadow_ui hands every cable but 2 to `onMidiMessageInternal`**, so the shim publishes a surface's messages as cable 2 whatever they arrived on, or its knobs read as Move's own buttons. `external_surface` carries WHICH map is claimed (1 = E16/EC4, 2 = LCXL3), and the claim is written twice, C and JS, compared byte for byte by `test_lcxl3_claim.sh`. Entering DAW mode can land on the user's custom mode, where nothing reports: select the DAW page when seeking, never once connected.
- `docs/ADDRESSING_MOVE_SYNTHS.md` — Sending MIDI to Move tracks/slot synths from tools, overtake modules, chain MIDI FX. Ref: `src/modules/tools/seq-test/`.
- `../schwung-catalog-site/manual.html` — User-facing manual (canonical, lives in the catalog-site repo)
- `BUILDING.md` — Build system, cross-compilation

## Release Checklist

1. **Build**: `./scripts/build.sh` succeeds
2. **Deploy + test**: `./scripts/install.sh local --skip-modules --skip-confirmation`, verify on hardware
3. **Version**: bump **all three** in the release PR — `src/host/version.txt`,
   `module-catalog.json` (host `latest_version` + download URL, and
   `channels.stable` if present) and **`release.json`**. `release.yml`
   deliberately commits none of them: `main` is branch-protected, so a
   `github-actions[bot]` push is rejected (GH006) and would fail the workflow
   *after* the release and its asset had published. That note delegated to
   "the release PR" and this step did not name `release.json`, so it sat at
   **0.12.1 from v1.0.0 through v1.4.0** — fourteen releases — undetected,
   because nothing shipped reads it any more (the manager takes both the offer
   and the download URL from the catalog's host block). The enforcement is
   `tests/host/test_release_version_agreement.sh`, which also fails on a
   bumped version beside a stale URL — that downloads the old tarball while
   reporting the new number.
4. **Docs**: update the subsystem file (`docs/PARAM_PAGES.md`, `docs/SHADOW_UI.md`,
   `docs/CHAIN.md`, `docs/DIAGNOSTICS.md`) and add a bullet to `CLAUDE.md`'s hook
   for it — **not** the prose itself. Then `docs/API.md`, `docs/MODULES.md`, `src/shared/help_content.json`, and `../schwung-catalog-site/manual.html` for new features / changed behavior. If a knob-grid widget changed, regenerate the sheet with `node tools/param-pages/widget_sheet.mjs --manual` — `tests/host/test_widget_sheet.sh` fails until the `docs/` half is current, and `--manual` also rewrites the manual's generated widget section and its images (skipped silently when the sibling repo is not checked out, so it is safe on any machine).
5. **Help files**: update `help.json` in modified tool modules
6. **Module catalog**: bump `min_host_version` for modules depending on new host features — in the catalog entry AND in the module's own `module.json`, which the manager and the host check on every install and load path (`src/host/host_version.h`, `src/shared/host_compat.mjs`)
7. **Commit + tag**: `git tag v0.X.0 && git push --tags`
8. **Release notes**: `gh release edit` with concise bullets

## Dependencies

QuickJS (`libs/quickjs/`), stb_image.h (`src/lib/`), curl (`libs/curl/`, download backend for catalog detection + manual refresh).

### Schwung's SOURCE is MIT; only `schwung-tts` is conveyed as GPL-3.0

Two different relationships, and collapsing them is the trap — the first draft
of `THIRD_PARTY_LICENSES.md` asserted "nothing copyleft is linked into
`schwung` or `schwung-shim.so`" and was **wrong about the shim** at the time.

**Aggregated** (imposes nothing): `link-subscriber` (Ableton Link, GPL-2.0+),
`lib/jack/jack_shadow.so` (jack2 + Cycling '74's JackMoveDriver, GPL-2.0+) and
`schwung-tts` are separate programs reached over `/dev/shm`, sockets and `exec`.

**Linked** (makes a combined work): `schwung-tts` links **`-lespeak-ng`**
(GPL-3.0-or-later), so that BINARY is conveyed under GPL-3.0-or-later. It used
to be the SHIM that linked it — and the shim is the process every native module
is `dlopen`ed into (and is LD_PRELOADed into MoveOriginal), which put a
proprietary module's author in the position of loading into a GPL-3.0 binary.
Synthesis now lives in the sidecar (`src/host/tts_shm.h`: a seqlocked request
block + an SPSC audio ring); `tts_client.c` implements `tts_engine.h` over it so
the shim's call sites did not change. **Never link an engine into the shim
again**: `test_license_consistency.sh` fails on `espeak|flite` in `SHIM_LIBS`,
and CI fails on a `NEEDED` entry for either in the built shim.
`test_tts_sidecar_roundtrip.sh` runs the real client against the real sidecar
loop with a fake engine — including a 300-cut stress, which is what found that
a speak must drop ALL audio until the sidecar ACKs it (`discard_until` alone
arrives too late to cover the window).

Flite is BSD and is linked alongside eSpeak (in `schwung-tts`); it is not the
copyleft one. Check the real binary (`NEEDED` entries), not the intent.

The trap is that **one file's header can silently claim otherwise.**
`JackShadowDriver.cpp` read `License: MIT` three lines above its own "Based on
JackMoveDriver by Cycling '74 (GPL-2.0)", while its `.h` carried the correct
GPL block the whole time — which is exactly what made the `.cpp` read as a typo
rather than as a claim about somebody else's code. It is built with
`-DSERVER_SIDE` against jack2's GPL-only server headers (39 of the 138 vendored
headers are GPL-2.0+, the other 96 LGPL-2.1+), so MIT was never available to it.

`THIRD_PARTY_LICENSES.md` is the single third-party document — an extensionless
second copy diverged for months — and it **must ship**: it was absent from
`package.sh`'s `ITEMS` entirely, so the tarball carried GPL-2.0 and GPL-3.0
binaries with no licence text and no attribution. `build.sh` stages it,
`LICENSE`, and `licenses/GPL-{2,3}.0.txt` **unconditionally** (a `|| true` here
is the link-subscriber silent-skip shape: a non-compliant release that looks
identical to a good one), and `package.sh` HARD-FAILS on a missing one.
`tests/host/test_license_consistency.sh` pins all of it, including that no
CC BY-NC-SA claim returns — `LICENSE` went MIT in 2026-03 and the third-party
doc went on asserting CC BY-NC-SA 4.0, a licence that is not a software licence
and whose NC clause is incompatible with every GPL component above.

**`lib/libpcaudio.so.0` is ours** (`src/host/pcaudio_stub.c`), not pcaudiolib —
a stub so eSpeak NG resolves without dragging in libpulse/libX11.
