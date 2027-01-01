# Move Hardware API Reference

This document describes the JavaScript API available for developing Schwung modules.

> **Note on contexts.** Two QuickJS hosts register JS bindings:
> `src/schwung_host.c` (the standalone `schwung` host binary) and
> `src/shadow/shadow_ui.c` (the shadow-UI process the shim launches).
> In production, only **shadow_ui** runs — `schwung_host.c main()` is
> not invoked on device. Modules executed inside the Shadow UI see the
> `shadow_*`, `tts_*`, `display_mirror_*`, `set_pages_*`,
> `overlay_knobs_*`, `host_sampler_*`, `move_midi_inject_to_move`,
> `unified_log`, and `shadow_ui_trigger_*` bindings in addition to the
> generic `host_*` set. Bindings registered only in `schwung_host.c`
> are listed below for completeness but won't be reachable on hardware
> until/unless the standalone host runtime ships.

## Display

The Move has a 128x64 pixel 1-bit (black/white) display.

### Functions

```javascript
clear_screen()                    // Clear display to black
print(x, y, text, color)          // Draw text at position (color: 0=black, 1=white)
set_pixel(x, y, value)            // Set pixel at position (value: 0=black, 1=white)
draw_rect(x, y, w, h, value)      // Draw rectangle outline
fill_rect(x, y, w, h, value)      // Draw filled rectangle
text_width(text)                  // Get width of text string in pixels
```

### Display Object (Alternative API)

An object-oriented display API is also available:

```javascript
display.clear()                          // Clear display to black
display.drawText(x, y, text, color)      // Draw text at position
display.fillRect(x, y, w, h, value)      // Draw filled rectangle
display.drawRect(x, y, w, h, value)      // Draw rectangle outline
display.drawLine(x1, y1, x2, y2, value)  // Draw line between two points
display.flush()                          // Force immediate display update
```

## MIDI

### Sending MIDI

```javascript
// Send to external USB-A port
move_midi_external_send([cable, status, data1, data2])

// Send to internal Move hardware (LEDs, etc.)
move_midi_internal_send([type, status, note, value])
```

Cable numbers for external send: `0x00`-`0x0F` (shifted left 4 bits in real MIDI)

Type codes for internal send:
- `0x09` - Note messages (for LED control)
- `0x0b` - CC messages (for LED control)

### Receiving MIDI

```javascript
// Called when MIDI arrives from external USB-A devices
globalThis.onMidiMessageExternal = function(data) {
    // data = [status, data1, data2] or [status, data1, data2, data3...]
}

// Called when MIDI arrives from Move hardware (pads, knobs, buttons)
globalThis.onMidiMessageInternal = function(data) {
    // data = [status, data1, data2]
}
```

## Module Lifecycle

```javascript
// Called once when module loads
globalThis.init = function() {
    // Initialize state, set up LEDs, etc.
}

// Called every audio block (~344 ticks/sec; 128 frames @ 44.1kHz).
// Display is rendered out at the configured refresh rate (default ~11Hz,
// adjustable via host_set_refresh_rate). Avoid heavy per-tick work.
globalThis.tick = function() {
    // Update display, handle animations
}

// Called once when an overtake module is being torn down (optional)
globalThis.onUnload = function() {
    // Release resources, persist state, etc.
}

// Called once each time a suspended `suspend_keeps_js` overtake module is
// brought back to the foreground (optional)
globalThis.onResume = function() {
    // Invalidate LED delta-cache, force a full repaint, etc.
}
```

`onResume()` fires once each time a suspended `suspend_keeps_js` overtake module is brought back to the foreground — it is **not** called on first load (`init()` handles that). While the module is backgrounded its hardware LEDs were cleared, so the typical use is to invalidate any on-change LED delta-cache and force a full repaint on the next `tick()`. It is optional and opt-in: modules that do not define it are unaffected.

## Menu Layout Helpers

For list-based screens (title/list/footer), import the shared menu layout helpers:

```javascript
import {
    drawMenuHeader,
    drawMenuList,
    drawMenuFooter,
    menuLayoutDefaults
} from '../../shared/menu_layout.mjs';
```

## Encoder Utilities

### Delta Decoding

