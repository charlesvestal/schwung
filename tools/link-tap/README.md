# link-tap: can Schwung read Move's tracks straight from memory?

Today Move's tracks reach Schwung through Link Audio: out over the network
stack, into a helper process, back through shared memory, 11-20 ms late, and
they starve when cores 0-2 are busy
(`docs/plans/2026-08-27-osirus-linkaudio-breakup-HANDOFF.md`). Inside
MoveOriginal, the audio thread first commits every block to an in-process queue
and a network thread sends it afterwards. If Schwung can read that queue at
audio time, the trip is unnecessary and Move's own master chain can stay in.

`link_tap_probe` answers the two questions that decide it, on a real Move:

1. **Layout**: are the queues there, in the shape of Ableton's public Link
   library?
2. **Timing**: when Move has written a block of its mix, has it already
   committed the same block of every track?

It is a separate process that only calls `process_vm_readv()`. It installs
nothing, restarts nothing and never writes to Move's memory.

## Run it

1. Load a busy Set with audible tracks and press Play. Leave Schwung's slots
   empty and Move->Schwung **off**, so the mailbox holds Move's own mix.
   Link Audio must be on: a queue fills only while something subscribes, and
   Schwung's sidecar is what does.
2. `tools/link-tap/run_on_move.sh` (optionally: host, seconds).

Results land in `build/link-tap/results/`: `report.txt`, one `.pcm` per queue
and `mailbox.pcm` (s16le stereo 44100).

## Reading the verdicts

| Verdict | Meaning |
|---|---|
| Layout FOUND | Go on to timing |
| Layout FOUND BUT IDLE | Nothing subscribes: check the sidecar and Link Audio |
| Layout NOT FOUND | This firmware's layout differs; the shape has to be re-derived |
| Timing SAME BLOCK | Tracks can be processed with no added delay |
| Timing EARLY by N | Tracks are ready N frames before they are heard; hold them N frames |
| Timing LATE | Tracks arrive after the mix; the tap would cost at least one block |

Timing is seen from outside, by looking every ~0.1 ms, so it is a strong hint
and not the last word. The final check belongs in the shim, at the ioctl.

`tools/link-tap/test.sh` runs the probe against a stand-in Move built on the
real Link queue, for all three timing cases.
