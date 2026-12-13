# Novation Launch Control XL 3 as an external surface

Global Settings → Surfaces → **Surface = LCXL3**. Code:
`src/shared/lcxl3_surface.mjs` (the surface), `src/shared/lcxl3_protocol.mjs`
(the wire), `src/host/lcxl3_claim.h` (what the shim takes from the port).

**Status (2026-12-13): works on Move's USB-A port**, names and values included
(one device, first session). See "The USB-A question".

## Controls

| LCXL3 | Schwung |
|---|---|
| Encoder rows 1-3 | Three of the module's pages, each the page Move shows on its 8 knobs |
| Page up / down | Previous / next three pages |
| Track left / right | Previous / next slot |
| Top button row | The slot's modules in chain order (Shift: the 9th on) |
| Bottom button row | 1-4 mute slots, 5-8 solo slots |
| Faders 1-4 | Slot volumes |
| Faders 5, 6 | The current slot's Send A, B (Shift: Return A, B) |
| Fader 7 / 8 | The current slot's pan / the master filter |
| Shift + encoder | Shows the parameter without changing it |

- The encoders do not push, so a toggle or choice is changed by turning: one
  option per `CHOICE_PULSES`.
- **Faders are not motorised.** A fader does nothing until it reaches the value
  it would drive; the screen says `Move fader up` / `down`. Changing slot, or
  changing the value anywhere else, lets go of it again.
- **Surface Nav is hidden**: the shared Map / Knobs / Custom layouts are sixteen
  push encoders in a 4x4. So Custom knob assignments do not apply here yet.
- Picking one of the LCXL3's own custom modes hands it back: nothing is written
  or read until the DAW page is selected again (Mode button).

## The screen

At rest: a title and eight 4-character names, for the encoder row last touched.
While a control moves: title, name, value, raised by the DEVICE from text it was
sent beforehand. So all 32 controls are kept filled in, and after the first
~1 s only differences go out.

Measured: a line holds 15 ordinary characters, or 13 `W`. Names are trimmed
from the middle (`fitName`), because similar names differ at either end. The
title was tried to 17 characters without reaching its limit.

## Measured on the device (2026-12-13, over USB to a Mac)

- Entering DAW mode (`9F 0C 7F`) can come up on a **custom mode**, where no
  control reports. So seeking also selects the DAW page. Once connected the
  surface only asks for the mode, so a custom mode the user picks is kept.
- The mode query (`B7 1E 00`) is answered in DAW mode and **not** in standalone,
  so a power cycle looks like silence, and presence heals it.
- Sending "enter" again while in DAW mode changes nothing.
- The MIDI identity request is answered (`... 00 20 29 48 01 ...`) in either
  mode. The surface sends it on connecting: it is the proof SysEx gets through.
- Encoders accelerate by themselves: one message carries several ticks on a
  fast turn.
- USB: Full Speed, asks for 500 mA, two MIDI ports to the host and four from it.
- Filling the whole screen: ~925 USB-MIDI packets, ~1.1 s.
- A module swapped in place (same slot, same position) must be noticed by module
  id: `createBinding`'s `moduleOf`. Without it the knobs went on writing OB-Xd
  parameters into Osirus. The E16 and EC4 do not pass it yet, so they
  should have the same bug (read from the code, not tried).
- Cost: in QuickJS on a Mac, ~0.03 ms a tick against ~0.2 ms for the EC4.

**Not measured:** ticks per rotation. `DEFAULT_PULSES_PER_DETENT` is a guess:

```bash
ssh ableton@move.local "echo 0.8 > /data/UserData/schwung/lcxl3_knob_scale"  # bigger = slower
```

## The USB-A question

**Answered 2026-12-13: direct USB-A works**, SysEx included, with no hub, and the
DAW port arrives on cable 2 (`lcxl3: connected on cable 2`). One device. The rest
of this section is why it was in doubt, and what to do if it fails for you.

Move's USB host could not exchange SysEx with an E16 that presented three MIDI
ports, and worked once it presented one (`docs/E16_REMOTE.md`). The LCXL3 has no
documented single-port setting, and DAW mode is on its SECOND port. Against
that, a MiniLab 3 also presents several ports, and "an Arturia MiniLab" is
listed there as working — which model is not recorded.

So the surface finds out for itself. It seeks on cables 2 and 3 in turn and
keeps the one that answers, then tests SysEx. With this build on Move, Surface
set to LCXL3 and the LCXL3 on USB-A:

```bash
tools/lcxl3/usb_a_probe.sh
```

| Result | Meaning |
|---|---|
| Connected, SysEx works | Direct USB-A is fine |
| Connected, no SysEx | Knobs, faders and buttons work; no names, values or colours |
| No answer | Use the relay |

If it browns out, put it behind a powered hub: 500 mA is all the port gives.

**The relay** (written before direct USB-A was known to work; never tried with a
Move): Move and the LCXL3 both on a Mac, joined by a small program.
Move's end is its USB-C Standalone Port, which arrives as cable 2.

```bash
swiftc -O -o /tmp/lcxl3_midi tools/lcxl3/lcxl3_midi.swift
/tmp/lcxl3_midi relay
```

## Working on it without a Move

```bash
node tools/lcxl3/desk_test.mjs /tmp/lcxl3_midi 600
```

runs the shipped surface and page controller against a real LCXL3 on a Mac,
with captured module contracts, and logs every parameter written.