```javascript
import { decodeDelta, decodeAcceleratedDelta } from '../../shared/input_filter.mjs';

// Decode jog wheel CC value to simple ±1 delta
const delta = decodeDelta(value);  // -1, 0, or 1

// Decode with velocity-sensitive acceleration (for value editing)
const accelDelta = decodeAcceleratedDelta(value, encoderId);  // -10 to +10
```

**Acceleration behavior:**
- Slow turns (>150ms): step = 1
- Fast turns (<25ms): step = 10
- In between: interpolated

### LED Control

```javascript
import { setLED, setButtonLED, clearAllLEDs } from '../../shared/input_filter.mjs';

setLED(note, color);        // Set pad/step LED (uses note messages)
setButtonLED(cc, color);    // Set button LED (uses CC messages)
clearAllLEDs();             // Clear all LEDs
```

LED values are cached to avoid redundant MIDI sends.

## Host Functions (Module Management)

```javascript
host_list_modules()           // Returns [{id, name, version}, ...]
host_load_module(id_or_index) // Load a module by ID or index
host_load_ui_module(path)     // Load a UI module file (for chain UI shims)
host_unload_module()          // Unload current module
host_return_to_menu()         // Unload module and return to host menu UI
host_module_set_param(k, v)   // Set DSP parameter
host_module_get_param(k)      // Get DSP parameter
host_module_get_error()       // Get error message from last module operation
host_module_send_midi(msg, source) // Send MIDI into current DSP module
host_is_module_loaded()       // Returns bool
host_get_current_module()     // Returns {id, name, version, ui_script} or null
host_rescan_modules()         // Rescan modules directory, returns count

// Host volume control
host_get_volume()             // Returns volume (0-100)
host_set_volume(vol)          // Set host output volume (0-100)

// Host settings
host_get_setting(key)         // Get setting value (velocity_curve, aftertouch_enabled, aftertouch_deadzone)
host_set_setting(key, val)    // Set setting value
host_save_settings()          // Save settings to disk
host_reload_settings()        // Reload settings from disk

// Display control
host_flush_display()          // Force immediate display update
host_set_refresh_rate(hz)     // Set display refresh rate (default ~11Hz)
host_get_refresh_rate()       // Get current refresh rate

// File system utilities
host_file_exists(path)        // Returns bool - check if file/directory exists
host_read_file(path)          // Returns file contents as string, or null on error
host_write_file(path, content) // Write string content to file, returns bool
host_http_download(url, dest) // Download URL to dest path, returns bool
host_extract_tar(tarball, dir) // Extract .tar.gz to directory, returns bool
host_extract_tar_strip(tarball, dir, strip) // Extract with --strip-components
host_ensure_dir(path)         // Create directory if it doesn't exist, returns bool
host_remove_dir(path)         // Recursively remove directory, returns bool

// Jack state and module metadata (used by feedback-protection gate)
host_speaker_active()         // Returns bool - true when built-in speakers active (no headphones)
host_line_in_connected()      // Returns bool - true when line-in cable plugged (vs internal mic)
host_get_module_metadata(id)  // Returns parsed module.json object, or null if not installed

// Network
host_get_device_ip()          // Returns "192.168.1.42", or "" when the device has no usable
                              // LAN address. Skips loopback, down interfaces, 169.254/16
                              // link-local, and the USB-C gadget (reachable only from the
                              // computer holding the cable). Prefers wlan*.

// Screen reader
host_announce_screenreader(text) // Speak text via TTS (if screen reader enabled)

// Tool module lifecycle
host_exit_module()            // Exit current tool module, return to tools menu (tool modules only)

// MIDI injection (inject MIDI into Move's firmware input path).
// packet[0] is the USB-MIDI byte: high nibble = cable, low nibble = CIN.
//   cable 0 (e.g. 0x09 note-on, 0x08 note-off) → Move treats as a physical
//     pad/button press; use this to simulate the surface.
//   cable 2 (e.g. 0x29, 0x28) → Move routes by channel to its track
//     instruments, as if the event came from a USB-A MIDI device.
// The cable nibble is preserved as-is (no rewrite). See
// docs/ADDRESSING_MOVE_SYNTHS.md for the cable-2 routing flow.
move_midi_inject_to_move([packet0, status, d1, d2])

// Cable-2 (external USB) MIDI channel remap — overtake modules only.
// Rewrites the channel byte of incoming external MIDI before Move's firmware
// processes it. Solves live-external-MIDI ↔ Move-track routing without the
// cable-2 echo cascade. See CLAUDE.md "Cable-2 Channel Remap" for behavior.
host_ext_midi_remap_set(in_ch, out_ch) // 0-15. out_ch >= 16 or < 0 = passthrough
host_ext_midi_remap_clear()            // reset all 16 entries to passthrough
host_ext_midi_remap_enable(on)         // bool: global enable/disable

// Sampler (record audio output to WAV)
host_sampler_start(path)      // Start recording to the given WAV file path
host_sampler_stop()           // Stop recording
host_sampler_is_recording()   // Returns bool - true if currently recording

// Shadow-mode only functions (available in shadow_ui.js context)
host_system_cmd(cmd)          // Execute allowlisted system command
host_wake_all_slots()         // Clear idle flags on all shadow slots
host_mute_move_audio(bool)    // Mute/unmute Move's audio output
host_http_download_background(url, dest) // Background HTTP download
host_sampler_set_external_stop(bool)     // Set external stop flag for sampler
host_sampler_pause()          // Pause active recording
host_sampler_resume()         // Resume paused recording
host_sampler_is_paused()      // -> bool
host_sampler_get_samples_written() // -> int
host_pad_block(bool)          // Suppress pad notes (68-99) from reaching Move
host_cc_claim_set([[ch, cc], ...]) // The CC map's bound CCs (cable 2): the shim hands
                              //   each to the UI and swallows it from Move. Restated
                              //   whenever the set's bindings change (cc_claim.h)
host_cc_learn(bool)           // While on, the shim hands EVERY external CC to the UI
                              //   (not swallowed) so CC learn can see it
host_preview_play(path)       // Play a WAV preview through Move's speakers
host_preview_stop()
host_send_screenreader(text)  // Same as host_announce_screenreader
host_get_analytics_enabled()  // -> 0/1
host_set_analytics_enabled(v) // 0/1
host_track_event(name, props) // Send analytics event (if enabled)

// Shadow control / state queries (shadow_ui only)
shadow_get_param(slot, key) / shadow_set_param(slot, key, val)
shadow_set_param_timeout(ms)
shadow_get_slots() / shadow_set_focused_slot(slot)
shadow_get_selected_slot() / shadow_get_ui_slot()
shadow_get_track_window()      // Move's Session track window: Track button k selects Move
                              //   track window + k. 0 on a 4-track set; 0..4 on 8 tracks
shadow_get_display_mode() / shadow_set_display_overlay(mode)
shadow_get_overlay_state() / shadow_get_overlay_sequence()
                              //   .transportPlaying, .transportPulses (24 PPQN since MIDI Start;
                              //   the downbeat is pulse 1)
shadow_get_pad_led_snapshot()
shadow_get_shift_held()
shadow_get_move_ui_mode()
shadow_get_open_tool_cmd()
shadow_get_ui_flags() / shadow_clear_ui_flags(mask)
shadow_get_suspend_overtake() / shadow_set_suspend_overtake(v)
shadow_set_overtake_mode(mode)
shadow_set_skip_led_clear(v)
shadow_set_overtake_suppress_sysex(v)          // overtake: strip Move's cable-0 LED sysex (see docs/CORUN.md)
shadow_set_overtake_suppress_master_volume(v)  // overtake: take CC 79 + master-touch note 8 from Move (see docs/CORUN.md)
shadow_request_patch(slot, name) / shadow_request_exit()
shadow_send_midi_to_dsp(slot, msg)
shadow_load_ui_module(path)
shadow_log(msg)
shadow_control_restart()
shadow_inbound_pad_midi_active()              // -> bool: host delivers Move's internal pad MIDI to the overtake DSP's on_midi hook
shadow_overtake_move_inject_active()           // -> bool: overtake DSP midi_inject_to_move reaches Move while the takeover is active
shadow_overtake_send_external_async_active()  // -> bool: overtake DSP's midi_send_external uses the audio-thread-safe async ring

// Global setting bindings (shadow_ui only)
display_mirror_get() / display_mirror_set(v) / display_mirror_set_shm(v)
set_pages_get() / set_pages_set(v) / set_pages_set_shm(v)
overlay_knobs_get_mode() / overlay_knobs_set_mode(v)
skipback_seconds_get() / skipback_seconds_set(v)
skipback_shortcut_get() / skipback_shortcut_set(v)
shadow_ui_trigger_get() / shadow_ui_trigger_set(v) / shadow_ui_trigger_set_shm(v)
stay_in_shadow_get() / stay_in_shadow_set(v) / stay_in_shadow_set_shm(v)  // Keep Schwung: a Track tap switches slot instead of dismissing

// TTS / screen reader bindings (shadow_ui only)
tts_get_enabled() / tts_set_enabled(v)
tts_get_engine() / tts_set_engine(name)   // "espeak" or "flite"
tts_get_speed() / tts_set_speed(f)        // 0.5–6.0
tts_get_pitch() / tts_set_pitch(hz)       // 80–180
tts_get_volume() / tts_set_volume(v)      // 0–100
tts_get_debounce() / tts_set_debounce(ms) // 0–1000

// Unified logger (shadow_ui only)
unified_log(source, level, msg)
unified_log_enabled() // -> bool
move_midi_inject_to_move([type, status, d1, d2])

// Drawing helpers (in addition to clear_screen/print/set_pixel/draw_rect/fill_rect/text_width)
fill_circle(x, y, r, value)   // solid disk
draw_circle(x, y, r, value)   // 1px outline (midpoint) — NOT fill_circle minus a
                              // smaller fill_circle; that leaves a detached pixel
                              // at each of the four cardinals, not a ring
draw_arc(cx, cy, r, start_deg, sweep_deg, value)
                              // partial ring, same rasteriser as draw_circle.
                              // Angles in DEGREES, 0 = UP (12 o'clock),
                              // increasing CLOCKWISE: 90 = right, 180 = down,
                              // 270 = left. `sweep_deg` is a span, not an end
                              // angle — a full ring is sweep 360, and sweep <= 0
                              // draws nothing. `value` optional, defaults to 1.
                              // A knob ring from the 7-o'clock rest position is
                              // draw_arc(cx, cy, r, 225, 270).
draw_line(x1, y1, x2, y2, value)
draw_image(x, y, image)
get_int16(buf, off) / set_int16(buf, off, v)

// Fonts
set_font(path)                // load a .bdf-derived font; returns bool.
                              // Affects print()/text_width() until changed.
get_font_height()             // -> px height of the current font
```

