"""On-device checks for Move sets with more than 4 tracks.

See CLAUDE.md "Sets with more than 4 tracks".
Each test skips, with a reason, when the loaded set has the wrong number of
tracks or the device cannot give a usable measurement, so the file runs on
any device. Needs schwung-testd (the ``bus`` fixture) and SSH
(``device_files``).

The driving follows rules MEASURED on the device. Nothing here reads the
shim's ``move_ui_mode`` or ``transport_playing`` as truth: both are under
test, and ``transport_playing`` reads 0 while Move plays.

- VIEW. A Menu tap (CC 50) toggles Note/Session and draws a "Session Mode" or
  "Note Mode" overlay. Pages 4..6 of /dev/shm/schwung-display-live, read ~8
  frames after the tap, are bit-exact per view. The two references are
  captured at setup; the one with more lit pixels is Session (wider text).
  A Track button press leaves Move in Note view.
- TRANSPORT. Truth is the Link meter (la_level_on): any track rms > 0 means
  playing. Play (CC 85) toggles.
- WINDOW. Only navigated with the transport STOPPED and in Session view. Then
  a press that moves the window makes Move send exactly 4 track-colour SysEx
  (f0 00 21 1d 01 01 3b 10 <0x28..0x2b> ...), and a press at an end sends 0.
  While the transport plays Move streams colour messages in both views, so
  counts mean nothing then. On release the Up (CC 55) / Down (CC 54) LED is 0
  at that end and 24 otherwise (delta-only). The window position is the count
  of moving presses from the top.
- MUTE/SOLO. Mute+Track toggles mute, Shift+Mute+Track toggles solo. The
  shim's "Mix: muted=[..] soloed=[..] track5-8 solo=N" debug.log line comes
  from Move's model and is the feedback for tracks 1-4 and track 5-8 solo.
- A silent source is not a pass. The meter must show signal before an audio
  assertion, and each silence check has a control.
- Every setting a test changes is put back to the value it READ.
"""

from __future__ import annotations

import json
import math
import re
import shlex
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
SCHWUNG_DIR = "/data/UserData/schwung"
SETS_DIR = "/data/UserData/UserLibrary/Sets"
SETTINGS = "/data/UserData/settings/Settings.json"
FEATURES = f"{SCHWUNG_DIR}/config/features.json"
SKIPBACK_DIR = "/data/UserData/UserLibrary/Samples/Schwung/Skipback"
CONTROL_SHM = "/dev/shm/schwung-control"
DISPLAY_SHM = "/dev/shm/schwung-display-live"
DEBUG_LOG = f"{SCHWUNG_DIR}/debug.log"

# Move controls (cable 0).
CC_UP, CC_DOWN = 55, 54
CC_MENU, CC_SHIFT, CC_MUTE, CC_PLAY = 50, 49, 88, 85
CC_TRACK = [43, 42, 41, 40]          # Track button k (k = 0 at the top)

COLOUR_SYSEX = bytes([0xF0, 0x00, 0x21, 0x1D, 0x01, 0x01, 0x3B, 0x10])
NAV_FRAMES = 40          # frames a navigation press is observed for
OVERLAY_FRAMES = 8       # Menu tap -> display read
MENU_SETTLE_S = 1.5      # let a Menu overlay clear before the next Menu tap
                         # or navigation press (Menu on an overlay dismisses it)

SIGNAL_DBFS = -50.0    # "carries audio"
SILENT_DBFS = -70.0    # "silent"

MIX_RE = re.compile(r"Mix: muted=\[(\d),(\d),(\d),(\d)\] soloed=\[(\d),(\d),(\d),(\d)\] "
                    r"track5-8 solo=(\d)")
MIX_CLEAN = ((0, 0, 0, 0), (0, 0, 0, 0), 0)


# --------------------------------------------------------------- helpers

def cc(bus, n: int, v: int) -> None:
    bus.inject_midi(bytes([0x0B, 0xB0, n, v]))


def tap(bus, n: int, frames: int = 3, after: int = 20) -> None:
    cc(bus, n, 127)
    bus.wait_frame(frames)
    cc(bus, n, 0)
    bus.wait_frame(after)


