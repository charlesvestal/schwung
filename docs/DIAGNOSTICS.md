# Measuring the device

Split out of `CLAUDE.md`, which keeps the test-suite commands and the unified
logger, and points here.

Every switch below is **off by default** and armed by touching a file under
`/data/UserData/schwung/`. Disarm them when you stop measuring — `debug_log_on`
has itself caused the audio dropouts it was being used to hunt.

(`lanes_off` in the same directory is NOT a diagnostic: it is the kill switch
for automation lanes, which are on by default — see `docs/CHAIN.md`.)

**`param-slow` is ALWAYS ON, and is the exception to the sentence above.**
There is no file to touch. When a param serve exceeds 1000 us the shim worker
logs, at WARN:

```
param-slow: set slot 0 synth:module took 124.825 ms on the SPI callback — the module is doing blocking work in its entry point
```

**Why it is not armed like everything else.** Module entry points ARE the SPI
callback and the ecosystem does not know it (~150 confirmed violations across
113 catalogued modules), so a module blocking in `set_param` is the steady
state, not an anomaly. The question is never "shall we go looking", it is
"which key was it this time" — and a flag you must arm first is a flag nobody
has armed at the moment the glitch happens. Twice the same defect cost a full
diagnosis session for want of a name: overtake's `dlopen` (param stage
7us -> 11513us) and dr32's kit load inside `synth:state` (7us -> 20051us).

Cost is two vDSO clock reads (~340ns each — not the ~1.8us syscall) per serve
and, past the threshold, one bounded string copy. No formatting and no logging
on the callback; the worker does both at 1 Hz. Unlike the drop counters beside
it, this only fires when something has already overrun the budget, so it is
never noise. Loss is by construction — the callback cannot wait for a
consumer — but never silent: overwritten entries are counted and reported.

`src/host/param_slow.h`, `tests/host/test_param_slow.sh`.

**A single blown frame is invisible to the SPI frame tally.** `backlog` and
`frames / irq` are 1 Hz aggregates, so an overrun that drains immediately never
appears, and a 20 ms serve produced **zero `LATE` lines** across a whole
session. What catches it is `spi_timing`'s `Pre(us): ... param=avg/max` line
(`param=7/20051`) — reach for that, not the tally, for a one-frame stall.

**On-device E2E tests** (opt-in, not in CI): `tools/pytest-schwung/` is a pip-installable pytest plugin that drives a real Move end-to-end through `schwung-testd`, an opt-in test-bus daemon (TCP loopback, started manually over SSH; built into the tarball but not auto-started). Tests inject MIDI, wait for SPI frames, snapshot pad LEDs, capture MIDI_OUT, and reset to a known-empty set (`pristine_set`). Run `pytest tests/e2e` against attached hardware. Full protocol, fixtures, and hardware pitfalls in `tools/pytest-schwung/README.md`.

**`schwung-testd` is a third client of the param channel, and it must claim it
the way shadow_ui and schwung-manager do** -- compare-exchange on the head word,
refusing a channel that holds an unread answer, and consuming its own answer
after copying it out. It used to wait for `request_type == 0` and then zero
`response_ready`, which destroyed the shadow UI's answers unread: a set switch
under test lost nearly every restore answer and took ~70 s. Any measurement of
UI behaviour taken with an older testd running beside it is suspect.
`tests/host/test_testd_param_claim.sh` pins the protocol.

**OTLP span tracing** (perf profiling, off by default): `touch /data/UserData/schwung/otlp_trace_on` makes **both** the shim and the `shadow_ui` process emit realtime-safe spans as OTLP/JSONL to `/data/UserData/schwung/traces/`, one file per service (`schwung-shim-*` / `schwung-shadow-ui-*`). Shim: `spi.pre`/`spi.post` roots + `shadow.mix_audio`, `midi.process`, `param.serve` children. shadow_ui: `js.tick` + `param.get`. Spans correlate **cross-process by trace_id** — the shim's `param.serve` is emitted as a child of shadow_ui's `param.get` (context propagated through `shadow_param_t`), so Tempo/Jaeger stitch the two files into one trace. JS modules (overtake/chain, incl. ion) can add spans via `host_trace_begin(name) -> handle` / `host_trace_end(handle)` (shadow_ui context only); balance the pair within one `tick()` (handles come from a 16-entry table reset each `js.tick`). `rm` the file to stop. Zero hot-path cost when off. See `docs/tracing.md`.