`draw_circle` and `draw_arc` are native primitives — do not emulate them in JS.
A QuickJS→C binding is ~490 ns, so the C rasteriser wins comfortably, and the
midpoint algorithm produces a closed ring that a difference-of-fills does not.

`host_module_send_midi` accepts a 3-byte array `[status, data1, data2]` and an optional `source` (`"internal"`, `"external"`, or `"host"`).
`host_load_ui_module` returns a boolean and loads the file as an ES module without invoking `globalThis.init`.

Both UI-only loaders evaluate into shared `globalThis`. Framework callers use
`shared/ui_module_load.mjs` to capture callbacks and restore the host in `finally`,
including failed loads. See [callback ownership](SHADOW_UI.md#ui-loads-preserve-the-hosts-callbacks).

`host_exit_module` is dynamically created for tool modules only — it is not available in the main host context.

### Trailing pages for a module-owned param grid

A module that ships `ui_chain.js` draws its own param pages, so it does not get
the **My Presets** and **Module** pages the shadow UI appends to every component
it paginates itself. These two bindings hand them across; both are installed
with the slot and component already applied, like `host_swap_module`.

```javascript
shadow_component_trailing_menus()        // [{name, entries}] — feed to the
                                         // controller as io.trailingMenus
shadow_component_run_action(action)      // perform a row's action;
                                         // returns true if it opened a screen
```

Wire them into the controller you create:

```javascript
const controller = createController({
    getParam, setParam, announce,
    trailingMenus: () => (typeof shadow_component_trailing_menus === "function"
        ? shadow_component_trailing_menus() : []),
});

// A row activation comes back from applyInput as { action: "menu", entry }:
// "menu" is the intent's kind, and the ENTRY carries the action key.
if (todo && todo.action === "menu") {
    const act = todo.entry && todo.entry.action;
    if (act && typeof shadow_component_run_action === "function")
        shadow_component_run_action(act);      // true = a screen opened over you
    return;
}
```

The host consumes the Back button and calls your `handleBack()` first, so
climb the same ladder the stock grid does, one rung per press — otherwise Back
from inside My Presets leaves the module and skips the page bar:

```javascript
function handleBack() {
    // the rungs page_input.mjs's own `case "back"` climbs, in its order
    if (controller.dismissHint && controller.dismissHint()) return true;
    if (controller.dismissPeek && controller.dismissPeek()) return true;
    if (controller.pickerOpen) { controller.closePicker(); return true; }
    if (controller.exitMenu && controller.exitMenu()) return true;   // out of the menu, not the module
    return false;                                                    // the host exits the editor
}
```

Guard on the functions existing: they are absent on an older host, and a
Master FX position never reaches them at all — `loadModuleUi` has one call
site, `enterComponentEditFallback`, which is the slot chain's door; the master
chain opens its own editor and never loads a module UI.

**`shadow_component_trailing_menus()` is not free.** It reads
`<prefix>:state` off the param channel to decide whether the loaded preset is
modified. An IPC read is ~2.8 ms against ~1.68 ms for a whole page render, so
call it when your pages are PLANNED (which is what `trailingMenus` is for) and
never once per frame — a per-frame call costs more than redrawing the screen
and will halve your frame rate with nothing logged. Use `onPresetsChanged`
below to refresh it on the events that change the answer.

A row's action may leave your grid — Load, Delete, Swap and Remove hand off to
host screens — and the host brings you back by reloading your `ui_chain.js`
(your `init()` runs again). Save and Save As stay put, with the keyboard drawn
over your grid; declare an optional hook so your "My Presets" row updates:

```javascript
globalThis.chain_ui = {
    init, tick, onMidiMessageInternal, handleBack,
    onPresetsChanged: () => { if (controller) controller.refreshTrailing(); },
    // the host reloads you after Load/Delete/Swap/Help; land where you left from
    restorePage: (name, opts) => { if (controller) controller.restorePage(name, opts || {}); },
};
```

**Swap Module.** After a completed swap the position holds a different module, so the host does not restore anything: it unloads the old module UI (if one was up) and opens the new module through its normal editor door (`openComponentEditor`), which waits for the new module's contract and then shows its hierarchy editor or its own UI on page 1. A module needs no hook for this.

The pages arrive as `PAGE_MENU`, which the param_pages library draws itself —
so a chain UI whose render guard only admits `PAGE_KNOBS` will paint its
unsupported-page fallback over them. Admit `PAGE_MENU` too.

### Jack state and module metadata

`host_speaker_active()` — returns `true` when built-in speakers are active (no headphones plugged), `false` otherwise. Reflects XMOS CC 115 line-out detect, observed at SPI frame ~180ms after boot.

`host_line_in_connected()` — returns `true` when a line-in cable is plugged, `false` otherwise (internal mic active). Reflects XMOS CC 114 mic-in detect.

`host_get_module_metadata(id)` — returns the parsed `module.json` for the given module id, or `null` if the module isn't installed. Used by the feedback-protection gate to inspect `capabilities.audio_in` and `component_type`.

### Fullscreen canvas live values

A canvas parameter may combine up to four `extra_keys` with
`fullscreen_live_ms`. While its fullscreen view is open, Schwung reads those
keys no faster than every 50 ms and calls
`canvas_overlay.onValues(ctx, { values, nowMs })`. This is the supported route
for meters and transport displays. `draw()` and `tick()` intentionally have no
parameter accessors because a synchronous read costs an SPI frame.

The keys are read ONE PER TICK and `onValues` fires once all of them have
answered, so with four keys the oldest value is about three frames old. A value
whose read did not complete is `null` (see the three-answer rule for
`shadow_get_param`). Nothing is read while the overlay has no `onValues` hook or
has been disabled after a throw.

### Move's set (`host_get_move_info`)

`host_get_move_info()` returns what Move's own set says, or `null` when this
Schwung does not publish it. Same fields as `move_info.h` (docs/MODULES.md), in
camelCase: `valid`, `changes` (bumps on any change), `playing`, `metronomeOn`,
`midiClockSync`, `inputMonitoring`, `rootNote`, `selectedTrack`, `globalQuant`,
`globalQuantName`, `tsUpper`, `tsLower`, `tempo`, `groove`, `masterDb`,
`songBeats`, `scale`, `stepBeats` (one step button, 1/16 = 0.25; 0 = unknown),
`stepTriplet`, and `tracks[4]` of `{name, colorId, type, muted, soloed,
selected, volumeDb, currentSlot, launchState, drumRack, slots}`.
`slots` is `null` when unknown, otherwise 8 entries: `null` for an empty slot,
or `{loopOn, regionStart, regionEnd, loopStart, loopEnd}` in beats. `currentSlot`
is the slot playing, or selected while stopped (-1 = none); `launchState` is 0
nothing launched yet, 1 `currentSlot` is current, 2 the track was stopped. Unknown values keep the header's convention (-1 / 255 /
negative / `""`); treat everything as unknown while `valid` is false. A
seqlock copy of a few hundred bytes — cheap enough to call from `tick()`;
watch `changes` to redraw only when something moved.

