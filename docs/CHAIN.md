# Signal Chain — the module contract and the chain host

Split out of `CLAUDE.md`, which keeps the pipeline diagram and points here.

Covers what a chainable module must publish (`ui_hierarchy`, `chain_params`),
the chain host's file layout, and the shape-edit verbs in `chain_reorder.c`.

### Shadow UI Parameter Hierarchy

Modules expose `ui_hierarchy` (menu structure + knob mappings) via get_param:

```json
{
  "modes": null,
  "levels": {
    "root": {
      "label": "SF2", "list_param": "preset", "count_param": "preset_count", "name_param": "preset_name",
      "knobs": ["octave_transpose", "gain"],
      "params": [
        {"key": "octave_transpose", "label": "Octave"},
        {"key": "gain", "label": "Gain"},
        {"level": "soundfont", "label": "Choose Soundfont"}
      ]
    },
    "soundfont": {"label": "Soundfont", "items_param": "soundfont_list", "select_param": "soundfont_index"}
  }
}
```

- `knobs`: array of param-key **strings** mapped to physical knobs 1–8
- `params` items: string (param key), `{key, label}` (editable), or `{level, label}` (navigation)
- Preset levels use `list_param`/`count_param`/`name_param`; selection levels use `items_param`/`select_param`
- **Use `key`, not `param`**, for editable entries. Metadata comes from `chain_params`.

### Chain Parameters

`chain_params` (get_param JSON array) is **required** for Shadow UI to know step sizes, ranges, enum options:

```c
"[{\"key\":\"cutoff\",\"name\":\"Cutoff\",\"type\":\"float\",\"min\":0,\"max\":1,\"step\":0.01},"
 "{\"key\":\"mode\",\"name\":\"Mode\",\"type\":\"enum\",\"options\":[\"LP\",\"HP\",\"BP\"]}]"
```

Types: `float` (min/max/step), `int` (min/max), `enum` (options). Optional: `default`, `unit`, `display_format`.

### Reading a modulated parameter — four forms, one rule

While a chain-mod source (slot LFO, etc.) drives `<prefix>:<key>`, the overlay
holds two numbers: the **base** (what the user set — what `set_param` writes)
and the **effective** value (base + contributions — what the overlay keeps
writing into the plugin so the modulation is audible). The read forms
(`chain_mod.c`, dispatched from every `get_param` branch in `chain_host.c`):

```
<key>              BASE while actively modulated; otherwise the plugin's value
<key>:base         BASE (explicit; falls back to the plugin value if unmodulated)
<key>:effective    driven base+mod value (the dot on the arc; same fallback)
<key>:modulated    "1" / "0"
```

**A plain read answers with the base** — read-after-write must return what was
written, or every mod-unaware UI (module web UIs, anything polling plain keys)
shows the LFO's number and the knob reads as dead (#276). A UI that wants the
driven value asks for `:effective` by name; the plugin itself is not the place
to ask, since it holds whatever effective value the overlay last wrote.

**`:effective` ON AN UNMODULATED KEY REACHES THE PLUGIN.** The chain owns the
suffix and answers from its own table while a source is routed. When none is,
it used to strip `:effective` and ask the plugin for the PLAIN key — which is
right only if the chain is the sole thing that can move a parameter, and it is
not. A synth driving its own value (MonkSynth sweeps its vowel from pad
pressure) serves `<key>:effective` itself, and that answer was being thrown
away: the suffix consumed, the plain key asked, the knob's value returned. Every
picture of that parameter sat still while the sound moved.

It now asks the plugin **by name first** and falls back to the plain key only on
a miss, so a module that has never heard of the suffix is unaffected. An empty
answer counts as a miss — an unserved key comes back as an empty buffer, and
taking that for a value would blank the reading. See `"live": true` in
`docs/MODULES.md` for the UI half: it is what makes the host ask often enough
for the answer to be worth serving.

### `synth:last_note` — the chain host's own key, and why it is a NOTE

**`synth:last_note`** — the MIDI note last played *into* the synth,
post-MIDI-FX, or `-1`.

**It is a DIAGNOSTIC. Nothing navigates on it**, and `test_voice_follow.sh`
asserts the knob grid never even reads it. It was briefly the third input to
"which voice is focused", for a module declaring neither `child_index_param`
nor `focus_param`, and that was wrong: **a sequencer plays notes**, so a
running pattern changed the editor's page on every hit in the bar. A pad press
and a clip cannot be told apart here either — both reach the synth through
Move's MIDI_OUT echo, tagged the same. The focus is the module's to declare
(see `docs/MODULES.md`, "Declaring your performance surface"); a sequencer
asking what last sounded is the legitimate use of this key.

It is reset to `-1` on instance create and on every synth load, so a
note left over from the previous module can never name a voice in a list that
no longer exists.

**Two paths feed the synth and both record it**, through one inline helper,
`chain_record_synth_note` in `chain_midi.c`. `v2_on_midi` carries the notes a
MIDI FX transformed in its `process_midi`; `v2_tick_midi_fx` carries the notes
it emitted from its `tick()` instead — **which is exactly what an arpeggiator
does**, swallowing the held note and emitting its pattern on the clock.
Instrumenting only the first means `last_note` never updates at all with an arp
in the slot, and the grid follows a pad nobody played. The same split already
bit the MIDI trace, for the same reason.

`tick()` also continues while an otherwise silent chain slot is parked by the
audio idle gate: the shim's `mod:tick` runs it alongside the LFOs, so a
time-driven MIDI FX keeps generating with no audio render behind it. If it
**delivers a message to the synth**, that same block wakes and renders, so the
generated note is heard now rather than on the next idle probe up to ~0.5 s
later. The tick is marked as already advanced, so the wake-up render does not
advance MIDI FX or LFO time a second time.

Delivery, not emission, is the trigger — and the distinction is not academic.
A slot carrying MIDI FX with **no synth loaded** (Pre mode, driving Move's own
track instrument) is silent by construction and therefore permanently idle, so
waking it on "a MIDI FX emitted" would un-park it on every generating frame to
render a synth that is not there: the idle gate switched off for exactly the
slot that can never need it.

The handshake is three calls and it is order-dependent — `mod:tick`, then one
`chain_take_midi_tick_wake`, then the render. `take` is one-shot and clears the
double-tick guard when the answer is no, because in that case no render is
coming to consume it; ask twice and the second answer erases the first. The
transitions are pure and live in `chain_idle_tick.h` so `tests/host` can drive
them (`test_chain_idle_tick.c`); the wiring is pinned by
`test_idle_midi_tick_wake.sh`.

Note-offs are ignored: a released pad is still the pad you are editing. The
record is an int store on the SPI callback and nothing else — no allocation, no
parsing, no logging.

**It reports a note and not a voice index on purpose.** Resolving the index
needs the canonical voice order — `root`'s nav links, then unlinked voice
levels, then child instances — and `chain_json.c`'s helpers are flat key scans
that cannot walk `levels` in order. A C implementation would therefore be a
*second* copy of that order sitting beside `voices.mjs`. That is the shape that
gave the metronome and `recall_quantize` the same off-by-one, and here it would
fail silently as "the grid follows the wrong pad". One fact, one
implementation: the note → voice lookup happens wherever the voice list already
lives (`src/shared/param_pages/voices.mjs` for the grid, a sequencer's own
parse for itself).

### Chain Architecture

Chain host (`modules/chain/dsp/chain_host.c` — lifecycle/set+get_param/render; helpers split into `chain_{json,params,mod,midi,patch,reorder}.c`, shared decls in `chain_internal.h`) dlopens sub-plugins, forwards MIDI to sound generator, routes audio through FX. Patches in `/data/UserData/schwung/patches/*.json`. Built-in MIDI FX: chord, arp (up/down/up_down/random). Built-in audio FX: freeverb. MIDI sources can provide `ui_chain.js` for fullscreen chain UI.

### Chain shape edits are a PERMUTATION, never a reload

Adding, removing or reordering a position used to be expressed as a run of
`<id>:module` writes, and each of those unloads the position and dlopen()s a
fresh instance — so inserting at the head rebuilt every module behind it and
removing a mid-chain FX rebuilt everything downstream. A running arp lost its
phase; a reverb lost its tail. Three set_param verbs replace that, **1-based to
match the ids**:

```
fx:insert = "1"     midi_fx:insert = "1"    open an empty position, shift the rest along
fx:remove = "3"     midi_fx:remove = "2"    unload that position and close the gap
fx:move   = "1>3"   midi_fx:move   = "3>1"  rotate the span between two positions
```

`chain_reorder.c` shifts every per-position array together (`chain_permute.h`)
and re-aims the three tables that name a position by string — modulation targets,
the two LFOs, the knob mappings. Instances keep running, so **nothing is
carried**: state, modulation base and routing are still the originals.

**Two kinds of per-position array, and the difference is a crash.** A VALUE
array is vacated by zeroing its bytes (`PERM_FIELD`). An OWNED-BUFFER array
holds a pointer to a block allocated once per position by
`chain_alloc_position_storage` and **never null** — `fx_params`,
`midi_fx_params`, and the two `ui_hierarchy` caches (`PERM_OWNED`). Those are
**rotated**: the vacated position gets the buffer displaced off the end of the
shift and its *contents* are cleared. Zeroing the pointer instead left a NULL
that `v2_load_midi_fx_slot` parsed a param table through — SIGSEGV on the SPI
callback, loading a MIDI FX in front of an existing one — and leaked the
allocation the shift overwrote.

`tests/host/test_chain_permute.sh` pins both: a new
`[MAX_AUDIO_FX]`/`[MAX_MIDI_FX]` member not in a collector fails, and the
owned/value split is derived from `chain_alloc_position_storage` rather than
trusted. `tests/host/test_chain_midi_fx_slot.sh` drives the crashing sequence
against a real `chain_instance_t` with the real loader.

Insert only opens the hole — the caller follows with the ordinary
`<id>:module` write. Both chain walks skip a hole per position, so the frame in
between renders correctly.

**Thread safety is free**: parameter requests are serviced from
`shim_pre_transfer` on the SPI audio thread, after `shadow_mix_audio`, and
nothing else touches a chain instance — a permutation cannot interleave with a
render. (That same property is what lets module loading `dlopen()` from this
thread, which *is* a pre-existing realtime violation.)

In the shadow UI, `writeChainShape` emits these verbs. It replaced
`writeChainOrder`, whose state / modulation-base / LFO-remap carries are all
deleted. `clearLfoRoutingForComponent` stays: a picker **swap** genuinely does
destroy and create a module.

The two `+` boxes add **where they are drawn** — the MIDI one at the head of the
chain (index 0), the audio one appended. Backing out of a `+` picker, or picking
`None` in one, writes nothing at all.

### Buses: a module declares which voices it can render APART

A splittable module publishes **`split_voices`** from `get_param` and exports
**`move_plugin_render_split`**. Neither is required; a module that does neither
is rendered exactly as before, and the shadow UI offers no bus affordance at all
(see `docs/SHADOW_UI.md`, "Slot buses").

```json
[{"id":"kick","label":"Kick"},{"id":"snare","label":"Snare"}]
```

```c
/* Exported alongside move_plugin_init_v2. NOT a field on plugin_api_v2_t. */
void move_plugin_render_split(void *instance, int16_t *const *voice_out,
                              int n_voices, int16_t *main_out, int frames);
```

**`split_voices` is FLAT AND ORDERED, and entry *i* is buffer *i*.** The
bus→voice map has to be resolved in C on the SPI callback, and `chain_json.c`'s
helpers are flat key scans that **cannot walk `ui_hierarchy`'s `levels` in
order** — the same constraint that makes `synth:last_note` report a note rather
than a voice index. So the module publishes a flat array and the host never
tries to walk its hierarchy for this. `split_voices_parse.h` does the scan; it
has no escape handling and no brace tracking, so an id containing `\"`
truncates and a *nested* `"id"` key is harvested as a phantom voice.

**A rejected entry is a HOLE at its own index, never a compaction.** An id that
is empty, or too long for `SPLIT_VOICE_ID_LEN`, is stored as an empty string and
still counted. Dropping it and shifting everything up would be worse than the
truncation the rejection exists to prevent: a truncated id orphans one bus,
visibly, while a shifted index silently re-points **every voice behind it** to
the wrong render buffer, with nothing on screen to say so. An empty stored id
never matches a lookup (`bus_voice_index`), so a hole resolves to Main like any
unassigned voice.