**Two more UI perf diagnostics** (both off by default):

- `touch /data/UserData/schwung/param_tally_on` — wraps `shadow_get_param` /
  `shadow_set_param` and reports once a second: reads and writes per tick, the
  keys by frequency with a sampled caller, any single call over 24 ms, and each
  key's value RANGE (`MOVING synth:timbre 0.115 .. 1.000`) so you can tell
  whether a value is actually moving — which is how the idle-LFO fix was
  confirmed. Needs a `shadow_ui` restart to install (it wraps at init). Writes
  `param_tally.txt` once per window. See `src/shared/param_tally.mjs`.
- `param_pages fps: 55 draws / 55 ticks / 1004ms` in `debug.log` while the knob
  grid is up. Draws vs ticks separates the two causes of "dropped frames":
  draws << ticks means something gates the redraw; draws == ticks and both low
  means the tick is slow or its pacing is wrong.

**SPI frame tally** (`touch /data/UserData/schwung/spi_tally_on`, off by
default) reports at ~1 Hz:

```
spi-tally: 345 frames / 345 irq  tx avg 389us (max 447us)  headroom 2513us  backlog 8
spi-tally: LATE 1 irq(s) arrived while busy — frames queued, not dropped (backlog 8, worst window 1)
```

(345/s is right: the block rate is **344.5 Hz**, not 44 — 128 frames per block
at 44.1 kHz, 2.902 ms per block.)

Both numbers come from ablspi itself, which ships in Ableton's GPL source drop
(see `docs/SPI_PROTOCOL.md`). `tx` is the driver's own `spi_tx_time`, stamped
after every transfer into `struct ablspi_sys_info` at the END of the mmap'd page
— one aligned 8-byte load of memory the shim already maps, no syscall. `irq` is
`/proc/ableton/ablspi0.0/irq_count`, read on the worker because it is file I/O.

**The gap between them is the point, and it exists because ablspi's IRQ is a
counting semaphore rather than a flag** (`atomic_inc` in the ISR, `atomic_dec`
in the wait). Overrun the budget and the frame is **not dropped** — it queues,
and the next waits return immediately, replaying back-to-back. So a late frame
never appears as a gap; it appears as a **burst**, which is exactly the shape
that gets attributed to somebody else's producer misbehaving. `backlog` is that
queue. Point it at the Link Audio dropouts before blaming Move's `Link Main`.

**Measured 2026-08-26, and it corrects the budget in `CLAUDE.md`'s Realtime
Safety section.** The ioctl takes
2569µs but only **389µs of that is the transfer** — the other ~2180µs is
`wait_event_interruptible` blocking for the next XMOS IRQ, i.e. frame pacing,
not work and not the wire. With ~140µs of our own compute (`pre` 97 + `post`
43), real slack is **~2370µs, not ~900µs**. See docs/REALTIME_SAFETY.md.

A corollary worth holding: **`total_us` is not a load signal.** Our work
growing shrinks the driver's wait by the same amount, so the loop total sits
near the period whatever we do. The old overrun counter compared it against
2000µs — below the 2902µs period — and so counted *every* frame: 43,986
"overruns" in two minutes on an idle device. Now `OVERRUN_THRESHOLD_US`.