### Scenes (shadow UI)

The scene crossfader lives in shared memory, so these cost no IPC:

```javascript
shadow_get_scene_state()      // { a, b, edit, flash, xfade, rev, active, pcSeq, turnSeq }
                              //   a/b/edit are HALVES 0..31 (A i = i, B i = 16+i) or -1
                              //   turnSeq bumps on every Shift+Volume detent, even a clamped one
shadow_set_scene_ab(a, b)     // the fader's two ends, as halves; -1 = none
shadow_set_scene_xfade(x)     // 0..1; the shim slews it
shadow_set_scene_edit(n)      // arm half n for editing, -1 disarms
shadow_set_scene_unlock(on)   // Delete held: an armed write unlocks instead
shadow_clear_scene_flash()
shadow_set_scene_pairs(flat32, active)  // mirror the 16 pairings + active scene for the PC path
shadow_scene_pc_channel_set(ch)         // 0 = off, 1..16 (persisted to features.json)
shadow_scene_shift_vol_set(on)          // Shift+Volume = the fader (persisted)
shadow_pad_layout_set(id, flags, custom32 | null)  // finger-drumming pads (persisted); flags 1 = Both Hands, 2 = Mirror
shadow_pad_layout_left(id)              // a built-in layout's left 4x4: 16 sounds, bottom-left first; null for Custom
host_scene_surface(bits)      // SCENE_SURF_PADS | SCENE_SURF_STEPS: what the Scenes screen takes from Move
```