**`render_split` is a dlsym'd symbol, never a field on `plugin_api_v2_t`.**
Appending to that struct is what boot-looped a device via breakbeat's header
drift (see `CLAUDE.md`, "`host_api_v1_t` ends in a run of NULLs"): a module
cannot extend the ABI from its side, and a guarded read of a field we do not
have tests memory belonging to somebody else. A dlsym'd symbol is
absent-or-present with no offset to get wrong. `v2_load_synth` resolves it on
the synth handle and clears it on unload — the pointer is resolved against a
handle that is about to be `dlclose`d.

**`main_out` is the audio that belongs to NO voice.** A drum bus, a mix
compressor, a global filter, an internal reverb return — any master section has
audio that is not attributable to one voice, and in split mode there is no
single `out` for it to land in. It is the *same* pointer an unassigned voice is
handed, so it is usually reachable through `voice_out[]` as well; it is passed
explicitly because **it is not reachable that way when every voice is on a
bus** — assign all 32 pads of a rack and no entry points at main. A module with
no master section ignores the argument. `frames` stays last, as in
`render_block(inst, out, frames)`.

**It ACCUMULATES, and `voice_out[]` entries ALIAS.** `v2_render_block` clears
the main buffer and the *distinct* bus buffers named by `bus_mix_active_mask`,
then hands `voice_out[i]` to the module for voice *i*. Two voices assigned to
one bus get **the same pointer**, so their sum happens inside the module's own
render with no mixing pass of ours; a voice on no bus gets the main buffer, so
the sparse case costs nothing at all. Four consequences a module author owns:

- **Accumulate, never overwrite** — the opposite of `render_block`. Overwriting
  makes two voices on one bus into "whichever wrote last".
- **Never `memset` a destination.** The chain has already cleared main and the
  bus buffers before the call, and the buffers alias, so zeroing one is zeroing
  another voice's audio for that frame. This is the exact carry-over mistake a
  module ported from a single-`out` render is set up to make: its old entry
  point almost certainly cleared its own output first.
- **Never write more than `frames` frames** into any `voice_out[]` entry. These
  point at shared bus buffers, so an overrun is another bus's audio, not your
  own tail. Nothing checks this.
- **Both entry points must be state-compatible.** The host switches between
  `render_split` and `render_block` **at runtime, per frame**, on whether any
  voice is currently assigned to a bus — assigning one voice on the shadow UI
  flips the module's active entry point mid-stream with no reload. Same voice
  allocator, same envelope / LFO / phase state, or the flip is audible.

`bus_mix.h` holds that arithmetic, header-only so `tests/host` can run it
natively: `v2_render_block` lives in a translation unit that cannot be built on
the dev machine, which is how arithmetic like this ships untested.

**Two threads own a bus, and the split is the design** (`chain_bus.c`). The RT
side (the SPI callback) owns the **request** — which module, which voices, the
send levels — and never allocates, opens a file or `dlopen`s. The **worker**
(`chain_bus_worker_fn`, SCHED_OTHER on cores 0–2) owns the **realisation** —
the bus buffer, the `dlopen`, the `create_instance`, the ~1.1 MB param table.
`get_param` answers from the *request* side, so the UI never reads a field the
worker is writing and "what is loaded" is positional and immediate rather than
lagging a load. Two gates join them: `buf` (release/acquire) and a **sequence
number**, not a flag — the boolean it replaced could be resurrected by a
preempted worker, putting `process_block` on the audio thread in a race with the
next reconcile's `destroy_instance` and `dlclose`.

**That worker is why the threading contract is now true-with-one-exception**;
see `src/host/plugin_api_v1.h` and rule 4 of `docs/REALTIME_SAFETY.md`, and keep
all three in step.

### Per-voice sends: a superset over the bus send, not a replacement

The aliasing above is what makes a bus free, and it is also what makes a bus
**coarse**. Two voices in one bus are handed one pointer and are already summed
by the time the chain sees the buffer, so they cannot be scaled differently: a
slot's per-bus send levels are `SLOT_BUSES × BUS_MIX_SENDS` = **16**, with every
voice belonging to exactly one bus. The reference consumer, `schwung-dr32`, carries
**64** — a `send_db[0]`/`send_db[1]` on each of 32 pads. It could not drop its
internal sends and adopt the platform feature without losing capability, which
is the test of whether the feature is sufficient.

So a voice may carry its own two levels, and **nothing existing changes
meaning**:

| | taken from | when |
|---|---|---|
| **per-BUS send** (unchanged) | the bus buffer, **post-insert**, post-fader | after the bus's chain runs |
| **per-VOICE send** (new) | the voice's **own** audio, **pre-insert**, post-fader | straight out of `render_split` |

### The slot send: the drain point after the slot FX

A bus send and a voice send both need the module to publish `split_voices`, and
one module in the fleet does. **The slot send needs nothing of the module**: the
whole slot feeds Send A and Send B, which is what makes the global send buses
reachable on an ordinary synth at all — and is the classic reason a console has
them, one reverb shared by four slots instead of four instances inside them.

It could not exist while `chain_drain_sends` was the only tap. That runs
immediately after `render_block`, and under the same-frame-FX mode the device
always runs, `render_block` returns the **raw synth** (the `external_fx_mode`
early return) while the slot's own 8 FX run later, in the shim. There is no
post-FX buffer at that point, so a slot send taken there would have been
pre-FX while every bus send was post-insert — two meanings behind one control.
It shipped once as exactly that and was inert; the level was written, saved,
restored and read by nobody.

`chain_drain_main_send` is the second tap, and the shim calls it from the **mix
pass** instead, at the three sites where a slot's finished audio exists:
`shadow_slot_fx_deferred[s]` on the normal path, the inline legacy branch, and
`fx_buf` under `rebuild_from_la` (where the slot is Move's track plus the synth
through the same chain — inseparable by construction, the same reason a stem is
a slot). The audio is passed IN, because the chain does not hold it.

The timing works because `send_accum[]` is **cleared in the render pass**, which
runs post-ioctl, *after* the mix pass: clear → per-bus and per-voice drains →
ioctl → the next mix pass's slot drains → the send-bus loop consumes. Both taps
describe the same block and neither is consumed twice.

Post-fader like every other send here — the shim passes
`shadow_effective_volume(s) * fade.gain`, which is 0 for a muted or soloed-out
slot. The level is `buses:main_send<N>`, the key `chain_bus.c` already read and
persisted; it is edited in **Slot Settings** (a `Sends` page on the knob grid,
two rows on both settings lists), never on the bus Send Mixer, because a slot
with no buses never sees that screen.

The three **sum** into the same `send_accum[]`. A voice with all-zero per-voice
sends **costs nothing and still aliases** into its bus buffer exactly as before
— you pay only for what you use.

**The partition rule is: a voice is solo-buffered iff any of its per-voice send
levels is above zero.** It lives in `bus_mix.h` (`bus_mix_solo_mask`,
`bus_mix_build_table_split`) beside the routing it modifies, because that header
is what `tests/host` can compile and run — `test_bus_mix.c` asserts the sparse
case is **pointer-for-pointer identical** to the pre-sends build and that not
one pool slot is touched, which is the property that keeps buses cheap. A
solo-buffered voice renders into `chain_instance_t::voice_send_buf[i]`, its
sends are taken from that in `chain_drain_sends`, and its audio is then
accumulated into the destination it would have had — so it still reaches its
bus and still goes through that bus's inserts. `bus_mix_active_mask` is
deliberately unchanged by the partition for exactly that reason.

**The pool is 16 KB inline on the instance and does NOT go through the bus
worker.** Everything else in this feature does, because it has to be
*allocated*; this does not — the array is part of the instance, live for exactly
as long as the instance is, so there is nothing to publish, no release/acquire
pair and no lifetime question. It is not on the callback's stack either.

**The tap is chain-side. The module is never told sends exist** — it is handed
a pointer and accumulates into it, the same contract as before.

Two things the drain does that are not obvious from the arithmetic. It runs in
`chain_drain_sends` rather than in `v2_render_block` because **`accum` does not
exist there**: the shim owns the global send buses and passes them in after the
render, together with the slot's volume, so that is the only point at which a
per-voice send can be both taken from the voice's own audio and scaled by the
fader. And `voice_send_mask` is cleared on **every** path out of
`v2_render_block`, bypass included — "has a level" is not "was rendered this
frame", and draining on the level alone would send a voice's final 128 frames
forever.

### THE MODULE OWNS A VOICE'S SEND LEVEL

Three tiers of send exist and each is owned where the thing it sends lives:

| Tier | Owner | Where the control lives |
|---|---|---|
| **Voice** | the **MODULE** | its own pages |
| **Bus** | the host | the bus's row on the Send Mixer |
| **Slot** | the host | Slot Settings |

The host briefly owned the first tier too — an id-keyed config, a fader per
voice on the Send Mixer, a `buses:voice<V>:send<M>` route and a `voice_sends`
array in the slot document. dr32 already published per-pad `send1`/`send2`
knobs on its own `pads` level, beside pan and cutoff, so **the same concept
appeared twice, in two places, meaning different things.** All four of the
host's halves are deleted. The audio machinery — the solo partition, the
fold-back, `chain_drain_sends` — is untouched; only the source of the numbers
moved.

**A module declares a key TEMPLATE beside its voices:**

```json
"split_voices":      [{"id":"pad1","label":"Kick"}, …],
"voice_send_params": ["{id}_send1", "{id}_send2"]
```

Both are served through `get_param`. `{id}` is substituted **verbatim** with
the voice id, so the host reads `pad1_send1`, `pad1_send2`, … straight off the
module's own parameter surface.

- **Array position is the send index.** `[0]` is Send A, `[1]` is Send B. A
  shorter array declares fewer sends — a real answer. Longer than
  `BUS_MIX_SENDS` is an **error and the whole declaration is refused**, never a
  silent truncation: a module that believes it declared three sends while the
  host kept two has a control writing into nothing.
- **An entry with no `{id}` is refused too**, for the same reason — it would be
  one key for every voice, i.e. every pad writing the same level, which looks
  like a working feature.
- **A module declaring nothing gets no per-voice sends.** That is the correct
  fallback and not a gap: put the voice in a bus and ride the bus's send.
- **The host never adjusts the id it was given.** If a module's `split_voices`
  ids do not address its own params when substituted, that is the module's
  contract to fix — a host that corrected an off-by-one would be unpredictable
  for every other module.

**THE RANGE IS THE MODULE'S, AND IS NEVER ASSUMED.** A send level is 0..127
(`BUS_MIX_SEND_LEVEL_MAX`, 127 exactly unity); a module's own parameter is
whatever it says it is — dr32's is dB over −70..+6. The host looks the
parameter's declared range up in the module's own `chain_params` (the same
metadata the knob grid draws the control from) and maps:

| `unit` | law |
|---|---|
| `dB` | `127 × 10^(v/20)`, clamped — **0 dB is exactly unity** |
| anything else | `127 × (v − min) / (max − min)` |

In both, a value **at or below the declared minimum is exactly 0**, so the
control's own off position is off whatever floor the module chose. **When the
metadata cannot be found the host REFUSES that send** rather than picking a
scale — assuming 0..127 mis-scales a 0..1 module by two orders of magnitude,
assuming 0..1 mutes a 0..127 one, and both are silent. The lookup tries the
focus-addressed spelling first (`{id}_send1` → `send1`, which is how a
per-voice param is actually authored in a `ui_hierarchy`, once on the child
level, because 32 voices × N params would not fit `chain_params`) and then the
fully substituted key.

All of that is in **`src/host/voice_send_source.h`** — header-only for the same
reason `bus_mix.h` is, so `tests/host/test_voice_send_source.sh` compiles and
RUNS it; `chain_bus.c` is a translation unit the dev machine cannot build.

**`voice_send[]` is a CACHE, not configuration.** Nothing about it is saved: the
levels ride in the synth's own opaque `state` blob, which the slot document
already carries, so a reload restores them by the same route every other one of
the module's parameters takes. It is refreshed two ways, and the split is
deliberate:

- `chain_voice_sends_poll` runs on the render path, **before** the solo mask
  (which is computed from the cache), and asks the module for
  `VOICE_SEND_POLL_PER_FRAME` = 4 keys a frame — a 32-pad rack sweeps in 16
  frames (~0.36 s). A module's `get_param` is on the SPI callback, so the full
  64 calls cannot be a per-frame cost. This is the **ground truth**, catching
  what no write of ours went past: a state restore, a preset load, a value the
  module moved itself. Those are followed by silence.
