# USB-C on Move

What Move's USB-C port presents to a computer, what Linux on Move can and cannot
do with it, and what has been tried.

Everything here was measured on hardware or read from Ableton's GPL kernel
source on the date given, unless it is marked **not tested**. Kernel:
`5.15.92-rt57-v8`. A firmware update can change any of it.

## One port, two devices

USB-C is a Microchip hub (`0424:2533`) with two independent devices behind it:

| | Linux gadget | XMOS |
|---|---|---|
| USB ID | `2982:1959` | `2982:1958` |
| Provides | Ethernet over USB (NCM) | Audio (UAC2), MIDI, a vendor "Display" interface |
| Runs on | The Pi's DWC2 controller, `fe980000.usb` | The XMOS chip, closed firmware |
| Can Schwung change it? | Yes, as root | No |

"Gadget mode" only concerns the first one. **The "Ableton Move" audio and MIDI
ports a computer sees come from the XMOS**, and Linux reaches them only through
the SPI mailbox (`docs/SPI_PROTOCOL.md`).

**USB-A also belongs to the XMOS.** Linux sees no devices there, so it carries
MIDI and nothing else: no storage, no audio interfaces.

## The Ethernet gadget

Measured 2026-08-25.

- Interface `usb0`, address `172.16.254.1/24`.
- dnsmasq gives the computer an address from `172.16.254.2`-`254`.
- mDNS answers on `usb0` too, so `move.local` resolves over the cable.
- The gadget is configfs `g1` (`/sys/kernel/config/usb_gadget/g1`), with one
  function, `ncm.usb0`.
- `/etc/init.d/setup-usb-network-gadget` builds it at boot.

### No Wi-Fi needed

With only a USB-C cable:

```bash
ssh ableton@172.16.254.1            # or ableton@move.local
open http://172.16.254.1:7700       # Schwung Manager; or http://move.local:7700
```

Checked from a Mac. Windows is **not tested**.

- `172.16.254.1` is the same on every Move, so use the hostnames when two are
  connected to one computer.
- `host_get_device_ip()` skips `usb0` on purpose, because only the computer
  holding the cable can reach it. The on-device **Connect** screen therefore
  never shows this address.
- Link Audio discovers peers over `usb0` as well as Wi-Fi.

## The XMOS device

**MIDI** has four ports: Live, User, External and Standalone. Only the
**Standalone Port** reaches the SPI mailbox, on **cable 2**, the same cable as
USB-A MIDI (measured 2026-08-31). That makes it a way to test external MIDI
without extra hardware: see `docs/SYSEX.md`.

**Audio from the computer** arrives in SPI AUDIO_IN with the line input, so the
Line In module and the sampler's Move Input source both receive it.

**Audio to the computer** is Mic or Main Out, chosen in Move's own settings.
Schwung does not touch it: see "USB-C Audio-Out Source" in
`docs/SPI_PROTOCOL.md`.

**It needs a high-speed USB host.** At full speed the XMOS reports a
configuration with **zero interfaces** (measured 2026-11-20). A full-speed-only
host, such as an RP2350 using PIO-USB, enumerates the device but never sees its
MIDI, and nothing on the host side can fix that. Check the host's speed before
planning to plug Move into another instrument.

## What the kernel supports

| Gadget function | Stock kernel |
|---|---|
| NCM | Built in, in use |
| ECM, ECM subset, RNDIS | Built |
| FunctionFS (`usb_f_fs`) | Module, already loaded |
| USB audio (`f_uac2`) | Not built, but can be added as modules (below) |
| USB MIDI (`f_midi`) | Not built |

`CONFIG_SND` is unset, so **there is no ALSA at all**. The `alsa-utils` on the
root filesystem have nothing to talk to.

FunctionFS lets a userspace program define a USB device by writing its own
descriptors, so a custom MIDI device should be possible without kernel changes.
**Not tested.**

### Changing the gadget

- It needs root: `ssh root@move.local`. There is no `sudo`, and `ableton` cannot
  load modules.
- Adding a function means unbinding and rebinding the UDC, which **drops
  `usb0`**. Connect over Wi-Fi first.
- The stock gadget declares `bDeviceClass = 2`, which is right for NCM alone. A
  gadget with more than one function must declare `0xEF/0x02/0x01` so the host
  binds them all.
- Changes made through configfs are gone after a reboot.

## Experiments

### Multi-channel USB audio

Move has been made a 10-input USB audio interface, alongside the Ethernet
gadget, by loading five kernel modules built from Ableton's GPL source. No kernel
image was replaced. All ten channels were verified on a Mac on 2026-09-04, and
the manager still answered over the cable.

It sent test tones only: feeding it Schwung's audio was never written, and
Windows was not tested. A firmware update would remove the modules, and a new
kernel version would need a rebuild.

The code and the full write-up are in PR #416, which was closed without merging:

```bash
git fetch origin pull/416/head
git show FETCH_HEAD:docs/plans/2026-09-04-usbc-multiout.md
```

### Host mode

The Pi's controller can be switched from gadget to host mode, to read a USB
drive for example. It needs a powered hub, takes `usb0` away while it is active,
and may need a power cycle to undo. Steps:
`docs/plans/2026-04-08-usb-c-host-mode.md`.