def colour_bursts(cap) -> int:
    """How many track-colour SysEx messages Move sent in ``cap``."""
    raw = bytearray()
    for e in cap:
        if e.cable == 0 and e.cin in (4, 5, 6, 7):   # SysEx packets
            raw += bytes([e.status, e.data1, e.data2])
    n, i = 0, 0
    while True:
        i = raw.find(COLOUR_SYSEX, i)
        if i < 0:
            return n
        if i + 8 < len(raw) and 0x28 <= raw[i + 8] <= 0x2B:
            n += 1
        i += 1


def last_cc(cap, n: int) -> int | None:
    """The last value Move sent on CC ``n`` (an LED), or None if not sent."""
    v = None
    for e in cap:
        if e.cable == 0 and (e.status & 0xF0) == 0xB0 and e.data1 == n:
            v = e.data2
    return v


def remote(device_files, cmd: str, check: bool = True) -> str:
    return device_files.run(cmd, check=check).stdout.strip()


def remote_py(device_files, script: str, *args: str) -> str:
    argv = " ".join(shlex.quote(a) for a in args)
    return remote(device_files, f"python3 -c {shlex.quote(script)} {argv}")


# --------------------------------------------------------------- debug.log

def log_size(device_files) -> int:
    out = remote(device_files, f"wc -c < {DEBUG_LOG} 2>/dev/null || echo 0", check=False)
    try:
        return int(out.split()[0])
    except (ValueError, IndexError):
        return 0


_LOG_SINCE = r"""
import os, sys
p, off = sys.argv[1], int(sys.argv[2])
try:
    sz = os.path.getsize(p)
except OSError:
    raise SystemExit
f = open(p, 'rb')
f.seek(off if sz >= off else 0)     # shrunk: rotated, read it all
sys.stdout.write(f.read().decode('utf-8', 'replace'))
"""


def log_since(device_files, offset: int) -> str:
    return remote_py(device_files, _LOG_SINCE, DEBUG_LOG, str(offset))


def wait_log(device_files, offset: int, pattern: re.Pattern, timeout: float):
    """Poll debug.log past ``offset`` for ``pattern``; return the LAST match
    in the new text, or None on timeout."""
    deadline = time.monotonic() + timeout
    while True:
        found = list(pattern.finditer(log_since(device_files, offset)))
        if found:
            return found[-1]
        if time.monotonic() > deadline:
            return None
        time.sleep(0.4)


def mix_state(m: re.Match):
    g = [int(x) for x in m.groups()]
    return tuple(g[0:4]), tuple(g[4:8]), g[8]


def latest_mix(device_files):
    """The newest Mix line in debug.log, or None."""
    line = remote(device_files, f"grep 'Mix: muted=' {DEBUG_LOG} | tail -n 1", check=False)
    m = MIX_RE.search(line)
    return mix_state(m) if m else None


# ------------------------------------------------- the set and the window

_COUNT_TRACKS = r"""
import glob, json, os
idx = str(json.load(open(%r)).get("currentSongIndex"))
for d in glob.glob(%r + "/*/"):
    try:
        v = os.getxattr(d, "user.song-index").decode().strip()
    except OSError:
        continue
    if v == idx:
        for s in glob.glob(d + "*/Song.abl"):
            print(len(json.load(open(s)).get("tracks", [])))
            raise SystemExit
print(-1)
""" % (SETTINGS, SETS_DIR)


def loaded_track_count(device_files) -> int:
    """Tracks in the set Move has loaded, from its Song.abl; -1 if unknown."""
    try:
        return int(remote_py(device_files, _COUNT_TRACKS) or -1)
    except Exception:
        return -1


_window_offset: int | None = None


def track_window_offset() -> int:
    """offsetof(shadow_control_t, track_window), from the header in this repo.

    Compiled on the dev machine: both are LP64 with the same alignment rules,
    and the struct holds only fixed-width fields."""
    global _window_offset
    if _window_offset is not None:
        return _window_offset
    compiler = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not compiler:
        pytest.skip("no C compiler to compute offsetof(shadow_control_t, track_window)")
    src = ('#include <stdio.h>\n#include <stddef.h>\n#include "shadow_constants.h"\n'
           'int main(void){printf("%zu\\n", offsetof(shadow_control_t, track_window));return 0;}\n')
    with tempfile.TemporaryDirectory() as d:
        c, exe = Path(d) / "off.c", Path(d) / "off"
        c.write_text(src)
        r = subprocess.run([compiler, "-std=gnu11", f"-I{REPO}/src/host", f"-I{REPO}/src",
                            "-o", str(exe), str(c)], capture_output=True, text=True)
        if r.returncode != 0:
            pytest.skip(f"cannot compile the track_window offset probe: {r.stderr.strip()[:200]}")
        _window_offset = int(subprocess.run([str(exe)], capture_output=True,
                                            text=True, check=True).stdout)
    return _window_offset