Pure accumulator in `src/host/spi_tally.c` (no I/O, so `spi_tally_record` is
SPI-callback-safe and the whole thing is host-tested by
`tests/host/test_spi_tally.c`); `/proc` read and reporting in `shim_worker.c`.
**Arming gotchas, the measured table, and the two experiments still owed are in
`docs/plans/2026-08-26-spi-tally-followups.md`** — read it before re-measuring;
the tally stays silent for ~20 s after arming, which looks like a broken build.
The IRQ delta is a **32-bit** subtraction on purpose — that counter is printed
from an `int`, goes negative past 2^31 (~72 days) and wraps at 2^32, and only
modular arithmetic survives both. Widening it is the regression the test fails on.

**Link Audio level meter** (`touch /data/UserData/schwung/la_level_on`, off by
default). The `link-subscriber` sidecar measures each Move channel as it
arrives, before the shim sees it, and logs one INFO line a second:
`lvl rms/peak per track: 1:812/9120 2:0/0 ... 8:430/5011`. Keys are Move track
numbers 1-8 (and `Main`, only if something subscribes to it — nothing does);
values are int16 RMS / peak over that second. A channel that delivered nothing
is left out of the line, so a missing key means "not subscribed or not
publishing" and `k:0/0` means "Move sends silence". Use it to tell a track
Move does not send apart from one we drop. The arm file is polled once a
second, so the first line lands 1-2 s after arming. The callback side is
relaxed atomics only. Source: `la_level_note` in `src/host/link_subscriber.cpp`.

## CPU usage page (`/system/cpu`, schwung-manager) — the one always-on diagnostic

Every switch above is off by default and armed by touching a file. This one is
not — **collection is unconditional**, and only the button on the page (`Measure
CPU`) arms anything.

**Why it can be unconditional: the timing was already being collected.**
`SHADOW_TIMING_LOG` is `0` in `src/schwung_shim.c`, but it gates only the
`fopen`/`fprintf` calls that used to write it to a log file. All 35
`clock_gettime` sites and 25 `TIME_SECTION_START` macros run on every SPI frame
regardless of that flag, today, whether or not anyone reads the result.
Publishing them costs one `mmap` at attach and two stores per ~1000 frames,
because `spi_snap` is now a **pointer** into `/schwung-perf` rather than a
static later copied there — no new memcpy. Arming collection the way every
other switch in this file arms would make the page blank until it warmed up,
which reads as a broken build — the exact failure the SPI tally documents above
("silent for ~20 s after arming"). What `Measure CPU` actually arms is the
manager's 1 Hz `/proc` polling — the only part of this feature with a real
cost — which runs `SCHED_OTHER` on cores 0–2 and never touches core 3.

**Measured on the device 2026-09-02, not assumed**, because the answer
determined whether the extra `clock_gettime` calls were free:

```
current_clocksource   : arch_sys_counter   (the only one available)
vdso mapped            : yes
kernel                 : 5.15.92-rt57-v8 aarch64 (PREEMPT_RT)

time.monotonic()  (vDSO clock_gettime)   340 ns/call
os.getppid()      (genuine syscall)     2133 ns/call
```

A real syscall costs **~1.8 µs** on this device; `clock_gettime` resolves in
the vDSO and is nowhere near that. The shim's ~78 `clock_gettime` calls/frame
are **≈2–3 µs of a 2902 µs frame — under 0.1%.** Worth stating the
counterfactual: **had the clocksource gone the other way**, glibc's vDSO path
falls through to a real syscall and 78 × 1.8 µs = **140 µs, 4.8% of every
frame, permanently, on the RT thread** — a pre-existing defect more
interesting than the feature itself, and invisible from the source; only
measuring on the device would have caught it.

**The page shows two numbers that must never be added together:**

- **Frame budget (core 3)** — per-module µs as a percentage of the measured SPI
  frame period (`frame_period_us`, not the 2902 µs nominal). This is what
  decides dropouts.
- **Process CPU (cores 0–3)** — ordinary `/proc` percentages for
  `MoveOriginal`, `link-subscriber`, `shadow_ui`, `jackd`, `schwung-manager`.