- `chain_voice_sends_touch` sees a `synth:` write whose key ends like one of the
  declared templates and arms a **full sweep next frame**, so a knob turn is
  heard immediately. It never sets a level from the written value — the module
  may clamp, and the key may be a focus alias (`pad_send1`) naming a pad the
  host cannot resolve. It says "ask again now", not "the answer is".

**A key the module does not serve leaves the level ALONE.** An unserved read is
not an answer of zero, and letting one become a level is how a send silently
mutes. `chain_voice_sends_load` is the one place the cache is cleared, on the
one event that changes the voice list — a synth load or unload — because a level
cached against the previous module's render index would be a send on whatever
voice now holds that index.

Worst case, all 32 voices carrying a distinct level, the added per-frame work is
a 16 KB clear, a 16 KB fold-back and 32 × 2 scaled adds. The sparse case is a
32-bit mask scan.

### The bus↔send seam, and whose design it is

A bus's audio is summed into the slot's main output **before** the slot's own
eight audio FX, so a slot compressor sees the whole kit; the two **global send**
levels are taken from the post-insert bus buffer at the same point, and drained
by the shim, where the per-voice levels above are added to the same
accumulators. The sends themselves — the topology, the post-fader rule, the
return levels, the feedback-safe A→B and the generic FX-bus picker — are
documented in `docs/SHADOW_UI.md`.

**Design credit: PR #121 by legsmechanical**, which designed and
device-verified the global-send half of this feature: two post-fader send buses
hosted as `master_fx_slot_t`, a `send_accum[]` in the shim, return levels, the
A→B ordering that makes feedback impossible by construction, shared presets, and
one picker over all three FX buses. That branch is unmergeable — its merge-base
is 2026-03-04, `main` is 1696 commits ahead and the branch carries 864 of its
own — so this is a re-implementation of its design on current `main`, not an
independent invention of it. `send_fx_key.h` carries the same credit at the
point the keys are parsed.

### Automation lanes — a clip's knob moves, recorded and played back

A **lane** records a parameter against the clip playing on a Move track and
plays it back every loop. One lane is `(track, clip slot, target, param)` — the
same `(target, param)` address the knob grid, the mod bus and the E16 surface
already use — plus a *fingerprint* of the clip it was recorded against. Its
content is an ordered list of breakpoints, each `(phase in beats from the
clip's loop start, value in the parameter's own units)`.

The pure model is `src/host/lane_store.{h,c}` (runnable from `tests/host/`); the
`lanes:state` document is `src/host/lane_serial.{h,c}`; the glue that knows
about `chain_instance_t`, parameter types and the mod bus is
`src/modules/chain/dsp/chain_lanes.c`. `lane_tick` runs once per block from
`render_block` **and** from the `mod:tick` branch on a silent slot — the shim
skips `render_block` on a silent slot for 171 frames in 172, and a lane must
keep playing through silence.

**ON by default; `/data/UserData/schwung/lanes_off` is the KILL SWITCH** (#564,
`SHIM_FLAG_LANES_OFF` in `shim_worker.h`, pinned by
`tests/host/test_lanes_default_on.sh`). It was an opt-in `lanes_on` while
lanes could attach to the wrong clip silently; the live model closed that. The
flag is pushed per slot with no restart. Disarmed, the chain RELEASES whatever
it is driving and then does nothing — merely stopping the tick would leave an
override asserted and the parameter stuck where the clip left it.

#### It is ABSOLUTE, and that is why `chain_mod` grew an override class

The lane *is* the value; the knob is the base underneath it. So
`chain_mod_recompute_effective` computes

```
effective = clamp((override ? override : base) + Σ offset contributions)
```

One source per target may be flagged `is_override`. **LFOs still sum on top** of
whatever the lane plays, exactly as they sum on top of the knob, and clearing a
lane goes through the ordinary clear path (`chain_mod_emit_override` with
`enabled = 0`), so the parameter **returns to the knob** with a forced write
rather than sticking wherever the lane stopped. Nothing about write throttling,
the change epsilon or base tracking on `set_param` is re-implemented: a lane is
just another source.

**An unarmed knob turn must not be inaudible.** Under an absolute lane a turn
moves the base, which the override masks, and the encoder reads as broken. So an
unarmed turn **punches through until the loop comes round** — per
`(target, param)`, expiring when the phase wraps past where it started, so it
survives a tempo change and needs no timer. An *armed* turn cancels any open
punch on that lane, or the point just recorded would sit silent for a loop.

#### VERIFIED END TO END ON HARDWARE (2026-09-13)

Driven through the param channel with `schwung-testd`, against
`bouba-kiki` in slot 0 — which is how recording and p-locks were verified
without a hand on the device: a lane records from a **param write**, and an
injected knob CC cannot produce one (the drain writes Move's mailbox, not
Schwung's param channel).

**A p-lock, with the transport STOPPED:**

```
SET_PARAM lanes:plock synth pinch 9.0 0.9   ->  lanes:plocked = 1
GET_PARAM lanes:state                       ->  V 2
                                                L synth pinch 0 2 8 12 3 50 1
                                                P 9 0.899999976 1
```

Keyed to (track 0, slot 2) = T1 s3, the fingerprint matching the file's clip
(loop 8..20, 3 notes, first note 50), one point, `hold = 1`.

**And it reaches the synth, not just the mod bus.** `:effective` and
`:modulated` prove only that an override is registered — this project has been
burned by exactly that (`:effective` is the bus's own table). The independent
witness is the plugin's own state blob:

```
synth:pinch            0.47   (the user's knob, untouched)
synth:pinch:effective  0.9
synth:pinch:modulated  1      <- the on-screen lane-driven mark reads this
synth:state            {"pinch":0.9, ...}   <- the synth itself
```

`lanes:clear` then returned all four to 0.47 / 0 — the release reaches the
plugin too.

**Recording a pass**, armed by injecting Move's own Record button (`lanes:armed`
went 0 → 1, LED `SOLID`), five writes ~0.7 s apart:

```
P 9.5416666666666679 0.100000001
P 11.583333333333332 0.25
P 13.625 0.400000006
P 15.625 0.550000012
P 17.583333333333336 0.699999988
```

**Those phases are CLIP time** — 9.54, not 1.54 — which is the clip-time change
proving itself on the device rather than in a fixture. Playback interpolated
along the curve (0.13 → 0.37 → 0.61 → 0.70, holding past the last point).

Two things this also settled, both previously listed as unverified: the
`:modulated` mark exists and reads 1, and the clip gained **no notes** from
arming Record (`[50, 50, 60]`, loop 8..20 unchanged).

#### Step p-locks

A p-lock is **hold a step, turn a knob** — set a value *on* that step.

> **Where the facts come from now.** The clip, its scroll, its length and the
> grid are read from Move's live model (`shadow_lanes_step_phase()`,
> `docs/MOVE_MODEL.md`). The step strip and the `Song.abl` re-parse
> (`clip_regions`) that some bullets below name were deleted in #569; those
> bullets are kept for what they measured, and say so.