def shim_window(device_files) -> int:
    """The SHIM's window: the thing under test, never used to drive."""
    off = track_window_offset()
    out = remote_py(device_files,
                    "import sys; f = open(sys.argv[1], 'rb'); f.seek(int(sys.argv[2])); "
                    "print(f.read(1)[0])", CONTROL_SHM, str(off))
    return int(out)


# ------------------------------------------------------------ the driver

def overlay_band(device_files) -> bytes:
    """Display pages 4..6 (bytes 512..895) of the live display."""
    # BusyBox od has no -An: read the band with the device's python3.
    out = remote_py(device_files,
                    "import sys; b = open(sys.argv[1], 'rb').read(); print(b[512:896].hex())",
                    DISPLAY_SHM)
    band = bytes.fromhex(out.strip())
    assert len(band) == 384, f"read {len(band)} bytes of the display band from {DISPLAY_SHM}, want 384"
    return band


def lit(band: bytes) -> int:
    return sum(bin(b).count("1") for b in band)


class MoveDriver:
    """Drives Move by the measured rules in the module docstring.

    Knows: the two overlay references, the window (counted from the top, None
    until measured), and the transport (last confirmed state)."""

    def __init__(self, bus, midi, device_files, meter):
        self.bus, self.midi, self.dev, self.meter = bus, midi, device_files, meter
        self.session_ref: bytes | None = None
        self.note_ref: bytes | None = None
        self.window: int | None = None
        self.playing = False
        self.mix_touched = False
        self._last_menu = 0.0

    # -- view ------------------------------------------------------------

    def _settle(self) -> None:
        wait = MENU_SETTLE_S - (time.monotonic() - self._last_menu)
        if wait > 0:
            time.sleep(wait)

    def _menu_band(self) -> bytes:
        """Tap Menu and read the overlay band ~OVERLAY_FRAMES after the tap."""
        self._settle()
        cc(self.bus, CC_MENU, 127)
        self.bus.wait_frame(3)
        cc(self.bus, CC_MENU, 0)
        self.bus.wait_frame(OVERLAY_FRAMES - 3)
        band = overlay_band(self.dev)
        # The overlay is up for a short time and one read over ssh can miss
        # it (measured once in a full run). Once both references are known,
        # read again a few times until one of them matches.
        refs = (getattr(self, "session_ref", None), getattr(self, "note_ref", None))
        for _ in range(4):
            if None in refs or band in refs:
                break
            band = overlay_band(self.dev)
        self._last_menu = time.monotonic()
        return band

    def capture_refs(self) -> str:
        """Learn both overlays; return the view Move was in. Four taps, so
        Move ends in the view it started in."""
        a, b, c, d = (self._menu_band() for _ in range(4))
        assert a != b, ("two Menu taps drew the same pages 4..6: Menu did not toggle "
                        "Note/Session, or no overlay was up when the display was read")
        assert c == a and d == b, ("Menu overlays did not alternate A,B,A,B: a tap was "
                                   "eaten (dismissing an overlay?) or the read missed one")
        la, lb = lit(a), lit(b)
        assert la != lb and min(la, lb) > 0, \
            f"cannot tell Session from Note: lit pixels {la} vs {lb} (Session's text is wider)"
        self.session_ref, self.note_ref = (a, b) if la > lb else (b, a)
        # ``a`` is the view after ONE toggle, so the start was the other.
        return "note" if a == self.session_ref else "session"

    def _view_of(self, band: bytes) -> str:
        if band == self.session_ref:
            return "session"
        if band == self.note_ref:
            return "note"
        raise AssertionError(f"Menu overlay matches neither reference ({lit(band)} lit pixels; "
                             f"Session {lit(self.session_ref)}, Note {lit(self.note_ref)})")

    def to_view(self, want: str) -> None:
        got = self._view_of(self._menu_band())
        if got != want:
            got = self._view_of(self._menu_band())
            assert got == want, f"two Menu taps did not reach {want} view (overlay said {got})"

    # -- transport -------------------------------------------------------

    def sounding(self) -> bool:
        return any(v > 0 for v in self.meter().values())

    def stop(self) -> bool:
        """Stop the transport if it plays. Returns whether it was playing."""
        if not (self.playing or self.sounding()):
            return False
        tap(self.bus, CC_PLAY, frames=4, after=60)
        for _ in range(5):
            if not self.sounding():
                break
        else:
            raise AssertionError("Play did not stop the transport: the Link meter still shows signal")
        self.playing = False
        return True

    def start(self, skip_if_silent: bool = False) -> None:
        tap(self.bus, CC_PLAY, frames=4, after=150)
        for _ in range(4):
            if self.sounding():
                self.playing = True
                return
        if skip_if_silent:
            tap(self.bus, CC_PLAY, frames=4, after=60)     # Play toggles: undo
            pytest.skip("the Link meter shows no signal with the transport started: "
                        "the set is silent, so playing cannot be measured")
        raise AssertionError("Play did not restart the transport: the Link meter shows no signal")

    def _assert_stopped_quietly(self) -> None:
        self.midi.drain()
        self.bus.wait_frame(NAV_FRAMES)
        n = colour_bursts(self.midi.drain())
        assert n == 0, (f"Move sent {n} track-colour messages in {NAV_FRAMES} idle frames: it streams "
                        "them while the transport plays, so it is not stopped (a silent set fools the meter)")

    # -- window ----------------------------------------------------------

    def nav_press(self, n: int) -> tuple[bool, int | None]:
        """One Up/Down press, stopped, in Session view. Returns (moved, LED
        value on release or None if not re-sent)."""
        self.midi.drain()
        tap(self.bus, n, after=NAV_FRAMES)
        cap = self.midi.drain()
        k = colour_bursts(cap)
        assert k in (0, 4), (f"{'Up' if n == CC_UP else 'Down'} drew {k} track-colour messages; "
                             "stopped in Session view a press sends 4 (moved) or 0 (end)")
        moved = k == 4
        if moved and self.window is not None:
            self.window += -1 if n == CC_UP else 1
        return moved, last_cc(cap, n)

    def _to_top(self) -> int:
        led = None
        for moves in range(10):
            moved, v = self.nav_press(CC_UP)
            if v is not None:
                led = v
            if not moved:
                break
        else:
            raise AssertionError("Up moved the window 10 times without reaching the top")
        assert led in (None, 0), f"at the top the Up LED released at {led}, want 0"
        self.window = 0
        return moves

    def _down(self, count: int) -> None:
        for i in range(count):
            moved, _ = self.nav_press(CC_DOWN)
            assert moved, f"Down #{i + 1} of {count} did not move the window (end of the set?)"

    def navigate(self, fn):
        """Run ``fn`` stopped and in Session view; restart the transport after."""
        was = self.stop()
        try:
            self.to_view("session")
            self._settle()
            self._assert_stopped_quietly()
            return fn()
        finally:
            if was:
                self.start()

    def to_top(self) -> int:
        """Window to 0; returns how many moves that took (= where it was)."""
        return self.navigate(self._to_top)

    def scroll_to(self, w: int) -> None:
        if self.window == w:
            return
        self.navigate(lambda: (self._to_top(), self._down(w)))

    # -- mute / solo -----------------------------------------------------

    def _mix_after(self, action, what: str):
        off = log_size(self.dev)
        action()
        m = wait_log(self.dev, off, MIX_RE, timeout=4)
        assert m, f"{what}: no 'Mix:' line in debug.log (is the model sync running?)"
        return mix_state(m)

    def toggle_mute(self, k: int) -> None:
        """Mute+Track k: toggles the mute of Move track window + k."""
        self.mix_touched = True
        cc(self.bus, CC_MUTE, 127)
        self.bus.wait_frame(4)
        tap(self.bus, CC_TRACK[k], after=4)
        cc(self.bus, CC_MUTE, 0)
        self.bus.wait_frame(20)

    def toggle_solo(self, k: int) -> None:
        """Shift+Mute+Track k: toggles the solo of Move track window + k."""
        self.mix_touched = True
        cc(self.bus, CC_SHIFT, 127)
        self.bus.wait_frame(3)
        cc(self.bus, CC_MUTE, 127)
        self.bus.wait_frame(3)
        tap(self.bus, CC_TRACK[k], after=4)
        cc(self.bus, CC_MUTE, 0)
        cc(self.bus, CC_SHIFT, 0)
        self.bus.wait_frame(60)

    def set_top_mute(self, k: int, want: bool) -> None:
        """Mute of track k+1 (window 0), confirmed by the Mix line."""
        assert self.window == 0, f"set_top_mute needs window 0, at {self.window}"
        for _ in range(2):          # a toggle; a second one if it went the wrong way
            muted, _, _ = self._mix_after(lambda: self.toggle_mute(k), f"Mute+Track {k + 1}")
            if muted[k] == int(want):
                return
        raise AssertionError(f"track {k + 1} mute is {muted[k]} after two toggles, want {int(want)}")

    def set_outside_solo(self, k: int, want: bool) -> None:
        """Solo of track window+k (5-8), confirmed by 'track5-8 solo'."""
        assert self.window is not None and self.window + k >= 4, \
            f"button {k + 1} at window {self.window} is not a track 5-8"
        for _ in range(2):
            _, _, solo = self._mix_after(lambda: self.toggle_solo(k),
                                         f"Shift+Mute+Track {k + 1}")
            if solo == int(want):
                return
        raise AssertionError(f"track5-8 solo is {solo} after two toggles, want {int(want)}")