Adding them double-counts everything the shim does — `MoveOriginal`'s `/proc`
percentage already *includes* every module's SPI-callback time. They sit under
separate headings naming their cores for this reason, not decoration.

**MIDI FX are not separable.** They have no per-frame render — they run
event-driven inside the chain host's `on_midi` — so their cost lands inside the
`proc_midi` host section, attributed to no module. The page labels that row
rather than inventing a per-module figure for it.

**The segment**: `/schwung-perf`, `schwung_perf_snapshot_t` in
`src/host/perf_snapshot.h`, version 1, one page (880 bytes used of 4096 —
headroom is free, see "An SHM buffer sized to `sizeof` reads as FULL" in
`CLAUDE.md`). `magic` and `version` are the first two fields, so a short
segment left by an older shim can be version-checked without touching its
tail. A seqlock on `seq` (odd = writing) makes cross-process reads tear-free —
**both failure shapes retry**: a torn read makes a fresh attempt, an in-flight
write (odd `seq`) makes a fresh attempt, and after 3 attempts the reader
reports the read as **failed**, never as zeros — "shim not running" and
"everything idle" must never render the same picture. Shim and manager ship
together (as `install.sh` already does); a version mismatch shows an explicit
"deploy both" message instead of garbage.

**A failed read must never become a picture — and four did, found only by
loading the page in a browser, not by reading the code or the tests.**
Discarded `ok` flags rendered: `/proc/loadavg` unreadable as "Load average:
0.00 / 0.00 / 0.00"; `/proc/stat` unreadable as a table of headings with no
rows; an unreadable `/proc` as five named processes reported "not running";
an absent `MoveOriginal` as "None found" for realtime threads. All four wore
the costume of a real measurement. `schwung-manager/perf_render_test.go` pins
all four.

**Three tests hold this together:**
- `tests/host/test_perf_snapshot_size.c` — the container can only grow.
- `tests/host/test_perf_shm_offsets.sh` — compiles a probe that prints
  `offsetof` for every field and diffs it against the hand-mirrored Go offset
  block in `perf_shm.go`. This is the one that matters: `shmparams.go` carries
  the same kind of hand-mirrored layout, and when two `uint64`s were added to
  `shadow_param_t` the Go side went unupdated — every key landed 16 bytes late,
  the shim read an empty key, and every GET returned empty, with nothing
  crashing and no test failing. Drift in a hand-mirrored layout is silent and
  total.
- `schwung-manager/perf_render_test.go` — pins the four rendered-failure cases
  above.

See `docs/superpowers/specs/2026-09-02-manager-cpu-view-design.md` for the full
design.

### Cross-core attribution, and why names are useless

**A fork-parallel module hides from the frame budget.** JP-8000 (JE-8086)
calls `fork()` from `create_instance` — which IS the SPI callback — and the
child forks again once per pipeline stage, pinning each to a core. The
frame-budget table above only measures time spent *inside* the callback, so
it showed JP-8000 at **~5%** while its real DSP was running on cores 0–2 the
whole time. The frame budget was never wrong about what it measures; it was
never going to see this.

**The children cannot be identified by name.** A fork inherits its parent's
`comm`, and JP-8000 never calls `prctl(PR_SET_NAME)`. Observed on the device,
MoveOriginal's children were `display-server`, `schwung-manager`,
`link-subscriber`, `shadow_ui`, and one reporting as **`Audio Main/SPI`** —
the same name **six of MoveOriginal's own realtime threads use**. Filtering
by name cannot separate a JP-8000 pipeline worker from Move's own audio
thread; the two are indistinguishable in `/proc`.

So attribution walks the process **tree** instead, recursively — the stage
workers are grandchildren of MoveOriginal, and stopping at one level misses
them — subtracts the four shim helpers named above, and treats whatever CPU
remains as forked by a module. **Ownership is layered**: a module declaring
`capabilities.forks_processes` (see `docs/MODULES.md`) wins; failing that,
the page infers ownership when exactly one synth is loaded, always marked
**inferred** on screen so a guess never reads as a fact; failing that, the
remainder is shown as an unattributed group. A process is never hidden
because the page cannot name it — an unattributed row with real CPU is the
honest failure mode, not a silently absent one.