- **A point can be a RECTANGLE.** `lane_point_t.hold` says "this value stands
  until the next point" instead of ramping into it, because that is what a
  p-lock is: under plain interpolation two neighbouring p-locks glide into each
  other and sound like automation rather than a sequencer. It is **free** —
  `{double, float}` is 12 bytes padded to 16 — and it is in the format now
  precisely so nothing has to be migrated later. `stepped` (the parameter's
  type) and `hold` (the point's own shape) are independent, and **the LEFT
  point of a segment decides it**. A write within `LANE_MIN_POINT_BEATS`
  replaces the shape along with the value, so recording a sweep over an old
  p-lock produces a slope and p-locking over a recorded point produces a
  rectangle. Serialized as an optional third field on the `P` line, absent
  meaning 0, so an ordinary sweep's document is byte-identical to before.
- **MOVE NAMES THE DISPLAYED PAGE ITSELF, and that is the whole mapping.**
  `stepEditorScrollPosition` is the origin of the 16 buttons in quarters, per
  clip, so a held step is `phase = scroll + step * step_resolution` —
  `step_plock_phase_from_scroll()`. No bar, no signature, no page count: 4/4
  and 11/8 are one code path.

  It replaced a bar-and-page reconstruction that could only REFUSE a bar
  spanning more than 16 buttons (`MULTI_PAGE`), which is every bar of an 11/8
  set at 1/16 — 22 steps — so p-locks did not work at all there. The bar form
  survives for a clip the file has never seen.

  The scroll is read LIVE from the model (it was file-aged, and a step-strip
  cross-check papered over that; both are gone). A scroll at or past the
  clip's end — Move lets you page onto the `+` beyond a clip — is still
  refused (`outside_clip`).
- **A TRIPLET GRID DEACTIVATES EVERY FOURTH BUTTON**, so a page is 12 steps
  across 16 buttons and `button != step` (button 4 is step 3, button 14 is
  step 11; button 3 refuses). Measured: at 1/16t one right-arrow moved the
  scroll 0 → 2.0, exactly 12 × (1/6). Carried as a flag beside the
  resolution because the DURATION cannot reveal it — 1/16t and a straight
  1/24 are both 1/6 of a quarter. Without it every value from the fourth
  button on lands progressively early, which reads as "triplets drift".
- **The Step Grid is GLOBAL PER SET** (Move's manual), so parsing it once at
  song level is right and there is no per-clip grid to miss.
- **A P-LOCK EDITS THE SELECTED CLIP, NOT THE PLAYING ONE.** The live identity
  decodes PLAYBACK and says `clip_slot -1` for a stopped track — correct for a
  lane's position gate, and wrong here, because step editing is mostly done
  stopped. Move records the selection as **`isPlaying` on the clip**, which
  survives a stop and names the clip `Shift+Step 14` just created. The model's
  `PlayingState` answers exactly that, live (with the transport stopped it
  names the selected clip), so the file lookup that did this is gone.
- *(RETIRED with the strip.)* **The bar strip's vocabulary** (manual): a
  **thick** segment is the selected bar *in* the loop, a **thin** one is in
  the loop but not selected, and a **`+`** is a bar *outside* it. A one-bar
  loop draws thin with no thickening, so "bar 1" and "cannot say" drew alike.
- **A refusal can name itself.** `lanes:plock_reason` reports the last refusal
  per slot (`no_bar`, `no_grid`, `bad_index`, `multi_page`, `outside_clip`,
  `bad_request`, or `ok`). The translation runs on the SPI callback where
  `shadow_log()` is a no-op, so without this a p-lock that did nothing offered
  one bit — `lanes:plocked` staying 0 — for five distinct causes, and one
  defect hid another.
- **`lanes:plock_step` IS THE GESTURE'S KEY**, and the step→phase translation
  happens **once**, shim-side, because every fact it needs lives there: the
  scroll, the grid and the clip's length, all from the model. The UI passes only
  `"<target> <param> <step> <value>"`, so neither it nor the chain carries a
  copy of the arithmetic — this feature has already paid twice for computing
  one fact in two places.
  **Verified on hardware:** under 4/4, `lanes:plock_step synth pinch 4 0.81`
  produced `P 1 0.810000002 1` — phase 1.0, keyed to the live clip with its
  fingerprint — and under 11/8 the same call was refused, because 22 steps to
  the bar is not placeable on 16 buttons.
  **It must be translated in BOTH param paths.** The first version lived only
  in `shadow_direct_set_param` (the web UI's ring buffer), so the key the
  gesture will actually use went through the SHM handler, fell through to the
  chain — which serves `lanes:plock`, not `plock_step` — and was dropped with
  *no log line at all*, because the branch was never reached.
- **The page must come from the SAME track's clip.** The strip reported
  whichever track's editor it last decoded; the model reads the scroll off the
  slot's own track's clip, so a foreign page cannot be used.
- **THE GESTURE IS BUILT AND VERIFIED END TO END.** `step_observe` has the shim
  forward Move's step notes to the UI; the UI remembers which is held and, on a
  knob **commit**, writes `lanes:plock_step`. Driven entirely by the harness —
  long-press Track 1, jog click into the component, hold note 20, turn CC 71 —
  it produced `P 1 0.0350000001 1`: bar 1 step 5, the value the knob made, a
  rectangle, keyed to the live clip. Under 11/8 the same gesture is refused and
  the log names the reason.
- **The forward is PASSIVE, so a p-lock also toggles a note.** Nothing is
  withheld from Move (measured: a step press took the clip 3 notes → 4 → 3).
  Withholding needs a latched both-edge swallow in the MIDI filter, whose
  failure mode is a stuck button or a note Move never sees released. Undo fixes
  a stray note; a stuck filter does not, so that is its own change — and it now
  has a harness that can test it (`inject_as_hardware`).
- **The write hook WRAPS `setParam`, it does not sit on one call site.** A knob
  turn's write is DEBOUNCED through `flushDueWrites`, so hooking the immediate
  commit missed the very gesture it exists for: the parameter moved on the
  device and the hook never fired. Six write sites today, and six will not stay
  six.
- **A MODULE THAT DRAWS ITS OWN SCREEN COULD NOT P-LOCK, and the decision had
  to move below the UI.** Both halves of the gesture lived in the host's
  param-pages path: `onValueWritten` is part of the io the HOST builds, and
  `reconcileStepObserve()` arms `step_observe` only while `VIEWS.PARAM_PAGES`
  is up. A module binding the controller from its own `ui_chain.js` (9W9,
  via `createController`) supplies its own io and runs in `COMPONENT_EDIT`, so
  it had neither. **Recording worked there the whole time** —
  `lane_on_set_param` intercepts every component write, whatever UI made it —
  which is exactly what made this read as a module bug rather than ours. Same
  shape as the enum peek, which lived in the same layer and was invisible to
  the same modules.

  So a component write made while **exactly one** step is held is also a
  p-lock, decided in `shadow_lanes_plock_from_write()` where every write
  already passes. The live write still happens first, so the knob sounds as it
  would with no step held; this only adds the breakpoint.

- **A RECORDING PASS IS NEVER CONVERTED, and that is why the first attempt was
  reverted.** It added a p-lock after every component write while a step was
  held. A p-lock writes a RECTANGLE at one phase; recording writes a SLOPE
  across a span — into the same lane — so a stale or incidental held step
  punched stepped points through a take as it was being recorded. The report
  was not "the p-lock did nothing" but *"or even automation? worse than
  before"*, which is the worse failure of the two. The guard asks the chain
  `lanes:recording`, which IS the record branch's own condition
  (`lane_is_recording`), never a host-side restatement of it; **a failed read
  is not a "no"**.

- *(Strip-era, kept as a record.)* **`no_bar` ON A MODULE'S OWN UI WAS A
  STATE ARTIFACT, not a structural blocker** — and believing otherwise cost
  the revert. With 9W9 on its own screen and its clip playing,
  `lanes:plock_step synth bd_c_drive 3 100` landed as `P 0.75 100 1`; the
  strip only ever named ONE track. Today `no_bar` means the track's clip is
  not a MIDI clip (no scroll).

- **THE GESTURE IS SILENT BY NATURE, so it needs a MARK.** A p-lock changes
  nothing audible until the loop reaches that step, so "did that work?" had no
  answer on any screen — and eight p-locks that landed correctly on hardware
  were reported as the feature not working. That is worse than a refusal,
  which at least names itself in `lanes:plock_reason`.

  `shadow_control_t.plock_seq` is bumped once per **accepted** p-lock — asked
  of the chain via `lanes:plocked`, never assumed from "we forwarded it", or
  the mark would appear for an unknown param or a full store. All THREE write
  paths confirm (write-time, SHM, direct/web) or the gesture reports itself on
  some screens and not others. `drawPlockMark()` draws the knob grid's own
  mod-dot plus, top right, for 600 ms, from the overlay block **after** the
  view switch — which is what puts it over a module's own frame too. It is
  read straight out of SHM: a `lanes:plocked` param read per frame is ~2.8 ms,
  more than a whole page render.

- **HOLD A STEP AND SEE WHAT IS LOCKED ON IT** — the READ half, which did not
  exist while the write half worked. You could set a value on a step and never
  see one again, which is most of why a working gesture was reported as broken.

  `<target>:<param>:held` is answered by the SHIM, because the held step and
  the step→phase arithmetic both live there and the chain knows only phases;
  the chain evaluates its lane at that phase (`lanes:probe`) and answers
  `"<value> <exact>"`. **`exact` is a separate fact**: it says a point SITS on
  that step (within `LANE_MIN_POINT_BEATS`, the window `lane_write` replaces
  in) rather than the curve merely passing through, so "turning here edits
  this point" is what the mark means. Every kind of "no" — no step, two steps,
  a step that cannot be placed, no lane, nothing at that phase — is the EMPTY
  STRING, and none of them is the value 0.

  **The window goes with the question.** `lane_eval` answers nothing for a
  `loop_len` of 0, and the chain's live geometry IS 0 whenever the transport
  is stopped — which is when step editing is mostly done, so the first version
  read "nothing locked here" for every p-lock on a stopped clip. The host
  passes `[0, clip_len)`, which it has already computed for the translation's
  own OUTSIDE_CLIP bound. Verified on hardware, transport stopped: step 0 →
  `101 1`, step 2 → `101 0` (the curve holds, no point there), step 4 →
  `109 1`, a parameter with no lane → empty.

- **THE GESTURE IS ELEKTRON'S, and two of its rules were missing.** Holding a
  trig shows what that step will play; an encoder turn continues **from the
  value on screen**; releasing returns the display to the track's values; and
  **the track value is not what a trig-held turn changes.**
  - The turn seeds from the lock (`heldValues`) rather than the base, or the
    first detent jumps from a number you can see to one you cannot and then
    p-locks the jumped value. An unlocked param under a held step still seeds
    from the base — also Elektron: the first turn CREATES a lock from what the
    track is doing.
  - A landed p-lock **REPLACES** the live write rather than accompanying it.
    The first version applied both, so one gesture silently changed two things
    and the one you did not ask for is the one that plays on every other step.
    Only a p-lock that LANDED suppresses the write: a refusal falls through to
    the ordinary write, so a knob never goes dead for a reason nothing states.
  - The optimistic value cache follows the same rule (`cacheWritten`), or the
    base cache ends up holding a number that belonged to one step — and
    nothing re-reads a key that already has a value until the cursor comes
    round, so the knob would keep walking from it after the finger came off.
  - `knobStates` for locked keys are dropped when the finger moves between
    steps or comes off one, because the knob engine seeds once and then walks
    its own state.

  The display is the renderer's existing `decorations[slot] = {locked, value}`
  — the sequencer parameter-lock path, whose own comment already said "on the
  step-held view, where locks are read". **A caller's own decorations win**;
  `heldDecOwned` is what lets the release clear only what the grid installed.

- **Which step is held comes from the SHIM, not from an io hook**
  (`shadow_control_t.held_step`, a byte; `shadow_get_held_step()`). The shim
  already decides it for the write side, so the value shown and the value a
  turn replaces cannot disagree — and a hook only the host's io supplied would
  have been invisible to every module-drawn grid, which is the mistake this
  feature has now made three times. Verified on hardware: step note 20 →
  `held_step 4`, release → 255, **two steps down → 255** (the "exactly one"
  guard).

- **A P-LOCK ENDS AT ITS OWN STEP — "you're just editing a step".** A held
  point used to stand until the next point, and the "before the first point"
  rule held it BACKWARDS to the start, so one lock at step 4 was the whole
  bar: measured on the device, all sixteen steps reported the locked value and
  playback was already at it before phase 1. That is what an automation lane
  does; it is not what locking a step means, and the in-product help promised
  the second one.

  `lane_point_t` carries a **`span`**, and a spanned point owns
  `[phase, phase+span)` and nothing else. Outside every span the lane answers
  as if the spanned points were not in the array — which is what lets a
  recorded sweep keep playing underneath a lock, and what makes a lane of
  nothing but locks go SILENT between them so the knob owns the parameter
  again. **Zero is the legacy meaning** (hold until the next point), so every
  lane already on disk behaves exactly as it did and a recorded sweep never
  has a span at all.

  **The step LENGTH comes from the host**, which is the only side that knows
  the grid — the chain is told, never asked to work it out, the same split as
  the phase. It rides in `lanes:plock` as an optional field BEFORE the value
  (the value is whatever remains verbatim, since an enum option can contain
  spaces), told apart from a value by requiring both a number there AND
  something after it. Serialized as an optional FOURTH field on the `P` line,
  written only when a held point has one.

  Verified on hardware: `P 1 0.899999976 1 0.25` stored for step 4 of a 1/16
  grid, `<key>:held` empty on steps 0, 2, 3, 5, 8 and 15, and in pixels —
  holding the locked step changes 360 bytes of the panel, holding its
  neighbour changes **zero**.

- **A P-LOCK PLAYS ON THE FIRST PASS, and it used not to.** Reported from the
  device as "they seemed to need a loop first", and that was exactly right:
  `punch_until_wrap` hands a parameter to the knob until the clip wraps, and
  it is set by an unarmed component write under an existing lane. The old
  gesture wrote the VALUE and the LOCK, so the value write punched the lane
  out and the lock — correctly stored — was silent until the loop came round.

  A landed p-lock replaces the live write now, so nothing punches. A REFUSED
  one still writes the value and still punches, which is the right way round:
  no lock was stored, so the turn must be audible. Both directions are in
  `tests/host/test_chain_lanes_playback.c`, including that an unarmed turn
  still punches — without that control the first assertion could pass for
  reasons having nothing to do with the punch.

- **REMOVING ONE STEP'S AUTOMATION: hold DELETE, then PICK.** There was no
  grain for this at all — `clear`, `clear_clip`, `clear_param` and
  `clear_target` each take a whole lane or more, so getting rid of one bad
  p-lock meant throwing away that parameter's entire automation.

  Elektron removes a lock by **pressing the encoder** of that parameter, and
  **Move has no encoder press** — the only press is the jog. So the gesture is
  the one this grid already uses for instance copy/clear: with a step held,
  **Delete arms**, a **knob touch picks** that parameter, and **releasing
  without a pick takes the whole step**. The notice says so, because a gesture
  nobody can discover is one nobody uses. The pick is on the TOUCH, not a
  turn: a turn under a held step writes a p-lock, so asking for one would
  create the thing it is meant to remove.

  **Delete must be claimed even when the module has no child levels**, or it
  falls through to Move, which deletes the CLIP. That check sits before
  `instanceLevel()` for exactly that reason.

  `lanes:clear_point` takes `"<phase>"` (every lane of the clip) or
  `"<phase> <target> <param>"` (one), and the host translates the held step
  through the SAME function the write uses, so a clear and a p-lock cannot
  disagree about which step is which. A point is "on" the step within
  `LANE_MIN_POINT_BEATS` — the window `lane_write` replaces in — and a
  recorded point sitting there goes too: refusing exactly where a sweep
  crosses a visible step would be worse than a curve with one fewer
  breakpoint. **A lane emptied this way is freed and its override released**,
  or the parameter stays stuck at the value it last drove instead of returning
  to the knob. Undo takes the whole store, like every other clear verb.

  **Verified on hardware:** two locks on step 9 and one on step 11; clearing
  one parameter left the other's lock reading `55 1` and turned the cleared
  one's answer to `55 0` (the curve still passes, no point there); clearing
  the rest emptied it; step 11 still read `55 1`.

- **A STEP IS TWO GESTURES AND THE RELEASE SAYS WHICH: tap toggles the note,
  hold locks the parameter.** The grid withholds every bare step press so that
  locking a value does not also write a note — and swallowing it outright took
  Move's own step editing away for as long as the grid was on screen: while
  Schwung was up you could not put a note on a step at all. Elektron splits the
  same button the same way, so the press is DEFERRED rather than swallowed
  (`step_note_withhold`, `STEP_TAP_MS` = 250). Under the threshold Move is
  handed the press and release it never saw, synthesised into the free tail
  **after** `shadow_midi_in_compact()` (where the slots are contiguous and
  nothing above may still be pairing `sh[j]` with `hw[j]`), note-on in one
  frame and note-off in the next. Over it, Move is told nothing: that is a
  **lock trig** — automation on a step with no note.

  Both swallow sites take the decision through one function, because a tap can
  end *after* the grid is dismissed and is still a tap. A release with no
  recorded press replays NOTHING, or a latch surviving a redeploy puts a note
  on a step nobody touched.

  **Verified on hardware** by counting notes in `Song.abl`: a 1.5 s hold left
  the clip at 25 notes, a 90 ms tap took it to 24, and another tap restored it.

- **THE WHOLE GESTURE IS VERIFIED IN PIXELS, ON BOTH KINDS OF GRID**, by
  locking every parameter of a module at one step through the test bus,
  holding that step, and diffing the OLED (`/dev/shm/schwung-display-live`):

  | module | grid | bytes changed while held |
  |---|---|---|
  | hank (no `ui_chain.js`) | the HOST's `PARAM_PAGES` | 564 |
  | 9W9 (`createController` from its own `ui_chain.js`) | its own | 278 |

  In both the label bands become inverted strips carrying the locked value.
  (The dials *jumped* to it at the time; see the next bullet for why they no
  longer do.)

- **A LOCK IS SHOWN THE WAY MODULATION IS: the pointer keeps the BASE and the
  mark rides at the step's value.** The lock used to replace the pointer,
  which made one picture mean two different things — while you held the step
  the pointer was the step's value, and while the lane played it back the
  pointer was the base with a mark at the driven value. Same cell, two
  grammars, and the user has to know which mode they are in to read it.

  Now they are the same picture. Rendered side by side, "an LFO is driving
  this to 0.1" and "this step plays 0.1" are pixel-identical in the knob:
  pointer at 0.9, mark at 0.1. What a held step adds is the corner mark and
  the inverted band, which say *which step* rather than *what value*. **The
  mark is also what moves as you turn**, because the value being set is the
  step's, not the track's — and a widget that can only show one value shows
  the lock, for the same reason it shows a modulated value. Both had to be checked: the host grid and a
  module-drawn one differ in exactly the layer that has now hidden four
  separate facilities from module-drawn grids.

  **Locking 40 keys hit the store**: 31 landed and the rest were refused
  `store_full` against `LANE_MAX` 32, which is the cap doing its job.

- **`step_observe` HAD TO BE ARMED FOR A MODULE-DRAWN GRID TOO, and this is the
  fourth instance of one blind spot.** It asked `view === VIEWS.PARAM_PAGES`
  alone, so on 9W9 — which draws its grid in `COMPONENT_EDIT` from its own
  `ui_chain.js` — no step was forwarded to the UI and **no step was withheld
  from Move**. It fails silently in both directions: no p-lock gesture, and
  every press toggling a note. Measured before the fix: a 1.5 s hold ADDED a
  note and a tap removed one, i.e. Move receiving every press as if the grid
  were not there. The condition is now the same "a module owns this screen"
  test `reconcilePadBlock` uses, so the two cannot drift. A p-lock is a CHAIN
  gesture — any component's parameter can be locked — so which UI draws the
  knobs cannot decide whether a held step means "lock this".

- **The shadow UI had no observable for its own view**, which is why driving it
  from a harness was guesswork — and why a `ReferenceError` in a reconcile
  (`currentView`; the variable is `view`) went unnoticed while it aborted every
  tick. There is a throttled `ui_view:` line now, behind the debug flag.

#### Recording on a clip Move has not saved yet

> **RETIRED — the model names a new clip, its length and its origin at once**
> (`docs/MOVE_MODEL.md`, "Automation lanes on the model"). The fallback that
> lived here — a length from the step strip, the identity and origin from
> `Song.abl` ~10 s later, then **adoption** (`lane_adopt_fingerprint`,
> `origin_pending`) — is deleted on the host side. The chain's adoption
> machinery stays, inert, because saved lane files can hold pending rows.

#### A point is CLIP TIME, and the loop is a WINDOW over it

Measured in Move's own file (2026-09-12), a clip whose `region`/`loop` is
`8.0 .. 20.0`:

```
"region": { "start": 8.0, "end": 20.0, "loop": { "start": 8.0, "end": 20.0 } }
notes:    startTime 0.0, 9.5, 16.5      <- absolute from the CLIP's start
```

The note at 0.0 sits **outside** the loop and does not play. So notes are
absolute clip time and the loop is a window over them — and a lane stored in
that same coordinate makes *"the automation lines up with the notes"*
definitional rather than something the host maintains.

**Loop-relative storage was the first design, and it was wrong in two ways.** A
sweep recorded one beat into that loop was stored as `1.0` instead of `9.0`, so
opening the loop out to the whole clip replayed it at beat 1 — two bars early,
on different notes. And a step p-lock has the same problem in reverse: *"bar 3,
step 5"* cannot be turned into a loop-relative phase at all without knowing
where the loop begins. The counter-argument — that `loop_start` is unobservable
for a clip Move has not saved yet — holds only for the save latency, which is
**10 s measured, not the ~35 s long assumed**.

- **The unit is the QUARTER NOTE, and that is what makes it signature-proof.**
  Changing the set to **11/8** changed not one number in `Song.abl`: the same
  clip stayed `8..20`. An 11/8 bar is 5.5 quarters, so that 12-quarter loop is
  ~2.18 bars. The signature is therefore needed **only to convert bars**, which
  is the strip reader's problem alone (`quarters per bar = upper * 4 / lower`).
  It lives in the file **per clip** *and* song-wide — and for a brand-new clip
  the song-level one is available even though the clip is not.
- **Points outside the window are dormant, never deleted** — the same rule as a
  shrunk clip, generalised from a prefix to a window. A point *below*
  `loop_start` is dormant too, which a prefix test `[0, loop_len)` got wrong.
- **A recording pass wraps at the WINDOW.** The swept span is
  `(prev, loop_start + loop_len)` then `[loop_start, phase)`. Erasing from 0
  instead would delete automation on the bars *before* the loop — material the
  gesture never touched, invisible from inside the loop, and audible the moment
  the loop is opened out.
- **`lane_pass_travel` checks window membership BEFORE direction.** A `prev`
  outside the current loop cannot have been swept from inside it, and that is
  just as true walking forward: prev 2.0 to phase 8.2 on a loop of 8..20 reads
  as a tidy 6.2 beats, with only the gap threshold downstream stopping it from
  erasing two bars.
- **The seam did NOT grow an argument.** `chain_set_clip_phase` is dlsym'd, so
  adding a parameter is the one change that cannot be made safely — a chain
  `.so` and a shim disagreeing about a signature is the breakbeat header drift
  that boot-looped a device, and the callee would read an uninitialised
  register as a loop start. The window's start is taken from **`fp[0]`**, the
  fingerprint's geometry half, already pushed in the same call from the same
  parse. A valid phase implies `fp_valid`, so the window is never unknown while
  the phase is known.
- **The document is `V 2`, and a `V 1` one is REFUSED rather than migrated.**
  That is a fact about this feature's history, not a policy: the format never
  left this branch, so the only v1 documents in existence are the author's own
  tests. The version is compared for **equality** so the refusal is loud — the
  two coordinates are indistinguishable per point, so a tolerated v1 would
  place every breakpoint wrong while looking healthy. If a migration is ever
  needed it is exact: each lane's header line carries the `loop_start` it was
  recorded against.

#### Time-addressed, with no length of its own

Clip length is mutable from Move's step editor and extending a clip by adding a
note past the end is routine, so:

- breakpoints are stored **unbounded**; the lane has no length, only the clip's;
- playback wraps at the clip's **current** `loop_len`;
- **nothing is ever rescaled.** Stretching a lane to a new length turns a filter
  sweep into a different filter sweep — the musically wrong answer even though
  it is the tidy-looking one;
- evaluation considers **only points below `loop_len`**, and holds at both ends
  rather than interpolating across the wrap. A dormant point past the end is
  **retained** but cannot bend the audible curve — and in particular cannot do
  so through wrap-around interpolation, which is how a hidden point would
  otherwise become audible while appearing nowhere on screen.

Growing a clip reveals what was recorded there; shrinking it hides the tail;
neither loses data. Interpolation is linear for floats and **stepped for int and
enum**, from the module's own `chain_param_info_t` rather than from anything the
lane stored — a parameter that changed from float to enum must not keep ramping
across its options.

#### Move's clips carry no identity, so a lane can only be keyed to a POSITION

A clip in `Song.abl` has `name` (usually `""`), `color`, `region`, `grooveId`,
`stepEditorScrollPosition`, `notes` and `envelopes` — **no id, no uuid**. A lane
therefore cannot be bound to "this clip". It is bound to a grid position plus
evidence about what was there when it was recorded:

```
key         = (set, track, clip slot, target, param)
fingerprint = (loop_start, loop_len, note count, first note)   at record time
compared    = (note count, first note)                         only
```

**Only the content half is compared.** The note count catches a copy of a
same-length clip; the first note catches a same-length same-density different
clip. **Neither loop field is**, and that is the same decision twice: a clip
that grew is the same clip, and so is a clip whose loop area the user dragged.
Going stale on either is **silent** — the automation simply stops, with no
gesture short of re-recording the pass that brings it back — and a moved loop
costs the lane nothing, because phases are stored **loop-relative**
(`shadow_slot_clip_phase` subtracts `loop_start`). Clip-relative storage was
considered and rejected: `loop_start` is observable by nothing for a clip just
made and then edited, so re-origining would have to guess and would put every
value a bar out while looking healthy. Both loop fields are recorded for
**diagnostics only**.

**IDENTITY IS CONTINUITY; the fingerprint is the tiebreak for the
discontinuous case.** A content mismatch while the lane is NOT orphaned is an
EDIT — the lane re-stamps its fingerprint and plays on. That rule replaced
"any content change is a replacement", which cost more than it bought:
`note_count` plus `first_note` means **adding or deleting ONE note** read as a
replacement, so a clip's automation went silent the moment anyone edited it.
Measured on hardware — a lane driving at 0.9 with `:modulated` 1 read the
knob's 0.47 and 0 after a single step press. Editing notes, copying a bar and
deleting notes are most of what anyone does to a clip.

A clip that was really replaced went through a **deletion**, which the worker's
before/after parse reports as `orphaned` — and an orphaned lane still refuses a
stranger, still comes back when the original clip does, and a lane carrying the
**absent** fingerprint is excluded from re-stamping entirely (it was never
identified, so there is nothing to call an edit of; those go through
`lane_adopt_fingerprint`, which demands that this session recorded them blind).

The hole this leaves, stated plainly: a clip deleted and recreated in the same
slot **inside one save window (~10 s)** shows no deletion to the worker, so the
lane treats it as an edit and plays on the new clip. That is worse than silence
when it happens, and rarer than editing a note, which is the failure it
replaces — and Move's own Copy lands in the next FREE slot rather than over an
existing clip.

On a mismatch of the kind that remains, the lane is **stale: retained, silent,
and never guessed at.** A
clip copied into a slot that once held automation does not inherit it. A match
clears both `stale` and `orphaned` — the clip coming back is an undo, and there
is no gesture in the UI that would otherwise un-strand a lane. A *mismatch* only
ever sets `stale`, because `orphaned` is a statement about the clip's
**existence** and only the worker's before/after parse can make it. No
fingerprint at all is a third answer and marks nothing either way; the absent
fingerprint is `{note_count: 0, first_note: -1}`, never all-zero, because note 0
is a real note number and, with no loop field compared, a zeroed `first_note`
plus a zeroed count would match the first clip the lane ever met.

A **deleted clip orphans its lanes; it does not delete them.** Move saves
`Song.abl` about 35 s after an edit, so "absent from the file" is a statement
about the last save and not about the user's intent. Pruning is only ever an
explicit `Clear Lanes`.

(`envelopes[]` in `Song.abl` is **Move's own** clip automation. We never read or
write it. Do not reuse the word "envelope" for a lane.)

#### Phase is DLSYM'd into the chain, never a `host_api_v1_t` field

`chain_set_clip_phase(instance, valid, phase_beats, loop_len, track, clip_slot,
fp_valid, fp[4])` and `chain_set_clip_deleted(instance, track, slot)` are
default-visibility exports of `dsp.so`, resolved in `shadow_chain_mgmt.c` and
called from the shim's per-slot loop. **Not** fields on the host struct: the
front of its `reserved` tail is **+120**, the offset a shipped breakbeat build
over-reads and calls as `get_project_bpm()`, so a live pointer there boot-loops
the device (`CLAUDE.md`, `src/host/plugin_api_v1.h`). The fingerprint crosses as
four doubles so the shim never has to agree with `lane_store.h`'s layout.

**Unknown phase refuses, and is never phase 0.** Phase has three answers — a
number, "nothing is playing", and "I could not tell" — and the third reaches the
chain as a refusal. It is stored as **NaN**, not as the caller's zeroed local:
`0.0` is a legal phase (the loop start), so a reader that forgot the
`clip_phase_valid` gate would otherwise play every lane's first breakpoint
forever, in silence. With no phase, `lane_tick` releases everything it drives —
once, which is what `driving` is for — and ends every recording pass.

#### Recording: a pass ERASES the span it sweeps

The arm is **Move's own Record button**, decoded from its LED on cable 0
(`src/host/rec_arm.h`) and pushed to each slot as `lanes:armed` **on change
only**. Three rules, measured on hardware 2026-09-12:

- Record is **CC 86**. Not 118 — `schwung-spi` documents 118 as the same
  physical button as Sample, and 118 never appeared in the arm sequence.
- The **animation is carried in the channel nibble** (0x06–0x0F) and the value
  byte is the colour it animates to. Any animation channel means *flashing* —
  armed, or counting in — and records nothing, so no rate measurement and no
  colour comparison is needed.
- **Static alone does not mean recording.** The resting state is static and
  non-zero too (122 and 124 were both observed). The discriminator is **full
  brightness**, `d2 == 127`, read as a brightness rather than as a palette
  index. And it is evaluated **once per frame, from the last CC 86 in it**:
  Move writes the base colour statically and *then* applies the animation, so a
  burst contains `static 127` immediately followed by `blink`, and acting on
  each message in turn reports one frame of RECORDING every time a count-in
  starts. One frame is enough to record a breakpoint.

While armed *and* the phase is known, a write to a parameter that resolves
through `find_param_by_key` creates a lane implicitly and records a breakpoint
at the phase sampled **on the callback at the moment of the write** — a UI frame
is ~23 ms and a knob sweep is faster than that, so frame-time phase would
quantize a sweep into steps. A key too long for `lane_t`'s fields is **refused,
not truncated** (two over-length keys would collide onto one stored string), and
a full store records nothing rather than pretending to.

**Playback cannot record itself**, structurally rather than by a flag:
`chain_mod_set_param_string` writes the sub-plugin's `set_param` directly and
never re-enters `v2_set_param`, which is the only caller of the recorder. If
that ever stops being true a lane compounds its own curve every loop, silently
and worse every bar; the unit test asserts it.

**A second pass over an existing lane erases the span it swept.** That is
`lane_record_point`, and it is *not* `LANE_MIN_POINT_BEATS`. The thinning window
is ~5 ms at 120 BPM — below a knob detent's spacing — and for a while it was
claimed to do punch's job as well. It cannot: a second pass's writes land tens
of milliseconds from the first pass's, so they miss the window entirely and the
two curves **interleaved** (20 → 90 → 40 → 91 → 60). The user heard it as
"super jumpiness". Replacing a pass is a *swept region*, not a point window:
everything strictly between the previous write of **this** pass and this one is
deleted. The first write of a pass erases nothing, and neither does a gap wider
than `LANE_PASS_GAP_BEATS` (one beat — a knob detent stream is an order of
magnitude inside that, so a whole beat with no write is a hand that stopped). A
wrapped sweep is one gesture: the swept span is `(prev, loop_len)` plus
`[0, phase)`. Every pass therefore needs an **end** — `lane_record_end_all` on
disarm, and `lane_record_end` when a lane stops being the one playing — or the
first write of the next take erases back to wherever the last one happened to
stop.

#### The `lanes:` param surface, behind ONE dispatch

| Key | Direction | Meaning |
|---|---|---|
| `lanes:state` | get / set | The whole store as one opaque document. `0` bytes means *this slot has no automation*; `-1` means the host's buffer was too small, which the UI must read as a **failed** read and not as an empty one. A set is **all or nothing** — a malformed document leaves the store exactly as it was — but a `{}` document (the snapshot's no-lanes marker) EMPTIES it. A bare empty string does not: that is what a lost write looks like. A set that applies also drops the undo buffer: it belonged to the outgoing set. |
| `lanes:rev` | get | A hash of the store's CONTENT (16 hex digits). The autosave reads it first and skips `lanes:state` -- a serialise of the whole store on the SPI callback -- while it matches the last verified write. A hash rather than a bumped counter, so no mutation site can forget to bump it; playback alone (`driving`, punch, the recording pass) does not move it. |
| `lanes:reset` | set | The RESTORE of "no lanes" — a set change or snapshot recall for a slot with no lanes file. Same as `lanes:state` with an empty document: releases, empties, drops the undo buffer, journals nothing. **Not** `lanes:clear`, which is the user's verb and saves the outgoing store as undo — so after a set change Undo swapped the previous set's lanes in. |
| `lanes:armed` | get / set | Move's Record button, pushed by the shim on change. Readable because the UI has no other source for it. Disarming releases nothing and clears nothing — a take must keep driving its parameter the moment Record goes out. |
| `lanes:clear` | set | Throw this slot's automation away. Releases first, then resets. Guarded on a non-zero value so a stray `=0` cannot destroy a set's automation. |
| `lanes:cleared` | get | How many lanes the last clear threw away. Written unconditionally, so a second press answers `0` rather than repeating the first take's number. |
| `lanes:phase_valid` | get | **Why** a recording was refused. `0` is *unknown*, not phase zero. |
| `lanes:clear_clip` | set | Throw away only the automation of the clip this slot is bound to — every parameter of every component, and no other clip. With nothing playing and nothing selected there is no clip to name, so it refuses and reports `0` rather than guessing at one. |
| `lanes:clear_param` | set | `"<target> <param>"` — one knob on that clip. The finest grain, and the one that matches how the mistake is made. |
| `lanes:clear_target` | set | `"<target>"` — one component's automation on that clip. What the module's own page offers, because that is where the knobs you automated are. |
| `lanes:undo` | set | Put the last automation edit back — and press it again to redo, because the buffer is **swapped**, not copied back. One level. |
| `lanes:undone` | get | `1` if the last undo did something. `0` when there was nothing to put back. |
| `lanes:undoable` | get | Whether anything has been recorded into the undo buffer yet, so a row can say *Nothing to undo* without performing one. |
| `lanes:clip` | get | Which clip this slot is bound to, `"<track> <slot>"` 0-based, or **empty** for none. The UI needs it to NAME what a clip-scoped action will act on: without it the row is a promise about a clip the user cannot see. |
| `lanes:plock_reason` | get | Why the last p-lock was refused — `ok`, `no_bar`, `no_grid`, `bad_index`, `multi_page`, `outside_clip`, `bad_request`. The translation runs on the SPI callback where `shadow_log()` is a no-op, so without this a p-lock that did nothing offered one bit (`lanes:plocked` staying 0) for five distinct causes, and one defect hid another. |

**WHAT IT COSTS, measured 2026-09-13** — and the shape is the surprise. Four
readings on one slot with a clip playing and the same synth loaded, taken from
`/schwung-perf`'s `slot_render_avg` with the ONLY difference being the lanes:

| lanes | breakpoints | slot render |
|---|---|---|
| 0 | 0 | 2.0 us |
| 4 | 32 | 15.3 us |
| 8 | 48 | 21.9 us |
| 8 | 108 | 23.1 us |

Fits **~6.7 us fixed + ~1.65 us per automated PARAMETER + ~0.02 us per
breakpoint**. The last column is the point: sixty extra breakpoints cost
**1.2 us between them**, so a lane's length is nearly free and its EXISTENCE
is what costs — `find_param_by_key` is a strcmp scan run twice per lane per
block, and that is the per-lane term.

**MEASURE IT AGAINST THE WORK, NOT THE FRAME.** A 2134 us frame is mostly
`ioctl` — 1845 us of idle IRQ wait, which is not our time — so "1% of a
frame" flatters this badly. What Schwung actually spends per frame
(`frame_pre + frame_post`) is **266 us with no automation and 287 us with
eight automated parameters**: the same 21 us is **+8% of the work we do**.

Scaled out: one slot at the `LANE_MAX` 32 is ~59 us (+22%), and all four
slots full is ~236 us, which roughly **doubles** Schwung's per-frame work.
That is still ~500 us against a 2134 us frame with ~1600 us idle, so it is
not dangerous — but it is real, and it is per-PARAMETER.

So of the two inefficiencies left unfixed on purpose so that a measurement
could decide: caching the `chain_param_info_t *` on the lane is the one that
would pay, because it IS the per-lane term. `lane_eval`'s rescan from index 0
is **not worth fixing** — sixty extra breakpoints cost 1.2 us between them,
which is the term the numbers say is already free.

**THE STORE CANNOT CLEAR ANYTHING BY ITSELF**, which is why the three
clip-scoped verbs live in the chain and `lane_store.h` only offers
predicates (`lane_is_for_clip`, `lane_is_for_param`, `lane_clear_one`): a
**driving** lane holds a modulation override, and dropping the lane without
handing that back leaves the parameter pinned wherever the automation last
wrote it, with nothing left to move it.

**Undo is a SWAP, and that is the right shape for automation specifically.**
The mistake is *heard*, not seen, so the real gesture is "put it back; no, the
other one". It costs one extra `lane_store_t` on the instance (37 KB beside
the 8 MB already there) and no allocation. The snapshot is taken before
DISCRETE edits and once at the start of a recording pass — never per recorded
point, which would be a 37 KB memcpy per breakpoint of a sweep on the SPI
callback.

**On-device surface.** The knob grid gives automation its own **section**
(Main / Sends / LFO 1 / LFO 2 / **Automation** / Actions) holding *Clear This
Clip*, *Clear All Clips* and *Undo Last Edit*; each component's **Module**
page carries *Clear Automation* for that component alone. Both name the clip
in the row's value (`C1`) — never the track, which `lane_track` makes equal to
the slot index and which every breadcrumb already shows. **Undo is offered
only at slot level**: one buffer per slot, shared by every module in it, so a
module-scoped undo is not something it can honestly promise. The word on
every row is *automation*; **lane** is this codebase's term for the store and
means nothing to somebody reading a menu.

All of them arrive through **one** branch in `v2_set_param` / `v2_get_param`
that forwards the key past `lanes:` to `lane_param_set` / `lane_param_get`.
That is not tidiness: `chain_host.c` is pinned under 2900 lines by
`tests/host/test_chain_host_file_split.sh` and was sitting two under it, so a
per-key ladder there would have made the next lane key a choice between the pin
and the feature. An unknown subkey returns `-1` — the dispatch swallows the
whole prefix, so there is nothing left to fall through to and it must say so
rather than answer `""` and be believed.

`stale`, `orphaned`, `driving` and the punch and pass fields are **runtime, not
content**, and are not in the document. `lane_tick` recomputes the first two
from the live clip every block, and only a *match* clears `stale` — a persisted
`stale` would strand a lane whose clip is present with no gesture anywhere that
un-strands it.

Lanes ride with the **set**: `set_state/<uuid>/lanes_<i>.json`, written by the
existing autosave (see `docs/SHADOW_UI.md`). A clip position means nothing in
another set. There is no second serializer.

#### Move's own screen carries the length, and we read it rather than model it

> **RETIRED.** `step_strip.c` is deleted, with the `clip_state.json` / `/clip-state`
> strip readout; clip length and page come from Move's live model
> (`docs/MOVE_MODEL.md`). Kept as the record of what was measured.

Make a clip in Move's step editor, press Play, try to record automation:
refused. `T1 -`, `loop_len 0.00`, `has_phase false`. The clip is not in
`Song.abl` yet — Move saves about **35 s** after an edit — so there is no
length; with no length there is no phase; with no phase, recording refuses
rather than guessing. That is the hole, and Move's step-editor screen carries
both missing facts.

Measured on hardware 2026-09-12, a 5-bar loop (`src/host/step_strip.c`):

```
row 59       (1-23) (26-49) (52-74) (77-100) (103-126)   5 segments = 5 bars
rows 58-60   thicker over one segment                    the DISPLAYED bar
playhead     a 1 px INTERRUPTION in the strip, plus a stub at rows 55-57/61-63
```

- **Segments are 23–24 px with 2 px gaps**, and the 1 px playhead against a
  2 px gap is what makes the two separable: a hole splits the strip into bars
  only when it is **at least 2 wide**, so the playhead cannot inflate the bar
  count. A playhead sitting *on* a boundary widens that gap to 3 — still one
  boundary, and its column is then named by the stub alone.
- **It is page-independent**, which is what makes it better than the step LEDs:
  measured drawn at bars 3 and 4 while bar **5** was the displayed one. The LED
  playhead is visible only while the displayed page IS the playing page, so on
  a long clip it is dark for 15 bars in 16.
- **It does not say where the loop BEGINS** — confirmed by eye. Which costs
  nothing, because lane phases are **loop-relative**.
- **Opportunistic, not a clock.** The bar count does not change while you
  record, so a reading from ten seconds ago is as good as a live one; that is
  what keeps this to one cached fact per track rather than a second position
  pipeline. Phase stays with the existing anchor machinery.
- **The decode runs where the frame COMPLETES** (the SPI callback, off
  `pin_accumulate_slice`'s new completion return), because the frame is only
  whole at that instant and because the selected track must be read *then* —
  the editor shows one track, and pairing the reading with whatever is selected
  200 ms later attributes a bar count to the wrong clip.
- **Do NOT build a model of Move's sequencer UI.** Read Move's answer off the
  screen; never track its modes, pages or loop points. Every time this work
  drifted that way it produced a bug.
- **A SEGMENT IS A BAR, ROUNDED UP — so the strip answers a RANGE.** Move's
  manual, on this strip: *"Each line represents a bar… A thick line specifies
  that the bar is selected and part of the loop… A plus icon signifies that the
  bar is outside of the loop."* Measured on an 11/8 set (5.5 quarters/bar),
  against the file:

  | clip | file | bars (ceil) | 16-step pages | strip drew |
  |---|---|---|---|---|
  | T2 | 16 q | 2.91 → **3** | **4** | **3** |
  | T1 | 12 q | 2.18 → 3 | 3 | 3 |
  | T4 | 4 q | 0.73 → 1 | 1 | 1 (thin) |

  T2 is the only clip that separates the two models, and it says bars. So
  `quarters ≈ segments × quarters_per_bar`, as a **ceiling**: 3 segments under
  11/8 means (11.0, 16.5], exact only when the loop is a whole number of bars
  — which a clip Move created in the current signature is. Anything needing
  better than bar resolution must wait for the file.
  **Two wrong answers preceded this**, both from coincidences: `bars × 4` (a
  4/4 assumption), then "a segment is a 16-step page", which came from T1
  agreeing *exactly* through pages — 12 quarters is 3 pages **and** 3
  bars-rounded-up. One coincidence, believed twice; T2 is what broke it.
- **A ONE-BAR LOOP DRAWS A THIN LINE WITH NO THICKENING**, straight from the
  manual — *"if a loop contains only one bar, a thin line is displayed
  instead"* — and the displayed-bar gate therefore refused **every new clip**,
  which is the case the reader exists for. The 1-bar T4 clip came back as gate
  6 twice before the manual explained it. It is accepted now and **flagged**
  (`single_thin`), because it is the one shape indistinguishable from an
  unrelated full-width line; with two or more segments the thickening is still
  required. Surveyed by driving Move through Menu, Loop Mode and the screen
  Back lands on: row 59 empty on all three. Three screens is not proof, which
  is what the flag is for.
- **The step grid runs 1/8t to 1/64, so `stepEditorResolution` must parse a
  TRIPLET suffix.** The old `sscanf("\"%d/%d\"")` accepted `"1/8t"` as a
  straight eighth — its two `%d`s succeed and the trailing literal quote fails
  without changing the return count — a silent 50% error in every step index.
  Per the manual the grid divides a **bar**, and above 1/16 a bar spans several
  pages of step buttons.
- **Move's lit step is BAR-relative, then PAGE-wrapped** — and this is the
  mapping a step p-lock needs:

  ```
  idx = (step_in_CLIP mod steps_per_bar) mod 16      steps_per_bar = qpb / res
  ```

  The manual says the grid divides a **bar**, and that above 1/16 a bar spans
  several pages of step buttons — an 11/8 bar at 1/16 is 22 steps, so it pages
  **16 + 6** even at the default grid. Measured: 16 sightings on the 11/8 set
  where Move's index was always our loop-relative step **+10**, arriving in
  bursts of six with a ~43-step gap. The loop starts at quarter 8.0 = 32 steps,
  `32 mod 22 = 10` — it begins ten steps into bar 2, so only steps 10–15 of
  that bar's *first* page are ever displayed while it plays. The model
  reproduced all 16 offline, and on hardware the check went from 0/16 to
  **26/26, 100%, zero misses**.
  **Three attempts, each missing one term:** a bare `% 16` (no bar), then
  `% steps_per_bar` with no page wrap *and* a loop-relative step — which was
  worse than either, taking the page column from 16/16 to 0/18. In 4/4 at 1/16
  all three coincide, which is why a 4/4 device reads 99.3% whatever this line
  says. Grids coarser than 1/16 (a 4/4 bar is 8 steps at 1/8) are **not
  measured**: the model predicts an index in 0–7 there, and nothing has
  checked it.
- **VALIDATED ON HARDWARE 2026-09-12.** With the editor open the reading
  followed the selection across three tracks — 4, 5 and 3 bars — the decoded
  displayed bar agreed twice with Move's *independently announced* "Bar N",
  and the playhead swept 1→126 and wrapped while the displayed bar stayed put
  (the page-independence claim, and one of the two committed fixtures is that
  case in Move's own pixels: playhead in bar 2, bar 3 bold). Session and Set
  Overview refused with "nothing on the row".
- **A frame can be TORN, and the cache waits for a second reading because of
  it.** The accumulator stitches six slices, so a frame can straddle two of
  Move's screen updates. Paging and switching tracks each produced a *one-off*
  refusal on a different gate (not-full-width, non-uniform, no-displayed-bar)
  — which is what a half-drawn strip looks like, and refusing is the safe
  direction. But a torn frame could in principle read uniform and WRONG, and a
  wrong bar count is a wrong loop length, so `g_bars[]` commits only after
  `STEP_STRIP_CONFIRM` consecutive readings agree (~33 ms at 30 fps). An
  invalid frame breaks the run without clearing the cache.
  **The refusing frame itself was NOT captured**: the dump trigger writes the
  *next* complete frame, so by the time it landed the screen had moved on —
  the file is a healthy editor screen, not the refusal. Capturing the frame a
  decode rejected needs the copy taken inside the decode.
- **The gates are the risky half, so this is a DIAGNOSTIC first.** The geometry
  is measured; the rejection gates (full-width span, uniform segments, the
  displayed-bar thickening) are reasoned, and a false positive is a *wrong loop
  length*. So `clip_state.json`'s `step_strip` block and the manager's
  `/clip-state` panel report it and **nothing depends on it**: the hardware
  pass must see `valid` with the right bars on the editor and a named `reject`
  on Move's other screens before the loop-length fallback is wired in. The
  displayed-bar gate is load-bearing for the one-bar case — a 1-bar loop is a
  single solid 126 px run with no gaps for the uniformity test to measure, so
  without it any full-width line would read as a one-bar clip.

#### The budgets are small, and knowingly too small

`LANE_MAX` is **32** per slot — 8 clip slots × 4 parameters, because the key
spans clips *and* parameters — and `LANE_POINTS_MAX` is **64** per lane
regardless of loop length. The memory is irrelevant (a `lane_t` is ~1.1 KB and
`lane_store_t` sits on `chain_instance_t`, **not** inside `patch_info_t`, which
is a stack local on the SPI callback). **What caps it is the param contract:**
`lanes:state` is served as one param value, so `LANE_SERIAL_MAX_BYTES` must stay
under `SHADOW_PARAM_VALUE_LEN`, which a `_Static_assert` in `lane_serial.c`
enforces. At 32 lanes the worst-case document is ~104 KB against a 128 KB
ceiling, and ~40 lanes is the hard wall — so do not raise `LANE_MAX` without
reading that assert.

64 points is coarse for a long clip and 32 lanes is few for a kit. Scaling it —
a **shared point pool** so a dense lane can borrow from an empty one, a point
**density per beat** rather than per lane, and a **per-clip transfer key** so the
document is fetched a clip at a time instead of whole — is designed and
**deliberately deferred to a follow-up**. None of it exists today. A full lane
degrades resolution rather than dropping the gesture (the write replaces its
nearest point and counts a `full_hits`), because a lost write mid-sweep is a
hole the user can neither see nor fix.

### Step chance -- hold ONE step, press Menu

Elektron-style trig conditions on Move's own notes: a percentage (Elektron's
ladder, 99..1 %) or **A:B** -- play on pass A of every B loop passes. The step
menu also shows Move's own **Length** and **Velocity** for the held note.
Design and measurements: `docs/plans/2026-09-30-step-menu-design.md`.

- **The gesture is the SHIM's, over MOVE's screen AND the shadow UI**
  (`step_menu.h` pure, `step_menu.c` glue). 1.6 took it over Move's screen
  only; from the shadow UI Menu fell through and Move flipped to Session,
  reported as the menu not opening. **Only in Move's NOTE view**: in Session
  view and Set Overview there is no step editor, and Menu stays Move's own view
  toggle. The view is Move's own announcement (`move_ui_mode`, shadow_dbus.c),
  which never handled "Note Mode" before this -- the label stuck on Session
  until a Track press. Measured with Schwung's screen reader OFF: 10/10
  Note/Session toggles and 6/6 Set Overview exits announced, each twice. Only a
  POSITIVE Session / Set Overview label refuses; unknown opens. Menu is swallowed on BOTH edges, latched -- measured on
  2.1.x, Menu with a step held still flips Note/Session and the pads start
  launching clips. Further Menu presses cycle Chance -> Length -> Velocity.
  The jog is SWALLOWED on Chance (Move would edit the note length under it),
  PASSED on Length (Move's own hold-step + jog) and REWRITTEN IN PLACE into a
  Volume detent on Velocity (Move's own hold-step + Volume; no touch note
  needed, measured). Releasing the step closes it.
- **On a p-lock grid the held step is HANDED to Move when the menu opens.**
  The knob grid, a module's own grid and Scenes withhold a step press from
  Move (`step_observe`) so a knob turn can lock a value, which leaves Move not
  holding the step -- and Length and Velocity ARE Move's hold-step edits. So
  opening the menu on a withheld step emits the press to Move then (after
  compaction, the step's own velocity) and marks it used, so the withhold
  never replays it as a tap. From then the release is Move's: taken at the
  step menu's site, the withhold latch retired, the UI still told (its held
  step feeds the p-lock gesture), and owed to Move through the menu's queue
  (`sm_owe_release`) no earlier than `SM_HOLD_SAFE_MS` after the hand-off --
  sooner is a tap to Move and toggles the note being edited. Over the shadow
  UI the jog is not forwarded to the UI while the card is open, and a REWRITE
  restores the packet's CIN, which the display-mode filter already zeroed.
  `tests/host/test_step_menu_handoff.sh` pins the wiring.
- **Chance reaches SCHWUNG's instruments only.** The gate
  (`step_chance_gate.h`, `chance_filter` in `chain_chance.c`) sits in
  `v2_on_midi` AHEAD of the LFO retrigger, MIDI FX and synth, and drops a
  losing note-on AND its note-off. Move's own instrument on the track still
  plays: we see the note after Move played it. In Pre mode (Schw+Move) the
  gate moves AFTER the echo filter, which counts what the MIDI FX injected: a
  dropped ECHO would leave that count up and a later real note-off would be
  taken for an echo. Rolled after it, a dropped note never reaches the MIDI
  FX, so neither the synth nor Move's injected copy plays it.
- **MOVE'S OWN CHANCE (2.2+) TAKES THE PERCENTAGES.** Move now rolls a note's
  probability itself (hold a step, click the wheel, Chance), and a note it rolls
  out never reaches the slot -- measured 2026-12-01 on 2.2.0b1: a step set to
  0% was missing from every pass of `chance:diag` while its neighbours played,
  and came back at 100%. A Schwung percentage on the same note would be a
  second roll compounding Move's (50% and 50% plays a quarter of the time, and
  Move's own instrument hears only the first). So with native chance the jog
  walks **Always and the A:B rungs only** (`sc_step` in `step_chance.h`), the
  bars take their height from **Move's %** (`step_menu_prob`, read off each
  note's `probability`), and the value line reads `1:2, Move 50%`. A
  percentage stored before the update still plays and still shows, named
  `Schwung 50%`; the jog moves off it and cannot set it again. **The detection
  is `native_chance.h`, never the note format**: 2.1.1 already stores a
  probability in every note (`hasProbability()`) and has NO Chance UI. It takes
  three facts from the image at boot: the UI's own source path, the absence of
  the hidden flag that gated it (`enableNoteProbabilityEditing`, recovered from
  its salted hash; compiled into 2.1.5-2.1.10b1, removed in 2.2), or that flag
  set true in `FeatureFlags.json`. The verdict is one line in
  `move_model_status.txt` (`chance: ...`).
- **Length and Velocity are ACCELERATED.** Move honours a relative jog
  value's magnitude (one +5 moved a note 0.5 step, measured), so a fast turn
  is rewritten in place into a bigger detent: x3 / x8 / x16 under 90 / 50 /
  25 ms between detents, x1 on a slow turn or a reversal -- Move's own 0.1
  step stays the fine control. Chance is not accelerated (57 values).
- **NO WIND-UP past Move's cap.** Within one hold Move COUNTS detents past a
  note's limit without moving it (200 forward then 5 back left 16.0; a fresh
  hold's 5 back gave 15.5), and acceleration multiplied that into a jog that
  "kept going" and took ages to come back. The model thread computes each
  note's cap from the WHOLE clip -- the next note of the same pitch, else the
  clip end (both measured: 2.2 and 16.0) -- and the step menu trims or
  swallows any detent that would only bank. Floors too (0.1 step, velocity 1).
- **The TAP GUARD.** Move decides tap-vs-hold on the step's RELEASE at
  ~500 ms (500 toggled, 520 did not). The Menu press is swallowed, so a quick
  step + Menu + release is a tap to Move and toggles the note -- deleting the
  one being edited. A release within 700 ms of a press the menu used is
  withheld and handed to Move at 700 ms, after compaction.
- **A step is the span a note STARTS in**, not the nearest step start --
  Move's own rule, measured on a clip played in live (a chord at 17.425 q shows
  on the step spanning 17.25-17.5). "Nearest" also split live chords that
  straddle the half-step point.
- **One roll per TRIG per pass**: notes set together on a step share its
  position as `sc_entry_t.grp` (sent as `g=` on `chance:notes`, saved as an
  optional 6th field), so a chord drops whole even played in live, where its
  notes start a few ms apart and no start time is shared.
- **Keyed by Move's note id, matched by pitch + clip phase.** A note-on is bare
  MIDI; Move's notes arrive exactly on their start phase (measured 2026-09-17),
  so the match tolerance is 0.03 q and wraps at the loop window. Because the
  match is POSITIONAL, the shim follows Move's edits on the page it shows:
  a nudged/re-pitched note is relocated by id, a deleted one is pruned (else
  the next note placed there inherits its condition). Never from a truncated
  or undecodable page -- absence from a list not finished says nothing.
- **The A:B pass is DERIVED, not counted** -- `sc_clip_pass` from Move's launch
  beat and the transport, pushed each frame through `chain_set_clip_pass`, a
  NEW dlsym'd export (the phase seam's signature is final). The instance stores
  pass + 1 so calloc's zero reads as UNKNOWN, and an unknown pass plays.
- **CHANCE FOLLOWS MOVE'S EDITS off the LANES' verbs** (`step_chance_follow.h`,
  `chance_on_lane_verb`): `paste_span` (step/page paste AND Double Loop),
  `journal undo|redo`, `stash`/`unstash` (clip delete + Undo), `copy_clip`.
  Each is issued by `edit_follow` only once the model confirms Move made the
  edit, and chance sees it BEFORE the lanes and regardless of `lanes_off`, so
  the two cannot disagree. A paste REPLACES the destination's conditions,
  scoped by the `v=` pitches Move actually pasted (a drum paste moves one
  pad), journaled per jid for Move's Undo/Redo.
  **A copy cannot carry Move's note id** -- copied notes are new notes -- so a
  copied condition gets a SYNTHETIC (negative) id and plays at once (matching
  is by pitch + position); the shim ADOPTS it to Move's real id the first
  time its page is shown, BEFORE the prune that would otherwise take it.
  A deleted clip parks its conditions on rows 200..203 (never matched, never
  serialized) until Move's Undo brings the very clip back.
  **Deliberately NOT followed**, because each would need a heuristic rather
  than a confirmed event: a single deleted NOTE's condition is gone for good
  (Move's Undo restores the note, not the condition -- Move reuses note ids,
  so "the same id came back" cannot tell an Undo from a re-tap), and a clip
  copied to ANOTHER TRACK arrives with no conditions.
- **Drum voice**: Move's document does not name the selected drum cell (all 93
  classes checked); its pad LED does -- the left-4x4 pad lit 122. Chance scopes
  to that voice when it is on the step, else to every note on the step.