@pytest.fixture
def many_track_set(device_files):
    n = loaded_track_count(device_files)
    if n != 8:
        pytest.skip(f"needs a set with 8 tracks loaded (this one has {n if n >= 0 else 'unknown'} tracks)")
    return n


@pytest.fixture
def four_track_set(device_files):
    n = loaded_track_count(device_files)
    if n != 4:
        pytest.skip(f"needs a 4-track set loaded (this one has {n if n >= 0 else 'unknown'} tracks)")
    return n


# ----------------------------------------------------- audio measurement

def _arm_file(device_files, name: str):
    path = f"{SCHWUNG_DIR}/{name}"
    had = remote(device_files, f"test -e {path} && echo 1 || echo 0") == "1"
    if not had:
        remote(device_files, f"touch {path}")
    return path, had


@pytest.fixture
def la_meter(device_files):
    """Arms the sidecar's Link Audio meter (and the debug log it writes to),
    and returns a reader: {track number: rms} from the latest line."""
    armed = [_arm_file(device_files, "debug_log_on"), _arm_file(device_files, "la_level_on")]

    def read() -> dict[int, int]:
        time.sleep(2.2)    # the meter logs once a second, polled once a second
        line = remote(device_files,
                      f"grep 'lvl rms' {DEBUG_LOG} | tail -n 1", check=False)
        if "per track:" not in line:
            return {}
        tail = line.split("per track:", 1)[1]
        return {int(k): int(r) for k, r, _p in re.findall(r"\b([1-8]):(\d+)/(\d+)", tail)}

    time.sleep(1.5)        # first line lands 1-2 s after arming
    yield read
    for path, had in reversed(armed):
        if not had:
            remote(device_files, f"rm -f {path}", check=False)