### Identity comes from disk

Naming positions was the obvious way to resolve `capabilities.forks_processes`
against a loaded module — ask the shim over the param channel which module is
in each slot. Measured cost: 12 requests per refresh, each served by the shim
**on the SPI callback**, and the `Param requests` section's own max went from
~36 µs to ~140 µs once the page started polling it that way. The page reads
module identity from the on-disk set state instead — no param round-trip on
the steady-state path.

**The schema is not what you would guess.** Every line below was got wrong
once before being checked against the actual files on the device:

```
active_set.txt     line 1 = set uuid    NOT the newest mtime. 27 sets existed;
                                        mtime order and glob order each pointed
                                        at a DIFFERENT wrong one.
slot_N.json        chain.synth.module   NOT synth.module
                   chain.audio_fx[].type   the key is "type", not "module"
master_fx_N.json   module_id            a different key again
```

A param read still happens, but only on a **contradiction**: disk reports a
position empty while the perf snapshot shows measured time for it — the
hot-swap window where the on-disk mirror is momentarily stale relative to
what is actually running. Every other refresh is disk-only.

## The web mirror: `/mirror` (screen + device)

`move.local:7700/mirror` shows the OLED large and, under it, the whole control
surface: every LED as the hardware was last told to light it and every control
as it is held. **Save PNG** / **Record** capture screen, device or both — the
cheapest way to show a bug report what the hands and the lights were doing.
Gated by the same Mirror Display setting as the screen.

- **Two tap points, each the only place its half is true.** LEDs are read from
  the FINAL MIDI_OUT at the end of `shim_pre_transfer` (beside the `PREEND`
  log) — Move's writes, the LED queue and an overtake module's merged, i.e.
  what the XMOS receives. `move_note_led_state[]` is NOT that: it holds Move's
  writes only and stops during overtake, so it would draw Move's intent under a
  Schwung screen. Presses are read from the RAW hardware MIDI_IN at the top of
  `shim_post_transfer`, before any blocking site, so a press Schwung withholds
  from Move still shows. `src/host/surface_live_shm.h`; always tracked (a
  few byte compares a frame, no store to the page unless something changed),
  because an LED is written once and a viewer arriving later must see it.
- **Fingers, for video.** With the **Fingers** button on (the default; the
  choice is remembered per browser) the device drawing shows a translucent
  fingertip on every control as it is touched or pressed — solid while held,
  fading over half a second once let go — so a recording shows what the hands
  did. A knob or wheel turn adds a curved arrow for the direction; a wheel
  click adds a dot under the finger and a spreading ring, so a push does not
  read as a rest. Presses come from the held state AND the event ring: a tap
  that begins and ends between two snapshots exists only in the ring. Turns
  are in neither and are read off the encoder positions. Drawn in the page
  only, from the snapshot it already receives; `tests/host/test_mirror_fingers.sh`
  lifts the tracker out and runs it.
- **The byte after `3B` in Move's RGB LED SysEx is a CHANNEL**, not a
  subcommand: `00` addresses a NOTE (pads, steps), `10` a CC (tracks, knob
  rings, transport). Decoding only `10` misses every pad. Latest write wins
  between a palette write and an RGB write to the same LED. The palette,
  layout and this reading follow Cycling '74's MIT `move_midi_emulator.html`
  (rnbo.move.templates) — see `THIRD_PARTY_LICENSES.md`.
