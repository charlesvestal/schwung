# HANDOFF: Move's tracks from memory instead of Link Audio

Status 2026-12-26: probe written and tested on a stand-in. **Nothing here has
run on a Move.** Two unknowns decide the whole job, and the probe answers both.

## Goal

Move->Schwung with no added delay, no starves under load, and Move's own master
effects, returns and metronome still in place (#660).

    out = Move's own mix + master volume x sum( FX(track) - track )

With no effects loaded that is bit-for-bit Move's own output. Today the shim
throws Move's mix away and rebuilds it from Link Audio, 11-20 ms late.

## Why it might work

- Move uses Ableton's public Link library. The audio thread COMMITS each track
  block to an in-process queue (`libs/link/include/ableton/link_audio/Sink.hpp`,
  `Queue.hpp`: 128 slots + 2, about 370 ms); a network thread sends it later.
- The shim already lives in that process.
- A prototype found all 5 queues by shape alone among 200,000 junk allocations
  and read 100,000 blocks with none wrong, on x86 and on emulated ARM. It used
  the library's own `Sink`, not Move's binary.
- The starves in `2026-08-27-osirus-linkaudio-breakup-HANDOFF.md` are in
  delivery. If they come from the sending side, the tap is immune to them. If
  Move's audio thread itself stalls, it is not. Unknown.

## Unknowns, in the order to settle them

1. **Layout**: are Move's queues in the public shape? `tools/link-tap/`.
2. **Timing**: is each block committed before the same frame's ioctl?
   `tools/link-tap/` sees this from outside to ~0.1 ms. Confirm it in the shim,
   at the ioctl, before building on it.
   - Same block: subtract directly.
   - Early by N frames: hold the tracks N frames, still sample-exact.
   - Late: the formula needs Move's mix delayed too. Stop and rethink.
3. **Connected flag**: a queue fills only while something subscribes
   (`Sink::retainBuffer` returns null otherwise). The sidecar does that today.
   Decide whether it stays as the subscriber.

## Then

- Find the queues on a worker thread (never the SPI callback); re-find on set
  load, where Move rebuilds its tracks. On the callback: an acquire-load of the
  writer index and a memcpy per track, nothing else.
- Never trust a stale pointer: Move can free a queue at any time. The model
  reader's answer is `process_vm_readv`, which fails instead of crashing.
- Keep Link Audio as the fallback, plus a switch back to it from the first build.
- `ME-N` output to Live still goes through Link Audio. This changes input only.

## Limits to state openly

- Move's return effects still hear the dry track.
- A compressor or saturator on Move's master hears the dry tracks, so the result
  is exact only when the master is linear. Clipping in Move's mix breaks it too.

## Proving it, on a Move

- Null: Schwung on with no effects against Schwung off. Every sample equal.
- Same block: a track through an effect that outputs silence disappears
  completely, with no comb-filtered ghost.
- Load: the busy loop from the August handoff for 30 minutes, zero starves. Use
  FIFO 20; **FIFO 70 locks the device until it is power-cycled.**
- Set change during playback, fast volume moves, 4 and 8 tracks.

## Where it goes

`src/schwung_shim.c`: the rebuild decision (`rebuild_from_la`, ~2849), reads
(`shim_read_move_channel`, ~2970), the mix after it, and `unity_view` for
captures. Search by name; the line numbers are from `041be76`.