The bank itself is reached through the param channel, per scope: a slot's
`scenes:<verb>`, `master_fx:scenes:<verb>`, `send<N>:scenes:<verb>` and
`host:scenes:<verb>` (slot 0) for Schwung's own settings (`lock`, `unlock`,
`clear`, `copy`, `load`; reads `dump`, `count`, `locks`, `rev`, and the
diagnostic `driven` -- what each driven param actually holds at the plugin or
host). The CC Map / surface target `scenes:xfade` addresses the fader.

## Utility Functions

```javascript
exit()                        // Exit Schwung, return to stock Move
console.log(msg)              // Routed to the unified logger when enabled
                              // (file: /data/UserData/schwung/debug.log).
                              // See docs/LOGGING.md for enable/disable.
```

## Move Hardware MIDI Mapping

### Pads
- Notes 68-99: 32 pads (bottom-left to top-right, 4 rows of 8)

### Sequencer Steps
- Notes 16-31: 16 step buttons

### Track Selectors
- CCs 40-43: 4 track buttons (reversed: CC43=Track1, CC40=Track4)

### Control CCs
| CC  | Control           | Notes                          |
|-----|-------------------|--------------------------------|
| 3   | Jog wheel click   | 127 = pressed                  |
| 14  | Jog wheel rotate  | 1-63 = CW, 65-127 = CCW        |
| 49  | Shift             | 127 = held                     |
| 50  | Menu              |                                |
| 51  | Back              |                                |
| 52  | Capture           |                                |
| 54  | Down arrow        |                                |
| 55  | Up arrow          |                                |
| 62  | Left arrow        |                                |
| 63  | Right arrow       |                                |
| 71-78 | Knobs 1-8       | Relative encoder (1-63 CW, 65-127 CCW) |
| 79  | Master volume     | Relative encoder (1-63 CW, 65-127 CCW) |
| 102-109 | Knobs 1-8 (absolute) | Absolute value (0-127 scaled to assigned param range); targets the same user-assigned knob mappings as CC 71-78 |
| 85  | Play              |                                |
| 86  | Record            |                                |
| 88  | Mute              |                                |
| 56  | Undo              |                                |
| 60  | Copy              |                                |
| 118 | Sample            | Also acts as Record on some firmwares; LED is RGB |
| 119 | Delete            |                                |