- **Persistence**: `chance_<i>.txt` in the set's state dir, the same rev skip,
  three-answer rule and restore readback as `lanes_<i>.json`.
- **A track with no Schwung synth says "Move only"** on the Chance field
  (`SM_FLAG_NO_SYNTH`), and the jog does nothing there -- a value that cannot
  move reads as broken. `chance:stats` ("matched dropped") is how chance is
  verified on a device nobody can hear, and tells "does nothing" from a
  routing problem (Move track MIDI Out Off: nothing ever matches).
- **Unknown is never "drop"**: stopped transport, no clip, no row, unknown pass
  -- all play the note.
- **The gate matches the pitch MOVE played, not the one it was handed.** The
  slot's Transpose is applied in the shim (`shadow_chain_apply_transpose`)
  BEFORE `v2_on_midi`, so a +12 slot delivers 76 for Move's 64 -- and every
  condition on a transposed slot matched nothing (`chance:stats` "0 0" on
  hardware, 2026-10-01). The shim pushes `chance:transpose` on change (keyed on
  the instance, so a reloaded slot is told again) and `sc_gate` subtracts it
  for the MATCH only; the dropped set stays keyed on the delivered pitch,
  which is what the note-off carries.
- **A RESTORED id is a HINT.** Move renumbers its notes when it loads a set,
  so an id saved in `chance_<i>.txt` can name a different note after a
  restart. The follow trusted it: it RELOCATED the step-1 chord's condition
  onto the next note of that pitch and pruned the rest (hardware,
  2026-10-01 -- one note of each chord then played every pass). A restore now
  gives every entry a synthetic id (`sc_store_unbind_ids`), and the page
  follow ADOPTS it by pitch + position, the path copies already take.
  Playback never needed the id. `chance:diag` lists the last 16 note-ons the
  gate saw (pitch, phase, pass, result, distance to the nearest condition) --
  the readout that found this.

