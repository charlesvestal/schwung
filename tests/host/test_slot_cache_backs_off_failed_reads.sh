#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# A key the module does not implement must not be asked on every frame (#187).
#
# A plugin returns -1 for a key it does not know. The shim flags an error and
# the JS binding returns null for it, the same as a timeout. drawChainEdit asks
# `<prefix>:name`, `<prefix>:preset_name` and `<prefix>:preset` for the focused
# box, so a module that implements none of them (prepiano) cost three ~2.8 ms
# round trips per frame, ~90 a second, while its box was focused.
#
# getSlotParamCached must still never STORE a failed read (see
# test_slot_cache_never_stores_failures.sh); it only waits before asking
# again. This drives the real function against a fake clock.

if ! command -v node >/dev/null 2>&1; then
  echo "FAIL: node is required" >&2
  exit 1
fi

node -e '
const src = require("fs").readFileSync("src/shadow/shadow_ui.js", "utf8");
let failures = 0;
const fail = (m) => { console.log("FAIL: " + m); failures++; };

const grab = (re, what) => {
  const m = src.match(re);
  if (!m) { console.log("FAIL: " + what + " is gone"); process.exit(1); }
  return Number(m[1]);
};
const TTL = grab(/const SLOT_PARAM_CACHE_TTL_MS = (\d+);/, "SLOT_PARAM_CACHE_TTL_MS");

const at = src.indexOf("function getSlotParamCached(");
if (at < 0) { console.log("FAIL: getSlotParamCached is gone"); process.exit(1); }
const body = src.slice(at, src.indexOf("\n}\n", at) + 2);
const minMatch = src.match(/const SLOT_PARAM_RETRY_MIN_MS = (\d+);/);
const RETRY_MIN = minMatch ? Number(minMatch[1]) : 0;

/* A fresh world: the cache, the retry map, a clock and a counted reader. */
function world(answerFor) {
  const w = { t: 1000000, reads: 0, cache: {}, retry: {} };
  const clock = { now: () => w.t };
  const reader = (slot, key) => { w.reads++; return answerFor(w, slot, key); };
  w.get = new Function(
    "slotParamCache", "slotParamRetry", "SLOT_PARAM_CACHE_TTL_MS",
    "SLOT_PARAM_RETRY_MIN_MS", "getSlotParam", "Date",
    body + "\nreturn getSlotParamCached;"
  )(w.cache, w.retry, TTL, RETRY_MIN, reader, clock);
  return w;
}

const FRAME_MS = 33;   /* REDRAW_INTERVAL 2 at the 60 Hz tick */
const KEYS = ["synth:name", "synth:preset_name", "synth:preset"];

/* 1. Three unimplemented keys, three seconds of chain-editor frames. */
{
  const w = world(() => null);
  const frames = Math.round(3000 / FRAME_MS);
  for (let i = 0; i < frames; i++) {
    for (const k of KEYS) w.get(0, k, "prepiano");
    w.t += FRAME_MS;
  }
  const unbacked = frames * KEYS.length;
  /* Doubling to the TTL: at most ~5 reads in the first second and ~2 a second
     after, per key. 10 per key over three seconds is generous. */
  if (w.reads > 10 * KEYS.length)
    fail(w.reads + " reads in 3 s for three keys the module does not implement " +
         "(one per key per frame would be " + unbacked + ")");
  for (const k of KEYS)
    if (k in w.cache) fail("a failed read of " + k + " was stored as a value");
}

/* 2. A stall with a known-good value: the value is shown, not a blank. */
{
  let ok = true;
  const w = world(() => (ok ? "Grand" : null));
  if (w.get(0, "synth:preset_name", "prepiano") !== "Grand") fail("a good read was not returned");
  ok = false;
  w.t += TTL + 1;   /* entry expired, so the next call reads and fails */
  if (w.get(0, "synth:preset_name", "prepiano") !== "Grand")
    fail("a failed read did not fall back to the known-good value");
  const before = w.reads;
  w.t += 1;         /* inside the back-off */
  if (w.get(0, "synth:preset_name", "prepiano") !== "Grand")
    fail("during the back-off the known-good value was not returned");
  if (w.reads !== before) fail("a read was made inside the back-off window");
}

/* 3. A module that starts answering is picked up within one TTL. */
{
  let ok = false;
  const w = world(() => (ok ? "granny" : null));
  for (let i = 0; i < 60; i++) { w.get(1, "synth:name", "granny"); w.t += FRAME_MS; }
  ok = true;
  let seenAt = -1;
  for (let ms = 0; ms <= TTL + FRAME_MS; ms += FRAME_MS) {
    if (w.get(1, "synth:name", "granny") === "granny") { seenAt = ms; break; }
    w.t += FRAME_MS;
  }
  if (seenAt < 0) fail("a module that started answering was not read again within " + TTL + " ms");
  if (!w.cache["1:synth:name"]) fail("the recovered answer was not cached");
  if ("1:synth:name" in w.retry) fail("the back-off was not cleared by a good read");
}

/* 4. A swap is read at once: back-off for one module does not hold another. */
{
  const w = world((w2, s, k) => (w2.swapped ? "B-name" : null));
  w.get(2, "synth:name", "modA");
  w.get(2, "synth:name", "modA");   /* the second call is inside the back-off */
  w.swapped = true;
  const before = w.reads;
  if (w.get(2, "synth:name", "modB") !== "B-name")
    fail("a swapped-in module was held by the previous module back-off");
  if (w.reads !== before + 1) fail("the swapped-in module was not read");
}

/* 5. "" is a real answer and is cached, as before. */
{
  const w = world(() => "");
  w.get(3, "fx1:name", "x");
  w.get(3, "fx1:name", "x");
  if (w.reads !== 1) fail("an empty answer was not cached (" + w.reads + " reads)");
}

if (failures) process.exit(1);
console.log("  ok  unimplemented keys are asked a few times a second, not every frame");
console.log("  ok  a failed read is still never stored as a value");
console.log("  ok  a stall shows the known-good value; recovery lands within one TTL");
console.log("  ok  a module swap is read at once");
console.log("PASS: the slot cache backs off failed reads");
'