### Chain Knob CC Out (answering a control surface)

CC 102-109 above are the *inbound* half: they drive a chain slot's eight knob
mappings. A slot can also send them, so a motorised controller follows values
changed anywhere else — Move's own encoder, or a patch load.

Off by default. Enable it per slot on the device at **Slot Settings > Knobs >
Knob CC Out**, at the bottom of the knob list. Turning it on immediately sends
every mapped knob, so the controller starts in sync. The setting is saved with
the slot patch:

```json
{ "receive_channel": 1, "knob_cc_out": 1 }
```

It is also reachable as a plain param — `set_param("knob_cc_out", "1")` — for
the web UI and automation.

When on, the slot emits `CC 102-109` on its **receive channel**, to the
external port (USB-A), whenever a mapped knob's value changes. Details worth
knowing:

- The value is the exact inverse of the inbound scaling, so a round trip
  through a controller does not drift.
- Change is detected at CC resolution — a parameter sweep too small to move the
  0-127 value sends nothing.
- An **inbound** CC 102-109 is deliberately **not** echoed. The sender already
  has that value, and a controller that hears its own output would fight the
  user mid-turn. Inbound CC 71-78 (relative) *is* answered, because a sender
  moving by a delta has no way to know where it landed.
- A slot whose receive channel is `All` emits nothing — there is no single
  channel to answer on.