@pytest.fixture
def session_view(bus, midi_out_capture, device_files, la_meter):
    """A MoveDriver, left in Session view at window 0 with the transport as
    found. Teardown puts back the window, view and transport it MEASURED at
    setup, and if the test touched mute/solo, asserts the Mix state is clean."""
    d = MoveDriver(bus, midi_out_capture, device_files, la_meter)
    start_view = d.capture_refs()
    start_playing = d.playing = d.sounding()
    start_window = d.to_top()
    yield d

    mix_error = None
    if d.mix_touched:
        time.sleep(1)
        got = latest_mix(device_files)
        if got != MIX_CLEAN:
            mix_error = (f"mute/solo not restored: last Mix line says {got}, want "
                         "muted=[0,0,0,0] soloed=[0,0,0,0] track5-8 solo=0")
    try:
        d.scroll_to(start_window)
        d.to_view(start_view)
        if start_playing and not d.playing:
            d.start()
        elif not start_playing and (d.playing or d.sounding()):
            d.stop()
    finally:
        if mix_error:
            pytest.fail(mix_error)


@pytest.fixture
def restore_selection(request, bus, device_files):
    """Put Schwung's selected slot back by tapping its button at window 0.
    A selection on tracks 5-8 cannot be read, so it is not restored."""
    d = request.getfixturevalue("session_view") if "session_view" in request.fixturenames else None
    slot = bus.state().selected_slot
    yield
    if not 0 <= slot < 4:
        return
    if d is not None:
        d.scroll_to(0)
    elif loaded_track_count(device_files) != 4:
        return                       # window unknown without a driver
    tap(bus, CC_TRACK[slot], after=60)   # leaves Move in Note view