### Scenes -- a MORPH contribution, the table verbs, and the edit arm

A slot's share of the scene bank lives on `chain_instance_t` (`scenes`, a
`scene_table_t` from `src/host/scene_morph.h`) and is projected into the
modulation bus by `chain_scene.c`. The user-facing model is in
`docs/SHADOW_UI.md` ("Scenes").

- **A MORPH is a fourth contribution kind** beside offsets and overrides:
  `mod_source_contribution_t.is_morph` stores the two ENDS (`morph_has_a`,
  `morph_a`, `morph_has_b`, `morph_b`) and the fader, and
  `chain_mod_recompute_effective` resolves them against `entry->base_value`.
  Storing ends rather than a value is what makes a knob write mid-morph move
  the unlocked end with nothing re-emitting. Offsets still sum on top.
- **`MAX_MOD_TARGETS` is 64**, not 32: a scene takes a target per locked pair
  (up to `SCENE_MAX_PAIRS`) beside the LFOs. ~14 KB per instance.
- **The crossfader is the dlsym'd `chain_set_scene_morph(inst, a, b, x, edit,
  edit_flags)`**, called by the shim for every active slot every frame before
  the idle gate. It only stores and marks dirty; `chain_scene_tick` runs first
  thing in `lfo_tick` (so on idle frames too, via `mod:tick`), only when
  something changed plus a revalidation every 32 blocks that picks up late
  modules and swaps. It returns the slot's scene revision and a one-shot
  refusal code.
- **An int/enum write inside `MOD_INT_ENUM_MIN_INTERVAL_MS` is DROPPED, not
  queued.** The tick stays dirty until the module holds what the scene says,
  or an enum that crossed 0.5 just after another write sits on the wrong option
  until the next revalidation (found by the unit test).
- **Verbs**, never JSON on the callback: `scenes:lock` `"<n> <target> <param>
  <value> <module>"`, `scenes:unlock`, `scenes:clear`, `scenes:copy`,
  `scenes:load` (one lock per line, ALL-OR-NOTHING, parsed into a static
  scratch); reads `scenes:dump`, `scenes:count`, `scenes:locks`, `scenes:rev`.