- A patch load re-sends every mapped knob, since nothing else would tell a
  control surface that all eight moved at once.

### Knob Touch (Capacitive)
Notes 0-9 are generated when knobs are touched. Filter these if you don't need them:
```javascript
if (data[1] < 10) return;  // Ignore capacitive touch
```
When `raw_midi` is false, the host filters knob-touch notes from internal MIDI before modules receive them.

## Host Volume Control

The volume knob (CC 79) controls host-level output volume by default:
- Volume is applied after DSP rendering, before audio output
- Range: 0-100 (default: 100)
- Displayed in host menu UI
- Use `host_get_volume()` and `host_set_volume()` to read/write from JS

Modules can claim the volume knob for their own use by setting `"claims_master_knob": true` in module.json. When claimed, the host passes CC 79 through to the module instead of adjusting volume.

## Host Input Settings

The host provides MIDI input processing that can be configured from the Settings menu:

### Velocity Curve

Applied to Note On messages before forwarding to modules:

| Curve | Behavior |
|-------|----------|
| `linear` | No transform (default) |
| `soft` | Boost low velocities: `64 + (velocity / 2)` |
| `hard` | Exponential curve: `(velocity * velocity) / 127` |
| `full` | Always 127 |

### Aftertouch

- **Enabled/Disabled**: When disabled, aftertouch messages are dropped
- **Dead Zone (0-50)**: Values below threshold become 0, reducing accidental triggers

### Settings Access

```javascript
// Get current velocity curve
let curve = host_get_setting('velocity_curve');  // 'linear', 'soft', 'hard', 'full'

// Get aftertouch settings
let atEnabled = host_get_setting('aftertouch_enabled');  // 0 or 1
let atDeadzone = host_get_setting('aftertouch_deadzone');  // 0-50

// Modify settings
host_set_setting('velocity_curve', 'hard');
host_set_setting('aftertouch_deadzone', 15);
host_save_settings();  // Persist to disk
```