@pytest.fixture
def playing(session_view):
    """Transport running; stopped again afterwards if it was stopped."""
    d = session_view
    started = False
    if not d.playing:
        d.start(skip_if_silent=True)
        started = True
    yield
    if started:
        d.stop()


def require_signal(levels: dict[int, int], tracks, what: str) -> None:
    if not any(levels.get(t, 0) > 0 for t in tracks):
        pytest.skip(f"Link meter shows no signal on {what} (levels {levels}): nothing to measure")


_PCM_DBFS = r"""
import math, struct, sys
b = open(sys.argv[1], 'rb').read()
n = len(b) // 2
s = struct.unpack('<%dh' % n, b[:n * 2])
r = math.sqrt(sum(x * x for x in s) / n) if n else 0.0
print(20 * math.log10(max(r, 1e-9) / 32768))
"""

_WAV_DBFS = r"""
import json, math, struct, sys, wave
out = {}
for p in sys.argv[1:]:
    w = wave.open(p); n = w.getnframes(); sr = w.getframerate(); sw = w.getsampwidth()
    take = min(n, sr * 4); w.setpos(n - take); b = w.readframes(take)
    if sw == 2:
        s = struct.unpack('<%dh' % (len(b) // 2), b); full = 32768
    elif sw == 3:
        s = [int.from_bytes(b[i:i + 3], 'little', signed=True) for i in range(0, len(b), 3)]; full = 8388608
    else:
        s = struct.unpack('<%di' % (len(b) // 4), b); full = 2147483648
    r = math.sqrt(sum(x * x for x in s) / max(len(s), 1))
    out[p.rsplit('/', 1)[-1]] = 20 * math.log10(max(r, 1e-9) / full)
print(json.dumps(out))
"""

# WAVs under the Skipback tree written at or after a time. Not ``find
# -newer``: busybox compares whole seconds and wants strictly newer, so a
# save that lands in the same second as the marker is invisible to it (and
# to the cleanup that used the same test).
_SKIPBACK_SINCE = r"""
import os, sys
root, t0 = sys.argv[1], float(sys.argv[2])
for d, _, names in os.walk(root):
    for n in names:
        p = os.path.join(d, n)
        if n.startswith('skipback_') and n.endswith('.wav') and os.stat(p).st_mtime >= t0:
            print(p)
"""

SKIPBACK_DONE = re.compile(r"Skipback(?::)? saved[^\n]*|Skipback failed|No audio captured yet|"
                           r"Skipback already saving|Skipback: nothing written[^\n]*")


def mailbox_dbfs(device_files, seconds: int = 3) -> float:
    """RMS of the DAC output (align_dump_trigger's mailbox_out.pcm). Removes
    the capture files the dump wrote."""
    marker = f"{SCHWUNG_DIR}/.test_track_count_marker"
    remote(device_files, f"touch {marker}")
    try:
        remote(device_files, f"echo '{seconds} 0' > {SCHWUNG_DIR}/align_dump_trigger")
        time.sleep(seconds + 4)
        return float(remote_py(device_files, _PCM_DBFS, f"{SCHWUNG_DIR}/mailbox_out.pcm"))
    finally:
        remote(device_files,
               f"find {SCHWUNG_DIR} -maxdepth 1 -type f -name '*.pcm' -newer {marker} -delete; "
               f"rm -f {marker}", check=False)