- **The edit arm is routed AHEAD of the component routes**
  (`chain_scene_route_set`), and a plain read of a param locked in the armed
  scene answers the lock (`chain_scene_edit_read`, in front of the plain-key
  base answer on all three component routes).
- **Dormancy is by module id**: a pair locked under `obxd` is skipped while
  anything else is loaded at that position. `chain_reorder.c` re-aims pair
  targets on a permutation and drops the pairs of a removed position.
- **`v2_get_param` is a wrapper**: `chain_scene_get_around_state` puts the base
  back into the module around a `<comp>:state` read, so a save records the knob
  rather than the morph -- and around `lfo_config`, for the LFO fields below.
- **SLOT SETTINGS lock too, as target `slot` / `lfo1` / `lfo2` with module
  `chain`** (never dormant). Keys: `buses:main_send<N>` (target `slot`) and
  `lfo<N>:<field>`; the shape comes from `chain_setting_meta`, not
  `chain_params`. The two sends are an OFFSET (`scene_send_mod`, recomputed
  every block against the live level and summed at the send drain), never a
  write to `main_send_level`, which `saveSendLevels` reads back. LFO fields are
  WRITTEN, with the knob kept as the drive's `base` (`scene_lfo_drive`):
  a read of a driven field answers the base, and a patch load drops the drives
  so they re-engage against what was loaded.