### Raw MIDI Mode

Modules that need unprocessed MIDI input can opt out of transforms by setting `"raw_midi": true` in module.json (this also disables the host knob-touch filter).

### Raw UI Mode

Modules that want full control of UI input can opt out of host Back-to-menu handling by setting `"raw_ui": true` in module.json.
Some modules (like Signal Chain) also use `raw_midi` to bypass their own MIDI filters (for example, allowing knob-touch notes through).

## Overtake Mode

Overtake modules take full control of Move's UI. The host provides special handling for these modules.

### LED Buffer Constraints

The MIDI output buffer holds approximately 64 USB-MIDI packets. Sending more than ~60 LED commands in a single frame causes buffer overflow. Additionally, LED sends can be overwritten by Move's own firmware updating the same LEDs in the same frame. Use progressive LED handling with a queue-based approach:

**Queue pattern:** Instead of sending LED commands immediately, push them to a queue and drain a fixed number per tick. This prevents buffer overflow and improves reliability when competing with Move's own LED updates.

```javascript
const LEDS_PER_FRAME = 8;
let ledInitIndex = 0;
let ledInitPending = true;

function setupLedBatch() {
    const ledsToSet = [...]; // All LEDs you want to set
    const start = ledInitIndex;
    const end = Math.min(start + LEDS_PER_FRAME, ledsToSet.length);

    for (let i = start; i < end; i++) {
        setLED(ledsToSet[i].note, ledsToSet[i].color);
    }

    ledInitIndex = end;
    if (ledInitIndex >= ledsToSet.length) {
        ledInitPending = false;
    }
}

globalThis.tick = function() {
    if (ledInitPending) setupLedBatch();
    drawUI();
};
```

### Host-Level Escape

The host provides a built-in escape that works regardless of module behavior:

**Shift + Volume Touch + Jog Click**

The host tracks these inputs locally (independent of the shim) to ensure escape always works. Modules should not block or consume these inputs for other purposes.

### MIDI Routing in Overtake Mode

| Input | Behavior |
|-------|----------|
| Shift (CC 49) | Tracked by host for escape; passed to module |
| Volume touch (Note 8) | Tracked by host for escape; passed to module |
| Jog click (CC 3) | If Shift+Vol held, triggers escape; otherwise passed to module |
| All other MIDI | Passed directly to module |

Modules receive full MIDI access and can send to both internal (LEDs) and external (USB-A) targets.

## Audio (DSP Modules Only)

Audio is handled by native DSP plugins (`.so` files). See [MODULES.md](MODULES.md) for plugin API.

- Sample rate: 44100 Hz
- Block size: 128 frames
- Format: Stereo interleaved int16 (L0, R0, L1, R1, ...)

### Audio Input

Native plugins can access audio input through the host API:

```c
// In your plugin's render_block function:
int16_t *audio_in = (int16_t *)(host->mapped_memory + host->audio_in_offset);
// audio_in contains 128 stereo samples in interleaved format
```

Note: Audio input routing depends on the last selected input in the stock Move interface before launching Schwung.

### Chain Runtime Modulation Callbacks (DSP)

When a DSP plugin runs inside Signal Chain, `host_api_v1_t` may expose optional modulation callbacks:

```c
int (*mod_emit_value)(void *ctx,
                      const char *source_id,
                      const char *target,
                      const char *param,
                      float signal,
                      float depth,
                      float offset,
                      int bipolar,
                      int enabled);
void (*mod_clear_source)(void *ctx, const char *source_id);
void *mod_host_ctx;
```

Use these to publish temporary modulation contributions without overwriting saved base parameter values.
If callbacks are unavailable, plugins should fail silently and keep operating normally.

## LED Colors

Common color values for pad LEDs (from `constants.mjs`):
```javascript
const Black = 0;        // 0x00
const White = 120;      // 0x78
const LightGrey = 118;  // 0x76
const Red = 127;        // 0x7F
const Blue = 125;       // 0x7D
const BrightGreen = 8;  // 0x08
const BrightRed = 1;    // 0x01
```

See `src/shared/constants.mjs` for the full RGB color palette (0-127).