def skipback_dbfs(bus, device_files) -> dict[str, float]:
    """Save a Skipback, return {suffix: dBFS of its last 4 s} for the master
    ('master') and each stem kept ('Slot1'..'Move'), and delete the files.
    Waits for the shim's own "saved" log line (needs debug_log_on, which
    la_meter arms), then lists the WAVs written since the request."""
    t0 = int(remote(device_files, "date +%s"))
    off = log_size(device_files)
    bus.set_param("master_fx:skipback_save", "1", overtake=False)
    done = wait_log(device_files, off, SKIPBACK_DONE, timeout=90)
    if done is None:
        pytest.fail("Skipback: no 'saved' or failure line in debug.log within 90 s of the request")
    if "saved" not in done.group(0):
        pytest.fail(f"Skipback did not save: {done.group(0)!r}")
    files = remote_py(device_files, _SKIPBACK_SINCE, SKIPBACK_DIR, str(t0)).splitlines()
    try:
        if not files:
            pytest.fail(f"Skipback logged {done.group(0)!r} but no skipback_*.wav under "
                        f"{SKIPBACK_DIR} has mtime >= {t0}")
        raw = json.loads(remote_py(device_files, _WAV_DBFS, *files))
    finally:
        if files:
            remote(device_files, "rm -f " + " ".join(shlex.quote(f) for f in files), check=False)
    out = {}
    for name, db in raw.items():
        m = re.match(r"skipback_\d{8}_\d{6}(?:_(\w+))?\.wav$", name)
        if m:
            out[m.group(1) or "master"] = db
    return out


def stems_enabled(device_files) -> bool:
    raw = remote(device_files, f"cat {FEATURES}", check=False)
    m = re.search(r'"save_stems"\s*:\s*"([^"]*)"', raw)
    return bool(m and m.group(1) in ("stems", "both"))


# ------------------------------------------------------------------ tests

def test_window_follows_up_down_and_buttons(bus, many_track_set, session_view,
                                            restore_selection, device_files):
    """Up/Down scroll one track per press; button k selects window + k, and a
    track 5-8 leaves Schwung's slot alone."""
    sv = session_view
    n = many_track_set

    def walk():
        sv._to_top()
        time.sleep(0.3)
        assert shim_window(device_files) == 0, "window not 0 at the top"
        w = 0
        for i in range(5):                   # the 5th Down is past the end
            if sv.nav_press(CC_DOWN)[0]:
                w += 1
            time.sleep(0.3)
            assert shim_window(device_files) == w, f"after Down #{i + 1}"
        assert w == n - 4, f"Move scrolled to {w}, want {n - 4}"
        for i in range(2):
            if sv.nav_press(CC_UP)[0]:
                w -= 1
            time.sleep(0.3)
            assert shim_window(device_files) == w, f"after Up #{i + 1}"
        assert w == 2
        assert sv.window == w

    sv.navigate(walk)

    tap(bus, CC_TRACK[0], after=60)          # track 3 (Move -> Note view)
    time.sleep(0.5)
    assert bus.state().selected_slot == 2, "button 1 at window 2 should select slot 3"
    tap(bus, CC_TRACK[2], after=60)          # track 5: no slot
    time.sleep(0.5)
    assert bus.state().selected_slot == 2, "a track 5 press moved Schwung's slot"


def test_four_track_set_unchanged(bus, four_track_set, midi_out_capture,
                                  restore_selection, device_files):
    """On a 4-track set the window stays 0 and button k is slot k."""
    assert shim_window(device_files) == 0
    # Down, Up, Up, Down: a no-op pair in either view (in Note view they are
    # octave shifts, so the octave ends where it began).
    for n in (CC_DOWN, CC_UP, CC_UP, CC_DOWN):
        tap(bus, n, after=NAV_FRAMES)
    time.sleep(0.3)
    assert shim_window(device_files) == 0, "Up/Down moved the window on a 4-track set"
    for k in range(4):
        tap(bus, CC_TRACK[k], after=60)
        time.sleep(0.5)
        assert bus.state().selected_slot == k, f"button {k + 1} should select slot {k + 1}"