- **THE LIVE TAKEOVER** (`scene_takeover_t`, `docs/SHADOW_UI.md`): a non-armed
  write to a driven param anchors it at the fader -- `chain_scene_route_set`
  calls `chain_mod_scene_takeover` BEFORE the base takes the write, so the old
  base is still there to measure the turn against. The anchor lives on the
  MORPH contribution (zeroed with it) and `chain_mod_recompute_effective`
  resolves it; `chain_mod_clear_takeovers` runs when A, B or the arm change.
  The LFO drives and the two sends carry their own anchor.

## A rack's templated keys are typed by the CHAIN

A drum module declares each pad parameter ONCE per level and names every
instance's key through the level's template (`child_key_template`, or
`<child_prefix>{index}_{key}` -- dr32: `pad{index}_{key}`, pads 1..32). The UI
resolves those in `child_key.mjs`; the chain did not, so every dr32 pad
parameter was `unknown_param` to lanes, p-locks and modulation. At synth load
the chain now records each rack level's template (`parse_child_templates`), and
`find_param_by_key` resolves an instance key through it -- `{index}` digits
(longest first, `child_index_digits` honoured, within `child_count` from
`child_index_base`), `{key}` the base key. An empty `child_prefix` is not a
rack (as in JS). A fleet probe of 8,808 JS-generated keys agreed 100%.

**An earlier note here blamed the hierarchy parser's duplicate-key rule for
dr32. That was wrong** -- dr32's real module.json never hit it; template
resolution alone fixed dr32. The duplicate rule WAS fatal (a key on two levels
returned -1 and dropped every inline definition) and is now first-wins; its
real fleet effect is kr106 (0 -> 46 params), pivot, genera and magneto (whose
enum ranges were capped at 1 by the legacy parser and are now correct).

`chain_params` entries the hierarchy does not declare are now MERGED rather
than skipped whenever the hierarchy has inline params -- through the
brace-aware `parse_param_object`, and only float/int/enum: the flat legacy
parser ended an entry at its first `}`, so dr32's `kit` (a filepath with nested
browser hooks) came out as a float knob plus two phantom params. Entries past
the 256-entry table are dropped with a log line (forge: 345 declared).

**A miss on a dropped (or undeclared) key does not re-parse** (#711). A
metadata miss in `find_param_by_key` asks the module for `chain_params` again
(throttled to `MOD_PARAM_CACHE_REFRESH_MS`), in case its parameters changed at
runtime. A key the table cannot hold missed every time, so a lane driving one
re-parsed the whole answer on the SPI callback four times a second -- ~23 ms
each on the Move for a 309-key module, logged as `param-slow: ... synth:mac1`.
The refresh now hashes the answer (`chain_param_refresh_t.json_hash`) and
parses only when it changed, so the steady-state miss costs one `get_param`
and a hash. The hash lives in ONE struct with the throttle timestamp, so every
site that replaces a position's table resets both with one assignment, and the
struct is permuted with the table on `fx:move`.

Every position resolves this way -- synth, `fx<N>` and `midi_fx<N>` -- through
one `chain_child_keys_t` per position (templates + a 32-entry alias cache,
== LANE_MAX, round-robin when full, checked BEFORE the full scan). An alias
stores a hash of its BASE key and is re-checked on every hit, so a table replaced underneath it (a reload, the runtime `chain_params`
refresh) re-resolves instead of answering with whatever now sits at its index.
The fx/midi_fx copies are VALUE arrays in the permutation (`chain_reorder.c`),
so a rack's keys follow its module on `fx:move`; the struct is held under
`CHAIN_PERM_MAX_ELEM` by a `_Static_assert`, because a larger element makes
the permute REFUSE and every move silently do nothing. No installed effect
declares a rack yet (dr32, forge, minijv, simian, voice-poc are all synths).
`child_key_overrides` naming a different template per key are not resolved.
Pinned against dr32's real module.json (`tests/fixtures/dr32`).