- **The page freezing for good was three bugs, not flaky Wi-Fi alone.**
  (1) Frames are sent only on change and the keepalive was an SSE *comment*,
  invisible to JS, so a half-open link after a Wi-Fi blip (no FIN, no
  `onerror`) was indistinguishable from a still screen. The heartbeat is now
  `event: hb` every 2 s and the page rebuilds its connection after 6 s of
  silence. (2) A non-200 (display-server restarting, slots full → the proxy's
  502) closes `EventSource` PERMANENTLY while the old page said
  "reconnecting"; the page now reconnects itself, with backoff. (3) Full slots
  refused new connections, and a half-open one holds its slot for minutes — a
  new stream now evicts the oldest. Separately, every stream write was one
  non-blocking `write()`: `EAGAIN` dropped the client and a short write spliced
  half an event into the next. Output now goes through a per-client queue of
  WHOLE events; a backed-up client skips frames and is resynced with full
  snapshots. `tests/host/test_display_server_streams.sh` builds it with a 2 KB
  socket buffer to force that path — on default loopback buffers even a 20 s
  stall never touched the queue.
- **One connection per page**: `/stream-auto?v=2` carries frames, `surface`,
  `e16` and `hb`. A bare `/stream-auto` (older pages) is unchanged. The page
  decodes the struct by byte offset; `tests/host/test_mirror_page_layout.sh`
  asks the compiler for every offset and fails on a mismatch.
