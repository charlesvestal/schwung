# Module Development Guide

Modules are self-contained packages that extend Schwung with new functionality.

> **Contributing back to Schwung?** Read the
> [contribution provenance](../CONTRIBUTING.md#contribution-provenance) policy
> first: please disclose which AI coding tools you used, and note that
> contributions developed with Grok aren't accepted.

## Module Structure

```
src/modules/your-module/
  module.json              # Required: module metadata
  ui.js                    # Optional: JavaScript UI
  ui_chain.js              # Optional: Signal Chain UI shim
  dsp.so                   # Optional: native DSP plugin
  dsp/                     # Optional: DSP source code
    your_plugin.c
  settings-schema.json     # Optional: per-module settings (web UI)
  config.json              # Mutable: written by schwung-manager (do not ship)
  secrets/                 # Mutable: 0600 secret files (do not ship)
    <key>.txt
```

## module.json

```json
{
    "id": "your-module",
    "name": "Your Module Name",
    "version": "1.0.0",
    "abbrev": "MOD",
    "description": "What your module does",
    "author": "Your Name",
    "ui": "ui.js",
    "ui_chain": "ui_chain.js",
    "dsp": "dsp.so",
    "api_version": 2
}
```

Required fields: `id`, `name`, `version`, `api_version`
Optional fields: `description`, `author`, `ui`, `ui_chain`, `dsp`, `defaults`, `capabilities`, `abbrev`, `min_host_version`

**Notes:**
- `api_version`: Use `2` for new modules (supports multiple instances, required for Signal Chain)
- `min_host_version`: the oldest Schwung this release runs on, e.g. `"1.10.0"`. Top level only. Set it when the module starts using a host feature from a specific release. It travels with the module, so it is checked on every install path and at load:
  - **Install** (schwung-manager): catalog, GitHub URL and tarball upload all refuse a module that needs a newer Schwung, after unpacking and before anything is replaced, so a refused update keeps the installed version. If the catalog entry also has `min_host_version`, both are checked.
  - **Load** (host): the module stays listed as `<name> (needs X)` in the slot, Master FX, Tools and overtake lists; picking it shows "Update Schwung" instead of loading. The native loaders (synth, audio FX, MIDI FX, bus and Master/send FX, overtake DSP, standalone host) refuse it before `dlopen` and log `needs Schwung X (running Y)`. A slot restored at boot with such a synth shows `Needs Schwung X` as its load error. This covers side-loads and host downgrades.
  - A missing or unreadable `host/version.txt` refuses nothing.
  - Hosts before this feature ignore the field.
- `abbrev`: Short display name (3-6 chars) for Shadow UI slot display (e.g., "SF2", "Dexed", "CLAP")
- `module.json` is parsed by a minimal JSON reader. Use double quotes for keys, lowercase `true`/`false`, and avoid comments.
- Keep `module.json` reasonably small (the loader caps it at 8KB).
- `dsp`: any filename inside the module directory — **but only for the standalone/menu load**, which is the only path that reads this field (`module_manager.c`). **Inside Signal Chain the chain host builds the path itself and never consults `module.json`**, using a different rule per component type:

  | `component_type` | What the chain host opens | Source |
  |---|---|---|
  | `sound_generator` | `modules/sound_generators/<id>/**dsp.so**` | `chain_host.c` |
  | `midi_fx` | `modules/midi_fx/<id>/**dsp.so**` | `chain_midi.c` |
  | `audio_fx` | `modules/audio_fx/<id>/**<module-id>.so**` | `chain_host.c` |

  Get it wrong and the module does not load, with **no error on screen** — the only symptom is one line in `debug.log`: `dlopen failed: ... cannot open shared object file`. The failure mode is worth stating because the rules differ: copying an audio FX's build script to make a sound generator produces `<id>.so`, which is correct for the template and silently wrong for the copy. Set `dsp` to match whichever name your type requires, so the two agree.

### `boot_target`

A module that ships a binary worth booting into directly (or a platform
payload's `platform.json`) can declare a top-level `boot_target` block and let
Schwung Manager register it as a row in the boot selector's picker:

```json
"boot_target": { "id": "v", "name": "V", "exec": "entry.sh" }
```

- `id` (optional, defaults to your module id) matches `[a-z0-9-]+` and must
  not be `schwung` or `stock`.
- `name` is 1–24 printable-ASCII characters and must not contain `"` or `\`.
- `exec` is **relative to your own module directory** — a payload never states
  where it is installed, so the manager composes the absolute path.

The manager writes the registry entry with an `owner` field and never touches
one it does not own, so this is safe to declare alongside ordinary module
fields. See `docs/BOOT_TARGETS.md` for the whole contract — validation
details, the 14-target cap, and why the name rules are stricter than they look.

### `service`: a background process

A module that needs a process running all the time (a sync service, a
network bridge, a watcher) declares it, and Schwung Manager starts, limits and
supervises it:

```json
"service": { "exec": "service.sh" }
```

- Your module's `id` must be its folder name (it normally is). A service in a
  module whose id differs, or whose folder name appears in two install
  folders, is refused.
- `exec` is relative to your module folder and checked like a boot target's
  `exec`: it must stay inside the folder, a symlink out of it is refused, and
  it is made executable if it is not. The block takes `exec` and nothing else:
  no arguments, no options. Your script sets up anything more.
- **It runs as `ableton`, never root**, in its own session (`setsid`), with the
  module folder as its working directory and only `PATH`
  (`/usr/sbin:/usr/bin:/sbin:/bin`), `SCHWUNG_MODULE_DIR` and
  `SCHWUNG_MODULE_ID` in its environment. There is no `HOME`.
- **The manager sets the limits, not the module**: normal scheduling (never
  realtime), nice 10, CPU cores 0-2 (core 3 runs the audio callback), idle I/O
  priority, and the highest OOM score (1000), so if memory runs out the
  kernel kills your service first. Children your service starts inherit them. The service also gets
  `RLIMIT_NICE` and `RLIMIT_RTPRIO` limits, so it cannot raise its priority
  or become realtime. The CPU affinity is advisory: nothing stops a service
  moving itself to core 3, and it must not. A service is not part of the
  audio path and must not compete with it.
- stdout and stderr are appended to
  `/data/UserData/schwung/services/<id>.log`. Past 1 MB the manager cuts it to
  its last 256 KB (checked at each start and once a minute; while the manager
is not running nothing trims it, so a chatty service's log grows). The module page
  shows the last 50 lines.
- **Exit code 0 means finished on purpose**: the service is not restarted
  ("exited"), and anything it left running in its group is stopped. Any other exit, or a signal, restarts it after 1 s, then 2, 4,
  ... up to 60 s. Five crashes in a row, each within 30 s of starting, mark it
  "failed", and it is left alone until the user restarts it, switches it off
  and on, or the module is updated. A run longer than 5 minutes resets the
  backoff.
- Stop is SIGTERM to the process group, then SIGKILL after 10 s. Handle
  SIGTERM if you have state to save. The group also goes when the service
  ends on its own, with any exit code: a child left running in the
  background is stopped with it. A child that calls `setsid` leaves the group
  and is out of the manager's reach; do not do that.
- Services keep running when the manager restarts (and across
  `restart-move.sh`, which does not restart the manager). The manager writes
  `services/<id>.pid` (the pid and the process start time) and, when it
  starts, adopts a service that is still that same process, still leads its
  own session, runs as the service user and has `SCHWUNG_MODULE_ID` set to
  its id, rather than starting a second copy. Nothing else named by a pid
  file is adopted or signalled. Do not unset `SCHWUNG_MODULE_ID` before you
  exec your daemon. A service may `exec`
  its daemon; it stays the same process. An adopted service's exit code is
  unknown, so its exit counts as a crash.

**When it runs.** A first install through the manager switches the service
on and starts it. An update that adds a service to a module that had none
installs it switched off; the module page says "This update adds a background
service" and offers Enable. A module installed only because another one
requires it (`requires_modules`) never has its service switched on: it shows
as "Service found, not enabled" until the user enables it. An update keeps whatever the user chose, stopping
the service before the files change and starting it again after if it is on.
A module that arrives any other way (copied in, another installer) is shown
as "Service found, not enabled" and is never started on its own. The switch
lives in `/data/UserData/schwung/services.json`, which only the manager
writes. A record names the module folder and exec it switched on; if either
changes other than through a manager install, the service counts as not
enabled until the user enables it again. Uninstall stops the service and removes its record. A module deleted
from disk some other way has its service stopped when the manager next lists
services, and its record kept until the user forgets it (Disable does that
for a module that is gone).

**Enabling it from your own installer.** The manager's API is open to
requests from the device itself, so an installer working over SSH enables its
service with one request on the device:

```sh
wget -q -O /dev/null --post-data='' http://127.0.0.1:7700/api/services/<id>/enable
```

From the network the same API needs Move Manager's sign-in. The API:
`GET /api/services` (every service: `id`, `name`, `state`, `since`,
`restarts`, `enabled`, `update_added`, `error`) and
`POST /api/services/<id>/enable`, `/disable`, `/restart`. States are
`starting`, `running`, `restarting`, `stopped`, `exited`, `failed`,
`not_enabled`, `update_added`, `invalid` (the block was refused; `error` says
why) and `missing` (recorded, but the module is gone).

Use a service, not a boot target, for a background process: a boot target
replaces Schwung at boot instead of running beside it. The test module in
`tests/fixtures/service-module/` is a minimal example.

### Capabilities

Add capability flags to enable special module behaviors. You can group them under
`capabilities` (recommended) or place them at the top level (the host searches
for keys anywhere in `module.json`).

```json
{
    "id": "your-module",
    "name": "Your Module",
    "version": "1.0.0",
    "api_version": 1,
    "capabilities": {
        "audio_out": true,
        "midi_in": true,
        "claims_master_knob": true
    }
}
```

| Capability | Description |
|------------|-------------|
| `audio_out` | Module produces audio |
| `audio_in` | Module uses audio input |
| `midi_in` | Module processes MIDI input |
| `midi_out` | Module sends MIDI output (chain MIDI FX, generator tools) |
| `touch_observe` | Sound generator receives raw capacitive touch edges for Knobs 1–8 (notes 0–7) and the jog wheel (note 9) in `on_midi`, in the same SPI frame, with `source == MOVE_MIDI_SOURCE_TOUCH` (5). That source is how a touch is told apart from a played note 0–9. Touches go to the synth ONLY — never to the slot's MIDI FX, LFO retrigger, audio FX or Move's track. Master-volume touch (note 8) and external-cable notes are excluded. Opt in only for latency-sensitive performance control. |
| `aftertouch` | Module uses aftertouch |
| `claims_master_knob` | Module handles volume knob (CC 79) instead of host |
| `claims_ccs` | A list of CC numbers the module handles while its UI is on screen; they are withheld from Move firmware for that window. See "Claiming buttons" below. |
| `claims_edit_ccs` | Shorthand for `claims_ccs: [56, 60, 119]` — Undo, Copy and Delete. Default off. |
| `claims_surface` | A list of surfaces the module takes from Move while its own screen is up: `"pads"`, `"steps"`. Presses and LEDs both; Move's colours are restored on every exit. See "Claiming the pads and steps" below. |
| `raw_midi` | Skip host MIDI transforms (velocity curve, aftertouch filter); module may also bypass internal MIDI filters when set |
| `raw_ui` | Module owns UI input handling; host won't intercept Back to return to menu (use `host_return_to_menu()` to exit) |
| `chainable` | Marks a module as usable inside Signal Chain patches (metadata) |
| `requires_continuous_processing` | Audio FX that owns non-trivial internal time (rolling loopers, granular, modulated delays/reverb). Keeps the slot's DSP rendering through silence instead of idle-parking it after the silence threshold, so the plugin's internal clock doesn't freeze and resume at a wrong offset. Read by `chain_host.c`; null-checked so older chain DSPs still load. |
| `skip_led_clear` | Host skips clearing LEDs on module load/unload — preserves Move's native pad colors (useful for modules that overlay highlights on existing clip colors) |
| `default_forward_channel` | Default Forward Channel for shadow slots loading this module. `-2` = passthrough (preserve original MIDI channel, required for MPE), `1`–`16` = remap to a specific channel. |
| `button_passthrough` | Array of CC numbers the module wants Move to keep handling (e.g. `[85]` to let Play reach Move while the module is active). |
| `suspend_keeps_js` | Tool/overtake modules: pressing Back suspends the UI but the DSP keeps ticking; full exit requires Shift+Back. Useful for sequencers that should keep playing while you browse Move. |
| `component_type` | Module category: `sound_generator`, `audio_fx`, `midi_fx`, `utility`, `system`, `featured`, `overtake`, or `tool` |
| `forks_processes` | Module creates child **processes** (not threads) to do its DSP, as JE-8086 does. See below. |
| `standalone` | A **tool** that is a whole program: selecting it runs `<module dir>/standalone` through `launch-standalone.sh`, which restarts Move when the program exits. See below. |

> **Where these are read.** `src/host/module_manager.c` (used by the
> standalone host runtime) currently parses only `claims_master_knob`,
> `raw_midi`, and `raw_ui`. The remaining flags are honored in the
> shim and shadow UI code paths that actually run on device — search
> for the flag name in `src/schwung_shim.c`, `src/shadow/shadow_ui.{c,js}`,
> and `src/modules/chain/dsp/chain_host.c` to find the consumer.

### `standalone` tools, and a privileged helper of their own

A tool with `"standalone": true` carries an executable named `standalone` in its
module directory; the Tools menu runs it via `launch-standalone.sh` and Move is
restarted when it exits. Everything such a tool installs lives under its own
`modules/tools/<id>/` — ableton-owned, like every module.

Top-level `"standalone": true` is canonical; `capabilities.standalone` is
accepted too (the shadow UI used to read only the top-level spelling, while
`module_manager.c` matched either). **`standalone` wins over `tool_config`**: a
tool declaring both is launched as a standalone program, never as an
interactive or file-browser tool. It used to be tested last, so beside
`tool_config.interactive` it was silently ignored. The order lives in
`src/shared/tool_launch.mjs`.

**Move's supervisor is stood down while a standalone tool runs.**
`move-launcher.service` is `Restart=on-failure`, so killing MoveLauncher by
name used to bring the whole stock stack back ~2 s later, alongside the tool,
both driving `/dev/ablspi0.0`. `launch-standalone.sh` now asks `schwung-heal
--pause-launcher` to stop the unit before its kill sweep, and `--resume-launcher`
restarts it when the tool exits — the real boot path, not a bare exec of
`/opt/move/Move` with no supervisor. It only pauses when the unit is
`KillMode=process` and heal is blessed; otherwise the old behaviour stands.
shadow_ui is sent SIGTERM first and saves before anything else dies. A
standalone binary therefore must NOT start Move itself on exit.

Some standalone tools need one privileged step of their own — a shim of their own
that must reach `/usr/lib` setuid for glibc's AT_SECURE `LD_PRELOAD` check, or a
service to pause. They cannot reuse `schwung-heal`: its paths are compile-time
constants on purpose. Instead a tool stages **its own** helper and lets
`schwung-heal` install it:

- stage the helper at `modules/tools/<id>/bin/heal.new` (a regular file;
  `<id>` limited to `[A-Za-z0-9_.-]` and never leading-dot);
- run `/data/UserData/schwung/bin/schwung-heal` (it is setuid; the tool may run
  it as `ableton`);
- heal installs the stage beside itself as `bin/heal`, root-owned `04755`, and
  removes the stage — exactly the way it installs its own `schwung-heal.new`.

`<id>`, `bin/` and the stage itself are ableton-writable names, so heal resolves
every one of them with `O_NOFOLLOW` and copies through descriptors: **a symlink
at any component is refused, not followed.** Nothing here may be a symlink, and
the stage must be a regular file — a directory or a FIFO is ignored with a
message rather than blocking heal, which runs at every boot.

A tool's failure is reported but never changes heal's exit code, because that
code gates `--reboot` and the reboot belongs to heal's own mirror. A broken
stage cannot turn a repair into "shim mirrored, device never rebooted".

The trust model is unchanged: `ableton` can already stage `schwung-heal.new`
itself, so a staged helper adds convenience, not capability, and a device with
nothing staged never enters the path. Heal's own duties (the shim and entrypoint
mirror) run on the same invocation, idempotently.

Keep `bin/` itself ableton-owned. A tool launched while the stack runs as root
(after a root restart) that creates `bin/` leaves it root-owned, and every
later ableton launch then fails to stage `bin/heal.new` into it.

#### Shared memory a standalone tool may rely on

With Move stopped there is no shim and no shadow_ui, but two dev surfaces and
the screen reader's speech keep working if the standalone program speaks their
shared memory. All three layouts are stable contracts:

- **`/dev/shm/schwung-display-live`** (1024 bytes): the screen in
  `js_display_pack` format — 8 pages × 128 columns, bit 0 the topmost pixel of
  each page. `display-server` streams whatever is written there on its live
  view (port 7681 on the device only; browsers reach it through
  schwung-manager's `/mirror`), so a program that copies each packed frame into it is
  visible in the web viewer and screenshot tools exactly as shadow_ui is.
- **`/dev/shm/schwung-midi-inject`**: the MIDI inject ring
  (`shadow_midi_inject_t`, the bounded MPSC queue in
  `src/host/shadow_midi_inject_writer.h`). The inject tools are producers. A
  standalone program that drains it with `shadow_midi_inject_peek` /
  `shadow_midi_inject_pop` and feeds the packets in as hardware input keeps
  them working. Its creator must `shadow_midi_inject_init` it — zero-fill is
  not a valid state — and the shim that normally does is not running, so the
  standalone program initialises it on start (what is there is stale).
- **`/dev/shm/schwung-tts`**: the screen reader's speech (`tts_shm_t` in
  `src/host/tts_shm.h`). A standalone program plays the shim's side: create
  the segment, zero it, store `version` and then `magic` (release), and spawn
  `/data/UserData/schwung/schwung-tts` as its own child — its own session,
  SCHED_OTHER, stdio on `/dev/null`, no inherited fds. The sidecar publishes
  the user's voice settings in `state`; restate them in `want`, write text
  under the `req_seq` seqlock, and drain the ring from the audio thread, skipping
  samples below `discard_until` once `speak_ack` reaches your `speak_count`.
  Speak only while `state.enabled` is set. The sidecar exits when its parent
  does; stop it (SIGTERM) on a clean quit too, since the shim starts its own
  when Move comes back. A layout change bumps `TTS_SHM_VERSION`, and the
  sidecar then refuses the segment and exits, so an old tool goes silent
  rather than corrupt.

Either file may already exist from the stack, owned by whoever ran it. Create
with mode 0666 (`fchmod` after `shm_open`), so a later run under the other uid
can open it.

movy's standalone host (`host/display.c` and `host/inject_ring.c` in
[schwung-movy](https://github.com/DimaDake/schwung-movy)) is a working example
of both.
Melodee (`src/move/speech.cpp` in
[melodee-move](https://github.com/keremimo/melodee-move)) and RemoteFM1 are
working examples of speech.

### `forks_processes`

Set `capabilities.forks_processes: true` when your module's DSP runs in
child **processes** it forks (`fork()`), not threads. It is metadata
only — nothing about how your module runs changes because of this flag.

It exists for the CPU page (`/system/cpu` in schwung-manager, see
`docs/DIAGNOSTICS.md`), which cannot work out ownership from the forked
processes' names: a fork inherits its parent's `comm`, so your children
report as `MoveOriginal` — or worse, as `Audio Main/SPI`, the same name
six of Move's own realtime threads use. The flag tells the page these
processes are yours to attribute.

**Omitting it does not hide your module's cost.** The forked processes
still show up on the page with their real CPU time, just as
"Unattributed" instead of under your module's name.

### Tool Config

Tool modules (`"component_type": "tool"`) appear in the Tools menu and support additional options via `tool_config`:

```json
{
    "tool_config": {
        "interactive": true,
        "skip_file_browser": true
    }
}
```

| Field | Description |
|-------|-------------|
| `interactive` | Tool takes over the UI (like an overtake module) rather than running headlessly |
| `skip_file_browser` | Tool does not use the file browser on launch (goes straight to its own UI) |
| `input_extensions` | Array of file extensions the tool accepts (e.g., `[".wav"]`) |
| `allow_new_file` | Show a "+ New File" action in the file browser |
| `command` | Shell command to run for non-interactive tools |
| `overtake` | `true` to use overtake display mode (full LED clear, ~500ms init delay, Shift+Vol+Jog-Click exit). Default is `false`. |
| `stems` | Array of stem names a separation tool produces, used for the progress readout |
| `processing_ratio` | Wall time as a fraction of the input's duration, used only for the "about N remaining" estimate. `0.5` means a 4-minute file takes about 2 minutes. Default `0.5`. |

Interactive tools use `host_exit_module()` to return to the tools menu when the user presses Back.

**`processing_ratio` is a measurement, not an aspiration, and it should err
LONG.** An estimate that runs out while the tool is still working reads as a
hang; one that finishes early reads as a pleasant surprise.

A tool that ships several engines of different speeds puts a `processing_ratio`
on each entry of `tool_config.engines[]` instead; the per-engine value wins over
the module-level one.

The module-level field went unread for the life of the field — `getToolProcessingRatio()`
consulted only the per-engine value and otherwise returned a hardcoded `0.5`.
It stayed invisible because the single module declaring it declared `0.5`, the
same number as the default, so a working declaration and an ignored one were
indistinguishable. It surfaced only when that module corrected itself to a
measured figure and the on-screen estimate did not move.
`tests/host/test_tool_processing_ratio.sh` now runs both copies of the function
— `shadow_ui.js` drives the confirm screen, `shadow_ui_tools.mjs` the processing
screen — against the same cases and fails if they disagree.

### Defaults

Use `defaults` to pass initial parameters to DSP plugins at load time:

```json
{
    "defaults": {
        "preset": 0,
        "output_level": 50
    }
}
```

## Declaring a bus your module ships with

`capabilities.default_buses` hands your own effects over as a BUS — a container
of ordinary inserts — rather than baking them in:

```json
"capabilities": {
  "default_buses": [{
    "name": "Drum Bus",
    "voices": "*",
    "fx": [
      { "module": "dr32-fx", "params": { "effect": "Crunch" } },
      { "module": "clap", "params": { "plugin_id": "Pop3" }, "preset": "Glue" }
    ]
  }]
}
```

Shipping a multi-stage effect as ONE insert loses the only thing anyone wants
from it: swapping just the compressor, or putting a drive between two stages. As
a bus, every stage is a normal chain position — reorderable, bypassable with
`Mute`+`Jog Click`, an LFO target, swappable, removable.

**A bus, not the slot chain, and the difference is real.** A bus catches the
VOICES; the slot chain catches your whole output including anything you sum
internally. A bus also keeps your glue out of the eight slot positions the user
wants for their own effects.

**A bus returns BEFORE `fx1`**, so the user's slot effects see the glued result
— and sends are tapped post-insert, so a bus feeding Send A sends the glued
signal rather than the raw voices.

`voices: "*"` routes every voice you publish in `split_voices`. A list routes
those; an id you do not publish is dropped rather than written, since each
`bus<N>:voices` write is a whole-list replace and the host would otherwise keep
it as an orphan.

Same rules as `default_fx`: it fires on an interactive pick only, and only into
a slot with **no buses**. A slot that has buses has been arranged by somebody,
and adding to it silently re-routes their voices.

**Shipping several effects from one binary is the normal case.** Airwindows does
it — one `.so`, 500+ effects, chosen by `plugin_id`. `plugin_api_v2` is
multi-instance, so declaring the same module four times with a different
`effect` each is four ordinary instances of one file.

## Declaring the effects that belong behind your module

`capabilities.default_fx` names audio FX the slot chain should hold when the
user picks this module:

```json
"capabilities": {
  "default_fx": [
    { "module": "clap",
      "params":  { "plugin_id": "Galactic" },
      "preset":  "Big Room" }
  ]
}
```

`params` are written first, then `preset` — and that order is load-bearing. A
preset is a whole state, so anything written after it is overwritten by it, and
for a host like Airwindows `plugin_id` has to land first or the preset names
nothing.

**`preset` names one of the effect's own FACTORY presets**, written as
`preset_name` — the contract its preset browser already uses. Not a user preset:
those are dialled in after the fact and their names are unknowable when you are
authoring a module.

By name and not by index, because a module's preset list is its own and reorders
between versions — an index would quietly start naming a different sound.

Both fields are optional. `params` alone is a complete declaration, and so is
`preset` alone.

For a module whose sound genuinely includes a stage the chain can host — a drum
kit voiced through a bus compressor, say. The alternative has been to build that
effect INTO the module, which is a second and worse copy of what the slot chain
already provides: reachable only from inside your UI, persisted by you, and
invisible to the host's bypass, LFOs and presets.

**Declare `requires_modules` in your catalog entry for anything you name here.**
A `default_fx` naming a module the user does not have seeds nothing and says
nothing; the catalog field is what installs it.

Three rules, and they are the whole contract:

- **It fires when the user PICKS your module, and at no other time.** Not on
  boot, not on a set change, not on a patch load. Those reconstruct a chain the
  user has already shaped, so seeding there would put back an effect they
  deleted, on every boot, with no way to refuse it permanently.
- **It fires only into an EMPTY FX section.** A slot that already carries
  effects has been shaped by somebody, and appending to it silently rewrites
  their signal path.
- **What lands is an ORDINARY INSERT.** Editable, removable, saved by the same
  autosave as anything else. Nothing marks it as yours, because a position that
  could not be removed would be a worse version of the in-module effect this
  exists to replace.

A default is an opening position, not a policy. If your module cannot work
without the effect, it belongs inside your module.

## Per-Module Settings

A module that wants user-configurable settings exposed in the
Schwung Manager web UI ships a `settings-schema.json` next to its
`module.json`. schwung-manager auto-discovers it and renders a
Settings section inline on the module's detail page
(`http://move.local:7700/modules/<id>`). Saved values land in
`<module_dir>/config.json`; password-typed fields land in
`<module_dir>/secrets/<key>.txt`. The module reads its own values
at runtime via `host_read_file`.

Available since host **0.9.8** — set `min_host_version` accordingly
in your `module.json` and catalog entry if your module depends on
this system.

### Schema fragment

```json
{
    "id": "your-module",
    "label": "Your Module",
    "items": [
        { "key": "enabled", "label": "Enabled", "type": "bool", "default": true },
        { "key": "mode", "label": "Mode", "type": "enum",
          "options": ["Off", "Low", "High"], "values": ["off", "low", "high"], "default": "off" },
        { "key": "ratio", "label": "Ratio", "type": "float", "min": 0, "max": 1, "step": 0.01, "default": 0.5 },
        { "key": "label", "label": "Label", "type": "string", "default": "" },
        { "key": "system_prompt", "label": "System Prompt", "type": "textarea",
          "rows": 12, "default_source": "default_system_prompt.txt" },
        { "key": "api_key", "label": "API Key", "type": "password",
          "help": "Get a free key at", "help_url": "https://example.com/" }
    ]
}
```

**Required:** the schema's `id` MUST equal the parent directory
name (matches the module's catalog id). Mismatched fragments are
silently dropped at discovery time — this prevents a tampered
schema from impersonating a neighbor module.

**Two layouts are accepted.** The flat shorthand above (single
implicit section), or explicit sections:

```json
{
    "id": "your-module",
    "sections": [
        { "id": "general",  "label": "General",  "items": [...] },
        { "id": "advanced", "label": "Advanced", "items": [...] }
    ]
}
```

### Field types

| Type | Storage | Notes |
|------|---------|-------|
| `bool` | `config.json` | Renders as a toggle. |
| `enum` | `config.json` | Pair `options[]` (display labels) with `values[]` (saved values). |
| `int` | `config.json` | Supports `min`, `max`, `step`. |
| `float` | `config.json` | Supports `min`, `max`, `step`. |
| `string` | `config.json` | Single-line text input. |
| `textarea` | `config.json` | Multi-line. Set `rows` for height. Use `default_source` to load a default from a file shipped with the module. |
| `password` | `<module>/secrets/<key>.txt` (0600) | Never round-tripped through the web UI. Field shows `••••••••` when set, with an `(×)` button to clear. Optional `help` + `help_url` render under the input. |

Common item fields: `key` (snake_case, required), `label`
(required), `type` (required), `default` (any JSON value matching
the type), `default_source` (textarea only, path relative to the
module dir, must stay inside it).

### Reading values at runtime

The module owns its own defaults — schwung-manager only writes
saved values, never schema defaults. Read your config from
`<module_dir>/config.json`:

```javascript
const MODULE_DIR = "/data/UserData/schwung/modules/tools/your-module";

const cfg = JSON.parse(host_read_file(MODULE_DIR + "/config.json") || "{}");
const enabled = cfg.enabled === undefined ? true : !!cfg.enabled;  // schema default: true
const mode    = cfg.mode || "off";
const ratio   = cfg.ratio === undefined ? 0.5 : cfg.ratio;

const apiKey = (host_read_file(MODULE_DIR + "/secrets/api_key.txt") || "").trim();
```

For a more robust pattern that reads `default` and `default_source`
straight out of the schema and merges them under saved values, see
`src/modules/tools/config-test/ui.js`.

To pick up changes the user makes in the web UI without a reload,
re-read `config.json` periodically from `tick()` (e.g. once a
second).

### Upgrade and uninstall behavior

- `settings-schema.json` is **overwritten** by the new tarball on
  every install/upgrade — it ships with the module and reflects
  the version's feature set.
- `config.json` is **preserved** across upgrades. The user's saved
  values survive.
- `secrets/*.txt` are **preserved** across upgrades. API keys
  survive.
- `default_source` files (e.g. `default_system_prompt.txt`) are
  **overwritten** — they're part of the shipped module.

Uninstall removes the entire module directory atomically — schema,
config, and secrets all go away together.

**Do not ship `config.json` or `secrets/` in your release tarball.**
schwung-manager defends against this by snapshotting and restoring
both before/after extraction, but the cleanest module tarball
contains neither.

### File ownership

schwung-manager runs as root on the device but the module's
`ui.js` runs as `ableton`. schwung-manager `Lchown`s every file
it writes inside a module directory (`config.json`, `secrets/`,
each secret file) to `ableton:users` so the module can read its
own values.

### Build script

If you have files referenced by `default_source`, make sure your
build/packaging includes them. The main repo's `scripts/build.sh`
copies `*.{js,mjs,json,sh,py,txt}` from `src/modules/`; module
repos typically mirror that pattern.

## Loading modules from the Remote UI

The Remote UI page draws the slot's chain as a row of boxes above the knobs
(MIDI FX › Synth › FX 1 › FX 2 …), the same shape as the device's chain view:
**every position the chain reports, plus one empty `+` after each section**
while it has room, as the device draws its own `+`. Tap a box to pick a module
for that position, or remove it; picking on a `+` writes the next position
(`fx3:module` after two FX), which the chain appends. A slot holds up to eight
audio FX and eight MIDI FX (`MAX_AUDIO_FX` / `MAX_MIDI_FX`). The Master FX tab
shows its positions up to the last one filled plus a `+`, up to all eight
(`MASTER_FX_SLOTS`), and the Tool tab launches a tool. The list comes from
`GET /api/slot-modules`, which reads `module.json` from disk (not from the
catalog), so a custom install shows up too.

- A slot position is written as `<comp>:module` (`"none"` clears it), and a
  Master FX position as `master_fx:fxN:module` with the DSP **path** (`""`
  clears it).
- **What a slot holds is ASKED, not probed.** The manager reads the chain's
  `synth_module`, `midi_fx_count` and `fx_count`, then only the positions those
  counts name — an empty slot is three reads — and the master bus is ONE read,
  `master_fx:modules`. `slot_info` carries `fx` / `midi_fx` lists and the caps
  (`fx_cap`, `midi_fx_cap`); `master_fx_info` carries the positional `fx` list
  and `cap`. The old `fx1`/`fx2`/`midi_fx1` and `fx1`…`fx4` fields are still
  sent. The Go caps live once in `schwung-manager/remote_ui_chain.go` and a Go
  test parses the C headers so they cannot drift.
- **A read that did not complete is not an empty position.** A section the
  manager could not read is named in `slot_info.unknown` (`"synth"`,
  `"midi_fx"`, `"fx"`) and a master listing that failed sends
  `master_fx_info.unknown: true`; the page keeps what it had for those rather
  than resetting the component and losing its cached controls.
- **Module writes take the shadow_param mailbox, never the web-set ring.**
  The ring forwards to a module that is already loaded and cannot load
  one, so a pick sent that way was accepted and did nothing.
- **The manager waits for the load to END, and says when it failed.** A slot
  load's answer is held by the shim until its loader has finished, so once the
  write is answered a position that does not read back the module failed (a
  failed FX leaves its position empty); the synth's `load_error` is checked
  too. A Master FX write is only ACCEPTED, so the manager follows
  `master_fx:fxN:is_loading` until it clears and `load_error` to tell a failure
  from a load still arriving. Either way the cap is 20 s, the wait stops if the
  requesting browser disconnects, and a load that did not land is reported to
  that browser as an error the page shows under the chain row.
- A **line-in** sound generator is listed but cannot be picked from a
  browser. The device runs the speaker-feedback gate before loading one, and
  a remote write would skip it.
- The Tool tab uses `POST /api/open-in-tool`, like the file browser's
  "Open in tool". It needs the `X-CSRF-Token` header. Overtake modules and
  tools that start straight away (`tool_config.interactive` +
  `skip_file_browser`, not standalone) are launchable. Tools that open a
  file browser, a set picker or a standalone binary first are shown as
  "open on device".

## Remote UI Custom HTML (web_ui.html)

A module that wants a fully custom browser-based UI ships a
`web_ui.html` next to its `module.json`. schwung-manager
auto-discovers it and loads it in a sandboxed iframe on the Remote
UI page (`http://move.local:7700/remote-ui`) whenever that module
is loaded in a shadow slot. The iframe replaces the auto-generated
knob/slider UI for that component.

**Any chain component can supply one** — the synth, an audio FX
(`fx1` … `fx8`), or a MIDI FX (`midi_fx1` … `midi_fx8`). Where it appears
differs:

- A **synth** panel takes over the slot view, with the other
  components' sections rendered below it.
- An **audio/MIDI FX** panel renders inside that component's own
  collapsible section, with its own pop-out button, so a slot can
  show a custom synth panel and a custom FX panel at once.

The slot's **Interface: Default** toggle still shows the
auto-generated controls for every component, so a module's own
parameters stay reachable whatever its panel does.

A **Master FX** position works the same way as an audio FX: the panel
renders inside that position's own section, with its own pop-out, and
the Master FX tab has its own Interface toggle. The component there is
`master_fx:fx1` … `master_fx:fx8`, so a panel that builds its keys from
`schwungRemote.component` needs no change to work on the master bus —
one that hardcodes `fx1:` will address a chain slot instead.

**Know which component you are driving.** The manager appends
`?component=<comp>` to the iframe URL and exposes it as
`schwungRemote.component`. Use it to build your parameter keys —
an FX panel must write `fx1:mix`, not `synth:mix`:

```js
var comp = schwungRemote.component || "synth";   // "synth", "fx1", …
schwungRemote.setParam(comp + ":mix", "0.5");
```

`getHierarchy()` and `getChainParams()` already return the metadata
for *your* component, so they need no prefix. A page that ignores
the flag defaults to `synth` and behaves exactly as before.

**The module's page in the manager links the web UI once per place
the module is loaded** — "Open web UI: Track 2 Synth", "Master FX 3",
"Tool" — each carrying the same query the Remote UI's pop-out button
builds. There is no bare link: opened with no query, the page falls
back to slot 0 as `synth` and drives whatever is loaded on Track 1.
Not loaded anywhere means no button. The one exception is an
overtake/tool module with no DSP, which has no place to find and is
linked on the tool channel.

### File layout

```
modules/<category>/<your-module>/
  module.json
  web_ui.html         # entry point loaded into the iframe
  assets/             # optional: any sibling files (js, css, png, …)
    app.js
    style.css
```

Anything under the module directory is served at
`/api/remote-ui/module-assets/<module-id>/<path>` (see
`handleModuleWebUIAsset` in `schwung-manager/main.go`). Relative
URLs in `web_ui.html` (e.g. `<link href="assets/style.css">`)
resolve against that prefix, so a single module folder is
self-contained.

The asset endpoint rejects `..`, absolute paths, and any
`module.json`/`config.json`/`secrets/` request — those stay
private to the device.

### schwungRemote JavaScript API

schwung-manager exposes a small postMessage bridge to the iframe.
Include the bundled helper to get a Promise-based wrapper:

```html
<script src="/static/schwung-remote-api.js"></script>
<script>
  // Subscribe to parameter changes (hardware knobs, other clients).
  schwungRemote.onParamChange(function (params) {
    // params is { "synth:cutoff": "0.42", ... }
  });

  // Read a single value (resolves with the current cached string).
  schwungRemote.getParam("synth:cutoff").then(function (val) { ... });

  // Write a value. Fire-and-forget; goes straight to the device.
  schwungRemote.setParam("synth:cutoff", "0.75");

  // Read structural metadata once on load.
  schwungRemote.getHierarchy().then(function (hier) { ... });   // ui_hierarchy
  schwungRemote.getChainParams().then(function (params) { ... }); // chain_params array
</script>
```

| Method | Direction | Notes |
|--------|-----------|-------|
| `onParamChange(cb)` | device → iframe | Subscribes the iframe to all `param_update` messages for the active slot. Includes hardware knob changes and updates from other browser clients. |
| `getParam(key)` | local cache | Returns the **last value the iframe has seen** for `key`, not a fresh device read. If you need a value before any update has arrived, call `onParamChange` first and seed from the initial burst. |
| `setParam(key, value)` | iframe → device | Goes through the WebSocket `set_param` path. Value is coerced to a string. |
| `getHierarchy()` | local cache | Returns the parsed `ui_hierarchy` object for **your** component (or `null` if the module didn't expose one). |
| `getChainParams()` | local cache | Returns the parsed `chain_params` array for **your** component (or `null`). |
| `component` | property | The chain component this page drives — `"synth"`, `"fx1"` … `"fx8"`, `"midi_fx1"` … `"midi_fx8"`, or `"master_fx:fxN"`. Use it to build parameter keys. |

**Param keys are component-prefixed.** Use `"synth:cutoff"`, not
`"cutoff"` — and build the prefix from `schwungRemote.component`
rather than hardcoding `synth`, or your page will only work in a
synth slot. Slot-level keys like `slot:volume` and `knob_1_value`
also flow through `onParamChange` if you want to mirror the
slot/knob state.

### Iframe sandbox

The iframe is created with `sandbox="allow-scripts allow-same-origin"`.
That means:
- `<script>` runs and `fetch`/`XHR` to same-origin URLs works.
- No top-level navigation, popups, form submission, or pointer
  lock — design the UI to stay in-frame.
- No access to the parent window beyond `window.parent.postMessage`,
  which is exactly what `schwungRemote` uses.

### Minimal example

```html
<!doctype html>
<html><head><meta charset="utf-8"><title>My Module</title>
<style>
  body { font-family: system-ui; margin: 1em; }
  input[type=range] { width: 100%; }
</style>
</head><body>
  <label>Cutoff <input id="cutoff" type="range" min="0" max="1" step="0.01"></label>

  <script src="/static/schwung-remote-api.js"></script>
  <script>
    // Works in a synth slot or an FX slot: the host says which.
    const comp = schwungRemote.component || "synth";
    const key = comp + ":cutoff";

    const cutoff = document.getElementById("cutoff");
    cutoff.addEventListener("input", () => {
      schwungRemote.setParam(key, cutoff.value);
    });
    schwungRemote.onParamChange((params) => {
      if (params[key] !== undefined) {
        cutoff.value = params[key];
      }
    });
  </script>
</body></html>
```

### Notes

- The custom UI **adds to**, not replaces, the hardware UI on the
  Move display. Modules still need a working `ui.js` (or a chain
  shim) — the iframe only affects the browser view.
- `web_ui.html` is reloaded whenever the slot's synth module
  changes. Persist any iframe-side UI state via `setParam` or
  your own storage; don't rely on the iframe surviving slot swaps.
- Available since schwung-manager landed the Remote UI custom
  HTML support (see `docs/plans/2026-04-08-remote-ui-plan.md`
  Task 5). Bump `min_host_version` in your catalog entry if your
  module depends on it.
- **A panel that never appears was FOLDED, not missing.** A section's fold
  state is DERIVED from what the component is (a component that ships a panel
  opens; the lead position opens; the rest fold) and records only what the
  user clicked — the right default depends on the `custom_ui` message, which
  arrives after the slot state is built. Both render paths draw components in
  one order, signal flow: every MIDI FX, the synth, every audio FX
  (`midi_fx1, midi_fx2, …, synth, fx1, fx2, …`).
- **`viz.extra_keys` reach the browser.** A widget may name a value that owns
  no cell of its own (see `docs/PARAM_PAGES.md`), and a panel driven by one is
  blind without it. Every path that completes an initial value send fetches
  the extras — the `state` fast path returns early, so fixing only the
  streaming path is invisible — and sends them FIRST: they are what the panel
  draws with; the ordinary controls can populate a beat later. It reads every
  spelling the device reads (`viz.extra_keys`, `viz.extraKeys`, and an
  `as_page` canvas param's own `extra_keys` / `extraKeys`) under the device's
  cap of four per declaration, plus a ceiling of 16 per component because the
  browser reads every page's extras at once. Slot components only — a Master
  FX panel does not receive extras.
- **A declaration read that did not ANSWER is not "declares nothing".** The
  key list is cached per component, but a timed-out read or the `""` a module
  serves while still loading is believed for 5 s, not until the next module
  swap — otherwise the first read after a load latched the pump off.
- **An extra key is DERIVED, so no write ever names it.** The notify ring
  carries the key that was written; a viz extra is computed from whatever
  edit landed. A change to any of a component's params therefore refreshes
  its extras (throttled to 150 ms, cached key list, no read at all when no
  browser is subscribed), and a 500 ms heartbeat carries what no write
  announces — the transport, or a worker thread finishing. Only values that
  moved are sent. One push per component at a time: two overlapping reads
  answer in channel order, and the browser then gets an older value after a
  newer one, which presents as a playhead jumping backwards.

### Remote UI for overtake tools (the Tool tab)

Overtake tools (dsp.so loaded by the shim as `overtake_dsp`, not a chain slot)
get their own browser view: schwung-manager serves the tool's `web_ui.html`
under the **Tool tab**, addressed via the `overtake_dsp:<key>` param prefix.

- **Opt in** by answering `get_param("module_id")` with your module id. The
  manager probes it to discover the active tool, announces arrival/departure
  to open Tool tabs, and serves `web_ui.html` from your module folder.
- **Reads**: the manager seeds and refreshes the browser from
  `get_param("state")` — return a **flat JSON object of delimited string
  values** (nested arrays/objects are dropped by the param explosion).
- **Writes**: browser `setParam` calls with values under 256 bytes arrive as
  ordinary `set_param` dispatched from the shim's **web-set ring drain**
  (lossless, ~one SPI frame, immune to param-mailbox contention); larger
  values take the shadow_param mailbox (serialized round-trip, up to 64 KB).
  **No per-buffer coalescing** on either path (unlike the on-device JS
  channel). Ordering across the two paths is not guaranteed — keep any
  op-sequencing within one size class.
- **Off-audio-thread snapshots (optional)**: answer
  `get_param("remote_snapshot_rt_safe")` with `"1"` and the host serializes
  your `"state"` snapshot on a low-priority worker thread into a cached,
  rev-stamped double buffer; the audio thread then serves browser pulls with
  a single memcpy instead of running your serializer in the SPI frame budget.
  **Contract:** every byte of instance memory reachable by your `"state"` /
  `"rui_poll"` get_param must stay valid for the LIFETIME of the instance —
  never freed or realloc'd by `render_block` OR `set_param` (frees only in
  `destroy_instance`; use grow-only / clear-and-keep pools). Torn or
  one-rev-stale snapshots are acceptable (the manager re-pulls until the
  snapshot's own rev matches the digest); a use-after-free is not. Include
  your current rev in the `"state"` JSON so the manager can tell what it
  received. Note: a BULK_GET (request_type 3) of `"state"` bypasses this
  cache and runs your serializer on the audio thread — don't put `"state"`
  in bulk reads if you opt in.
- **Live sync (optional but recommended)**: expose a monotonic edit counter
  and a cheap digest, and the host pushes changes to the browser on-change:
  - `get_param("rui_poll")` → `rev:on:tick:bpm[:devms]` — `rev` bumps on every
    snapshot-visible edit; `on/tick/bpm` describe transport; `devms` (playing
    only — the stopped digest must stay byte-stable) is a free-running
    device-clock ms that lets the browser time-base its playhead independent
    of delivery latency. The shim probes this in-process every few frames and
    pushes changes through the notify ring; without it the manager falls back
    to polling.
  - Key-naming convention: keys suffixed `_ruisel` / `_cc_focus` and the key
    `transport` are treated as selection/transport (the manager echoes
    snapshots to their sender immediately instead of applying the editing
    quiet-window).

## Drop-In Modules

Modules are discovered at runtime from `/data/UserData/schwung/modules`.
To add a new module, copy a folder with `module.json` (plus `ui.js` and `dsp.so`
if needed) and either restart Schwung or call `host_rescan_modules()` in
your UI. No host recompile is required for new modules or UI updates.

## JavaScript UI (ui.js)

Module UIs are loaded as ES modules, so you can import shared utilities:

```javascript
import {
    MoveMainKnob, MoveShift, MoveMenu,
    MovePad1, MovePad32,
    MidiNoteOn, MidiCC
} from '../../shared/constants.mjs';

/* Module state */
let counter = 0;

/* Called once when module loads */
globalThis.init = function() {
    console.log("Module starting...");
    clear_screen();
    print(2, 2, "Hello Move!", 2);
}

/* Called every frame (~60fps) */
globalThis.tick = function() {
    // Update display here
}

/* Handle MIDI from external USB devices */
globalThis.onMidiMessageExternal = function(data) {
    // data = [status, data1, data2]
}

/* Handle MIDI from Move hardware */
globalThis.onMidiMessageInternal = function(data) {
    const isNoteOn = data[0] === 0x90;
    const note = data[1];
    const velocity = data[2];

    // Ignore capacitive touch from knobs
    if (note < 10) return;

    // Handle pad press
    if (isNoteOn && note >= 68 && note <= 99) {
        console.log("Pad pressed: " + note);
    }
}
```

### Signal Chain UI Shims

Modules can expose a full-screen UI when used as a Signal Chain MIDI source by
adding `ui_chain.js` (or setting `"ui_chain"` in `module.json` to a different
filename). The file should set `globalThis.chain_ui`:

```javascript
globalThis.chain_ui = {
    init,
    tick,
    onMidiMessageInternal,
    onMidiMessageExternal
};
```

Do not override `globalThis.init` or `globalThis.tick` in `ui_chain.js`.

UI-only loads restore parent callbacks; omitted child callbacks do not inherit
host handlers. Shadow component editors leave external MIDI with the host;
active tools receive it until hidden, exited or suspended.

**Your knobs on an external surface (`ui_pages`).** A module that draws its
own screen often refuses `ui_hierarchy` on purpose, because serving one stops
the host from loading `ui_chain.js`. External control surfaces (the E16,
EC4 and LCXL3) have no other way to find its parameters. So such a module can serve the
same document under `ui_pages`: when a surface's `ui_hierarchy` read fails, it
reads `ui_pages` instead and lays out those knobs. A module serving neither shows
"No controls" on the surface. Teng is the reference.
Make sure to ship `ui_chain.js` in your build/install step if you use it.
The host itself ignores `ui_chain`; it is consumed by the Signal Chain UI when
loading a MIDI source module.

Example `ui_chain.js` wrapper:

```javascript
import {
    init,
    tick,
    onMidiMessageInternal,
    onMidiMessageExternal
} from './ui_core.mjs';

globalThis.chain_ui = {
    init,
    tick,
    onMidiMessageInternal,
    onMidiMessageExternal
};
```

#### If your `ui_chain.js` draws the knob grid (`param_pages`)

A module may bind Schwung's own page engine instead of drawing its own screens
— import `page_controller.mjs` from `/data/UserData/schwung/shared/param_pages/`
and you get the whole knob grid, the widgets, the viz graphics, the section
picker and the gestures for free.

**Then two calls are yours, not one:**

```javascript
clear_screen();                                   /* the frame is YOURS */
controller.render(ctx, { title: title() });
controller.renderOverlays(ctx, { clearScreen: clear_screen });
```

The library never clears the screen — that is what lets `render()` place a page
inside a rect you own — so anything full-screen is handed back to you.
Today that is the enum peek: turn a multi-option enum and its option list
should rise over the grid for ~700 ms. Skip `renderOverlays` and the controller
still tracks the peek and still swallows the Back that dismisses it; it is
simply never painted, with no error anywhere. Two shipped modules had exactly
that bug.

#### Back-button handling (`handleBack`)

A chain module's `ui_chain.js` may export `handleBack()`. When the shadow UI is in
COMPONENT_EDIT with your module's chain UI loaded, a Back press calls your
`handleBack()` first:

- return a **truthy** value to **consume** Back (you handled internal navigation
  — e.g. popped your own sub-view);
- return **falsy** / omit the method to let the host handle Back (unload the module
  UI and return to the chain editor).

Only consume Back while you actually have somewhere to go back *to*. If `handleBack()`
always returns truthy the user can never leave your module via Back — it is the only
host-processed exit in this screen, so the sole remaining way out is to exit shadow mode.

#### Claiming buttons (`capabilities.claims_ccs`, `claims_edit_ccs`)

Move's buttons reach Move firmware by default and are **not** forwarded to
modules. A module that wants some of them for its own gestures opts in:

```json
{
  "capabilities": {
    "claims_edit_ccs": true,
    "claims_ccs": [85, 58]
  }
}
```

`claims_edit_ccs: true` is shorthand for Undo (CC 56), Copy (CC 60) and
Delete (CC 119) — the drum-rack trio. `claims_ccs` lists any others by CC
number; the two combine.

While that module's UI is on screen, a claimed button is delivered to the
module (a `type: "canvas"` UI receives it in `onMidi`; a module that draws its
own screen from `ui_chain.js` receives it in `onMidiMessageInternal`; on the
knob grid Undo, Copy and Delete drive the instance copy/clear gesture under
*Child Selectors*) **and withheld from Move firmware**, so a press cannot
double-fire into Move's own action — hold Copy and tap a pad without also
copying the Move clip behind the screen. The claim applies on the knob grid,
the hierarchy editor, a module's own `ui_chain.js` screen, and a canvas UI
(fullscreen or co-run overlay). The component screen claims nothing when it
falls back to the plain preset browser, because nothing there would receive
the button.
Leave any of those and the buttons return to Move immediately; the shim also
drops every claim on its own when the shadow display closes, so a shadow UI
that exits without reconciling cannot strand one.

> **Opt-in is the whole point.** #154 withheld Undo/Copy/Delete unconditionally
> whenever the shadow display was up, and #175 reverted it: it stole Move's
> native Undo during ordinary chain use, so you could not undo a note edit
> while any Schwung module was on screen. Modules that declare no claim are
> unaffected, and Move keeps its own buttons everywhere else.

**What cannot be claimed.** The controls the host itself owns are refused by
the shim whatever a module lists, and the shadow UI logs the refusal: Shift,
Menu and Back (how you leave a screen), the jog wheel and click, the eight
knobs and the master knob, the four track buttons, Mute (Move-native Mute+Pad
depends on it reaching firmware), and the two jack-detect CCs. Everything
else is the module's to claim, transport included: a module that claims Play
(CC 85) takes Move's transport button away while its UI is up, which is what
a claim means.

**Shift is the host's.** A press with Shift held is never claimed:
Shift+Copy / Shift+Delete stay the host's snapshot and recall over a claiming
module, and a module gets the bare buttons only.

Press/release pairing is latched per button: whoever receives the press also
receives the release, even if the claim changes mid-hold. Neither Move nor the
module can be left believing a button is still held.

#### Claiming the pads and steps (`capabilities.claims_surface`)

A module that draws its own screen (`ui_chain.js`) and paints the pads or step
buttons can take them from Move for as long as that screen is up, the same way
the Scenes screen does:

```json
{
  "capabilities": {
    "claims_surface": ["pads"]
  }
}
```

While the module's screen owns the surface:

- **Move's LED writes for it are stripped,** so Move cannot repaint the pads
  (a playing clip, a preset change) over the module's colours.
- **`"pads"` also blocks pad presses from Move** (`host_pad_block`), so the
  module does not need to restate that itself.
- **`"steps"` also consumes every step press:** no tap is replayed to Move, so
  Move's step sequencer cannot be edited while the screen is up. Only claim the
  steps if the module uses them.

On **every** exit — Back, a Track tap, Shift+Vol, a jump to Global Settings,
co-run, a set change — the claim is released and Move's last colours are put
back. A module without this capability that paints the pads keeps today's
behaviour: its colours stay until Move happens to redraw those pads.

The claim is re-derived every frame in `reconcilePadBlock()`, never tracked at
the exits, for the reason recorded there: the exits cannot be enumerated.

**Repainting: `onSurfaceClaimed(bits)`.** Optional, in `globalThis.chain_ui`.
Called each time the module gains a surface it did not hold — on first entry
and whenever its screen comes back — with `bits` = `1` pads, `2` steps. Move's
colours were put back while the module did not own the surface, so this is the
module's cue to repaint its pads.

Unknown surface names are ignored with a line in `debug.log`.

### Menu Layout Helpers

For list-based screens (title/list/footer), use the shared menu layout helpers:

```javascript
import {
    drawMenuHeader,
    drawMenuList,
    drawMenuFooter,
    menuLayoutDefaults
} from '../../shared/menu_layout.mjs';

const items = [
    { label: "Velocity", value: "Hard" },
    { label: "Aftertouch", value: "On" }
];

drawMenuHeader("Settings");
drawMenuList({
    items,
    selectedIndex,
    listArea: {
        topY: menuLayoutDefaults.listTopY,
        bottomY: menuLayoutDefaults.listBottomWithFooter
    },
    valueAlignRight: true,
    getLabel: (item) => `${item.label}:`,
    getValue: (item) => item.value
});
drawMenuFooter("Back:back  </>:change");
```

`drawMenuList` will derive row count from the list area and scroll automatically. When `valueAlignRight` is enabled, labels are truncated with `...` if they would overlap the value.

## Menu System

For modules that need hierarchical settings menus, the shared menu system provides a complete solution for navigation, input handling, and rendering.

### Menu Item Types

Import factory functions from `menu_items.mjs`:

```javascript
import {
    MenuItemType,
    createSubmenu,
    createValue,
    createEnum,
    createToggle,
    createAction,
    createBack,
    formatItemValue,
    isEditable
} from '../../shared/menu_items.mjs';
```

| Type | Factory | Description |
|------|---------|-------------|
| `SUBMENU` | `createSubmenu(label, getMenu)` | Navigate to child menu |
| `VALUE` | `createValue(label, {get, set, min, max, step, fineStep, format})` | Numeric value with range |
| `ENUM` | `createEnum(label, {get, set, options, format})` | Cycle through string options |
| `TOGGLE` | `createToggle(label, {get, set, onLabel, offLabel})` | Boolean on/off |
| `ACTION` | `createAction(label, onAction)` | Execute callback on click |
| `BACK` | `createBack(label)` | Return to parent menu |

Example menu definition:

```javascript
function getSettingsMenu() {
    return [
        createEnum('Velocity', {
            get: () => host_get_setting('velocity_curve'),
            set: (v) => { host_set_setting('velocity_curve', v); host_save_settings(); },
            options: ['linear', 'soft', 'hard', 'full']
        }),
        createValue('AT Deadzone', {
            get: () => host_get_setting('aftertouch_deadzone'),
            set: (v) => { host_set_setting('aftertouch_deadzone', v); host_save_settings(); },
            min: 0, max: 50, step: 5, fineStep: 1
        }),
        createToggle('Aftertouch', {
            get: () => host_get_setting('aftertouch_enabled') === 1,
            set: (v) => { host_set_setting('aftertouch_enabled', v ? 1 : 0); host_save_settings(); }
        }),
        createSubmenu('Advanced', () => getAdvancedMenu()),
        createBack()
    ];
}
```

### Menu Navigation

The `menu_nav.mjs` module handles all input for menu navigation:

```javascript
import { createMenuState, handleMenuInput } from '../../shared/menu_nav.mjs';
import { createMenuStack } from '../../shared/menu_stack.mjs';

const menuState = createMenuState();
const menuStack = createMenuStack();

// Initialize with root menu
menuStack.push({ title: 'Settings', items: getSettingsMenu() });

// In onMidiMessageInternal:
function onMidiMessageInternal(data) {
    if ((data[0] & 0xF0) === 0xB0) {  // CC message
        const cc = data[1];
        const value = data[2];
        const current = menuStack.current();

        const result = handleMenuInput({
            cc, value,
            items: current.items,
            state: menuState,
            stack: menuStack,
            shiftHeld: isShiftHeld,
            onBack: () => host_return_to_menu()
        });

        if (result.needsRedraw) {
            redraw();
        }
    }
}
```

**Navigation behavior:**
- **Jog wheel**: Scroll list (navigation) or adjust value (editing)
- **Jog click**: Enter submenu, start/confirm edit, execute action
- **Up/Down arrows**: Scroll list
- **Left/Right arrows**: Quick-adjust values without entering edit mode
- **Back button**: Cancel edit or go back in menu stack

### Encoder Acceleration

When editing numeric values with the jog wheel, acceleration provides smooth control:

```javascript
import { decodeDelta, decodeAcceleratedDelta } from '../../shared/input_filter.mjs';

// Simple delta (±1) for navigation
const delta = decodeDelta(ccValue);

// Accelerated delta for value editing
// Slow turns = step 1, fast turns = step up to 10
const accelDelta = decodeAcceleratedDelta(ccValue, 'my_encoder');
```

- Slow turns (<150ms between events): step = 1 (fine control)
- Fast turns (<25ms between events): step = 10 (coarse control)
- In between: interpolated step size
- Hold **Shift** for fine control (always step 1)

### Text Scrolling

Long labels automatically scroll after a delay:

```javascript
import { createTextScroller, getMenuLabelScroller } from '../../shared/text_scroll.mjs';

// Use singleton for menu labels
const scroller = getMenuLabelScroller();

// In tick():
scroller.setSelected(selectedIndex);  // Reset scroll on selection change
if (scroller.tick()) {
    redraw();  // Scroll position changed
}

// When rendering:
const displayText = scroller.getScrolledText(fullLabel, maxChars);
```

**Scroll behavior:**
- 2 second delay before scrolling starts
- ~100ms between scroll steps
- 2 second pause at end, then reset

### Menu Stack

For hierarchical menus with back navigation:

```javascript
import { createMenuStack } from '../../shared/menu_stack.mjs';

const stack = createMenuStack();

// Push root menu
stack.push({ title: 'Main', items: mainMenuItems });

// Navigate to submenu
stack.push({ title: 'Settings', items: settingsItems, selectedIndex: 0 });

// Go back
stack.pop();

// Get current menu
const current = stack.current();  // { title, items, selectedIndex }

// Get breadcrumb path
const path = stack.getPath();  // ['Main', 'Settings']
```

## Native DSP Plugin

For audio synthesis/processing, create a native plugin implementing the C API.

### Threading: there is no control thread

**Read this before writing a line of DSP.** Every plugin entry point runs on the
SPI audio callback — SCHED_FIFO 70, core 3, ~2370 µs of slack per block
(both measured: the RT-thread audit found nothing in MoveOriginal above 70, and
the SPI frame tally found the transfer is 389 µs, not the ~2 ms once assumed —
the remainder of the ioctl is idle IRQ wait you may spend):

| Entry point | Runs on the SPI callback? |
|---|---|
| `create_instance` / `destroy_instance` | **yes** |
| `set_param` | **yes** |
| `get_param` | **yes** |
| `on_midi` / `process_midi` | **yes** |
| `render_block` / `process_block` / `tick` | **yes** |

There is no separate control thread, no UI thread, and no "MIDI thread". A
2026-08 audit of all 113 catalogued modules found ~150 confirmed realtime
violations, and several came with comments asserting the opposite — *"control
thread only (blocking dir + file I/O)"*, *"run on the control thread, NEVER from
process_block — so this malloc is realtime-safe"*, *"safe because it runs in the
MIDI callback (not the RT render thread)"*. Each of those produced a
multi-megabyte blocking operation on the audio thread.

**Never, in any of the calls above:**

- file I/O — `fopen`/`fread`/`fwrite`/`open`/`stat`/`opendir`/`readdir`/`mkdir`
- allocation or free — `malloc`/`calloc`/`realloc`/`free`/`new`/`delete`
- locks held by a non-realtime thread
- `fork`/`exec`/`system`/`popen`/`dlopen`
- logging, including `host->log` **and a bare `fprintf(stderr, …)`** — stderr is
  unbuffered, so that is a `write()` syscall even when your debug flag is off
- unbounded work: an FFT, a whole-buffer `memset`, a directory sort

The symptom is not a glitch in your module: it is a **device-wide** audio
dropout, because you are holding the thread that services every other module's
audio and Move's own.

#### Threads inherit SCHED_FIFO 70

`pthread_create()` from any of those entry points gives your worker the audio
callback's realtime priority. Move's own `Link Main` publisher runs at **FIFO
35**, so an inherited-priority worker starves Move's audio and causes the very
dropouts you went off-thread to avoid. Demote as the worker's first action:

```c
static void *worker(void *arg) {
    struct sched_param sp = { .sched_priority = 0 };
    sched_setscheduler(0, SCHED_OTHER, &sp);      /* MUST be first */

    cpu_set_t set; CPU_ZERO(&set);                 /* keep core 3 free for SPI */
    CPU_SET(0, &set); CPU_SET(1, &set); CPU_SET(2, &set);
    sched_setaffinity(0, sizeof(set), &set);
    ...
}
```

References that do this correctly: `schwung-keydetect`
(`keyfinder_wrapper.cpp`) and `schwung-airwindows` (`clap_fx.cpp`,
`loader_thread_fn`). The audit found at least 14 modules that do not.

#### What to do instead

Load files, allocate buffers and build lists on your own `SCHED_OTHER` worker,
and publish the result to the audio path as a pointer swap. Keep `get_param`
cheap in particular — a `get_param` that rescans a directory is served on the
audio thread **once per repaint**, not once per click, so it is worse than the
equivalent `set_param`. Seven modules in the audit had exactly that bug.

See `docs/REALTIME_SAFETY.md` for the measurements.

#### One qualification: modules are LOADED off the callback

A module's `dlopen`, `create_instance`, `destroy_instance` and the `set_param`
that restores its saved state run on a `SCHED_OTHER` thread on cores 0–2 — the
shim's slot loader for a chain **slot**, the chain's bus worker (`chain_bus.c`)
for a **bus insert position**. `process_block`, `render_block`, `on_midi` and
every live `set_param` / `get_param` still run on the callback, exactly as the
table above says. A new module is built while the old one keeps playing, and
only that module is faded and swapped; the rest of the slot, and the device,
never stops. (Loading a whole patch fades its slot out and back in.)

This is not permission to relax anything:

- **You still may not do the forbidden things at create time.** The live entry
  points are the callback, and a slow `create_instance` is a module pick that
  takes that long to be heard — and a UI that waits for it.
- **Process-global initialisation must be thread-safe.** The same module can be
  constructed on the loader for one slot while another instance of it renders
  on the callback **at the same time**. Per-instance state is unaffected; a
  shared static table, a lazily built wavetable, or a library init that is not
  reentrant is not.
- **A thread you create in `create_instance` inherits `SCHED_OTHER`**, not the
  callback's FIFO 70. If it produces audio, set its policy explicitly
  (`PTHREAD_EXPLICIT_SCHED`); relying on inheritance was never supported.

**"There is no control thread" remains the rule to write code against.** Loading
is the one place the host does not hold still, and it buys you nothing. The same
qualification is in `src/host/plugin_api_v1.h` and in rule 4 of
`docs/REALTIME_SAFETY.md` — all three must move together.

### Rendering voices apart: `split_voices` and `move_plugin_render_split`

**Optional.** A sound generator can offer to render named voices into separate
buffers, so Signal Chain can put a kick and a snare on different insert chains
and different sends. A module that also declares `voice_send_params` (step 3
below) keeps ownership of each voice's own send LEVEL, on its own pages. A module that does not opt in is rendered exactly as
before and the shadow UI shows no bus affordance at all.

**1. Answer `get_param("split_voices")` with a flat ordered array:**

```c
if (strcmp(key, "split_voices") == 0)
    return snprintf(buf, buf_len,
        "[{\"id\":\"kick\",\"label\":\"Kick\"},"
        " {\"id\":\"snare\",\"label\":\"Snare\"}]");
```

**Entry *i* is buffer *i*, and the ORDER is the contract.** The host resolves
the bus→voice map in C on the SPI callback, and its JSON helpers are flat key
scans that cannot walk `ui_hierarchy`'s `levels` in order — so this list is flat
and is never reconciled against your hierarchy. A bus stores voice **ids**, so
adding a voice at the **end** is safe and *inserting* one is not: existing buses
keep pointing at the same ids, and an id that no longer resolves is reported to
the user as an orphan rather than silently re-pointed.

Return `-1` (or do not handle the key) if you cannot split — the chain host
clamps that to `""`, "served, produced nothing", so it can never be confused
with a param read that failed. Keep the answer under **4096 bytes**: that is the
buffer the chain host parses your id table out of.

**2. Export `move_plugin_render_split` — a separate symbol, not a struct field:**

```c
void move_plugin_render_split(void *instance, int16_t *const *voice_out,
                              int n_voices, int16_t *main_out, int frames)
{
    my_instance_t *inst = instance;
    for (int v = 0; v < n_voices; v++)
        render_voice_accumulating(inst, v, voice_out[v], frames);
    /* Anything that belongs to no voice — a drum bus, a mix compressor, an
     * internal reverb return — accumulates into main_out. Omit this if your
     * module has no master section. */
    render_master_section_accumulating(inst, main_out, frames);
}
```

It is dlsym'd off your `.so`, deliberately: appending a field to
`plugin_api_v2_t` is what boot-looped a device via breakbeat's header drift — a
module cannot extend the ABI from its side, and a guarded read of a field the
host does not have tests memory belonging to somebody else.

**`main_out` is where audio that belongs to no voice goes.** If you have a
master section — a drum bus, a mix compressor, a global filter, an internal
reverb return — it has no voice to attribute it to and, in split mode, no
single output buffer to land in. `main_out` is that buffer. It is the *same*
pointer an unassigned voice is handed, so it is usually reachable through
`voice_out[]` too; it is passed explicitly because **it is not reachable that
way when every one of your voices is on a bus**. If you have no master section,
ignore the argument. `frames` is last, as in `render_block`.

**It ACCUMULATES, and `voice_out[]` entries ALIAS.** The host clears every
destination first — `main_out` included — then hands you one pointer per voice.
Two voices routed to the same bus get **the same pointer**, so their sum happens
inside your own render loop with no mixing pass at all, and a voice on no bus
gets the main output buffer, so the sparse case costs nothing. So:

- **Accumulate** (`out[i] += sample`, saturating). Overwriting turns two voices
  on one bus into whichever one wrote last.
- **Never `memset` any destination.** The host cleared them already, and they
  alias, so zeroing one zeroes another voice's audio for that frame. Watch for
  this when porting: a single-buffer `render_block` usually clears its own
  output first, and carrying that line over silently deletes a bus.
- **Never write more than `frames` frames** into any entry. The buffers are
  shared, so an overrun is a *different bus's* audio, not your own tail, and
  nothing checks this for you.
- **Both entry points must be state-compatible.** The host switches between
  `render_split` and `render_block` at runtime, **per frame**, on whether any of
  your voices is currently assigned to a bus. Assigning one voice on the shadow
  UI flips your active entry point mid-stream with no reload — same voice
  allocator, same envelope / LFO / phase state, or the flip is audible.
- `n_voices` is what the host parsed from your own list, clamped to its maximum
  (32), so it can be **shorter** than what you published. Index only `[0,
  n_voices)`.

**3. Optional: declare where YOUR per-voice send levels live.**

A voice's send level is yours. The host reads it; it does not own it, does not
draw a fader for it and does not save it — your levels are already in your own
`state` blob. Publish a key TEMPLATE per send beside your voices:

```c
if (strcmp(key, "voice_send_params") == 0)
    return snprintf(buf, buf_len, "[\"{id}_send1\",\"{id}_send2\"]");
```

`{id}` is replaced with each voice id, **verbatim**, so the host reads
`kick_send1`, `kick_send2`, `snare_send1`, … off your normal parameter surface.
Rules, all of which fail LOUDLY rather than quietly:

- **Array position is the send index.** `[0]` is Send A, `[1]` is Send B. A
  shorter array declares fewer sends. **More than two is an error and the whole
  declaration is refused** — silently keeping the first two would leave you with
  a control that writes into nothing.
- **Every entry must contain `{id}`.** One without it would be a single key for
  every voice, i.e. every pad sharing one level.
- **Your ids must address your own params when substituted.** The host will not
  adjust them. If `split_voices` publishes `pad1`…`pad32` while your params are
  `pad0_…`…`pad31_…`, every level is off by one and the last one is
  unaddressable — that is yours to reconcile, not the host's to guess.
- **Declare the parameter in your `ui_hierarchy`** — once, on the child level,
  focus-addressed (`send1`), which is how a per-voice control is normally
  authored. The host reads `min` / `max` / `unit` from there to map your value
  onto its own 0..127: `unit: "dB"` takes the dB law (0 dB is exactly unity),
  anything else is linear over `min`..`max`, and a value at or below `min` is
  exactly off. **If the host cannot find that metadata it refuses the send
  rather than guessing a scale** — nothing will be heard, and nothing will be
  mis-scaled.
- Answering nothing is fine and is the default. A module with no
  `voice_send_params` simply has no per-voice sends; put the voice in a bus and
  ride the bus's send.
- The host asks you for these keys on the audio callback, a few per frame, so
  keep their `get_param` cheap — no allocation, no file I/O. (That is the rule
  for every entry point; it is just more visible here.)

Full contract and the host side: `src/host/plugin_api_v1.h`,
`src/host/bus_mix.h`, `src/host/voice_send_source.h`, and `docs/CHAIN.md`
("Buses", "The module owns a voice's send level").

### Reading Move's set: tempo, scale, track names (`move_info.h`)

Schwung reads Move's song document live and publishes the set-wide settings a
module might want, so no module does memory introspection of its own. Copy
`src/host/move_info.h` into your module (it needs nothing else from Schwung):

```c
#define _GNU_SOURCE
#include "move_info.h"

move_info_t mi;
if (move_info_read(&mi) && mi.valid) {
    /* mi.tempo, mi.ts_upper/ts_lower, mi.root_note (0 = C), mi.scale ("Major"),
     * mi.global_quant_name ("bar"), mi.groove, mi.metronome_on,
     * mi.midi_clock_sync, mi.input_monitoring, mi.playing, mi.song_beats,
     * mi.selected_track, mi.master_db, and per track: name, color_id, type,
     * muted, soloed, selected, volume_db */

    /* Clips, from MOVE_INFO_VERSION 2: does the current slot hold one? */
    const move_info_track_clips_t *c = &mi.clips[0];
    if (c->valid && c->current_slot >= 0 && c->slot[c->current_slot].exists) {
        /* .region_start/.region_end, .loop_on, .loop_start/.loop_end, in beats */
    }
    /* also c->launch_state, c->drum_rack, mi.step_beats, mi.step_triplet */
}
```

- **Inside MoveOriginal** (chain synths/FX, Master FX, overtake DSP) the read is
  a seqlock copy out of a page the shim already mapped — no syscalls, safe in
  `render_block`. Make the FIRST call in `create_instance`: that one resolves
  the shim's `schwung_move_info` export with `dlsym`, which takes the loader's
  lock once.
- **Outside it** (a fork-parallel module's children, a tool binary) the same
  call maps `/schwung-move-info` on first use — a file open, so keep that
  first call off the audio path.
- **Every field has an explicit UNKNOWN**: -1 for ints, 255 for flags, a
  negative float, `""` for text. `valid` 0 means Move's document is not being
  read right now (an unrecognised firmware, or a set load in progress). Values
  are Move's own; the firmware's names are passed through as Move spells them.
- **Compatibility is by size.** The struct starts with `size` and `version`
  and only ever grows at the end; a reader copies what it knows and the rest
  is zero. Clips came in version 2: on an older Schwung `clips[t].valid` is 0,
  which means unknown, not empty. An old module on a new Schwung and a new module on an old Schwung
  both work — `move_info_read()` returns 0 on a Schwung that does not publish
  it, and never crashes.
- **Use this, not `move_model_on` / `move_model.json`.** Those are diagnostics:
  their format changes without notice and arming them writes logs.

JS modules call `host_get_move_info()` (docs/API.md) for the same fields.

### Plugin API v2 (Recommended)

V2 supports multiple instances and is **required for Signal Chain integration**:

```c
#include "host/plugin_api_v1.h"  /* v2 API is defined in this file */

typedef struct my_instance {
    // Your synth state here
    float sample_rate;
    int preset;
} my_instance_t;

static void* create_instance(const char *module_dir, const char *json_defaults) {
    my_instance_t *inst = calloc(1, sizeof(my_instance_t));
    inst->sample_rate = 44100.0f;
    // Parse json_defaults if needed
    return inst;
}

static void destroy_instance(void *instance) {
    free(instance);
}

static void on_midi(void *instance, const uint8_t *msg, int len, int source) {
    my_instance_t *inst = (my_instance_t*)instance;
    // source: 0 = internal (Move), 1 = external (USB)
}

static void set_param(void *instance, const char *key, const char *val) {
    my_instance_t *inst = (my_instance_t*)instance;
    // Handle parameter changes
}

static int get_param(void *instance, const char *key, char *buf, int buf_len) {
    my_instance_t *inst = (my_instance_t*)instance;
    // Return parameter value, ui_hierarchy, chain_params, etc.
    return -1;
}

static void render_block(void *instance, int16_t *out_lr, int frames) {
    my_instance_t *inst = (my_instance_t*)instance;
    // Generate 'frames' stereo samples
    // Output format: [L0, R0, L1, R1, ...]
}

/* Export the plugin API */
static plugin_api_v2_t api = {
    .api_version = 2,
    .create_instance = create_instance,
    .destroy_instance = destroy_instance,
    .on_midi = on_midi,
    .set_param = set_param,
    .get_param = get_param,
    .render_block = render_block,
};

plugin_api_v2_t* move_plugin_init_v2(const host_api_v1_t* host) {
    return &api;
}
```

### Runtime Modulation Callbacks (Chain Host)

When a plugin runs inside Signal Chain, `host_api_v1_t` may provide optional modulation callbacks:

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

Use these to publish temporary modulation overlays without overwriting a target parameter's saved base value.

Guidelines:
- `source_id`: stable ID for the modulation source instance/lane.
- `target`: `"synth"`, `"fx1"`, `"fx2"`, `"midi_fx1"`, or `"midi_fx2"`.
- `enabled=0` or `mod_clear_source(...)`: clears that source's contribution.
- Missing/stale targets should fail silently (do not crash or spam logs).
- Multiple sources can target the same parameter; the host sums contributions and clamps to target range.
- A `state` read (autosave, snapshot, User Preset) is taken with every modulated parameter put back at its base, whatever the source (LFO, automation lane, scene), so `get_param("state")` must serialise what you currently hold rather than a cached copy.

### Scenes: what a module must do to be morphed (nothing new)

Scenes (the Scenes screen, Shift+Vol+Step3) lock and morph any parameter your
module declares in `chain_params`, through the same overlay LFOs use. Nothing
has to be added, but four things already true of a well-behaved module matter
more here:

- **Accept numbers for every declared key**, including enums: the host writes
  an enum as its option INDEX (`"2"`), a float with six decimals.
- **`set_param` must be cheap.** A fader sweep writes every locked parameter
  once per audio block while it moves -- on the SPI callback, like every entry
  point.
- **`state` must describe what you currently hold.** Around a `state` read the
  host briefly puts the knob's value back -- under ANY modulation source: a
  scene, an automation lane or an LFO -- so a save, snapshot or User Preset
  records the knob and not where the modulation happened to be; a module that
  caches its state blob elsewhere defeats that.
- **Keys that are not knobs should not be in `chain_params`.** Anything
  declared there can be locked by an armed scene.
- **Your knob stays live under a scene.** A write to a parameter a scene is
  driving is heard at once (the host anchors it at the fader), and a read of it
  answers the knob's own value -- so a module UI that reads a key back to draw
  it shows the knob, not the morph, exactly as under an LFO.

### Plugin API v1 (Deprecated)

V1 is a singleton API - only one instance can exist. **Do not use for new modules:**

```c
#include "plugin_api_v1.h"

static int on_load(const char *module_dir, const char *json_defaults) {
    return 0;  // 0 = success
}

static void on_unload(void) { }

static void on_midi(const uint8_t *msg, int len, int source) { }

static void set_param(const char *key, const char *val) { }

static int get_param(const char *key, char *buf, int buf_len) {
    return -1;
}

static void render_block(int16_t *out_lr, int frames) { }

static plugin_api_v1_t api = {
    .api_version = 1,
    .on_load = on_load,
    .on_unload = on_unload,
    .on_midi = on_midi,
    .set_param = set_param,
    .get_param = get_param,
    .render_block = render_block,
};

const plugin_api_v1_t* move_plugin_init_v1(const host_api_v1_t* host) {
    return &api;
}
```

### Building DSP Plugins

Add to `scripts/build.sh`:

```bash
"${CROSS_PREFIX}gcc" -g -O3 -shared -fPIC \
    src/modules/your-module/dsp/your_plugin.c \
    -o build/modules/your-module/dsp.so \
    -Isrc -Isrc/modules/your-module/dsp \
    -lm
```

## JS ↔ DSP Communication

Use `host_module_set_param()` and `host_module_get_param()` in your UI:

```javascript
// In ui.js
host_module_set_param("preset", "5");
let current = host_module_get_param("preset");
```

The DSP plugin receives these in `set_param()` and `get_param()`.

## Shadow UI Parameter Hierarchy

Modules expose a navigable parameter hierarchy to the Shadow UI via
`ui_hierarchy`. **Where it must live depends on your `component_type`, and a
sound generator has only one option: `get_param("ui_hierarchy")`.** A synth's
`module.json` hierarchy is never read, and declaring one there produces no
error -- the grid simply plans from `chain_params` as though you had declared
nothing, which on the device looks like a module with no pages at all, just its
preset row. Audio FX and MIDI FX may use either. The full rule, with the source
lines that implement it, is under
[Where the hierarchy must live](#where-the-hierarchy-must-live) below -- read it
before choosing, not after.

The hierarchy uses a **levels dictionary** format with named levels:

```json
{
  "ui_hierarchy": {
    "levels": {
      "root": {
        "name": "My Synth",
        "params": [
          {"key": "cutoff", "name": "Cutoff", "type": "int", "min": 0, "max": 127},
          {"key": "mode", "name": "Mode", "type": "enum", "options": ["LP", "HP", "BP"]},
          {"level": "advanced", "label": "Advanced Settings"}
        ],
        "knobs": ["cutoff", "mode"]
      },
      "advanced": {
        "name": "Advanced",
        "params": [
          {"key": "drive", "name": "Drive", "type": "float", "min": 0, "max": 1}
        ],
        "knobs": ["drive"]
      }
    }
  }
}
```

### Level Fields

| Field | Description |
|-------|-------------|
| `name` / `label` | Display name for the level |
| `params` | Array of parameter items (see below) |
| `knobs` | Array of parameter keys mapped to physical knobs 1-8; a `null` entry leaves that knob empty (see below) |
| `list_param` / `count_param` / `name_param` | For preset browser levels |
| `items_param` / `select_param` | For dynamic item selection levels |
| `child_prefix` / `child_count` / `child_label` | For repeated elements (see below) |
| `navigate_to` | Where to land after choosing from this level's list (see below) |
| `visible_if` | Optional conditional visibility rule for this level |
| `menu` | Array of `{label, action?, level?, value?}` rendered as a plain list page (see below) |

#### `menu` — a level's own action list, and where it lands

A level can declare its own list of actions/jumps that have no value to turn:

```json
"menu": [
  { "label": "Save", "action": "save" },
  { "label": "LFO 1", "level": "lfo1" },
  { "label": "Mode", "action": "mode", "value": "Poly" }
]
```

`value` is optional and right-aligned, so a settings-style menu reads like a
list. **It lands right after THAT LEVEL's own grid pages — not at the end of
the whole plan.** A `menu` on `root` is the SECOND page a user sees, not the
last, because the tree walk emits it before descending into any level `root`
navigates to. If you want your menu to read as a true finale, put it on its
own level and reference that level last — that is how Slot Settings does it,
and it only works there because that screen synthesises its entire hierarchy
end to end. A module author does not own the order the rest of the walk
takes, so there is no way to make an ordinary level's `menu` "last" from
inside `ui_hierarchy` itself.

**You never need this to get User Presets / Module actions.** Every loaded
chain component already gets a "My Presets" and a "Module" page appended
after its whole jog sequence, for free — declare nothing. Loaded as a Master FX
or Send FX (Send A / Send B) module, it gets "My Presets" (no "Module" page);
the same `state` round trip serves all of them, so a module needs nothing extra
for any. See CLAUDE.md,
"Every component's knob grid ends with two pages it never declared", for why
that append happens in the planner rather than through this field.

#### `null` in `knobs` — a knob with nothing on it

`knobs` is positional: entry *n* is knob *n+1* (entries 8-15 are knobs 1-8 of the
level's second page, and so on). A literal `null` keeps that position empty, so
you can put a group where it belongs instead of where the count happens to land:

```json
"knobs": ["gain", "pan", null, null, "send1", "send2", "send3"]
```

puts Volume and Pan on knobs 1-2 and the three sends together on row two
(knobs 5-7). Without the holes the sends land on knobs 3-5 — two beside Pan, one
alone underneath.

- The empty knob draws as a gap, does nothing when turned, and is never read.
- A trailing `null` describes nothing and is dropped.
- Params from `params[]` that are on no knob still fill the page, **after** your
  last knob, never into a hole you left.
- A page with a hole is treated as hand-laid-out: the planner does not move an
  envelope or other group across the row break on that page (see the
  one-row rule in `docs/PARAM_PAGES.md`).
- Only an explicit `null` makes a hole. A key hidden by `visible_if` still closes
  up as before.

#### Selector keys must not appear in `knobs`

The keys named by `list_param`, `count_param`, `name_param`, `items_param` and
`select_param` get their own page — a preset browser or an items list — which is
a better control than a knob and is where the host expects you to choose from.
**Listing one in `knobs` as well is now ignored.**

Two modules did it (`impressive-chords` `preset_index`, `breakbeat` `preset`) and
in both the `knobs` array was byte-identical to `params` — everything listed
rather than eight chosen — so the selector happened to land on knob 1. It could
not have worked anyway: `impressive-chords` declares `preset_index` as
`int 0..500` against 52 presets, so ~90% of that knob was dead travel landing on
nothing.

You lose nothing by leaving it out. Reported from the device as *"why is preset a
knob on impressive chords?"*.

#### `navigate_to` — where choosing leaves you

A level with `items_param` may declare `navigate_to: "<level>"`, meaning *"having
chosen from this list, the user wants to be there"*. Without it, choosing lands
on the first grid page.

Two behaviours worth knowing, both of which changed in 2026-08:

- **If the named level plans BOTH a preset browser and a knob grid, you get the
  browser.** `obxd` declares `banks -> navigate_to: "root"`, and its `root`
  carries `list_param`/`count_param` *and* `knobs`. Naming the level never said
  which, and the lookup used to filter to knob pages only — so choosing a bank
  landed on the sliders instead of in that bank's presets. A chooser that filters
  a list means "now show me the list".
- **You arrive with the page already open.** The jog is normally inert on a
  preset browser or items list until you click in (so that *paging past* one
  cannot audition every preset it goes by). A page you were **sent** to opens:
  you did not page there, you chose your way there, and one deliberate gesture
  should not need a second to take effect. Naming a level that plans no preset
  page still lands on its grid, as before.

There is deliberately no `navigate_to: {level, kind}` form. Only three modules in
the fleet declare `navigate_to` at all, and new vocabulary nobody adopts is how
`options_as_string` sat documented and unused for months.

### Parameter Item Types

Each entry in `params` is either:

- **Editable param**: `{"key": "cutoff", "name": "Cutoff", "type": "int", "min": 0, "max": 127}`
- **Navigation link**: `{"level": "advanced", "label": "Advanced Settings"}`

**Important:** Use `key` (not `param`) for editable parameter objects. Metadata (type, min, max) can come from either the hierarchy or `chain_params`.

### Naming a parameter: the knob grid has ~5 characters

A `name` (or a hierarchy item's `label`) is drawn into a 32px-wide cell on the
knob grid, and the label band budgets **the width of five `M`s**, which is
about 5-7 characters depending on the letters. Everything longer is squeezed,
and knowing how it is squeezed is the difference between a readable page and a
row of stumps.

Three passes, in order:

1. **Per-word mnemonics.** A shared table maps common audio vocabulary to a
   fixed short form — `attack`→`ATK`, `envelope`→`ENV`, `resonance`→`RES`,
   `rotation`→`ROT`, `polyphony`→`POLY`. Applied word by word, so "Filter
   Envelope" becomes `FLT ENV`.
2. **Squeeze.** Whatever is left is fitted to the cell: initials for the
   leading words, the last word kept longest, trailing indices preserved
   ("Osc 1 Octave" keeps its 1).
3. **Truncate**, if it still does not fit.

**The failure mode worth designing against is step 2 on an unknown word: it
drops vowels.** A word the table does not know becomes a non-word rather than
an abbreviation — `Rotation` used to draw `ROTATN`, `Wave Group` drew `WGROU`,
`Polyphony` drew `PLYPHN`. That is worse than truncation, and it is not fixed
by a wider cell.

So:

- **Prefer a short `name`.** "Fdbk Src" beats "Feedback Source"; you know the
  abbreviation you want, and the renderer is guessing.
- **Check what it actually draws** rather than counting characters — the
  budget is in pixels, so `I` and `M` are not the same:

  ```bash
  node -e 'import("./src/shared/param_pages/render_page_movy.mjs")
    .then(R => console.log(R.labelForCell("Your Param Name")))'
  ```

  Or see the whole page: `node tools/param-pages/preview_knob_card.mjs <module-id>`.
- **If a common word is missing from the table, add it there** rather than
  pre-abbreviating in your module — an entry fixes that word for every module
  that uses it. The table is `WORD_ABBREV` in
  `src/shared/param_pages/render_page_movy.mjs`, with the rules and a test in
  `tests/host/test_label_abbrev.sh`. Do not add a word that already fits: a
  mnemonic is a consolation for not fitting, never an improvement on the real
  word.

**Enum `options` are tighter still.** An enum value is drawn in a ~16px square,
roughly 3-4 characters, so long option strings are heavily cut. `["In", "Out"]`
survives where `["Input Env", "Output Env"]` does not — and the parameter's own
name is already carrying the context, so the option only has to disambiguate.

### Parameter Types

| Type | Fields | Description |
|------|--------|-------------|
| `int` | `min`, `max` | Integer value with knob control |
| `float` | `min`, `max`, `step` | Float value (0.0-1.0 typical) |
| `enum` | `options` | List of string options |
| `filepath` | `root`, `start_path`, `filter` | Opens Shadow UI file browser and stores selected path |
| `module_picker` | `allow_none`, `allow_self`, `allowed_targets`, `param_key` | Dynamic enum from loaded chain components |
| `parameter_picker` | `target_key`, `numeric_only`, `allow_none` | Dynamic enum from selected target's exposed params |
| `mode` | `options` | Mode selector (like enum, triggers mode switch) |
| `note` | `mode`, `min_note`, `max_note` | Generated note selector (`single` uses note names only, `multi` includes octaves) |
| `rate` | `include_bars`, `bars_mode`, `include_triplets` | Generated musical rate list (divisions, triplets, bars) |
| `wav_position` | `display_unit`, `mode`, `filepath_param`, `min`, `max`, `step`, `shift_increment_multiplier` | Numeric position/trim param with waveform preview and marker |
| `string` | none (or `default`/`value`) | Opens on-screen text entry keyboard on edit |
| `canvas` | `display_value_type`, `canvas_script`, `canvas_overlay`, `show_footer`, `show_value` | Opens fullscreen module-defined canvas UI when clicked |

`rate.bars_mode` values:
- `bars-every` (default): every bar count from `16` down to `1`
- `bars-simple`: `16, 8, 4, 2, 1`
- Legacy aliases are still accepted: `pow2` -> `bars-simple`, `all` -> `bars-every`

Rate options are emitted from slowest to fastest timing, for example:
`16 bars, ... 2 bars, 1 bar, 1/1T, 1/2, 1/2T, 1/4, ...`

`wav_position` and `canvas` behavior details are documented in dedicated subsections below:
- `wav_position` in module.json
- `canvas` in module.json

`visible_if` is a LEVEL field. It goes on a level, or on one of that level's
`params` entries -- **not** in `chain_params`. The planner reads it from the
level and nowhere else, so a gate declared beside a param's other metadata
hides nothing: every gated cell is drawn, with no error and nothing logged.
`validate.mjs` reports that as `visible-if-not-on-level`.

`visible_if` can be attached to level entries and param entries:

```json
{
  "param": "sync",
  "equals": true
}
```

Supported condition fields:
- `equals`, `not_equals`
- `gt`/`greater_than`/`greater`
- `lt`/`smaller_than`/`smaller`
- `truthy`, `falsey`/`falsy`

Visibility is evaluated dynamically; hidden entries are removed from list navigation and knob mappings for that level.

#### The gate does not need a cell

A condition's `param` does not need a knob of its own, so **a gate may be a
value the player never turns** — a
derived mode the module publishes and refuses writes to. That is the normal
shape for a multi-engine instrument: a drum machine where the pad you hit
selects the voice, and a cymbal wants different pages from a drum, publishes
`ui_engine` and gates its two page sets on it.

**It is an event, not a poll.** A gate whose value only moves because of a
write from the grid already re-plans — the write path does it, and the planner
reads whatever else the condition needs on demand. Nothing extra is read for
those, so a module gated on one of its own knobs costs exactly what it costs
today. The gates are read only when the grid learns of a move it did not
cause: a live pad press, or the module changing its own focus.

When that happens the gate keys of the WHOLE hierarchy are eligible, not just
those of the level you are standing on — a level that is currently hidden must
be able to come back. A gate declared on a child level is read for the
instance the grid is showing (`pad3_type` for a `{ "param": "type" }` on a
`child_prefix: "pad"` level) when the gate is per-instance. **List the key
on the level** to make it so: that is the rule the condition itself is
evaluated by. (The gate lane also treats a key as per-instance when the
module declares the concrete key, `pad3_type`, but the evaluator does not,
so do not rely on that alone.) A key the level does not list is module-wide
and read bare, like `ui_engine` above, which describes the FOCUSED pad and
is served under that one name. They share the cap and the budget of a canvas page's
`extra_keys`: at most four, one read per stop.

**Four counts distinct gate PARAMS, not values or levels.** A drum machine
with ten engines publishes one `ui_engine` taking ten values and gates every
engine's pages on it — that is one key, however many levels read it. The cap
only binds a module with more than four *independent* modes.

`validate.mjs` does not report a gate as `unreachable-params`. Having no cell
is what it is for, and giving one to a derived value would only let the player
disagree with whatever derives it.

### Parameter visualisations (`viz`)

A knob page can draw a parameter *group* as a picture instead of separate
controls — an ADSR as an envelope, cutoff+resonance as a filter response, three
band gains as an EQ curve. Declare the grouping and the UI draws it; leave it out
and the UI falls back to detecting the group from names and ranges, which works
but is a guess.

**Declare it.** Detection exists so that modules which say nothing still get
graphics; it is a fallback, not the contract. A declaration is also the only way
to correct a detector that guesses wrong.

Add an optional `viz` object to a `chain_params` entry:

```json
{ "key": "attack",  "name": "Attack",  "type": "float", "viz": { "group": "amp", "role": "attack"  } },
{ "key": "decay",   "name": "Decay",   "type": "float", "viz": { "group": "amp", "role": "decay"   } },
{ "key": "sustain", "name": "Sustain", "type": "float", "viz": { "group": "amp", "role": "sustain" } },
{ "key": "release", "name": "Release", "type": "float", "viz": { "group": "amp", "role": "release" } }
```

| Field | Meaning |
|-------|---------|
| `group` | An id shared by every param in one graphic. Any string; scoped to the module. Omit for single-param graphics. |
| `role` | This param's part in the group. Required when `group` is set. |
| `kind` | The graphic type. Optional — derived from the roles present when omitted. |
| `viz: false` | Never draw a graphic for this param, whatever a detector thinks. |

Kinds and their roles:

| `kind` | Roles | Notes |
|--------|-------|-------|
| `envelope` | `attack`, `hold`, `decay`, `sustain`, `release`, optional `mode` | Any 2–4 stages: AD, AR, AHR, ASR and ADSR all draw. `mode` is an enum switching the shape (see below). |
| `filter` | `cutoff`, `resonance`, optional `mode`, `slope` | `mode` should be an enum naming LP/HP/BP/notch. |
| `eq` | `low`, `mid`, `high` | Band **gains**, not crossover frequencies. |
| `lfo` | `shape`, `rate`, `depth`, optional `phase` | `shape` should be an enum of waveform names. |
| `waveform` | *(single param)* | An enum of waveform names, drawn as silhouettes. |
| `fader` | *(single param)* | A level/volume, drawn as a fader rather than a dial. |
| `switch` | *(single param)* | A `toggle` or **boolean-flavoured** two-option enum, drawn as an on/off switch. See the note below — not every two-option enum qualifies, and it changes the behaviour as well as the picture. |
| `sample` | *(single param)* + optional `position` | A `filepath`; a companion `wav_position` param marks playback position on the waveform. |

**An envelope that switches shape declares `mode`.** Some envelopes run the same
knobs as two shapes — DR32's pads switch between **A-H-D** (a timed hold at the
peak, then decay to silence) and **A-S-R** (full level while the pad is held,
then the Decay knob is the release, and Hold does nothing). Put the switch in
the group as `role: "mode"` with `span: false`, so it keeps its own cell and
only lends the picture its value:

```json
{ "key": "env_mode", "type": "enum", "options": ["A-H-D", "A-S-R"],
  "viz": { "group": "amp", "role": "mode", "span": false } }
```

An option naming A-H-D (or `AHD`, `One Shot`, `Trigger`) draws attack, hold and
decay; one naming A-S-R (or `ASR`, `Gate`, `Sustain`) draws attack, a full-level
sustain, and your `decay` (or `release`) as the fall. Any other option draws the
declared roles unchanged, and so does an older host.

**A `switch` is not just a picture — it suppresses the option list.** Turning an
enum knob normally flashes its options up over the grid for ~700ms. A switch
does not, because it already draws both of its states: the track is one and its
inversion is the other, so a list of `Off`/`On` says what the cell says.

That makes the Off/On wording load-bearing. A two-option enum whose values are a
straight **choice** rather than a boolean — `Mix`/`Reverb`, `Saw`/`Square`,
`Legato`/`Trig`, `Time`/`Rate` — is deliberately *not* detected as a switch: it
draws as an enum square showing one word, and the other word is exactly what the
list is for. 134 cells across the fleet are in that group against 212 real
switches, so this is a live distinction, not an edge case.

Practical upshot: if your parameter genuinely means on/off, name the options so
it reads that way and it will get the switch and lose the list. If it is a
choice between two named things, leave it as a plain enum.

Two more rules worth knowing:

- **A group's params must land contiguously on one row.** This is a hard gate,
  not a style preference: a page is two rows of four, and a graphic can span
  neither the gap between them nor a hole in the middle of a run. A group whose
  roles straddle the row boundary — or sit on different pages — is not drawn at
  all, and its members fall back to plain controls. Since knob order comes from
  `ui_hierarchy`, declaring a group can force you to reorder that level's knobs
  so the roles sit together. `validate.mjs` reports the failure as
  `viz-declared-not-adjacent`.
- **A group is only as good as its roles.** Do not group unrelated params to get
  a picture — an envelope drawn over four params that are not an envelope is
  worse than four honest knobs.

#### What happens when you declare nothing

Resolution order is: the module's own `chain_params` `viz` → a host override →
the detectors → nothing. A module always outranks the host, and both outrank a
detector.

The detectors run in risk order — envelope, filter, LFO, waveform, fader,
switch, EQ, sample — and each key the earlier ones claim is off the table for
the rest. None of them fire on a name alone; every one corroborates against
declared metadata. An envelope needs 2–4 numeric roles that share a key stem
(`f_attack`/`f_decay` group; `amp_attack`/`filter_decay` do not), a filter needs
both cutoff and resonance, a fader rejects a bipolar range as a pan or trim
rather than a level, and an EQ band gain must be bipolar and roughly symmetric.
All of them still require the contiguous-row run above.

A param no detector claims gets an ordinary knob dial — the same cell it would
have had before graphics existed. That is the default, and for most params it is
the right one: leaving something undeclared is a real choice, not a gap to fill.
Prefer it over inventing a group, and use `viz: false` when a detector keeps
claiming something it should not.

One page-wide exception: a graphic needs a row at least 14 px tall and a cell at
least 26 px wide. A page that cannot give it that drops to plain dials
*entirely*, rather than clipping pictures or mixing them with dials.

Check what a module declares, and what is being guessed on its behalf, with:

```bash
node tools/param-pages/validate.mjs <module-id>
```

`viz-inferred` findings are the detector reporting a guess it made — each one is
a group you could confirm or correct by declaring it.

### Child Selectors (for repeated elements)

For synths with multiple similar elements (tones, operators, parts), use child selectors:

```json
{
  "levels": {
    "tones": {
      "name": "Tones",
      "child_prefix": "nvram_tone_",
      "child_count": 4,
      "child_label": "Tone",
      "params": [
        {"key": "cutofffrequency", "name": "Cutoff"},
        {"key": "resonance", "name": "Resonance"},
        {"key": "level", "name": "Level"}
      ],
      "knobs": ["cutofffrequency", "resonance", "level"]
    }
  }
}
```

The Shadow UI will show a selector (Tone 1, Tone 2, etc.) and prefix parameter keys with `child_prefix` + index (e.g., `synth:nvram_tone_0_cutofffrequency`).

#### Custom key shapes

`child_prefix` assumes keys look like `<prefix><index>_<key>`, zero-based and
unpadded. Many modules — drum modules especially — use a different shape, and
without a way to declare it they end up listing an *alias* (`pad_vol`, meaning
"the focused pad") and leaving the concrete keys (`p01_vol` … `p16_vol`)
declared in `chain_params` but listed in no level. Those params are then
unreachable from any UI: fleet-wide that is the single largest source of
unreachable parameters.

These optional fields declare the real shape instead:

| Field | Purpose | Default |
|-------|---------|---------|
| `child_key_template` | Key pattern, with `{index}` and `{key}` placeholders | `<child_prefix>{index}_{key}` |
| `child_index_base` | First instance number — pads are usually 1..16 | `0` |
| `child_index_digits` | Zero-pad the index to this width (`p01_` not `p1_`) | none |
| `child_key_overrides` | Per-key template overrides, for the odd key that breaks the pattern | none |
| `child_index_param` | A param through which **your module** owns which instance is focused | none (UI-local) |

```json
"pad_settings": {
  "name": "Pad",
  "child_count": 16,
  "child_label": "Pad",
  "child_key_template": "p{index}_{key}",
  "child_index_base": 1,
  "child_index_digits": 2,
  "child_key_overrides": { "fx1": "v{index}_{key}" },
  "knobs": ["vol", "pan", "tune", "decay"]
}
```

That level declares four params and the host multiplies them into 64 real keys
(`p01_vol` … `p16_decay`), each one addressable, automatable and reachable from
the UI — with no per-module configuration file anywhere.

`child_prefix` continues to mean exactly what it always did, so existing
declarations are unaffected.

#### `child_index_param` — when the MODULE owns the focus

By default the focused instance is UI state, changed only by picking from the
instance list. That is right for a synth, where "Part 2" is a deliberate
navigation choice, and wrong for a drum module, where **hitting a pad** is how
you choose what you are editing.

Declare `child_index_param` and the param becomes the single source of truth in
both directions: the UI reads it and follows, and picking from the list writes
it. So a module that moves the focus itself and a user who picks from the list
can never disagree — they are the same write.

```json
"pad_settings": {
  "child_count": 16, "child_label": "Pad",
  "child_key_template": "p{index}_{key}",
  "child_index_base": 1, "child_index_digits": 2,
  "child_index_param": "focused_pad",
  "knobs": ["vol", "pan", "tune", "start"]
}
```

The value is the instance number **in your own numbering** — with
`child_index_base: 1`, pad 1 is `"1"`. Serve it from `get_param` and accept it
in `set_param`.

Two things the host guarantees, which you can rely on:

- **A read that does not answer never moves the focus.** An empty, non-numeric
  or out-of-range value is ignored rather than treated as instance 0 — moving
  the user off the pad they were editing because a read timed out would re-key
  every page on screen.
- **It costs no extra IPC.** The read shares a rotation stop with the preset
  name, and a level that does not declare it reads nothing at all.

Without this, adding a child level to a module that already follows the played
pad would *cost* that behaviour — the grid would sit on the instance the picker
last chose. With it, the declaration is purely additive.

#### Copying and clearing an instance — hold Copy or Delete, then pick

A drum rack's oldest gesture: hold **Copy**, hit a pad, hit another, and the
second now sounds like the first. The knob grid offers it to any child level,
once the module has claimed the buttons (`capabilities.claims_edit_ccs`; Move
keeps them otherwise):

- **Hold Copy** on an instance's page: that instance is the source. Every
  instance that becomes focused while Copy is held — a pad hit through
  `child_index_param`, or a pick from the instance list — is pasted into.
- **Hold Delete**: every instance that becomes focused is cleared.
- **Undo** puts back the last instance overwritten (one level).

What is copied is the level's **`child_copy_keys`**, in declared order (that
is also the write order, so list the sample first), or the level's own params
when none are declared. Declare the list: "what the page shows" is a weak
default. A pad's level-affecting params with no cell — a gain, a velocity
depth — would be skipped and the copy would be quieter than its source, and
a key that is a *pointer* (a position within this pad's folder, an identity
like its note) must not be copied at all.

```json
"pads": {
  "child_prefix": "pad", "child_count": 32,
  "child_index_param": "ui_current_pad",
  "child_copy_keys": ["sample", "start", "end", "transpose", "gain", "volume", "pan"],
  "knobs": ["start", "end", "transpose", "volume", "pan"]
}
```

Clear writes each key's declared `default`; a key without one is left alone,
and a filepath without one is written `""`. A key whose read does not complete
cancels the whole operation — a copy missing one key would leave the target's
own value in place and still report a paste — so declare keys the module
actually serves. The focused instance itself is
not touched by Delete going down — only the instances you pick while holding
it — so a pad already on screen is cleared by picking another first.

### Declaring your performance surface

A sequencer driving your module — movy is the live case — has to lay out Move's
pads before it can draw anything, and until now it could not ask you: a drum
module wants a rack where one pad is one voice and hitting a pad is how you pick
what to edit, a synth wants a chromatic keyboard, and nothing in `module.json`
or `ui_hierarchy` said which. So it kept a private table instead — a
`movy_config.json` per module, 14 bundled configs and a four-module override
list — in which `padScoping.concreteKeyTemplate` is a verbatim re-spelling of
`child_key_template`. Two optional declarations at the top of `ui_hierarchy`
replace that table for every consumer at once.

#### `pad_layout` — say it, because nobody can work it out

```json
{ "pad_layout": "drums", "levels": { } }
```

`"drums"` or `"chromatic"`. **Absent is a distinct third state meaning you have
not said** — which is where all 100 captured fleet modules sit today. Absent is
not a synonym for chromatic: a consumer picks its own default and is never told
you are melodic when you have not said, so a sequencer can keep a bundled
fallback for an undeclared module without that fallback ever overriding a real
declaration. An unrecognised string is also unspecified, not a licence to
guess. Same tri-state discipline the param channel already enforces between
`null` and `""`.

**The layout is never inferred from the presence of notes, and you must not
rely on it being.** Declaring notes is not declaring a layout. A sampler with
key zones, a multitimbral synth and a chord module all legitimately carry notes
on melodic per-zone pages, and a consumer that read "has notes" as "is a drum
rack" would seat every one of them as one. Notes describe *voices*; `pad_layout`
describes the *surface*; the two axes never imply each other. `"drums"` with no
voices declared is legal (a rack whose pages are not published yet), and
`"chromatic"` with a note on every zone page is legal and correct.

### Where the hierarchy must live

It lives in `ui_hierarchy` rather than in `module.json` capabilities so that a
module whose answer depends on what is loaded — an sfz player, a slicer: drums
or melodic according to the kit — can serve it from `get_param` and change it.
**Where you put it depends on your `component_type`, and for a sound generator
there is only one choice.** The chain host calls `parse_ui_hierarchy_cache` for
audio FX and MIDI FX only (`chain_host.c:337`, `:705`, `chain_midi.c:317`), so
those two may declare a fixed hierarchy in `module.json` and never implement
`get_param("ui_hierarchy")`. **A sound generator's `module.json` hierarchy is
never read** — `synth:ui_hierarchy` goes straight to the plugin
(`chain_host.c:1755`), with no fallback. If you are writing a synth, serve it
from `get_param` or it does not exist.

This is easy to get wrong because the declaration looks identical either way,
and a synth that declares one in `module.json` gets no error — it is simply
ignored, and the grid plans from `chain_params` as though you had declared
nothing.

#### Voices: a level that declares `note` is a voice; one that does not is a page

**The sibling shape** — one level per voice, each differently shaped, the way
9W9 / 6W6 / 8W8 / CW78 are built. `reverb` declares no note, so it is a page,
not a voice: it is navigable and it sounds nothing. That distinction is the
whole point. Those four modules are on movy's override list precisely because
their private configs put a pad on every bank *including* the ones with no
voice behind them, and "every bank is a voice" collapses the module to a single
page.

```json
{
  "pad_layout": "drums",
  "focus_param": "ui_voice",
  "levels": {
    "root": { "params": [
      { "level": "bass_drum", "label": "Bass Drum" },
      { "level": "snare",     "label": "Snare" },
      { "level": "reverb",    "label": "Reverb" }
    ] },
    "bass_drum": { "name": "Bass Drum", "note": 36, "role": "kick",  "knobs": ["tune", "decay"] },
    "snare":     { "name": "Snare",     "note": 38, "role": "snare", "knobs": ["tune", "snap"] },
    "reverb":    { "name": "Reverb", "knobs": ["size", "mix"] }
  }
}
```

Two voices — `bass_drum` (index 0) then `snare` (index 1), in `root`'s nav-link
order, which is the order the user sees and the order a rack is seated in. A
voice level `root` does not link is **appended** after the linked ones in
`levels` declaration order rather than dropped: a voice reachable only from a
sub-level still needs a stable index, and dropping it would make two consumers
disagree about the same list while both looked correct.

**The template shape** — interchangeable instances behind one key template, the
way mrdrums and po32-drum are built. The note map hangs off the same child
level you already declare:

```json
{
  "pad_layout": "drums",
  "levels": {
    "root": { "params": [{ "level": "pads", "label": "Pads" }] },
    "pads": {
      "child_count": 4,
      "child_label": "Pad",
      "child_key_template": "p{index}_{key}",
      "child_index_base": 1,
      "child_index_digits": 2,
      "child_index_param": "ui_current_pad",
      "child_notes": [36, 38, 42, 46],
      "child_names": ["Kick", "Snare", "Closed Hat"],
      "child_roles": ["kick", "snare", "hat", "hat"],
      "knobs": ["vol", "pan", "tune", "decay"]
    }
  }
}
```

Four voices: `Kick`/36, `Snare`/38, `Closed Hat`/42, and `Pad 4`/46 — the
fourth name falls back **per item** to the generated `child_label` + index, so
naming your first three pads is an improvement rather than a trade. The
generated number honours `child_index_base` (hence "Pad 4" for the fourth
instance under `child_index_base: 1`) while `child_names` and `child_notes` are
indexed from **0**, in declaration order, always.

**Your rack may be `root` itself.** Nothing requires a child level to sit
behind a nav link from `root` — mrdrums declares its 16 pads *on* `root`, and
that is the fleet's flagship template-shape drum module:

```json
{
  "pad_layout": "drums",
  "levels": {
    "root": {
      "name": "Pads",
      "child_count": 16,
      "child_label": "Pad",
      "child_key_template": "p{index}_{key}",
      "child_index_base": 1,
      "child_index_digits": 2,
      "child_index_param": "ui_current_pad",
      "child_note_base": 36,
      "knobs": ["vol", "pan", "tune", "decay"]
    }
  }
}
```

Sixteen voices, `Pad 1`/36 … `Pad 16`/51. `child_note_base` is the contiguous
form: instance *i* in declaration order plays `base + i`. Use `child_notes`
when the map is sparse; it wins over `child_note_base` wherever both are
declared.

#### The fields

| Field | Where | Purpose |
|---|---|---|
| `pad_layout` | hierarchy top level | `drums` \| `chromatic`; absent = unspecified, and unspecified is not chromatic |
| `note` | a level | the MIDI note this level's voice plays; a level with none is a page |
| `role` | a level | free-form hint (`kick`, `hat`); **no host behaviour depends on it** |
| `child_note_base` | a child level | instance *i* plays `base + i` |
| `child_notes` | a child level | sparse per-instance notes; wins over `child_note_base` |
| `child_names` | a child level | per-instance names; falls back **per item** to `child_label` + index |
| `child_roles` | a child level | per-instance roles, same free-form rule as `role` |
| `child_press_param` | a child level | a param the knob grid writes `"1"` to when a **finger** hits a pad while this component is on screen — see *Live presses* below |

#### A `note` is a MIDI NOTE, never a pad id

Move's own surface reports **pad identifiers** on cable 0 — pad 1 is 68 — and
those are not what you declare. A chain slot never sees them: it is fed the
TRACK's output, so what reaches your `on_midi` is the note the track plays
(36 for a drum track's first pad, a scale note for a melodic one). Declaring
the pad id instead makes a voice that can never match anything the module
receives, and the symptom is silent — the pads simply do nothing, with no error
anywhere.

The distinction is easy to lose because an **overtake** tool does see cable 0:
it owns the surface. That is exactly why the note belongs on this side. You say
"this voice plays note 38", and the consumer decides which pad to put it on —
movy seats its own grid, a sequencer seats its own, and an external keyboard
needs no seating at all. Declaring pad ids would invert that and bake one
controller's geometry into every module that ever declares a voice.

`synth:last_note` is the same fact from the host side: it records what the
SYNTH received, so it is directly comparable to a declared `note` and never to
a pad id. It is a diagnostic — **nothing navigates on it**, for the reason
under "Why there is no note-based fallback" below.

| `focus_param` | hierarchy top level | a param naming the focused voice: a **level name**, optionally prefixed `"<count>:"` |
| `focus_press_param` | hierarchy top level | the sibling-shape spelling of `child_press_param` — see *Live presses* below |

`role` is a **free string** and deliberately not an enumeration. It is a hint a
consumer may use to colour or seat a rack it has never seen, and one that does
not recognise a value ignores it. Constraining it would mean maintaining a
percussion vocabulary inside the host for a field the host never reads.

**Size.** `chain_params` over 64KB will not load, and `ui_hierarchy` shares
that budget. Sixteen `child_names` is nothing; 200 of them plus 200
`child_roles` is worth counting before you ship.

#### Which voice is focused — one live input, and you choose it

A consumer showing a per-voice page needs to know which voice is focused, and
to keep in step when *you* move that focus (a pad press, a preset load, an
auto-select). **YOU own that fact. Nothing infers it from what is played.**

| You declare | Input read | Resolved by |
|---|---|---|
| `child_index_param` (template shape) | `<prefix>:<child_index_param>` — your own instance numbering | instance → voice index |
| `focus_param` (sibling shape) | `<prefix>:<focus_param>` — a **level name** | level name → voice index |
| neither | nothing is read | the grid does not follow |

**Declaring neither is a valid choice**, not a gap: your voices are still
declared, so a sequencer can lay out pads and the header minimap still works —
the grid simply does not move on its own.

##### Why there is no note-based fallback

There used to be a third row here: the host would follow `synth:last_note`, the
note it last saw reach your synth. It is gone, and the reason is worth stating
because it is not obvious. **A SEQUENCER PLAYS NOTES.** With a pattern running,
every hit is a note, so the page changed on every drum in the bar — the editor
was unusable exactly while you listened to the thing you were editing. "The pad
you HIT" is a gesture; "the note that SOUNDED" is a different fact and cannot
stand in for it.

Nor can the two be separated where it mattered: a pad press and a clip both
reach your synth through Move's MIDI_OUT echo, tagged identically. Cable 0 does
carry real presses — the shim routes them to the focused slot — but only for a
module declaring capture rules, and a module able to do that is equally able to
publish a focus param.

`synth:last_note` is still served (see `docs/CHAIN.md`) and is a reasonable
thing for a sequencer to ask. **Nothing navigates on it.**

##### Live presses — a vouch, never a pad id

The follow above moves the grid to the voice **you** say is focused. For a
drum module the voice you want focused is the pad you just **hit**, and that
is the one fact the module cannot get on its own: Move turns a pad press into
an ordinary note before playing it, so by the time it reaches `on_midi` a hit
and a sequenced note are the same bytes — same status, channel, note and
source (measured on device). Capture rules would tell them apart, but they
take the pad away from Move, which is the opposite of what a drum rack wants.

The knob grid still sees the raw pad event. So a level may ask to be told:

```json
"pads": {
  "child_count": 16, "child_key_template": "p{index}_{key}",
  "child_index_param": "focused_pad",
  "child_press_param": "live_press",
  "knobs": ["vol", "pan", "tune"]
}
```

While the grid shows a component with such a level (or a `focus_press_param`
at the top of a sibling-shape hierarchy), the host forwards Move's hardware
pad notes to itself **passively** — nothing is blocked, the pad still plays —
and on each press writes `<prefix>:<child_press_param> = "1"`: *a finger did
that.* Note-on only, one write per press.

**It is a vouch, not a pad id.** The host does not say *which* pad, because
the pad-to-note map is Move's (drum layout, octave, a track's own transpose),
and a module told "pad 68" could only ever address the sixteen pads of one
bank, mis-strided. The module pairs the vouch with the note it receives
itself, in either order — the two cross a process boundary and arrive a few
milliseconds apart — inside a short window, and moves `child_index_param` to
that pad. A vouch with no note inside the window is dropped; a note with no
vouch is a sequenced note and moves nothing. That is the whole contract, and
it is why `child_index_param` stays the single source of truth: the host
never writes the index, it only reports the gesture.

Declaring neither costs nothing: the shim never forwards a pad for you and
no write is made. The list editor does not report presses; only the grid does.

##### A focus answer may carry a CHANGE TOKEN

Your focus param may answer either form:

```
snare        the level, and nothing else
17:snare     a monotonic hit COUNT, then the level
```

**Prefer the second.** The grid acts on a CHANGE, not on a value — otherwise it
would drag you back to the focused voice on every rotation stop and you could
never navigate away. But that means a repeat of the same answer does nothing,
and a repeat is exactly what a second hit on the pad you are already editing
looks like. Hit the kick, browse to Reverb, hit the kick again: with a bare
name you stay on Reverb, because the answer never changed. The count is the
only thing that records the *event*.

9W9 has published `"<count>:<level>"` from `ui_focus_level` since before this
contract existed, for exactly this reason. Both forms are accepted; a bare name
behaves as it always has.

The two guarantees carried over from `child_index_param` hold for all three
inputs. **A read that does not answer never moves the focus** — empty,
non-numeric, an unknown level name or an out-of-range index is ignored rather
than treated as voice 0. And **it costs no extra IPC**: the read rides a
rotation stop the grid already takes.

### Example: Chord MIDI FX Hierarchy

```json
{
  "levels": {
    "root": {
      "name": "Chord",
      "params": [
        {"key": "type", "name": "Type", "type": "enum",
         "options": ["none", "major", "minor", "dim", "aug", "sus2", "sus4", "power", "octave"]},
        {"key": "inversion", "name": "Inversion", "type": "enum",
         "options": ["root", "1st", "2nd", "3rd"]},
        {"key": "strum", "name": "Strum", "type": "int", "min": 0, "max": 100}
      ],
      "knobs": ["type", "inversion", "strum"]
    }
  }
}
```

## Chain Parameters (Knob Mappings)

Modules can expose quick-access knob mappings via `chain_params`. This can be defined statically in `module.json` or dynamically via `get_param("chain_params")`.

### Static Definition (module.json)

For modules with fixed parameters, define in capabilities:

```json
{
  "capabilities": {
    "chain_params": [
      {
        "key": "cutoff",
        "name": "Cutoff",
        "type": "int",
        "min": 0,
        "max": 127,
        "default": 64
      },
      {
        "key": "type",
        "name": "Filter Type",
        "type": "enum",
        "options": ["lowpass", "highpass", "bandpass"],
        "default": "lowpass"
      }
    ]
  }
}
```

### Dynamic Definition (get_param)

For modules with state-dependent parameters:

```c
int get_param(void *instance, const char *key, char *buf, int buf_len) {
    if (strcmp(key, "chain_params") == 0) {
        const char *json = "["
            "{\"key\": \"cutoff\", \"name\": \"Cutoff\", \"type\": \"int\", \"min\": 0, \"max\": 127, \"value\": 64},"
            "{\"key\": \"resonance\", \"name\": \"Resonance\", \"type\": \"int\", \"min\": 0, \"max\": 127, \"value\": 32}"
        "]";
        strncpy(buf, json, buf_len);
        return strlen(json);
    }
    return -1;
}
```

#### Pattern: a knob whose options depend on another selection

*"Select a folder, then turn a pot through the wavetables in it."* This works
today; nothing needs adding to the host. Reported as impossible by a module
author, so it is written down here.

**Why a `filepath` cannot do it.** `type: "filepath"` is **opaque**: the grid can
*open* it but never *turn* it, on purpose — turning would write nonsense into a
path. A knob asking to drive a filepath is asking for a control the host has
classified as un-turnable. That is usually the whole reason this looks impossible.

**The shape that works:**

1. Declare the dependent control as `type: "enum"` with an `options` array
   holding the current folder's entries. It becomes turnable *and* divable —
   hold the knob and click opens a scrolling picker, which is what you want past
   a handful of entries.
2. Serve `chain_params` from `get_param` (dynamic, above) rather than a static
   string, so the option list can change.
3. Offer the folder as its own level with `items_param` / `select_param`.

**The host re-reads your contract when the user chooses.** Committing an items
selection arms a settle deadline; once your answer stops changing, the host
re-reads `chain_params` / `ui_hierarchy` and re-plans the pages, so the knob
steps the new folder's list. It is throttled — the deadline re-arms per detent
and two agreeing readings are required — so spinning a folder list costs about
five contract reads in total, not one per step.

**The obligation: do not scan the filesystem to answer.** `get_param` and
`set_param` are the SPI audio callback (see the threading section). Scan on your
own `SCHED_OTHER` worker when the folder changes, publish the result by pointer
swap, and let `get_param` only *format* an already-cached list. A module that
scans a directory inside `get_param` pays that cost **once per repaint**.

**Limits to design against:**

| Limit | Value | What happens past it |
|---|---|---|
| `MAX_ENUM_OPTIONS` (`chain_internal.h`) | 128 | The knob grid still lists them (JS parses the JSON itself), but the chain host's C-side knob-mapping and modulation tables truncate — the picker works while CC mapping quietly does not |
| `chain_params` string | 64 KB (`SHADOW_PARAM_VALUE_LEN`) | The read fails; see the three-answers rule |
| `chain_params` entries (`MAX_CHAIN_PARAMS`) | 256 | Entries past the 256th are dropped from the chain host's table. The knob grid still shows them, but automation lanes, LFOs and knob mapping find no metadata for them. **Order matters**: declare every key a hand or a lane can turn within the first 256, and put remote-only keys after |

Keep a folder under 128 entries, or paginate it into sub-levels.

And the enum wire rule still applies: index in, index out — or names both ways
with `options_as_string: true`. A module that already resolves an index into its
scan list should report the index and declare nothing.

### Parameter Types

Use the canonical type list in `Shadow UI Parameter Hierarchy -> Parameter Types`.
For `chain_params`, the same types apply, and `default`/`value` can be used to provide initial values.

#### `filepath` in module.json

Use `type: "filepath"` in `capabilities.chain_params` to let Shadow UI open a reusable file browser.

```json
{
  "capabilities": {
    "chain_params": [
      {
        "key": "sample_file",
        "name": "Sample File",
        "type": "filepath",
        "root": "/data/UserData",
        "start_path": "/data/UserData/UserLibrary/Samples",
        "filter": ".wav",
        "default": ""
      }
    ]
  }
}
```

`filepath` fields:

- `key` (required): Parameter key passed to `set_param`.
- `name` (required): Label shown in Shadow UI.
- `type` (required): Must be `"filepath"`.
- `root` (optional, recommended): Absolute folder where browsing starts and is constrained.
- `start_path` (optional): Absolute folder or file path used as the initial location when current value is empty.
- `filter` (optional): File extension filter as a string or array, for example `".wav"` or `[".wav", ".aif"]`.
- `live_preview` (optional): When true, moving the file-browser cursor over files temporarily sets the parameter to that file until the user confirms or cancels.
- `browser_hooks` (optional): Event hooks to run additional parameter writes at browser lifecycle points. Supported keys: `on_open`, `on_preview`, `on_cancel`, `on_commit`.
- `default` or `value` (optional): Initial absolute path. If the path exists and is inside `root`, the browser opens to the parent folder and highlights the file.

Behavior notes:

- Selected files are stored as absolute paths.
- Initial browser location priority is: current/default value, then `start_path`, then `root`.
- If the chosen start location is missing, invalid, or outside `root`, the browser falls back to `root`.
- With `live_preview: true`, preview changes are temporary: Back cancels and restores the original value, Click commits the highlighted file.
- `browser_hooks` action format is `{ "key": "<param>", "value": "<string>", "restore": true|false }`. Non-prefixed keys are resolved against the active component prefix.
- `browser_hooks` supports value placeholders: `$path`/`$selected_path` and `$filename`/`$selected_filename`.
- For pad samplers, you can suspend auto-pad switching while browsing by adding `{"key":"ui_auto_select_pad","value":"off","restore":true}` to `browser_hooks.on_open`.
- Example user sample file path: `/data/UserData/UserLibrary/Samples/Drums/Kick01.wav`.

#### `wav_position` in module.json

Use `type: "wav_position"` for numeric position/trim controls with waveform visualization in edit mode.

`wav_position` fields:

- `key` (required): Parameter key passed to `set_param`.
- `name` (required): Label shown in Shadow UI.
- `type` (required): Must be `"wav_position"`.
- `display_unit` (optional): `percent`, `ms`, `sec`/`s` (default `percent`). In `percent` mode values are stored internally as normalized `0..1` and displayed as `0..100%`.
- `mode` (optional): `position`, `start`, `end` (legacy aliases: `trim_front`, `trim_end`).
- `filepath_param` (recommended): Key of the linked filepath parameter containing the WAV source.
- `min`, `max`, `step` (optional): Numeric range and increment for editing. Defaults: `percent` uses `0..1` with `step: 0.01`; `ms` uses `step: 1`; `sec` uses `step: 0.01`.
- `shift_increment_multiplier` (optional): Multiplier for Shift fine-step (default `0.1`; alias `shift_step_multiplier`).

Behavior notes:

- Waveform view opens only while the parameter is in edit mode.
- `mode: start` and `mode: end` use side-aware waveform rendering for trim workflows.
- On filepath selection commit, empty linked `mode: end` params are initialized to file end (`1.0` internal / `100%` displayed in percent mode, WAV duration for `ms`/`sec`).

#### `canvas` in module.json

Use `type: "canvas"` to open a module-defined fullscreen canvas UI from the hierarchy editor.

`canvas` fields:

- `key` (required): Parameter key passed to `set_param`.
- `name` (required): Label shown in Shadow UI.
- `type` (required): Must be `"canvas"`.
- `display_value_type` (optional): `string`, `int`, `float`, or `percent` formatting for value display.
- `canvas_script` (optional): Script path relative to module root (default `canvas.js`), supports `file.js#overlay_name`.
- `canvas_overlay` (optional): Named overlay object selector (aliases: `canvas_target`, `overlay`).
- `show_footer` (optional): Show/hide footer in canvas view (default `true`; alias `showfooter`).
- `show_value` (optional): Show/hide parameter value in hierarchy and canvas footer (default `true`; alias `showvalue`).
- `enterable` (optional): The canvas has navigation inside it — see below (default `false`).
- `page_first` (optional, with `as_page`): Plan this page BEFORE its level's knob grid instead of after it (default `false`). For a module whose drawn page is what you open it for — a browser — so it is the page you land on. It still carries the level's knobs.
- `extra_keys` (optional): Up to four additional parameter values used by an authored canvas page or bounded fullscreen live feed. An `as_page` canvas reads them on the page's staggered rotation **even when its level has no knobs**, so a knobless canvas page still draws live values. Hosts before this change read them only on a page carrying a knob.
- `fullscreen_live_ms` (optional): In fullscreen mode, refresh declared `extra_keys` at this interval and call `onValues(ctx, { values, nowMs })`. Clamped to at least 50 ms; omit it for no fullscreen reads. Keys are read one per tick and delivered together; a read that did not complete is `null`.

Behavior notes:

- Clicking the parameter enters a dedicated fullscreen canvas view.
- Set `show_value: false` for button-style canvas entries that should not show a value.
- The loaded script should expose `globalThis.canvas_overlay` (or `globalThis.canvas_overlays`) with hooks such as `onOpen`, `onMidi`, `onValues`, `tick`, `draw`, `onClose`, `onExit`.
- `draw` and `tick` still receive no parameter accessors. Use the bounded
  `onValues` payload instead of reading on the draw path.

##### `enterable`: a canvas you navigate, not just look at

By default a canvas gets the jog **wheel** and the knobs, while the host keeps
the jog **click** and **Back** as the two ways out. That suits a visualiser you
glance at and leave — a scope, a meter, a waveform.

It does not suit anything **nested**. A file browser needs "enter this folder"; a
settings menu needs "open this submenu"; and the only gesture that means enter
is the one the host spends on leave. So a canvas cannot express a hierarchy
unless it says it has one:

```json
{ "key": "browse", "name": "Browse", "type": "canvas",
  "canvas_script": "browser.js", "enterable": true }
```

With `enterable: true`:

- **the jog click is yours.** It arrives at `onMidi` as an ordinary CC like the
  wheel does. Nothing else changes about input.
- **Shift+jog closes the canvas** and keeps paging — the guaranteed way out, not
  yours to intercept, and not something to design around. It is there for when
  your navigation goes wrong, or when someone four levels in wants out.
- **`ctx.measureText(text)`** returns the drawn width of a string in the device
  font, for laying out your own chrome. Available on the draw path; it is a
  glyph-table sum, not a round trip.

**On fonts:** `ctx.print` draws in the device's 5×7. The host's own chrome — hint
rows, headers, knob labels — is drawn in a 4×5 the canvas does not expose, so a
footer you draw in the default font is legible but visibly foreign. If you want
your chrome to match, **carry the font**: the table is data and the blitter needs
only `fillRect`, which you already have. `schwung-dr32`'s `browser.js` does
exactly this in about a hundred lines. That keeps a screen you own drawable by
you alone, rather than pending a host release.
- **`ctx.shiftHeld()`** tells you whether Shift is down. Ask it rather than
  watching CC 49: the host reads Shift from shared memory and the CC does not
  reliably reach a canvas. Available on the draw path, so a module drawing its
  own footer can advertise the escape hatch only while it is live.

If you draw your own chrome, set **`show_footer: false`** on the param and the
host draws nothing at all — the screen is yours, including the bottom rows.
- **Back asks you first**, through a `handleBack(ctx)` hook:

```javascript
globalThis.canvas_overlay = {
    handleBack(ctx) {
        if (atTopLevel()) return false;   // "I'm at my top" -> the host closes
        goUpOneLevel();
        return true;                      // "I handled it"  -> you stay inside
    },
    onMidi(ctx, msg) { /* the click is in here now */ },
    draw(ctx) { /* ... */ },
};
```

So you implement a way **up**, never a way **out**: return `false` (or omit the
hook) once you have run out of levels and the host does what it would have done
anyway. A hook that throws disables the overlay and cannot consume the press, so
a script that dies mid-navigation still leaves on the next Back.

Holding Back is not required, and there is no special escape gesture. A canvas
that wrongly claims Back forever holds it on its own screen only — changing
track, swapping the module and leaving the editor all take the user out without
consulting it.

##### Leaving, and hearing the pads

Two more things an enterable canvas can do.

**`ctx.close()`** dismisses the screen from inside a gesture. Use it when the
job is finished — picking the sample *is* leaving a sample browser, and making
the user press Back afterwards is one gesture too many on the commonest path.
It is not available from `draw` or `tick` (a screen must not tear itself down
mid-render), and a host that predates it simply leaves the canvas up, so guard
with `typeof ctx.close === "function"` if you care about older hosts.
The close happens when your hook **returns**, not inside the call, so it is
safe from `handleBack` too — return whatever you like after it; the host leaves
exactly once.

**`wantsPads: true`** on the overlay asks for hardware pad notes (68–99):

```javascript
globalThis.canvas_overlay = { wantsPads: true, onMidi(ctx, msg) { /* ... */ } };
```

Opening a canvas leaves the knob grid, and the grid is what normally reconciles
pad observation — so without this a canvas hears knob touches but not pads.
It is **passive**: the pad still plays, and your screen is told as well. That
matters for an audition, where the point of hitting the pad is to hear what you
just loaded at the velocity you hit it with. The note is the raw pad number,
which a sequencer cannot produce, so it means "a finger hit this pad".

##### `enterable` on an `as_page` canvas: your page becomes a door

The same flag on a page (`as_page: true`) makes that page a **door** — the host
concept menus, preset browsers and items lists already use. It is not entered on
arrival: you page onto it normally, the bracket frame shows it can be entered,
and a click goes in.

While entered, the jog and the click are delivered to your `onMidi` as **CC 14**
and **CC 3** — the bytes the hardware actually sends — so one script serves a
page and a fullscreen dive without knowing which it is on. Back takes the same
`handleBack` contract, so one hook means one thing on both routes.

The eight knobs **stay with the level**, entered or not, exactly as they do
inside every other door. A page that wants them will need a future
`claims_knobs`; nothing has needed it yet.

Three things worth knowing before you declare it:

- **`enterable` + `preset_browser` is refused.** A preset page is already a door
  with every control spoken for — the wheel browses, the knobs stay on the level
  so the sound is still editable while you browse, and click and Back are its own
  enter and exit. Declaring both leaves the page not enterable rather than
  silently choosing a winner.
- **Shift+click still opens the section picker** from inside a door, so a page
  is never somewhere a user can be stuck.
- **Shift+jog pages out**, of a door and of a fullscreen dive alike, and is
  never offered to your module.

- **`state` is shared between your hooks and `drawPage`**, per slot: what
  `onMidi` puts in `ctx.state` arrives as `drawPage`'s `state` field. The hook
  `ctx` carries the same non-drawing methods as a dive's (`getParam`,
  `setParam`, `getValue`, `setValue`, `measureText`, `shiftHeld`, `now`,
  `random`, `close`), so one script serves both routes.
- **`ctx.openTextEntry({ title, initial })` (a page's hooks only)** opens the
  host's on-screen keyboard over the page, for a search or a name. It opens when
  the hook returns, and the answer comes back through the page's
  **`onTextEntry(ctx, { text, cancelled })`** hook with a fresh ctx (so it can
  `setParam`). Cancelling answers too, with `text: null`. It returns `false`
  (and opens nothing) when the keyboard is already up. A fullscreen dive has no
  keyboard: it draws over the page, not over a dive.
- **`ctx.openFileInTool(path, toolId)` (a page's hooks only)** opens a file in an
  installed Tool module — a downloaded WAV in `waveform-editor`, say. It is
  queued and run on the next tick (starting a tool takes the screen, which must
  not happen mid-gesture), and the knob grid is left first. Returns `false`
  when the tool is not installed.

See `CANVAS_PAGES.md` for the model this belongs to.

#### Custom widgets (`drawCell`)

A canvas overlay can also draw **inside a knob cell**, not only fullscreen. Same
file, same hooks object, two scales: `drawCell` paints one knob box in the grid,
and `draw` paints the fullscreen view you dive into from that same cell.

Declare the kind in `chain_params`, on the existing `viz` field — `viz` is an
object, so the namespace goes on its `kind`:

```json
{ "key": "drive", "name": "Drive", "type": "float",
  "viz": { "kind": "custom:mymeter" } }
```

Grouped widgets work exactly as built-in ones do; the kind may sit on any member:

```json
{ "key": "x", "name": "X", "type": "float", "viz": { "group": "pad", "role": "x", "kind": "custom:xy" } },
{ "key": "y", "name": "Y", "type": "float", "viz": { "group": "pad", "role": "y" } }
```

Then export three things from your `canvas.js` overlay:

```javascript
globalThis.canvas_overlay = {
    widgetKind: "custom:mymeter",
    widgetNominal: { w: 17, h: 15 },   // optional; only sprites need it

    drawCell(ctx, { values, group, metaIndex, anim, nowMs, baseValues }) {
        const v = Number(values[group.keys[0]]) || 0;
        ctx.fillRect(0, 0, Math.round(ctx.width * v), ctx.height, 1);
    },

    draw(ctx) { /* the fullscreen view, as before */ },
};
```

##### Declaring more than one widget

A module may supply several widgets. `widgetKind` is the single-widget spelling
and is unchanged; `widgetKinds` is the plural, in either of two forms:

```javascript
globalThis.canvas_overlay = {
    /* several names, ONE drawer -- right when they are one drawing at two
     * crops, told apart by group.keys[0] */
    widgetKinds: ["custom:face", "custom:mouth"],
    drawCell(ctx, { values, group }) { /* branch on group.keys[0] */ },
};
```

```javascript
globalThis.canvas_overlay = {
    /* a drawer EACH -- right when the widgets are unrelated, and the only form
     * that lets each carry its own nominal */
    widgetKinds: {
        "custom:meter": (ctx, o) => { /* ... */ },
        "custom:mode":  { draw(ctx, o) { /* ... */ }, nominal: { w: 17, h: 15 } },
    },
};
```

Both forms may be combined with `widgetKind`. A kind that cannot be registered —
no drawer, or a name outside the `custom:` namespace — is **named in
`debug.log`** rather than dropped: a declared widget that never registers falls
through to a built-in, which looks completely correct, so the log line is the
only way to find out the picture is not yours.

##### A widget that needs a value with no cell on the page

A widget is handed the page's value map and cannot read. So a picture that
depends on a value with **no cell on this page** — the vowel of *which*
character, a ratio against *which* base — has to name it:

```json
{ "key": "vowel", "type": "float", "min": 0, "max": 1,
  "viz": { "kind": "custom:mouth", "extra_keys": ["face"] } }
```

The controller adds each to its value rotation as one extra stop and hands it
over in `values`, exactly like a key that does have a cell.

**One read per stop, so declare what the picture needs and nothing else.**
Capped at four: a cell asking for twenty would spend the page's whole read
budget and starve every other value on screen. An unavailable custom kind
contributes none, since its group is abandoned whole.

Without this the only way to get a fact to a widget was to give it a knob —
which is how a module ended up shipping a read-only cell that existed purely to
carry a number to the cell beside it.

**An extra key may be live.** The rotation visits each key once per pass, a few
times a second, which is fine for a name or a ratio and a slideshow for a meter
or a playhead. Declare the extra key `"live": true` in its `chain_params` entry
(see the next section) and it is also read every tick, like a live cell key:

```json
{ "key": "peak", "type": "float", "min": 0, "max": 1, "access": "read", "live": true }
```

Serve `<key>:effective` (the plain key is the fallback). The widget finds the
fresh value in `values`. The rotation still visits the key as well, so it costs
one rotation stop and counts against the cap of four, and its plain read is the
base in `baseValues` once it has come round.

A live extra key shares the one-live-read-per-tick budget
(`MOD_FAST_READS_PER_TICK`) with every other live key on the page and takes
turns with them: with N live keys each is read once every N ticks, not every
tick. Declare only what animates. An extra key that is not live reads on the
rotation only, and a host that predates this treats `live` on an extra key as a
plain extra.

`live` applies to a widget's `viz.extra_keys`; a canvas page's own `extra_keys`
read on the rotation (a key that is also a widget extra on the same page is
live). A live key makes the page's graphics see base and effective values
separately, so a fader widget on the same page draws its base marks (a sample
widget is handed them too) even though its own value is not modulated. A custom
widget is only affected if it reads `baseValues`.

##### A parameter the module drives itself

A knob is not always the only thing moving a parameter. A synth that sweeps its
own vowel from pad pressure, a step sequencer walking its own position — the
picture of that value should follow what it is *doing*, not where its knob was
left.

```json
{ "key": "vowel", "type": "float", "min": 0, "max": 1, "live": true }
```

`live` buys the treatment a chain-modulated key already gets: the module is
asked for `<key>:effective` **every tick**, rather than on the value rotation,
and graphics are handed base-merged-with-effective. The rotation comes round
about four times a second on an eight-knob page, and an animation drawn from
that is a slideshow — the per-tick refresh is the entire point. This also works
for a widget's `extra_keys`, which have no cell: see the previous section.

Serve `<key>:effective` from your `get_param`, and `<key>:base` too if you want
to save the host a fallback read. `values` stays the BASE everywhere a value is
edited, because that is what a turn changes.

**A silent slot is barely rendered.** The shim skips `render_block` on a slot
making no sound — one probe frame in 172 — so an effective value computed inside
`render_block` will appear frozen until something plays. Compute it from state
your `set_param` already holds.

**What you can draw with.** The frame context carries `fillRect`, `print`,
`textWidth`, `setPixel`, `line`, `fillCircle`, `drawCircle` and `drawArc`. All of
them are always present — they are implemented on the frame's own clipped
`fillRect` rather than delegated to the host, so there is nothing to feature-detect
and nothing that can escape your frame. `drawArc(cx, cy, r, startDeg, sweepDeg,
color)` reads angles the way a knob does: **0 at twelve o'clock, increasing
clockwise**, so a track from 210 to 510 puts its gap at the bottom. The circle and
arc are pixel-identical to the host's, so yours sits beside a built-in arc knob
without looking like a different object.

They cost more bindings than the host's single call — a filled circle is one
`fillRect` per row — which is the price of clipping being structural. Fine at cell
and card sizes; reach for a rect if you are filling something large every frame.

**The frame is not the screen.** `(0,0)` is your knob box's top-left and
`ctx.width` / `ctx.height` are the box's, not the display's. There is no accessor
that reaches absolute coordinates, and anything you draw outside the frame is
clipped away. Size everything against `ctx.width`/`ctx.height`: the same widget
is handed at least sixteen different frame sizes across the two renderers,
because the grid's row height is dynamic and a group near the right edge is
clamped.

**You get values; you cannot read them.** `drawCell`'s ctx has no `getParam` —
values arrive in the `values` argument. A param read is ~2.8 ms against a
1.68 ms whole-page render, so one read costs more than redrawing the entire
screen. (The same restriction applies to a fullscreen `draw` and to `tick`.)

**The label is not yours.** Schwung keeps drawing every cell's label, so a page
mixing custom and built-in cells stays consistent.

**One strike.** If `drawCell` throws, that widget is disabled for the session,
the throw is logged, and the built-in widget draws in its place — the page stays
correct rather than showing a hole.

**An unknown kind degrades, it does not fail.** A host that has never heard of
your `custom:` name simply doesn't claim those keys, so the built-in draws. That
is what makes a module shipping custom widgets safe on an older Schwung.

##### Generating a widget from sprite art (no JavaScript)

If your widget is a lookup — a value picks one of N pictures — you don't have to
write the drawing code. Describe the frames and run the generator:

```json
{
  "kind": "custom:mymeter",
  "nominal": { "w": 17, "h": 15 },
  "frames": [
    { "atMost": 0.5, "rows": ["#####............", "..."] },
    { "atMost": 1.0, "rows": ["#################", "..."] }
  ]
}
```

```bash
node tools/param-pages/widget_gen.mjs widgets.json > widgets.mjs
```

`rows` is `#` for a set pixel and anything else for clear. **Every frame must
match `nominal` exactly** — 1-bit art is never rescaled (it dithers into mush),
so a mismatched frame cannot be corrected at runtime and the generator refuses
it on your machine instead. Output is run-length encoded because a page holds
eight knob boxes: per-pixel blitting would cost ~1 ms of the 1.68 ms page render.

##### The reference module

`src/modules/audio_fx/widget-test/` is a working example of **all three**
module-supplied surfaces: `canvas.js` supplies the `drawCell` segmented meter on
`level`, a SECOND widget kind on `mode` (through `widgetKinds`, to show that one
module may declare several), and the fullscreen `draw`; `cards.js` supplies the
card that floats while `level` turns — and that card reads `mode` out of
`o.values`, which is the worked example of a card whose meaning lives on another
parameter. A passthrough DSP makes it a real, loadable chain FX.

Its card is also the reference for the null contract: `raw` may be null, and the
drawer prints `--` with **no bar** rather than a bar at zero, because a bar at
zero is indistinguishable from a genuine zero.

**It does not ship.** Like `gesture-test` and `sysex-test` it is a hardware
fixture, built and packaged only on request:

```bash
SCHWUNG_BUILD_TEST_MODULES=1 ./scripts/build.sh
./scripts/install.sh local --skip-modules --skip-confirmation
```

Then add **Widget Test** as an audio FX and look at the Level knob.

Note that the gate covers both halves. Compiling the `.so` conditionally is not
enough on its own — `build.sh`'s generic copy step collects every `module.json`
under `src/modules/`, so a fixture also has to be scrubbed from `build/` when
the gate is off. A `module.json` shipped without its `.so` still appears in the
FX picker, and a chain slot pointing at a module that cannot load is restored on
every boot. `tests/host/test_test_fixtures_not_shipped.sh` pins both halves.

#### Custom UI pages (`as_page`)

A `type: "canvas"` param is a CELL you click to dive into a fullscreen view.
Add `as_page` and it becomes a **page in the level's jog rotation** instead,
carrying that level's own knobs:

```json
{ "key": "face", "name": "Face", "type": "canvas",
  "canvas_script": "canvas.js", "as_page": true, "show_value": false }
```

If the drawing needs a read-only value that is not one of the level's knobs,
declare it with `extra_keys`. Those values are added to the page's staggered
read rotation without becoming visible or turnable cells:

```json
{ "key": "activity", "name": "Activity", "type": "string", "access": "read" }
{ "key": "face", "name": "Face", "type": "canvas",
  "canvas_script": "canvas.js", "as_page": true,
  "show_value": false, "extra_keys": ["activity"] }
```

**Nothing hides `activity` and nothing needs to.** A param earns a cell by being
in a level's `knobs`; one that is only ever named by `extra_keys` has no cell to
suppress. (There is no `hidden` field — the planner honours `visible_if` and
nothing else, so a `"hidden": true` would be read by no one.)

```javascript
globalThis.canvas_overlay = {
    drawPage(ctx, { values, base, keys, touched, nowMs, preset, state }) {
        /* ctx is frame-scoped to the BODY BAND. (0,0) is its top-left. */
    },
};
```

- **It is reached by paging, not by diving**, and the canvas key gets no cell of
  its own — so it does not also appear as an orphan overflow page.
- **The eight encoders work**, doing exactly what they do on that level's grid.
  You write no input code: the page carries the same keys.
- **It animates.** The host redraws every tick and the page's keys are already
  in the read rotation, so `values` is fresh at no extra cost. `nowMs` is a wall
  clock for anything driven by time.
- **The chrome is the host's.** You are handed the band the eight cells would
  have occupied — the header (including the touch strip while a knob is held),
  the bank bar and the footer are drawn around you. You cannot paint over them
  and you should not draw any of your own.
- `values` carries live values merged over the base; `base` is the knob
  positions, for a page that wants to show both.
- `extra_keys` is **capped at four**, the same cap and the same reason as a
  widget's `viz.extra_keys` above: one read per stop, so a page asking for
  twenty would spend its whole read budget here and starve the knobs it is
  drawn beside. A key that already has a cell on the page costs nothing extra —
  it is already in the rotation and is skipped.
- **One strike**, as everywhere else: a `drawPage` that throws is retired for
  the session and the body is left empty under a normal page.

Internally a custom page is an ordinary knobs page carrying a drawer, not a new
page kind — which is why every knobs-page behaviour (reads, turns, touch,
announce) applies to it unchanged.

##### A custom page as the level's preset browser

If the level declares the preset triple (`list_param` / `count_param` /
`name_param`), add `preset_browser` and the custom page **becomes** that browser
rather than a second page beside it:

```json
{ "key": "face", "name": "Face", "type": "canvas", "canvas_script": "canvas.js",
  "as_page": true, "preset_browser": true, "show_value": false }
```

Same jog, same enter/exit, same announcements — and it is emitted first, so it
is what you land on. `drawPage` additionally receives
`preset: { name, index, count, entered }`, because what is being browsed is not
a parameter and no read would find it.

Use it when a picture is a better picker than a row of text — a face per
character, a waveform per sample. Two pages, one showing the thing and one
naming it, are two doors onto the same choice.

#### The parameter card (`card_script`)

A `drawCell` widget replaces one cell's graphic. A **card** is the other surface:
a picture that floats over the whole page while a knob is held or has just been
turned, and is gone the moment you let go. Use it when a value needs more room
than a 17×15 box — a crossfade sitting between two named anchors, a feedback
amount that computes to a repeat count, a mode whose meaning is a diagram.

Declare it on the parameter, in the same `chain_params` entry the rest of the
knob comes from:

```json
{ "key": "blend", "name": "Blend", "type": "float", "min": 0, "max": 1,
  "card_script": "cards.js#blend_card", "card_w": 96, "card_h": 44 }
```

- `card_script` (required to get a card): `file.js#exportName`, spelled exactly
  like `canvas_script`. The file is resolved from the module root, and the
  export is looked up on `globalThis`.
- `card_w` / `card_h` (optional): the size you want, in pixels. Defaults are
  96×34; anything nonsense (zero, negative, NaN, a string) falls back to the
  default, and anything larger than the panel is clamped to it.

Then export the drawer:

```javascript
globalThis.blend_card = function (ctx, o) {
    ctx.print(1, 0, o.name, 1);
    ctx.print(o.w - 1 - ctx.textWidth(o.value), 0, o.value, 1);
    const v = Number(o.raw);
    if (isFinite(v)) ctx.fillRect(0, 12, Math.round(o.w * v), 6, 1);
};
```

**The card is not the screen, exactly as a widget's cell is not.** `(0,0)` is the
inside of the card — the host has already cleared it and drawn its border — and
`ctx.width` / `ctx.height` (also `o.w` / `o.h`) are that inside, not the display.
There is no accessor that reaches absolute space and nothing you draw outside
the card can land, which matters twice here: the size is per parameter, so
coordinates authored against one card are wrong on the next, and a card that
could paint past its own border would eat the page it exists to float over.
**Size everything against `o.w` / `o.h`; never write a fixed screen offset.**

**You get the value; you cannot read it.** `o.name` is the parameter's name,
`o.value` is the same formatted reading the header would show, and `o.raw` is
the wire value — **and `o.raw` may be `null`**, meaning the module did not answer
that read. Draw a word and stop when it does; a read that did not answer must
never become a picture. There is no `getParam` on this path (~2.8 ms, against a
1.68 ms whole-page render).

**You also get the rest of the page.** `o.values` is the page's value map — the
same object a cell widget is handed — for a card whose meaning depends on a
sibling: the vowel of *which* character, a ratio against *which* base, a time in
*whose* clock division. `o.nowMs` is a wall clock, for a card that animates
during the gesture that raised it. The null rules are identical: a sibling may
be missing or `null`, and an absent one must not become a picture either.

Without `o.values` such a card had no route to that fact at all — no `getParam`
here, and the card script is loaded into its own closure, so it cannot see a
variable the module's own `drawCell` set. The first module to need it went
through `globalThis` with a staleness timestamp, which worked and was a hidden
side channel between two files the contract said were unrelated.

**One strike.** A drawer that throws is retired for the session, the card is
left as an empty frame rather than a hole, and the parameter goes back to
drawing like any other — which is also what a host too old to know `card_script`
shows, so the degraded state is one you already ship.

**Keep the card file small and separate from `canvas.js`.** The host evaluates
the script on the first touch of a declaring knob. If your bank editor lives in
the same file, that whole file is evaluated on a gesture to reach one drawing
function.

#### Dynamic Target Pickers

Use `module_picker` and `parameter_picker` for chain-aware target routing without custom UI code.

- `module_picker`: Renders as a normal enum editor whose options are refreshed from currently loaded chain components.
- `parameter_picker`: Renders as a normal enum editor whose options are refreshed from the component selected by `target_key`.
- `allow_none` (optional, default true): Includes an empty option for clearing assignment.
- `allow_self` (module_picker only, optional, default false): Allows selecting the hosting component itself.
- `allowed_targets` (module_picker only, optional): Comma-separated string or array of target IDs to whitelist.
- `param_key` (module_picker, optional): Companion parameter key to clear when target changes (for example `lfo1_target_param`).
- `target_key` (parameter_picker, recommended): Companion key holding selected module target.
- `numeric_only` (parameter_picker, optional, default true): Restricts options to float/int parameters.

These map to knobs 1-8 in the Shadow UI for quick access.

#### Additional Type Examples

```json
{
  "capabilities": {
    "chain_params": [
      { "key": "root_note", "name": "Root", "type": "note", "mode": "multi", "min_note": 24, "max_note": 96 },
      { "key": "lfo_rate", "name": "Rate", "type": "rate", "include_bars": true, "bars_mode": "bars-every", "include_triplets": true },
      { "key": "sample_file", "name": "Sample", "type": "filepath", "root": "/data/UserData/UserLibrary/Samples", "filter": [".wav", ".aif"] },
      { "key": "start_ms", "name": "Start", "type": "wav_position", "display_unit": "ms", "mode": "start", "filepath_param": "sample_file", "min": 0, "max": 5000, "step": 1, "shift_increment_multiplier": 0.05 },
      { "key": "label", "name": "Label", "type": "string", "default": "Init" },
      { "key": "draw", "name": "Draw", "type": "canvas", "display_value_type": "percent", "canvas_script": "canvas.js#draw_overlay", "canvas_overlay": "draw_overlay", "show_footer": false }
    ]
  }
}
```

```json
{
  "ui_hierarchy": {
    "levels": {
      "root": {
        "params": [
          { "key": "sync", "name": "Sync", "type": "enum", "options": ["Off", "On"] },
          { "key": "lfo_rate", "name": "Rate", "visible_if": { "param": "sync", "equals": "On" } },
          { "level": "advanced", "label": "Advanced" }
        ]
      },
      "advanced": {
        "visible_if": { "param": "sync", "truthy": true },
        "params": [
          { "key": "label", "name": "Label", "type": "string" }
        ]
      }
    }
  }
}
```

### `access` — which direction a param means something in

Optional on a `chain_params` entry. Defaults to `readwrite`; declare it when
your parameter is not both.

| value | meaning | host behaviour |
|---|---|---|
| `readwrite` | an ordinary control (default) | turnable, divable if it has options |
| `read` | a **readout** — the value means something, writing means nothing | never turnable, never opens a picker, still refreshed on screen, and drawn inside a **dotted frame** |
| `write` | a **trigger** — writing does something, the value means nothing | never turnable, a click **fires** it |

```json
{"key": "detected_key", "type": "enum", "options": ["C","C#","D"], "access": "read"}
{"key": "rnd_preset",   "type": "enum", "options": ["—","Rnd!"],   "access": "write"}
```

**Why a readout needs saying.** `keydetect`'s `detected_key` is 25 key names
with no `set_param` branch at all — deliberately, and documented as such back
when an enum could only be nudged one detent at a time. Enums became divable in
1.0, so the picker opened on it and silently discarded whatever you chose. That
was a gap in the contract, not a bug in the module: display-only was never
expressible.

The cell says so too: a readout is **dotted** — the enum square draws its own
frame dotted, a dial or a big number gains a dotted frame around the cell. See
*Which widget a cell draws* above.

**Why a trigger needs saying, and why it is the more urgent half.** A momentary
action modelled as a two-option enum is a live hazard. `euclidrum`'s
`rnd_preset` declares `["—","Rnd!"]` and fires on anything that is not the
em-dash — so an **index** write of `"0"`, which *means* the em-dash, "do
nothing", randomises all eight lanes and destroys the kit. Declaring
`access: "write"` makes the host fire it through your own enum wire (the
**name**, if that is what your `get_param` reports) and never scrub it with a
knob, so the "do nothing" option can never be written by accident.

A trigger is not the same as a **switch**. `["Off","On"]` is a two-state
*setting* — it has a value worth reading, it should be turnable, and it draws as
a switch. Leave those as ordinary enums; roughly 150 params in the fleet are
switches and only about ten are triggers.

### `max_param` is NOT supported — publish a real `max`

Eight modules declare `"max_param": "preset_count"` (or similar) hoping the host
will resolve the bound at runtime. **Nothing has ever consumed it.** It is
parsed and then read by no one, in C or in JS.

Until 2026-08 it also *damaged* the parameter it decorated: the parser set an
internal `max_val = -1` marker that the chain host serialised literally, so sf2
shipped `{"min":0,"max":-1}` — an inverted range — and every other user lost its
declared bound. That marker is gone; a `max_param` declaration is now recorded
and otherwise inert, and your declared `max` survives.

It is deliberately not implemented, because the two real uses disagree about
what the referenced key means:

```
preset        max_param="preset_count"   wants count - 1   (7 modules)
laneN_pulses  max_param="laneN_steps"    wants the value   (eucalypso)
```

Picking one convention would silently be wrong for the other, which is the exact
failure this field already caused once.

**Do this instead:** emit a real `max`. Every module using `max_param` builds its
`chain_params` string at runtime from `get_param`, so it already knows the number
at the moment it serialises:

```c
/* not: "min":0,"max_param":"preset_count"   */
offset += snprintf(buf + offset, buf_len - offset,
    "{\"key\":\"preset\",\"type\":\"int\",\"min\":0,\"max\":%d}",
    preset_count > 0 ? preset_count - 1 : 0);
```

A knob declared `0..9999` against 27 real presets is ~99.7% dead travel, and
that shape is currently in `hera`, `surge`, `moog`, `minijv`, `helm`, `nusaw`,
`rex` and `obxd`.

### Recognized Units

The shared shadow-UI formatter (`src/shared/param_format.mjs`) renders any
`chain_params` entry that declares a `unit` field consistently across modules.
Recognized units:

| Unit  | Behavior                                                 | Example display     |
|-------|----------------------------------------------------------|---------------------|
| `dB`  | Signed, decimals from `step` (fallback 1)                | `-6.0 dB`           |
| `Hz`  | Auto-scales to kHz at >= 1000                            | `440 Hz`, `1.50 kHz`|
| `ms`  | Non-negative, decimals from `step` (fallback 1)          | `12.5 ms`           |
| `sec` | Non-negative, decimals from `step` (fallback 3)          | `1.234 sec`         |
| `%`   | Values in `0..1` are scaled ×100; values >1 shown raw    | `50%`               |
| `st`  | Semitones; signed integer with explicit `+` prefix       | `+7 st`, `-3 st`    |
| `BPM` | Integer                                                  | `120 BPM`           |

Other unit strings are appended verbatim with a leading space (e.g. `unit:"cents"` → `"200 cents"`).

`display_format` (printf-style `.Nf` or `.N%`) overrides decimal selection but
still appends the unit suffix when present (e.g. `display_format:"%.2f"` with
`unit:"Hz"` → `"440.00 Hz"`).

For raw `set_param` writes the wire value never includes the unit suffix —
just the numeric string, with at least 3 decimals for floats.

#### `%` units and `max`

When using `unit:"%"`, **declare `max` explicitly** so the formatter knows
whether your raw values are normalized (`0..1`) or already in display range
(`0..100`). Without `max`, the default is `1` and the formatter scales by
×100 — a module that stores percentages as `0..100` and forgets `max:100`
will see `50` displayed as `5000%`.

#### Enum wire format

An enum can go over the `set_param` wire as its numeric INDEX or as its option
NAME. The UI **auto-detects which your plugin speaks** and latches the answer
per key: it looks at what `get_param` reports — a value that matches a declared
option means names, a value that parses as a number means indices, anything
else teaches nothing and leaves the question open for the next read.
Detection only ever uses values that came from the DSP, never values the UI
itself wrote (`learnEnumWireFormat` in `src/shared/param_format.mjs`); the
option picker asks the same question through `enumWireValue`.

`options_as_string: true` on the chain_params entry is therefore an **override,
not a requirement** — it is checked first and never learned over. Declare it if
you want the convention nailed down regardless of what your `get_param` says.

**The one obligation: a `set_param` that accepts only NAMES must report NAMES
from `get_param`.** That read is the only signal detection has. Report an index
while accepting only names and every write is discarded in silence — which is
exactly what the built-in `chord` module did: its `set_param` is a `strcmp`
ladder over the option names with **no trailing `else`**, so the value never
moved while the UI drew the index it had invented.

Two `set_param` shapes worth avoiding, both found in the fleet, neither of which
reports an error:

- **No trailing `else`** (chord) — an unrecognised value is silently ignored.
- **`else atof(val)`** (arp's `division`) — an unrecognised value is silently
  *accepted*, turning index `3` into a division of `3.0`.

Prefer accepting both conventions and rejecting anything else loudly enough to
show up in a log.

<!-- BEGIN generated widgets. Written by tools/param-pages/widget_sheet.mjs
     from the same code the device draws with. Do not hand-edit between these
     markers; regenerate instead. -->

#### Which widget a cell draws

Authors do not pick a widget. Declare `type`, a range and `options`; the
widget follows. `drawKnobWidget` (`render_page_movy.mjs`) is one ordered
dispatch, and the order is the specification — each branch owns its cell
outright:

| # | test | widget | |
|---|---|---|---|
| 1 | `kind === KIND_OPAQUE` | opaque box | ![opaque-box](images/widgets/opaque-box.png) |
| 2 | `writeOnly` (a trigger) | button | ![button](images/widgets/button.png) |
| 3 | `kind === KIND_ENUM` | enum square | ![enum-square](images/widgets/enum-square.png) |
| 4 | `shouldDrawBigNumber` | big number | ![big-number](images/widgets/big-number.png) |
| 5 | *(otherwise)* | arc knob | ![arc-knob](images/widgets/arc-knob.png) |

A **viz graphic** pre-empts all of it: a resolved group covers its cells and
draws one picture across them, and the per-cell widget is skipped.

Notes worth having before you declare something:

- **The opaque box shows three states** — a value, `NONE` for `""`, and
  `--` for a read that has not answered. Do not collapse the last two; an
  empty slot and a slow one are different facts.
- **A trigger is `access: "write"` on an ordinary enum**, not a type. The cap
  carries no text: the module reports a constant idle spelling and the fleet
  proves it is not readable (euclidrum's is an em-dash the 5x7 atlas cannot
  draw, which rendered as a blank square). The cell's label names the action.
  Fired by a jog click *or* a knob detent, either direction — the footer says
  `CLK FIRE` and `KNB FIRE`, one verb because it is one action. The knob
  path LATCHES: a whole spin is one fire, and the latch clears on RELEASE, or
  after `TRIGGER_KNOB_GESTURE_GAP_MS` of stillness if the cap sensor never
  registered. A rate limit was tried first and still fired eight times across
  a two-second spin.
- **`short_options` is for the enum square only.** The held-knob header keeps
  the full spelling, which is where a value has room to be read.
- **The big-number span bound is load-bearing.** An earlier version bounded at
  128 and drew 1392 params big, including `volume [0..100]` — a sweep, where
  an arc is the honest picture.
- **A modulated knob keeps the pointer on the base and adds a dot** at the live
  value. The dot is drawn even when they coincide: suppressing it there made a
  modulated knob pixel-identical to an unmodulated one.

  ![arc-knob-modulated](images/widgets/arc-knob-modulated.png)

#### Viz graphics

Detection runs in a fixed priority order and each detector gets first refusal
on unclaimed keys. A graphic must be **contiguous and within one row** — it
cannot span the label band between row 0 and row 1.

| graphic | from | |
|---|---|---|
| envelope | adjacent attack/decay/sustain/release | ![viz-envelope](images/widgets/viz-envelope.png) |
| filter | cutoff + resonance (mode/slope optional) | ![viz-filter](images/widgets/viz-filter.png) |
| lfo | shape + rate + depth, sharing a stem | ![viz-lfo](images/widgets/viz-lfo.png) |
| eq | bipolar, roughly symmetric band gains | ![viz-eq](images/widgets/viz-eq.png) |
| waveform | one oscillator-shape enum | ![viz-waveform](images/widgets/viz-waveform.png) |
| fader | a level | ![viz-fader](images/widgets/viz-fader.png) |
| switch | `enum` Off/On **or** `int` 0..1 | ![viz-switch](images/widgets/viz-switch.png) |
| sample | a file plus positions within it | ![viz-sample](images/widgets/viz-sample.png) |

- **An optional role is dropped when it does not fit.** `detectFilter` used to
  require every role it found to be contiguous, so a Mode knob parked at the far
  end of the page deleted the corroborated cutoff/resonance pair.
- **The switch takes `int` 0..1 as well as an Off/On enum** — 61 params across
  11 modules spell it that way and drew as a number, which is the one widget
  that tells you nothing. It draws both states, which is why it never raises the
  option-list peek.
- **The sample's file does not claim a cell.** It is `roles.value` — the
  waveform is drawn *from* it, never *on* it — because it dives to the file
  browser while every other member dives to the wave editor. With no file the
  graphic is not drawn at all and the cells fall back to their own widgets.
- **There is no representative shape.** A read that did not answer must never
  become a picture; the synthetic waveform that used to fill in for missing
  peaks drew a sample that was never loaded.

#### The marks

![brackets](images/widgets/brackets.png)

Corner brackets mean **the knob works, and it also opens something** —
`alsoOpens(meta)`, which in practice is a ranged `wav_position`. A viz group
wears one across its whole span when any covered cell `opensOnClick`.

See *Divability, and the two cell marks* below for why the brackets and the
chevron are not two spellings of one idea.

![readout](images/widgets/readout.png)

A **dotted frame** means `access: "read"` — telemetry you can look at and not
change. Each pair above is the same declaration with and without it.

The input layer has always honoured `access`: turning a readout shows the
reading and writes nothing, a click opens no picker, and `isDivable` /
`isTurnable` exclude it. The *drawing* did not, so a readout was
pixel-identical to a control — reported from the device as a knob that "does
not seem to do anything", which was a correct reading of the picture.

- **The rule is *a readout is dotted*; where the stroke lives is the widget's
  business.** A dial and a big number have none, so a frame is added around the
  cell; the enum square has one, so it dots that. One dotted rectangle per cell,
  never two. Either way the value does not move.
- **The square dots its own stroke because an outer frame did not work there.**
  Measured against an identical editable twin, an outer frame differed by 17
  pixels at full width against 27 at the narrow one — the wider the value, the
  more of the mark the square absorbed — and side by side the two cells were
  indistinguishable. It failed exactly where the feature is for: `keydetect`'s
  values are musical keys, always full width. Dotting the stroke inverts the
  gradient, to 39 against 26.
- **Not an inverted slab** — inversion already means *a finger is on this knob*
  in the label band and *this is the selection* in a list. **Not corner
  brackets** — those mean the opposite claim, that the knob works *and* opens
  something.
- **An opaque cell is not marked at all.** Its own notched frame is on the same
  rect, so an outer frame's dots would show only in the chevron's cut, and
  dotting that frame would blunt the one widget that says which direction its
  door goes.
- **A readout inside a viz graphic is not framed.** No fleet module has one;
  if one appears, mark the span once, the way the door bracket does.

#### Chrome

| | |
|---|---|
| ![chrome-header](images/widgets/chrome-header.png) | **Header** — where you are, and which page. The right side is a measured share against a `HEADER_MIN_LEFT` floor, not a fixed column. |
| ![chrome-header-held](images/widgets/chrome-header-held.png) | Holding a knob inverts the band and shows that parameter's full name and value. One clear row above and below is load-bearing *only* when inverted. |
| ![chrome-bank-bar](images/widgets/chrome-bank-bar.png) | **Bank bar** — one tick per page. It owns row 7, which is why a menu page cannot start its list at y=9 the way the enum picker does. |
| ![chrome-footer](images/widgets/chrome-footer.png) | **Footer** — hint pairs, key inverted into a pill. Fit-aware: three pairs need every word ≤4 chars, and a longer one drops a pair rather than overflowing. Hints come from the caller, never the renderer. |
| ![chrome-label-cell](images/widgets/chrome-label-cell.png) | **Label cell** — name at rest, value while held, `~` while modulated. Budgeted in *characters*, not pixels. |
| ![chrome-list](images/widgets/chrome-list.png) | **List** — one dotted column with a solid thumb, in `drawMenuList`, so every list in the tree has it. 2px thumb floor; the track covers the rows, not the rect; the selection highlight stops short of the gutter or it draws a phantom second thumb. |

#### Motion

Time is passed **in**, never read — there is no `Date.now()` in the renderer,
which is what lets a page be filmed deterministically.

**The store must be passed from the controller.** Every widget guards on
`anim && typeof nowMs === "number"`, so an undefined store draws the settled
frame forever — silently, and identically to a correct render of a value that
is not moving. `createAnimState` was written, exported, unit-tested and never
*called*; every animation below shipped inert for months.

*Slowed 5x — sampled at real time, so the curve is the device's.*

| | |
|---|---|
| ![motion-waveform](images/widgets/motion-waveform.gif) | **Waveform**, 100ms — one shape bends into the next. The enum peek is instant and covers this while it plays. |
| ![motion-enum](images/widgets/motion-enum.gif) | **Enum square**, 120ms — the frame travels, the glyphs swap outright. Text is served short while the box is narrow and completes as it arrives. |
| ![motion-button](images/widgets/motion-button.gif) | **Trigger**, 300ms — press then rings. Bursts append rather than replace, so a double-tap throws two. |

<!-- END generated widgets -->

### `short_name` — a cell label that differs from the full name

The cell is five characters wide; the header is the width of the screen. They
want different words, so declare both:

```json
{ "key": "osc1_pitch", "name": "Osc 1 Pitch", "short_name": "Pitch" }
```

The cell draws `PITCH` where it drew `OSC1PIT`. The held-knob header and the
list keep `Osc 1 Pitch`, which is what tells you *which* oscillator you are
holding. Optional, and inert when absent — this is the same split
`short_options` already makes for enum values.

**Do not repeat the page in the cell.** A page called *Filter Envelope* has
already said "filter envelope", so its knobs are `Attack` and `Decay` — not
`F.Atk` or `FENVAT`.

Measured across the 39 catalogued modules by this author: 1766 controls on
knob pages, 1150 of them squeezed past being words, and **500 whose name
merely repeats their own page**. 425 of those stop being squeezed with a
`short_name` alone, with no change to what the header says.

It is still a label, so it is still fitted to the cell — a long `short_name`
is not a way to smuggle six characters into five.

**Drawn as you typed it, when it fits.** A `short_name` of `Noise` draws
`NOISE`, not the `NSE` the abbreviation table would pick, and `Amt` stays
`AMT` rather than being expanded back to `AMOUNT`. Only when what you typed is
too wide does the table get a say (`Sustain` → `SUS`), and only then the
squeeze. You are the author; the grid does not second-guess a word that fits.

##### A page can override it

`short_name` belongs to the parameter, and the same parameter can sit on more
than one page. `env_amount` on an *Envelope* page wants `Amt`; on a *Main*
page beside an LFO Amt, `Amt` would name them both. So a level may carry its
own, in the inline entry it already uses to name its params:

```json
"levels": {
  "envelope": { "params": [ { "key": "env_amount", "short_name": "Amt" } ] }
}
```

The level's value wins on its own page; the parameter's applies everywhere
else.

##### Four questions, in order

These came out of naming ~1100 controls across 39 modules. Each is a word you
can delete because something on screen already says it.

1. **Does the page say it?** A page titled *VCF* has said "filter", so
   `VCF Cutoff` is just `Cutoff`. A page titled *Filter Envelope* has said
   both, so its knobs are `Attack`, `Decay`, `Sustain`, `Release`.

2. **Does the widget say it?** A fader *is* a level — `Output Level` under a
   fader is just `Output`, and `Noise Volume` is `Noise`. A switch is an
   enable; an LFO graphic is an LFO; a waveform is a shape.

3. **Does the word imply its own domain?** Cutoff and resonance are a
   filter's; attack, decay, sustain and release are an envelope's. So
   `Filter 1 Cutoff` is `Cutoff 1` — the index survives and moves to the end,
   because it is the only part that distinguishes it.

4. **Do the neighbours say it?** If every cell on the page carries the same
   word, that word is context, and the one that differs should lead.

##### Two things not to do

**Never reduce to a bare index.** `Volume 1` under a fader is *not* `1`. Four
cells reading `1 2 3 4` beneath four identical faders are worse than
`VOL 1`. A word is only redundant when something else in the label still
carries meaning.

**Never make two cells on a page draw the same thing.** Check the whole page,
not the one control — and check every page the parameter appears on. An ugly
long label beats an ambiguous short one. `obxd` shipped two cells both
reading `OCTAVE`, because it names `octave` and `octave_transpose` alike.

##### When a word must shrink anyway

Take the **front** of it: `Compression` → `Comp`, `Panorama` → `Pano`,
`Algorithm` → `Algo`. A leading prefix is what a reader recognises, where a
devowelled skeleton (`CMPRS`, `PANRM`, `ALGRTH`) has to be decoded. The
exception is a prefix that reads as a different word — `Scatter` → `SCAT` and
`Restart` → `REST` mislead, so those devowel instead: `Scttr`, `Rstrt`.

For **two** words, devowelling wins and prefixing does not: `Feedback Tone` is
better as `FBTONE` than `FEETON`. Cut the words, not the label.


#### Divability, and the two cell marks

Every enum with a non-empty `options` array is **divable**: on the knob grid,
holding its knob and clicking opens a scrolling option list. You get this for
free — there is nothing to declare, and nothing to declare it away.

**A two-option param is turned differently, too, and how it is DRAWN decides
how it turns.**

- A param drawn as a **switch** — `Off`/`On`, or an `int` 0..1 — is
  **direction-absolute**: clockwise is on, anticlockwise is off. The switch has
  a track with its knob at one end, so the picture already tells you which way
  is which. Turning an already-on switch clockwise is a no-op, not a flip, and
  there is no gesture latch because the write is idempotent.
- A param drawn as the **enum square** — `Mix`/`Reverb`, `Saw`/`Square` — is a
  boxed value: both options sit in the same place, so it shows a state and names
  no direction. A detent **toggles** it whichever way you turned, and one flick
  of the encoder is one flip, not a dozen.

You do not choose between these; the widget rule does, and it follows your
`options`. Three or more options keep the four-detent gate and clamp at the
ends. A trigger (`access: "write"`) is never toggled and never draws as a
switch; it fires.

**Except at exactly two options, where there is no list to open.** On the knob
grid the click FLIPS it — the picker would show the value already in the cell
and the one other value there is — and the footer reads `CLK FLIP` rather than
`CLK OPEN`. The knob still steps it.

In the **list** view the same parameter is FOCUSED instead: click puts the row
into edit mode and the jog steps it, exactly like a float row. The flip only
saves a gesture when a knob is already under your hand, and in a list none is,
so flipping there would leave one row with no focus state while every other row
has one.

This is a different line from the `switch` distinction two sections up, and
they do not have to agree: a switch is a **boolean-flavoured** two-option enum
and only that group loses the peek, whereas *every* two-option enum flips —
`Mix`/`Reverb` included. The peek exists to show a word the cell has no room
for; the flip exists to save a gesture, and a choice pays that gesture exactly
as a boolean does.

Triggers (`access: "write"`) and readouts (`access: "read"`) are not divable at
all, so neither flips: a trigger is a two-option enum on the wire, and firing
it is not the same as setting it.

**The cell marks do not mean "divable."** Measured over the fleet (2026-08):
967 divable cells on knob pages, and **953 of them — 99% — wear no mark at
all**, because almost every divable cell is an enum. Divability is announced by
the **footer**: hold the knob and it reads `CLK OPEN`. Marking every enum would
erase what a mark means.

The two marks you *will* see distinguish something narrower, with no overlap
anywhere in the fleet — a handful of cells each:

| mark | knob turns it? | means |
|---|---|---|
| corner brackets | always | the knob works, **and** it opens something |
| chevron box | never | there is no knob here — only a door |

The **chevron is not a mark at all**: it is the *widget*. An opaque param
(`filepath`/`file`, `string`, `canvas`, non-ranged `wav_position`, the two
picker types) has no value-shape to draw, so `drawOpaqueBox`'s notched frame
with a chevron in its broken edge is simply what that cell looks like.

The **brackets** are an annotation on a working widget, and in practice mean
one thing: a **ranged `wav_position`** — a number a knob turns perfectly well
that *also* has a waveform editor behind it. The predicate is `alsoOpens()` in
`param_meta.mjs`; the underlying declaration fact is `meta.opaque_type`.

Module authors influence all of this only through `type`, `options`, and
whether a `wav_position` declares `min`/`max`.

### `display: "big"` — a value that is read, not aimed

```json
{ "key": "cond", "name": "Condition", "type": "enum",
  "options": ["1:1", "1:2", "2:2", "3:4"], "display": "big" }
```

The cell draws the value in the big face instead of an arc or an enum square.
Small counted ints already get it without asking; this is for everything else
of the same shape — a trig condition, a swing percentage, a clip length.
Optional and inert when absent.

- It works on enums too, and draws the option (`short_options` first).
  Turning it raises no option panel: the cell already shows the answer.
- The text a host supplies through `formatValue` wins when it fits, so `54%`
  can carry its unit.
- **It must fit.** The face spells `0-9 + - : % / .` and the note names `A-G #`, and the widest thing the
  cell can ever show must fit in 30px. If it does not, the cell keeps the
  widget it would have had — an option list with a word in it stays an enum
  square — so a declaration can never smear into the next cell.

### `turn: "absolute"` — a two-option choice that has an order

A two-option enum drawn as a box TOGGLES on a turn, either way, because the box
shows a state and not a direction. If your two options are ordered — Chromatic
then In Key, Off then Latch — declare `"turn": "absolute"` and clockwise lands
on the second option and stays there, counter-clockwise on the first. It still
draws as the box; only the knob changes. Optional and inert when absent.

### Knob Acceleration

All chain / master-FX / slot / patch param knob edits share one acceleration
curve from `src/shared/knob_engine.mjs`. Modules don't opt in — every numeric
adjust path runs through the same engine.

| Time since last tick | Step divisor          |
|----------------------|-----------------------|
| First tick (cold)    | 1 (unscaled "click")  |
| < 50 ms              | 4 (fast sweep)        |
| 50 – 150 ms          | 8                     |
| > 150 ms             | 16 (fine control)     |
| > 2 seconds          | self-reset (staleness)|

`int` and `enum` params accumulate raw ticks until the divisor threshold,
then emit `floor(|accum| / divisor)` integer steps per call so a fast jog
sweep (batched delta) advances proportionally — a delta of 8 with divisor=4
emits 2 steps. `enum` types use a fixed `enum_divisor = 10` ticks per option
regardless of count — binary toggles and 47-option pickers feel equally
snappy.

The engine **self-resets** after a >2 second idle gap, so re-entering a
parameter editor after a long pause feels like a fresh edit rather than
continuing a stale acceleration curve. There's no JS-side lifecycle plumbing
to maintain — the engine handles it internally.

Default float step (when a chain_params entry doesn't declare `step`) is
`0.01`. Default int step is `1`. Modules that need a different feel should
declare `step` explicitly. (Note: this is half the previous default of
`0.02` for floats — most modules already declare step, so this is invisible
in practice.)

## Shared Utilities

Import path from modules: `../../shared/<file>.mjs`

| File | Contents |
|------|----------|
| `constants.mjs` | Hardware constants (pads, buttons, knobs), MIDI message types, colors |
| `input_filter.mjs` | Capacitive touch filtering, LED control, encoder delta decoding with acceleration |
| `menu_items.mjs` | Menu item types and factory functions |
| `menu_nav.mjs` | Menu input handling (jog wheel, arrows, back button) |
| `menu_stack.mjs` | Hierarchical menu navigation stack |
| `menu_render.mjs` | Menu rendering with scroll support |
| `menu_layout.mjs` | Title/list/footer menu layout helpers |
| `text_scroll.mjs` | Marquee scrolling for long text |
| `filepath_browser.mjs` | Reusable filesystem browser helpers for `chain_params` type `filepath` |
| `logger.mjs` | Unified logging utilities |
| `screen_reader.mjs` | Screen reader announce/announceMenuItem/announceView helpers |
| `sampler_overlay.mjs` | Quantized sampler UI overlay |
| `text_entry.mjs` | On-screen keyboard for text input |
| `store_utils.mjs` | Catalog fetching and install/remove functions (the standalone host; the shadow UI uses only `getHostVersion`) |
| `scrollable_text.mjs` | Scrollable text component |
| `sound_generator_ui.mjs` | Sound generator UI helpers |
| `knob_engine.mjs` | Knob turns to parameter values (`knobInit`, `knobStep`), for float, int and enum |
| `param_format.mjs` | Parameter values to display text and to `set_param` strings, using the `chain_params` metadata |
| `chain_ui_views.mjs` | Shadow UI view components |
| `parse_move_manual.mjs` | Move manual content parsing |

### Common Imports

```javascript
import {
    // Colors
    Black, White, LightGrey, BrightRed, BrightGreen,

    // MIDI message types
    MidiNoteOn, MidiNoteOff, MidiCC,

    // Hardware buttons (CC numbers)
    MoveShift, MoveMenu, MoveBack, MoveCapture,
    MoveUp, MoveDown, MoveLeft, MoveRight,
    MoveMainKnob, MoveMainButton,

    // Grouped arrays (preferred)
    MovePads,         // [68-99] all 32 pads
    MoveSteps,        // [16-31] all 16 step buttons
    MoveCCButtons,    // All CC button numbers
    MoveRGBLeds,      // All RGB LED addresses
    MoveWhiteLeds,    // All white LED addresses
} from '../../shared/constants.mjs';

// Usage:
if (MovePads.includes(note)) { /* handle pad */ }
const padIndex = note - MovePads[0];  // 0-31
```

### C Shared Utilities

For native code, shared headers are in `src/host/`:

| File | Contents |
|------|----------|
| `js_display.h/c` | Display primitives (set_pixel, draw_rect, print), font loading, QuickJS bindings |
| `shadow_constants.h` | Shadow mode shared memory names, buffer sizes, control structures |
| `plugin_api_v1.h` | DSP plugin interface |
| `audio_fx_api_v2.h` | Audio effects plugin interface |

## Help Content (help.json)

Modules can provide on-device help accessible from the Shadow UI's Help viewer (Global Settings → System → Help). Add a `help.json` file to your module's source directory.

### File Location

```
src/modules/your-module/
  module.json
  ui.js
  help.json          # Help content for the Help viewer
```

The host scans all installed module directories for `help.json` at runtime. Module help topics appear alphabetically in the "Modules" section of the Help viewer.

They are also reachable **in place**: a chain component whose module ships a
`help.json` with a non-empty `children` array gets a **`Module Help`** row on the
`Module` page at the end of its knob-grid jog sequence, which opens that module's
topics directly (Back returns to the module, not up into the Help tree). A module
with no help content gets no row — an empty viewer is worse than no door — so
shipping `help.json` is what puts your help one jog from your controls.

### Format

Help content is a tree of sections and leaf topics:

```json
{
  "title": "Your Module",
  "children": [
    {
      "title": "Overview",
      "lines": [
        "Brief description",
        "of your module.",
        "",
        "Second paragraph",
        "with more detail."
      ]
    },
    {
      "title": "Controls",
      "children": [
        {
          "title": "Knob Mapping",
          "lines": [
            "Knob 1: Cutoff",
            "Knob 2: Resonance",
            "Knob 3: Attack",
            "Knob 4: Release"
          ]
        },
        {
          "title": "Other Settings",
          "lines": [
            "Detail about other",
            "settings here."
          ]
        }
      ]
    },
    {
      "title": "MIDI",
      "lines": [
        "MIDI behavior",
        "description."
      ]
    }
  ]
}
```

### Node Types

| Type | Fields | Description |
|------|--------|-------------|
| Branch | `title`, `children` | Navigable folder (shows as a list) |
| Leaf | `title`, `lines` | Scrollable text content |

- **Branch nodes** have a `children` array of other branch or leaf nodes. Nesting depth is unlimited.
- **Leaf nodes** have a `lines` array of strings displayed as scrollable text.

**The top-level object MUST have `children`.** The loader's whole test is
`if (helpData.children) helpMap[id] = helpData.children;` — a file that parses
as valid JSON but names its topics something else (`sections`, `pages`,
`parameters`) is **discarded without a word**, and the viewer shows "No help
content available for this module" as though the file were absent. A 2026-08
sweep of the catalog found 12 modules in exactly that state, several of them
carrying several KB of carefully written help nobody could read. `title` and
any other sibling keys are ignored; `children` is the only one that is read.

### Text Formatting Rules

The display is 128x64 pixels and a help line is **drawn, never wrapped and
never truncated**. `drawScrollableText` calls `print(4, y, line)`, `print()`
walks the string one glyph at a time, and everything past x=127 is dropped by
`set_pixel` with no error anywhere. So an over-long line loses its tail
silently — there is no ellipsis and nothing in the log.

**The budget is pixels, not characters.** The atlas is fixed-pitch, but
`load_font` auto-trims every glyph to its own inked extent, so text is
*proportional* on screen: `.` advances 3 px and `W` advances 6 px. Roughly 20
average characters fit, which is why the guidance below is 20 — but a line of
narrow letters can run longer and a line of capitals can overflow sooner. If
you are near the edge, measure rather than count.

- Keep lines to about **20 characters**, and treat that as a budget to check
  rather than a number to trust. A 2026-08 sweep of the catalog found 27
  modules shipping lines that genuinely run off the screen, the worst by 100 px
  — most of a second line's worth of text, invisible.
- **Stay in ASCII.** The bitmap font carries the printable ASCII range plus
  exactly `Ä Ö Ü ä ö ü € † ‡ °`. Any other character — an em dash, a curly
  quote, `≥`, an arrow — has no glyph, and `glyph()` renders it as a bare 1 px
  gap. It does not fall back to anything.

`tests/host/test_help_content_width.sh` measures the host's own help content
this way, deriving the glyph widths from the `FONT` table in
`scripts/generate_font.py`.
- Use empty strings (`""`) for blank lines between paragraphs
- Indent continuation lines with a leading space for readability:
  ```json
  "lines": [
    "Knob 3: Contour",
    " (filter env depth)"
  ]
  ```

### Packaging

Include `help.json` in your build script so it ends up in the distributed tarball:

```bash
# In scripts/build.sh, after copying other files to dist/<id>/
[ -f src/help.json ] && cp src/help.json dist/<id>/help.json
```

The host discovers `help.json` automatically — no changes to `module.json` are needed.

### Recommended Sections

A typical module help file includes:

| Section | Content |
|---------|---------|
| Overview | What the module does, key features |
| Controls / Knob Mapping | Which knobs control which parameters |
| MIDI | MIDI behavior, supported CCs, channel info |
| Presets | List of factory presets (if applicable) |

## Example Modules

See these modules for reference:

- **chain**: Signal chain with synths, MIDI FX, and audio FX
- **dexed**: Dexed FM synthesizer with native DSP (loads .syx patches)
- **sf2**: SoundFont synthesizer with native DSP
- **m8**: MIDI translator (UI-only, no DSP)
- **controller**: MIDI controller with banks (UI-only)

## Signal Chain Module

The Signal Chain module allows combining MIDI sources, MIDI effects, sound generators, and audio effects into configurable patches.

### Chain Structure

```
[Input or MIDI Source] → [MIDI FX] → [Sound Generator] → [Audio FX] → [Output]
```

### Available Components

| Type | Components |
|------|------------|
| MIDI Sources | Sequencers or other modules referenced via `midi_source` |
| Sound Generators | Line In, SF2, Dexed, CLAP, plus any module marked `"chainable": true` with `"component_type": "sound_generator"` (for example `obxd`, `minijv`) |
| MIDI Effects | Chord (15 chord types with inversions, voicings, strum), Arpeggiator (off, up, down, up_down, random with BPM/division/sync), Velocity Scale (min/max velocity mapping), plus external MIDI FX from the catalog |
| Audio Effects | Freeverb (reverb), CLAP effects, plus external audio FX from the catalog (CloudSeed, PSXVerb, Tapescam, etc.) |

### CLAP Host Module

The CLAP module (separate repo: `move-anything-clap`) hosts arbitrary CLAP audio plugins:

- Place `.clap` plugin files in `/data/UserData/schwung/modules/clap/plugins/`
- Plugins are discovered at load time
- Use jog wheel to browse plugins, encoders to control parameters
- CLAP synths work as sound generators in Signal Chain
- CLAP effects can be used in the audio FX slot

### Patch Files

Patches are stored in `/data/UserData/schwung/patches/` on the device as JSON:

```json
{
    "name": "Arp Piano Verb",
    "version": 1,
    "chain": {
        "input": "pads",
        "midi_fx": {
            "arp": {
                "mode": "up",
                "bpm": 120,
                "division": "8th"
            }
        },
        "synth": {
            "module": "sf2",
            "config": {
                "preset": 0
            }
        },
        "midi_source": {
            "module": "sequencer"
        },
        "audio_fx": [
            {
                "type": "freeverb",
                "params": {
                    "room_size": 0.8,
                    "wet": 0.3
                }
            }
        ]
    }
}
```

JavaScript MIDI FX can be added per patch:

```json
"midi_fx_js": ["octave_up", "fifths"]
```

### Line In Sound Generator

The Line In sound generator passes external audio through the chain for processing:

```json
{
    "name": "Line In + Reverb",
    "chain": {
        "synth": {
            "module": "linein",
            "config": {}
        },
        "audio_fx": [
            {"type": "freeverb", "params": {"wet": 0.4}}
        ]
    }
}
```

Note: Audio input routing depends on the last selected input in the stock Move interface.

## Audio FX Plugin API

Audio effects use an in-place processing API. The v2 API supports multiple instances:

**Filename:** When loaded inside Signal Chain, the chain host expects the shared library at `modules/audio_fx/<id>/<id>.so` — it does not read `module.json`'s `dsp` field. Name your audio FX shared library `<module-id>.so` (e.g. `freeverb.so`, `cloudseed.so`), not `dsp.so`.

```c
typedef struct audio_fx_api_v2 {
    uint32_t api_version;
    void* (*create_instance)(const char *module_dir, const char *config_json);
    void (*destroy_instance)(void *instance);
    void (*process_block)(void *instance, int16_t *audio_inout, int frames);
    void (*set_param)(void *instance, const char *key, const char *val);
    int (*get_param)(void *instance, const char *key, char *buf, int buf_len);
    void (*on_midi)(void *instance, const uint8_t *msg, int len, int source);  // Optional
} audio_fx_api_v2_t;

// Entry point
audio_fx_api_v2_t* move_audio_fx_init_v2(const host_api_v1_t *host);
```

The `on_midi` callback is optional (can be NULL). Implement it to receive MIDI from capture rules or other sources.

## MIDI FX Plugin API

MIDI effects transform or generate MIDI messages. They use a separate API defined in `src/host/midi_fx_api_v1.h`:

```c
typedef struct midi_fx_api_v1 {
    uint32_t api_version;  /* Must be 1 (MIDI_FX_API_VERSION) */

    void* (*create_instance)(const char *module_dir, const char *config_json);
    void (*destroy_instance)(void *instance);

    /* Transform incoming MIDI. Returns number of output messages (0 = swallow, >1 = expand).
     * out_msgs: array of 3-byte MIDI messages
     * max_out: maximum output messages (MIDI_FX_MAX_OUT_MSGS = 16) */
    int (*process_midi)(void *instance,
                        const uint8_t *in_msg, int in_len,
                        uint8_t out_msgs[][3], int out_lens[],
                        int max_out);

    /* Time-based generation (e.g., arpeggiator). Called each audio block.
     * Returns number of output messages to inject. */
    int (*tick)(void *instance,
                int frames, int sample_rate,
                uint8_t out_msgs[][3], int out_lens[],
                int max_out);

    void (*set_param)(void *instance, const char *key, const char *val);
    int (*get_param)(void *instance, const char *key, char *buf, int buf_len);
} midi_fx_api_v1_t;

// Entry point
midi_fx_api_v1_t* move_midi_fx_init(const host_api_v1_t *host);
```

**Key differences from sound generators and audio FX:**

- `process_midi()` transforms incoming MIDI — can output 0 (swallow), 1 (pass/modify), or multiple messages (e.g., chord generates multiple notes)
- `tick()` handles time-based generation (e.g., arpeggiator note sequencing) — called every audio block
- No `render_block()` — MIDI FX don't process audio
- Maximum 2 native MIDI FX per chain (`MAX_MIDI_FX`)
- Maximum 16 output messages per `process_midi()` call (`MIDI_FX_MAX_OUT_MSGS`)

### Building MIDI FX

MIDI FX are built identically to other native plugins:

```bash
"${CROSS_PREFIX}gcc" -g -O3 -shared -fPIC \
    src/modules/midi_fx/your-fx/dsp/your_fx.c \
    -o build/modules/midi_fx/your-fx/dsp.so \
    -Isrc
```

### Built-in MIDI FX

| Module | ID | Description |
|--------|----|-------------|
| Chord | `chord` | Chord generator (15 types, inversions, voicings, strum) |
| Arpeggiator | `arp` | Arpeggiator (up, down, up_down, random with tempo sync) |

Velocity Scale is no longer among them: it moved to its own repo
(`charlesvestal/schwung-velocity-scale`) at 0.3.0 and installs from the catalog.
The example below is kept because it is still the clearest small MIDI FX
`module.json` in the tree — note that a catalog module drops `"builtin": true`
and declares `component_type` at the top level.

### MIDI FX module.json Example

```json
{
    "id": "velocity_scale",
    "name": "Velocity Scale",
    "abbrev": "VS",
    "version": "0.1.0",
    "builtin": true,
    "capabilities": {
        "chainable": true,
        "component_type": "midi_fx",
        "ui_hierarchy": {
            "levels": {
                "root": {
                    "name": "Velocity Scale",
                    "params": [
                        {"key": "min", "name": "Min", "type": "int", "min": 1, "max": 127},
                        {"key": "max", "name": "Max", "type": "int", "min": 1, "max": 127}
                    ],
                    "knobs": ["min", "max"]
                }
            }
        }
    }
}
```

## Host API (Passed to Plugins)

All plugin init functions receive a `host_api_v1_t` struct providing access to host services:

```c
typedef struct host_api_v1 {
    uint32_t api_version;

    /* Audio constants */
    int sample_rate;         /* 44100 */
    int frames_per_block;    /* 128 */

    /* Direct mailbox access (use with care) */
    uint8_t *mapped_memory;
    int audio_out_offset;    /* Offset to audio output in mailbox */
    int audio_in_offset;     /* Offset to audio input in mailbox */

    /* Logging */
    void (*log)(const char *msg);

    /* MIDI send functions
     * msg: 4-byte USB-MIDI packet [cable|CIN, status, data1, data2]
     * Returns: bytes queued, or 0 on failure */
    int (*midi_send_internal)(const uint8_t *msg, int len);
    int (*midi_send_external)(const uint8_t *msg, int len);

    /* Clock status for sync-aware plugins */
    int (*get_clock_status)(void);

    /* Transport beat position for phase-locked sync. Beats elapsed since the
     * active transport's start, derived from 24-PPQN MIDI clock and
     * interpolated per audio block, tracking whichever transport is playing —
     * Move's native sequencer (cable-0 clock) or an internal overtake
     * sequencer that emits clock (e.g. movy). Returns < 0 when no transport is
     * running (callers should fall back, e.g. free-run an LFO). Use this
     * instead of accumulating phase from get_bpm() to stay drift-free and
     * bar-aligned. May be NULL on older hosts — always guard. Appended 2026-07. */
    double (*get_beat_position)(void);
} host_api_v1_t;
```

**`get_bpm()` is steady.** On a steady tempo it returns the same value on every
call, so it is safe to derive a delay time from it every block. Where it comes
from, in order:

1. An internal overtake sequencer's clock (e.g. movy) while it runs and Move's
   transport does not — measured as below.
2. While Move's transport runs: **Move's own tempo, read from its live model**
   (`docs/MOVE_MODEL.md`) — exact, the number on Move's screen. If the model is
   not live, or Move is synced to an external MIDI clock (whose tempo that
   parameter is not known to follow), Move's clock is **measured over a
   16-beat window in sample time and held**: the value moves only when the
   window disagrees with it by more than the window can be wrong (~0.1 % at
   120 BPM). A step change lands within about a beat.
3. An internal sequencer's last tempo after it stops (so a synced LFO that
   switches from phase-lock to free-run keeps the same rate). That tempo comes
   from the clock it emitted, so changing the sequencer's tempo while it is
   *stopped* is not seen until it plays again.
4. While Move is stopped: the set's tempo from the model, followed at once if
   you change it while stopped; else the last measured clock, the settings
   file, then 120.

**It used to warble.** Until this was fixed, `get_bpm()` timed each beat of
Move's clock on the wall clock, which can only see a tick in the SPI frame it
arrives in — a steady 120 BPM read 120.19, 119.49, 120.19 … A delay that
resizes its line on each change bends the pitch of everything in it: measured
as bends of up to 548 cents (about 5½ semitones) every beat or two on Munchi
Delay's 1-bar echo, against a fixed-tempo render,
clicks on War Bells
(Sync), a wobble on Tape Echo 2 (Tempo Sync), all only while Move played. A
module that built its own clock estimator, or a deadband on `get_bpm()`, to
work around it can keep it; it is no longer needed.

For phase (where in the bar you are), use `get_beat_position()`, never
accumulated `get_bpm()`.

## Audio Specifications

- Sample rate: 44100 Hz
- Block size: 128 frames
- Latency: ~3ms
- Format: Stereo interleaved int16

## Shadow Mode Integration

Shadow Mode runs custom signal chains alongside stock Ableton Move. Your modules are **automatically available** in shadow mode without any additional work - no recompilation required.

### How It Works

Shadow mode loads the chain module and patches. When you install a module via Schwung Manager (or manually copy it to the modules directory), it becomes available in Shadow Mode.

Modules and patches are read from:
- Modules: `/data/UserData/schwung/modules/`
- Patches: `/data/UserData/schwung/patches/`

### Making Your Module Shadow-Compatible

If your module is chainable (sound generator or audio FX), it works in shadow mode automatically. Ensure your `module.json` has:

```json
{
    "capabilities": {
        "chainable": true,
        "component_type": "sound_generator"
    }
}
```

Valid `component_type` values for chainable modules:
- `sound_generator` - Synths and samplers
- `audio_fx` - Audio effects

### Creating Shadow Chain Patches

Patches are JSON files in `/data/UserData/schwung/patches/`. To create a patch using your module:

```json
{
    "name": "My Synth + Reverb",
    "version": 1,
    "chain": {
        "input": "pads",
        "synth": {
            "module": "your-module-id",
            "config": {
                "preset": 0
            }
        },
        "audio_fx": [
            {
                "type": "freeverb",
                "params": {
                    "room_size": 0.7,
                    "wet": 0.25
                }
            }
        ]
    }
}
```

The `module` field must match the `id` in your module's `module.json`.

### Shadow Mode MIDI Routing

Each shadow slot listens on a configurable MIDI channel (default 1-4):

| Shadow Slot | Default Channel |
|-------------|-----------------|
| Slot A | Ch 1 |
| Slot B | Ch 2 |
| Slot C | Ch 3 |
| Slot D | Ch 4 |

**Forward Channel:** Some synths need MIDI on a specific channel regardless of slot. Configure via the slot's "Forward Ch" setting:
- **Auto**: Pass MIDI through on the receive channel (default)
- **1-16**: Remap all MIDI to that specific channel before sending to the synth

Each shadow slot can load a different chain patch. Slot settings and synth states persist across restarts.

### Making a module compatible with Module Presets

The shadow UI lets users save/recall **module presets** — per-component snapshots of a
single chain component's state (one synth's patch, one FX's setting), independent of the
whole-chain patch. The feature is **generic and needs no per-module code**: it captures and
restores the same opaque `state` blob the host already uses for per-slot autosave. A module
is preset-compatible as long as it honors that state contract:

- `get_param("state", buf, len)` returns the module's **full, self-contained** state
  (everything needed to reproduce the current sound — not a reference/index into a bank).
- `set_param("<prefix>:state", blob)` restores it. The host drives recall through the
  verified slot-load restore path; `<prefix>` is the component slot (`synth`, `fx1`..`fxN`,
  or `midi_fx1`) and is supplied by the host.

Modules that already support per-slot autosave get module presets for free. A module that
doesn't expose a self-contained `state` (or that returns a referential blob) won't produce a
usable preset, so make `state` round-trip-complete. (User-facing usage is covered in the
manual.)

#### If you implement no `state` at all

Your parameters do not survive a reboot. That is the expected cost and it is
yours alone to pay — **but until 2026-08 it was not.** The host asked for
`state`, could not tell `""` ("this module declares none") apart from `null`
("the read did not complete"), and took the second reading: it then skipped the
save to avoid clobbering a good file with defaults, and skipped it for the
**whole slot**, including the other components in it.

So a slot containing `denis` or `branchage` never autosaved *anything*, ever —
not the synth, not the FX behind it — and silently, because the thing that fires
is a guard designed to leave your file alone. Fixed; the two answers are kept
apart now.

The obligation this leaves you: **answer the `state` query one way or the
other.** Return your blob, or return `-1` / an empty buffer to say you have
none. What you must not do is fail to answer — a read that times out is still
indistinguishable from a module that is simply slow, and the host will (rightly)
protect the existing file rather than overwrite it with defaults. If your
`get_param` can block — see the threading section; several modules read files
from it — that is the same bug wearing a different hat.

### Testing Shadow Mode

1. Build and install Schwung: `./scripts/build.sh && ./scripts/install.sh local`
2. Launch stock Move (or reboot device)
3. Toggle shadow mode: **Shift + touch Volume + touch Knob 1**
4. Use jog wheel to select a slot, click to browse patches
5. Load a patch that uses your module
6. Set a Move track to MIDI channel 5-8 and play pads

### Capture Rules

Chain patches can capture specific Move controls exclusively. When a slot with capture rules is focused in the shadow UI, captured controls are blocked from reaching Move and routed to the slot's DSP.

**Patch-level capture:**

```json
{
    "name": "Performance Effect",
    "synth": { "module": "sf2" },
    "audio_fx": [{ "type": "freeverb" }],
    "capture": {
        "groups": ["steps"]
    }
}
```

**Capture format:**

```json
{
    "capture": {
        "groups": ["steps", "pads"],
        "notes": [60, 61, 62],
        "note_ranges": [[68, 75]],
        "ccs": [118, 119],
        "cc_ranges": [[100, 110]]
    }
}
```

All fields are optional and combine as a union.

**Control group aliases:**

| Alias | Type | Values | Description |
|-------|------|--------|-------------|
| `pads` | notes | 68-99 | 32 performance pads |
| `steps` | notes | 16-31 | 16 step sequencer buttons |
| `tracks` | CCs | 40-43 | 4 track buttons |
| `knobs` | CCs | 71-78 | 8 encoders (relative) |
| `knobs_abs` | CCs | 102-109 | 8 knobs (absolute 0-127, scaled to assigned param range) |
| `jog` | CC | 14 | Main encoder |

**Module-level capture (for Master FX):**

Audio FX modules can define capture rules in their `module.json`:

```json
{
    "id": "perfverb",
    "capabilities": {
        "component_type": "audio_fx",
        "capture": {
            "groups": ["steps"]
        }
    }
}
```

**Note:** Audio FX modules that want to receive captured MIDI must implement `on_midi` in their API. If `on_midi` is NULL, captured MIDI is blocked from Move but not routed to the FX.

### Shadow Mode Configuration

Shadow slot configuration is stored in `/data/UserData/schwung/shadow_chain_config.json`:

```json
{
    "patches": [
        { "name": "SF2 + Freeverb", "channel": 5 },
        { "name": "Dexed + Freeverb", "channel": 6 },
        { "name": "OB-Xd + Freeverb", "channel": 7 },
        { "name": "Mini-JV + Freeverb", "channel": 8 }
    ]
}
```

The shadow UI updates this file when you select patches for each slot.

## Overtake Modules

Overtake modules take complete control of Move's UI while running in shadow mode. Unlike regular shadow mode (which displays a custom UI alongside Move), overtake modules fully replace Move's display and control all LEDs.

### Configuration

Set `component_type: "overtake"` in module.json:

```json
{
    "id": "controller",
    "name": "MIDI Controller",
    "version": "1.0.0",
    "component_type": "overtake",
    "ui": "ui.js",
    "api_version": 2
}
```

Overtake modules appear in a dedicated section of the shadow UI menu.

### Lifecycle

When an overtake module is loaded:

1. **LED Clearing**: The host progressively clears all LEDs (pads, steps, buttons, knob indicators)
2. **Loading Screen**: "Loading..." is displayed during LED clearing
3. **Deferred Init**: After ~500ms delay, the module's `init()` is called
4. **Module Takes Over**: Module controls display and all LEDs

The progressive LED clearing prevents MIDI buffer overflow (the buffer holds ~64 packets).

#### Optional lifecycle hooks

Beyond `init()`, `tick()`, and `onMidiMessageInternal()`/`onMidiMessageExternal()`, overtake modules may define two optional hooks:

- `globalThis.onUnload()` — called once when the module is being torn down. Use it to release resources or persist state.
- `globalThis.onResume()` — called once each time a suspended `suspend_keeps_js` overtake module is brought back to the foreground. It is **not** called on first load (`init()` handles that). While the module was backgrounded its hardware LEDs were cleared, so the typical use is to invalidate any on-change LED delta-cache and force a full repaint on the next `tick()`. Both hooks are opt-in: modules that do not define them are unaffected.

### Host-Level Escape

The host provides a built-in escape mechanism that always works, regardless of module implementation:

**Shift + Volume Touch + Jog Click** exits any overtake module

The host tracks shift and volume touch state locally (not relying on the shim's tracking, which doesn't work in overtake mode) to ensure the escape always functions.

### Progressive LED Handling

The MIDI output buffer is limited (~64 packets). Sending all LED commands at once causes buffer overflow. Use progressive LED handling:

**In the host (LED clearing):**
```javascript
const LEDS_PER_BATCH = 20;
let ledClearIndex = 0;

function clearLedBatch() {
    // Clear 20 LEDs per frame until done
    // Covers: pads (68-99), steps (16-31), buttons, knob indicators
}
```

**In your module (initialization):**

Use the shared `setLED()` and `setButtonLED()` from `input_filter.mjs` — they provide caching (skip duplicate sends) and correct MIDI packet formatting:

```javascript
import {
    MoveBack, MoveCapture, MoveUndo, MoveLoop, MoveCopy, MoveMute, MoveDelete,
    MovePads, White, DarkGrey,
    WhiteLedDim, WhiteLedMedium, WhiteLedBright
} from '/data/UserData/schwung/shared/constants.mjs';

import { setLED, setButtonLED } from '/data/UserData/schwung/shared/input_filter.mjs';

let ledInitPending = false;
let ledInitIndex = 0;
const LEDS_PER_FRAME = 8;

globalThis.init = function() {
    ledInitPending = true;
    ledInitIndex = 0;
};

function setupLedBatch() {
    const leds = [];
    // Button LEDs (CC-based) — use setButtonLED
    leds.push({ type: 'cc', id: MoveBack, color: WhiteLedDim });
    leds.push({ type: 'cc', id: MoveCapture, color: WhiteLedDim });
    // Pad LEDs (note-based) — use setLED
    for (const pad of MovePads) {
        leds.push({ type: 'note', id: pad, color: DarkGrey });
    }

    const end = Math.min(ledInitIndex + LEDS_PER_FRAME, leds.length);
    for (let i = ledInitIndex; i < end; i++) {
        if (leds[i].type === 'cc') setButtonLED(leds[i].id, leds[i].color);
        else setLED(leds[i].id, leds[i].color);
    }
    ledInitIndex = end;
    if (ledInitIndex >= leds.length) ledInitPending = false;
}

globalThis.tick = function() {
    if (ledInitPending) {
        setupLedBatch();
    }
    drawUI();
};
```

**Important:** Always use the shared `setLED()` and `setButtonLED()` from `input_filter.mjs` rather than calling `move_midi_internal_send()` directly. The shared helpers handle LED caching and correct USB-MIDI cable byte formatting. Use absolute import paths (`/data/UserData/schwung/shared/...`) for module location independence.

### LED Addresses

When clearing or setting LEDs, address both note-based and CC-based LEDs:

| Type | Addressing | Values |
|------|-----------|--------|
| Pads | Notes | 68-99 |
| Steps | Notes | 16-31 |
| Knob touch | Notes | 0-7 |
| Step icons | CCs | 16-31 |
| Track buttons | CCs | 40-43 |
| Shift | CC | 49 |
| Menu/Back/Capture | CCs | 50-52 |
| Up/Down | CCs | 54-55 |
| Undo/Loop/Copy | CCs | 56, 58, 60 |
| Left/Right | CCs | 62-63 |
| Knob indicators | CCs | 71-78 |
| Play/Rec | CCs | 85-86 |
| Mute | CC | 88 |
| Record/Delete | CCs | 118-119 |

### MIDI Routing

In overtake mode:
- All internal MIDI is passed to the module's `onMidiMessageInternal`
- External MIDI is passed to `onMidiMessageExternal`
- The host intercepts Shift+Vol+Jog before the module sees it (for escape)
- Modules can send MIDI out via `move_midi_external_send` and `move_midi_internal_send`

### Example: MIDI Controller

The built-in MIDI Controller module (`src/modules/controller/`) demonstrates overtake patterns:

- 16 banks of pad/knob mappings
- Step buttons switch banks
- Jog wheel and Up/Down buttons for octave shift
- Progressive LED initialization
- Dynamic C note highlighting based on octave

## Publishing to the Module Catalog

External modules are distributed through the module catalog. Users browse, install, update and remove modules in **Schwung Manager**, the web interface the Move serves on port 7700 — the single install/update path. (The on-device store was retired: its privileged writes silently no-opped for devices without a current shim. On the Move itself, **Global Settings → System → Web Manager** shows the device's IP and a QR code for reaching the manager.)

### Requirements

1. Module builds as a self-contained tarball: `<id>-module.tar.gz`
2. Tarball extracts to a folder matching the module ID (e.g., `minijv/`)
3. GitHub repository with releases enabled
4. GitHub Actions workflow for automated builds

### Tarball Structure

```
<id>-module.tar.gz
  └── <id>/
      ├── module.json       # Required
      ├── ui.js             # Optional: JavaScript UI
      ├── dsp.so            # Optional: Native DSP plugin
      └── ...               # Other module files
```

### Release Workflow

1. **Make changes and update version** in `src/module.json`:
   ```json
   {
     "version": "0.2.0"
   }
   ```

2. **Commit and tag the release**:
   ```bash
   git add .
   git commit -m "Release v0.2.0"
   git tag v0.2.0
   git push && git push --tags
   ```

3. **GitHub Actions automatically**:
   - Builds the module using Docker cross-compilation
   - Creates `<id>-module.tar.gz`
   - Attaches it to the GitHub release

4. **Update the catalog** in `move-anything/module-catalog.json` (if not already listed):
   ```json
   {
     "id": "your-module",
     "name": "Your Module",
     "description": "What it does",
     "author": "Your Name",
     "component_type": "sound_generator",
     "github_repo": "username/move-anything-yourmodule",
     "default_branch": "main",
     "asset_name": "your-module-module.tar.gz",
     "min_host_version": "0.3.0",
     "requires": "Optional: external assets needed (e.g. sample files, ROMs)"
   }
   ```

5. **Commit catalog update**:
   ```bash
   cd move-anything
   git add module-catalog.json
   git commit -m "Update your-module to v0.2.0"
   git push
   ```

### GitHub Actions Workflow Template

Add `.github/workflows/release.yml` to your module repository:

```yaml
name: Release

on:
  push:
    tags:
      - 'v*'

jobs:
  build:
    runs-on: ubuntu-latest

    steps:
      - uses: actions/checkout@v4

      - name: Set up Docker
        uses: docker/setup-buildx-action@v3

      - name: Build module
        run: ./scripts/build.sh

      - name: Package module
        run: |
          cd dist
          tar -czvf ../${{ github.event.repository.name }}-module.tar.gz */

      - name: Create Release
        uses: softprops/action-gh-release@v1
        with:
          files: ${{ github.event.repository.name }}-module.tar.gz
        env:
          GITHUB_TOKEN: ${{ secrets.GITHUB_TOKEN }}

      - name: Update release.json
        run: |
          VERSION="${GITHUB_REF_NAME#v}"
          git fetch origin main
          git checkout -f main
          git config user.name "github-actions[bot]"
          git config user.email "github-actions[bot]@users.noreply.github.com"

          cat > release.json << EOF
          {
            "version": "${VERSION}",
            "download_url": "https://github.com/${{ github.repository }}/releases/download/${{ github.ref_name }}/${{ github.event.repository.name }}-module.tar.gz"
          }
          EOF

          git add release.json
          git commit -m "chore: update release.json for ${{ github.ref_name }}" || echo "No changes to commit"
          git push origin main
```

### Catalog Entry Schema (v2)

Each module in `module-catalog.json`:

```json
{
  "id": "module-id",
  "name": "Display Name",
  "description": "Short description",
  "author": "Author Name",
  "component_type": "sound_generator|audio_fx|midi_fx|overtake|utility|tool",
  "github_repo": "username/repo-name",
  "default_branch": "main",
  "asset_name": "module-id-module.tar.gz",
  "min_host_version": "0.3.0",
  "requires": "Optional: external assets needed (e.g. ROM files, .sf2 soundfonts)"
}
```

| Field | Required | Description |
|-------|----------|-------------|
| `id` | Yes | Module ID (lowercase hyphenated) |
| `name` | Yes | Display name |
| `description` | Yes | Short description |
| `author` | Yes | Author name |
| `component_type` | Yes | `sound_generator`, `audio_fx`, `midi_fx`, `overtake`, `utility`, `tool` |
| `github_repo` | Yes | GitHub `owner/repo` |
| `default_branch` | Yes | Branch to fetch `release.json` from (usually `main`) |
| `asset_name` | Yes | Expected tarball filename |
| `min_host_version` | Yes | Minimum compatible host version |
| `requires` | No | User-facing note about required external assets |

### release.json

Each module repo must have a `release.json` on its main branch. Schwung Manager fetches this file (not the GitHub releases API) to determine the latest version and download URL.

```json
{
  "version": "0.2.0",
  "download_url": "https://github.com/username/move-anything-mymodule/releases/download/v0.2.0/mymodule-module.tar.gz"
}
```

For a repository that publishes more than one catalog module, use a `modules`
object keyed by the exact catalog IDs. Each entry has the same fields as a
single-module release:

```json
{
  "modules": {
    "module-a": {
      "version": "0.2.0",
      "download_url": "https://github.com/username/repo/releases/download/v0.2.0/module-a-module.tar.gz"
    },
    "module-b": {
      "version": "0.2.0",
      "download_url": "https://github.com/username/repo/releases/download/v0.2.0/module-b-module.tar.gz"
    }
  }
}
```

Schwung Manager and the shared store utilities select the entry matching the
catalog module ID. If it is missing, the manager falls back to the catalog's
`asset_name` latest-release URL.

**Install Custom Module → From GitHub URL** reads the same shape. Pasting a repo
whose `release.json` carries `modules` opens a chooser listing each id and
version; picking one installs that entry (beta/stable channels apply as for a
catalog install). A map with a single entry installs without asking, and a file
with only `modules` (no top-level `download_url`) is accepted. Keeping a
top-level `version`/`download_url` beside `modules` is still worthwhile: older
managers ignore `modules` and install that one.

Optional fields: `install_path`, `name`, `description`, `requires`, `post_install`, `repo_url`. Fields like `name`, `description`, and `requires` in `release.json` override their catalog equivalents.

The release workflow should auto-update `release.json` on each tagged release (see the workflow template above for an example).

### How installation works

1. Fetches `module-catalog.json` from the main branch
2. For each module, fetches `release.json` from the module's GitHub repo (on `default_branch`)
3. Compares `release.json` version to installed version
4. Downloads tarball from `release.json`'s `download_url`
5. Extracts tarball to category subdirectory (e.g., `modules/sound_generators/<id>/`)

### Component Types

| Type | Description |
|------|-------------|
| `sound_generator` | Synthesizers and samplers that produce audio |
| `audio_fx` | Audio effects that process audio |
| `midi_fx` | MIDI effects that transform MIDI |
| `overtake` | Overtake modules (full UI control) |
| `utility` | Utility modules |

## Host Updates

The Schwung host is updated through Schwung Manager, the same place modules are. There is no on-device update surface: `[Check Updates]` used to scan the catalog and list what was outdated, then send you to the manager to install any of it — and the manager shows that same list beside the button that acts on it.

### Releasing a Host Update

1. **Bump the version** in `src/host/version.txt`:
   ```
   1.0.1
   ```

2. **Build and package**:
   ```bash
   ./scripts/build.sh
   ```

3. **Create a GitHub release** with the tarball:
   ```bash
   gh release create v1.0.1 schwung.tar.gz --title "v1.0.1" --notes "Release notes here"
   ```

4. **Update the catalog** in `module-catalog.json`:
   ```json
   {
     "host": {
       "name": "Schwung",
       "github_repo": "charlesvestal/schwung",
       "asset_name": "schwung.tar.gz",
       "latest_version": "1.0.1",
       "min_host_version": "1.0.0"
     }
   }
   ```

5. **Push the catalog update**:
   ```bash
   git add module-catalog.json
   git commit -m "Update host to v1.0.1"
   git push
   ```

### How Host Updates Work

1. Schwung Manager fetches `module-catalog.json` from the main branch
2. Fetches `release.json` from the host repo for the latest version and download URL
3. Compares to installed version in `/data/UserData/schwung/host/version.txt`
4. If different, shows "Update Host" option with version numbers
5. Update downloads the tarball and extracts over the existing installation
6. User must restart Schwung for changes to take effect

### Catalog Location

The catalog is fetched from:
```
https://raw.githubusercontent.com/charlesvestal/schwung/main/module-catalog.json
```