def test_rebuild_keeps_tracks_5_to_8(bus, many_track_set, session_view, playing,
                                     la_meter, device_files):
    """Move->Schwung rebuilds Move's mix from Link Audio: with tracks 1-4
    muted, tracks 5-8 must still reach the DAC. Control: all 8 muted."""
    routing = bus.get_param("master_fx:link_audio_routing", overtake=False).strip()
    if routing not in ("0", "1"):
        pytest.skip(f"cannot read master_fx:link_audio_routing ({routing!r})")
    if routing == "0":
        bus.set_param("master_fx:link_audio_routing", "1", overtake=False)
        time.sleep(2)
    sv = session_view
    bottom = many_track_set - 4
    muted_top = []
    toggled_bottom = []
    levels = {}
    lost = []
    try:
        levels = la_meter()
        require_signal(levels, range(5, 9), "tracks 5-8")

        sv.scroll_to(0)
        for k in range(4):
            sv.set_top_mute(k, True)
            muted_top.append(k)
        time.sleep(1)
        lv = la_meter()
        assert all(lv.get(t, 0) == 0 for t in range(1, 5)), \
            f"tracks 1-4 still on the meter after Mute: {lv} (Link Audio is post-mute)"
        require_signal(lv, range(5, 9), "tracks 5-8 with 1-4 muted")
        db = mailbox_dbfs(device_files)
        assert db > SIGNAL_DBFS, f"tracks 5-8 missing from the DAC: {db:.1f} dBFS"

        # Navigate while 5-8 are still audible: the transport restart after
        # navigation is confirmed by the meter.
        sv.scroll_to(bottom)
        for k in range(4):
            sv.toggle_mute(k)
            toggled_bottom.append(k)
        time.sleep(1)
        lv = la_meter()
        assert all(lv.get(t, 0) == 0 for t in range(5, 9)), \
            f"Mute+Track at window {bottom} left tracks 5-8 on the meter: {lv}"
        db = mailbox_dbfs(device_files)
        assert db < SILENT_DBFS, f"control: all 8 muted still plays {db:.1f} dBFS"
    finally:
        # Un-mute 5-8 first, where we already are, so every later navigation
        # has audio for the meter to confirm the transport by.
        if toggled_bottom:
            sv.scroll_to(bottom)
            for k in toggled_bottom:
                sv.toggle_mute(k)
            time.sleep(1)
            lv = la_meter()
            lost = [t for t in range(5, 9) if levels.get(t, 0) > 0 and lv.get(t, 0) == 0]
        if muted_top:
            sv.scroll_to(0)
            for k in muted_top:
                sv.set_top_mute(k, False)
        if routing == "0":
            bus.set_param("master_fx:link_audio_routing", "0", overtake=False)
            back = bus.get_param("master_fx:link_audio_routing", overtake=False).strip()
            assert back == "0", f"link_audio_routing not restored: reads {back!r}, was '0'"
    # Only reached when the test itself passed, so it cannot mask a failure.
    assert not lost, f"tracks {lost} did not come back after un-mute (meter: no signal)"


def test_track5_solo_silences_slots(bus, many_track_set, session_view, playing,
                                    la_meter, device_files):
    """Move's solo is global: soloing track 5 silences tracks 1-4, so the slot
    stems must go silent while the master keeps track 5. Un-soloing brings
    the slots back."""
    if not stems_enabled(device_files):
        pytest.skip("Global Settings -> Audio -> Save is Master: no stems to check")
    levels = la_meter()
    require_signal(levels, [5], "track 5")

    before = skipback_dbfs(bus, device_files)
    live_slots = [s for s in ("Slot1", "Slot2", "Slot3", "Slot4")
                  if before.get(s, -math.inf) > SIGNAL_DBFS]
    if not live_slots:
        pytest.skip(f"no slot stem carries audio before the solo ({before}): nothing to silence")

    sv = session_view
    sv.scroll_to(2)                          # button 3 = track 5
    soloed = False
    try:
        sv.set_outside_solo(2, True)
        soloed = True
        time.sleep(5)                        # past the 4 s that is measured
        during = skipback_dbfs(bus, device_files)
        assert during.get("master", -math.inf) > SIGNAL_DBFS, f"master silent with track 5 soloed: {during}"
        for s in live_slots:
            assert during.get(s, -math.inf) < SILENT_DBFS, \
                f"{s} still plays with track 5 soloed: {during}"

        sv.set_outside_solo(2, False)
        soloed = False
        time.sleep(5)
        after = skipback_dbfs(bus, device_files)
        for s in live_slots:
            assert after.get(s, -math.inf) > SIGNAL_DBFS, f"{s} did not come back after un-solo: {after}"
    finally:
        if soloed:
            sv.scroll_to(2)
            sv.set_outside_solo(2, False)