- Animation (status channel 6-10 pulse, 11-15 blink; ch 16 is the steps' and
  white buttons' normal channel) is drawn at an assumed 120 BPM: no tempo
  reaches the page.
- **Sound rides the same stream and is ALWAYS recorded; Mute only decides
  whether the browser plays it** (muted by default). The shim appends each
  block of the CAPTURE mix -- `unity_view`, what Skipback records, or on the
  fast path Move's mailbox un-scaled by the same smoothed 1/mv so the level
  does not jump when a slot loads -- to `/schwung-audio-live`
  (`audio_live_shm.h`, a 371 ms ring, only while Mirror Display is on).
  display-server sends what is new each pass as `event: pcm` (base64 int16,
  `pos` = device frame index) to clients that asked with `&audio=1`, which the
  page does only once a gesture has let it start an AudioContext. The Move
  does NO encoding: the browser's MediaRecorder makes the .mp4/.webm.
- **Sync is a DELAY, not a timestamp match.** Picture and sound arrive
  together on one stream; only the sound then sits in a 150 ms jitter buffer.
  So every visual update is applied exactly as late as the sound that
  arrived with it will play (`later()`: the last scheduled chunk's lead plus
  output latency). Measured by recording a flash-and-burst fixture through
  the real page: 5-15 ms apart with the delay, ~180 ms without it (the
  positive control).
- **No secure-context APIs on this page.** `/mirror` is plain http, so an
  AudioWorklet does not EXIST there. The first sound build used one; a
  localhost test passed (localhost counts as secure) and on the device Unmute
  did nothing and recordings silently lost their audio track. Sound is
  scheduled AudioBuffers now, and `test_mirror_page_layout.sh` fails on any
  secure-context-only API. Test pages from a LAN address, not localhost.

## Driving Move's own controls: `tools/inject/schwung_inject.c`

Cross-compile it (`aarch64-linux-gnu-gcc -Isrc/host tools/inject/schwung_inject.c
-lrt`), drop it on the device, and press Move's buttons with no hands:

```
schwung_inject step 1          # a step button: toggles a note in the editor
schwung_inject track 3         # a track button (CCs 40-43, REVERSED)
schwung_inject 09 90 10 7f     # any raw USB-MIDI packet
```

It pushes into `/schwung-midi-inject`, the same MPSC ring pytest-schwung uses,
through `shadow_midi_inject_writer.h` rather than a hand-rolled copy of the
protocol — a cable-0/CIN-0 packet reaching MIDI_IN reads as "misc function" and
**aborts Move's firmware**, so the tool also refuses a `0x00` header outright.
Outside overtake the shim drains the ring into Move's mailbox, so an injected
packet is indistinguishable from a press *to Move*.

**It is ONE-SIDED, and that will mislead you.** The drain writes the SHADOW
mailbox — what Move reads — while Schwung's own control decoding scans
`hardware_mmap_addr`, the real one. So Move acts on an injected press and
Schwung never sees it: `shadow_control->selected_slot` (which is what
`clip_selected_track()` returns) does not move, so anything attributed to "the
selected track" is attributed to the previous one. Measured 2026-09-12 —
injected Track 2 / Track 4 / Track 1 presses each changed the step editor, which
the decoded bar strip followed exactly (4, invalid, 3 bars), while
`selected_track` sat at 1 for all three. A real finger lands in both buffers, so
this is an artifact of driving, not a bug in use.

**Rule: read the results of an injected press off MOVE** — its screen, its file
— never off Schwung's own state.

### Move's save latency is 10 s, and D-Bus will not shorten it

Measured 2026-09-12 with injected step presses, twice, identically:

| | edit -> `Song.abl` rewritten |
|---|---|
| control (nothing called) | **10 s** |
| `saveSongIfDirty` called at +2 s | **10 s** |

`com.ableton.move.Browser.saveSongIfDirty` is real — introspect
`/com/ableton/move/browser` — takes one string, and returns `method return` for
every argument shape tried (set directory, uuid, `Song.abl` path, empty). It
does not flush the LOADED song early. The interface is not the same thing as
the effect, and with a clean song it returns identically, so the reply proves
nothing on its own: the only thing that separated the two readings was measuring
the natural latency FIRST.

The inherited figure for that latency was "~35 s" and it is wrong by 3.5x,
which matters because every design around the blind window was sized against it.

### Driving SCHWUNG's own input, not just Move's

`schwung_inject` alone is **one-sided**: the drain writes the SHADOW mailbox
(Move's copy) while Schwung's control decoding scans `hardware_mmap_addr`, so
an injected press moves Move and is invisible to Schwung. That is what made
every Schwung-side input feature untestable by harness.

`shadow_control_t.inject_as_hardware` (default 0, poke it in `/dev/shm`) makes
the drain write **both** buffers at the top of `shim_post_transfer` — where the
library's hw→shadow copy has just left the real events — so an injected packet
arrives exactly where and when a real one would.

```
python3 -c 'import mmap,os; f=os.open("/dev/shm/schwung-control",os.O_RDWR); \
  m=mmap.mmap(f,256); m[108]=1; m.flush()'      # offset: offsetof(inject_as_hardware)
```

Measured 2026-09-13: with it clear, an injected Track 3 press left
`selected_track` at 1; with it set, `selected_track` followed to 3 and then 2,
and an injected Shift+Vol+Track1 opened the shadow UI. **Clear it when done** —
it makes every injected packet look like hardware, including the ones
song-mode and an overtake DSP send.

The offset is `offsetof(shadow_control_t, inject_as_hardware)`; compile
`src/host/shadow_constants.h` on the host and print it rather than counting
fields, because appending a field moves nothing but reading a stale offset
writes over whatever is there now.

## Link queue probe: `tools/link-tap/`

Answers whether Move's per-track audio can be read from Move's own memory
instead of over Link Audio: are the queues there in the public Link library's
shape, and is each block committed by the time Move's mix is written. A
separate read-only process (`process_vm_readv`), nothing installed, no arming
file. Run `tools/link-tap/run_on_move.sh` with a busy Set playing, empty slots
and Move->Schwung off. **Not yet run on a Move.** See its README.

## MIDI_OUT loss attribution — the THREE views, not two

Arm with `touch /data/UserData/schwung/log_xmos_sysex_on`; output is
`/data/UserData/schwung/xmos_sysex.txt`, 8 MB capped, disarm by removing the
flag. It records every cable-0 SysEx packet in MIDI_OUT at **three** points, and
the third one is the reason it can answer anything:

```
PRE     early in shim_pre_transfer
PREEND  its LAST statement, immediately before the library's shadow->hw copy
POSThw  the hardware mailbox, after the ioctl
```

```
PRE == PREEND != POSThw    lost during the IOCTL — Move's other threads, or the hardware
PRE != PREEND              lost in SCHWUNG's own pre-transfer work (~1100 lines of it)
PRE == PREEND == POSThw    survived
```

**`PREEND` has to stay the last statement of `shim_pre_transfer`.** A MIDI_OUT
writer added after it is not merely invisible — it is *exonerated*, because
anything it overwrites still reads intact at `PREEND` and the log then blames
the ioctl. `tests/host/test_xmos_log_slots_call_sites.sh` fails on a call that
is no longer last, on the two ends reading the same buffer, and on a missing or
duplicated view.

Score a capture with `tools/xmos/attribute_midi_out.py <file>` (`--key 37` for
the XMOS control messages, `--frame N` to dump one). It says *"PREEND view
ABSENT — cannot attribute"* on a capture taken by an older shim rather than
guessing.

**Why it exists.** Captured 2026-09-12 on hardware: **9 of the 13 `37`-family
XMOS control messages Move emitted were replaced in the mailbox by an RGB LED
SysEx (`3b 10`) before reaching the wire.** Move's USB-C audio-out selection
therefore silently did nothing on those frames — the field report is *"Main Out
stops working until a reboot"*, and re-selecting appears not to help because
the next attempt can be eaten too. The two-view capture could see the loss and
could not attribute it, and that ambiguity is what a whole session went into.

Two things the same capture already establishes, worth not re-deriving:

- **In ~25,000 frames `POSThw` carried cable-0 SysEx that was not present at
  `PRE`.** Move writes MIDI_OUT heavily *after* that early log point, so its own
  threads are live in the window — which is why "Schwung did not write those
  bytes" is not the same as "Schwung did not cause the loss".
- **A message surviving is not evidence about the XMOS.** Five lone `37 12`
  messages were once read as proof that Move firmware 2.1.0 preserves the
  monitoring bit; all five had been discarded before the wire, so they testified
  about nothing.

One dormant instance of the same hazard, found on the way:
`led_queue_flush_jack_sysex_restore()` opens by zeroing **every** cable-0 SysEx
packet in MIDI_OUT, reasoning only about RNBO's SysEx — Move's `37`-family and
its own LED commands ride that cable too.

### The re-send, and why it is not the 1.3.2 persistence

`src/host/xmos_resend.h` closes the failure above without knowing who caused it:
watch the `37`-family envelopes Move writes into MIDI_OUT, check the hardware
mailbox after the transfer, and if the bytes are not there, put them back —
bounded at `XMOS_RESEND_MAX_ATTEMPTS`, then abandoned with a log line.

**It replays Move's own bytes from this session, verbatim, milliseconds later.**
The persistence retired in 1.3.2 replayed a value read from a file written on a
*previous boot*, which is how it could assert Main Out — and mute the built-in
speaker — against what the user currently wanted. This has no source of intent
other than the message Move itself just emitted, so it cannot express one the
user did not. It is kept entirely separate from `shim_usbc_out_replay` and
`usbc_out_persist_enabled`, which stay hard-off.

Three things that are easy to get wrong:

- **Observe EARLY in `pre_transfer`, not at `PREEND`.** At `PREEND` you only see
  the survivors — the half of the problem that needs no defence.
- **Our own re-send is not a special case.** Confirmation asks whether the bytes
  are on the wire, not who put them there, so the re-send landing is what closes
  the watch.
- **An abandoned message must stay in its slot.** Clearing it let the next frame
  re-watch the same bytes with a fresh budget, which is an unbounded re-send
  loop — 150 emissions across 200 frames where 3 were intended. It is retired
  only when a *different* message arrives, because that is new intent. Found by
  `test_budget_is_bounded`, not by review.

The worker logs `XMOS ctl msg: N dropped from MIDI_OUT, M re-sent, K gave up`
when those counters move; detection is on the SPI callback, which may not log.
A `lost` with no `gave_up` is the defence working. A `gave_up` is the silent
USB-C failure, now with a line that names it.
