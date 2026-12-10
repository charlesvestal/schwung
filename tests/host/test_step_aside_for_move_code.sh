#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# The web manager's login asks Move to draw a 6-digit code on its OLED. While
# Schwung owns the screen the code is hidden, so the manager sets
# open_tool_cmd = 2 first and the shadow UI steps aside
# (stepAsideForMoveCode). This fails if:
#   - the open_tool_cmd poll stops sending 2 to stepAsideForMoveCode();
#   - stepAsideForMoveCode stops calling shadow_request_exit() or stops
#     parking a running Tool / overtake module the non-destructive way
#     (a suspend_keeps_js Tool must go through suspendOvertakeMode, as the
#     Tools-menu flag path does, or it stops running);
#   - the shim raises the shadow UI for 2 (it must only do that for 1).
#
# Part 1 runs the real function under node with stubs. Parts 2 and 3 are
# source pins: the poll sits in the middle of the 1000-line tick and the shim
# line is C.

file="src/shadow/shadow_ui.js"

if ! command -v node >/dev/null 2>&1; then
  echo "FAIL: node is required" >&2
  exit 1
fi

# ---- 1. behaviour: lift the function and drive it ----
fn=$(awk '/^function stepAsideForMoveCode\(/,/^}/' "$file")
if [ -z "$fn" ]; then
  echo "FAIL: stepAsideForMoveCode not found in $file" >&2
  exit 1
fi

printf '%s' "$fn" | node -e '
const fs = require("fs");
const src = fs.readFileSync("/dev/stdin", "utf8");
const fail = (m) => { console.log("FAIL: " + m); process.exit(1); };

/* Every free identifier is passed in, so a missing one throws instead of
 * silently reading undefined. */
function run(s) {
    const log = [];
    const deps = {
        shadow_get_display_mode: () => s.displayMode,
        shadow_request_exit: () => log.push("exit"),
        announce: (t) => log.push("announce:" + t),
        hideToolOvertake: () => log.push("hideTool"),
        suspendOvertakeMode: () => log.push("suspend"),
        overtakeModuleLoaded: !!s.overtakeLoaded,
        overtakeModuleCallbacks: s.overtakeLoaded ? {} : null,
        overtakeExitPending: false,
        toolOvertakeActive: !!s.tool,
        overtakeSuspendKeepsJs: !!s.keepsJs,
    };
    const names = Object.keys(deps);
    const body = "let globalSettingsReturnView = 5; let needsRedraw = false;\n" +
                 src + "\nreturn stepAsideForMoveCode();";
    const result = new Function(...names, body)(...names.map(n => deps[n]));
    return { result, log };
}

const SPEECH = "announce:Showing Move" + String.fromCharCode(39) + "s screen for a sign-in code";

/* Nothing of Schwung on screen: nothing at all. */
let r = run({ displayMode: 0 });
if (r.log.length !== 0) fail("hidden UI still acted: " + r.log.join(","));

/* Shadow UI on screen: speak, then exit. Speaking after the exit is silent. */
r = run({ displayMode: 1 });
if (r.log.join(",") !== SPEECH + ",exit")
    fail("plain dismiss did " + r.log.join(",") + ", want announce then exit");

/* A Tool on screen: parked with hideToolOvertake, then exit. */
r = run({ displayMode: 1, overtakeLoaded: true, tool: true });
if (r.log.join(",") !== SPEECH + ",hideTool,exit")
    fail("Tool case did " + r.log.join(",") + ", want announce, hideTool, exit");

/* A suspend_keeps_js Tool (TB-3PO): parked in suspendedOvertakes by
 * suspendOvertakeMode, which exits by itself. hideToolOvertake would drop its
 * callbacks and stop it. Same order as the Tools-menu flag path. */
r = run({ displayMode: 1, overtakeLoaded: true, tool: true, keepsJs: true });
if (r.log.join(",") !== SPEECH + ",suspend")
    fail("keeps-JS Tool case did " + r.log.join(",") + ", want announce, suspend");
if (r.result !== "suspended_overtake")
    fail("keeps-JS Tool case returned " + r.result);

/* A keeps-JS overtake module that is not a Tool: the same. */
r = run({ displayMode: 1, overtakeLoaded: true, tool: false, keepsJs: true });
if (r.log.join(",") !== SPEECH + ",suspend")
    fail("keeps-JS overtake case did " + r.log.join(",") + ", want announce, suspend");

/* An overtake module: suspended, and suspendOvertakeMode exits by itself. */
r = run({ displayMode: 1, overtakeLoaded: true, tool: false });
if (r.log.join(",") !== SPEECH + ",suspend")
    fail("overtake case did " + r.log.join(",") + ", want announce, suspend");
'

# ---- 2. the poll hands 2 to stepAsideForMoveCode ----
poll=$(awk '/const toolCmd = shadow_get_open_tool_cmd\(\);/,/if \(toolCmd === 1\)/' "$file")
if [ -z "$poll" ]; then
  echo "FAIL: open_tool_cmd poll not found in $file" >&2
  exit 1
fi
if ! printf '%s' "$poll" | grep -q 'if (toolCmd === 2)'; then
  echo "FAIL: the open_tool_cmd poll no longer handles 2" >&2
  exit 1
fi
if ! printf '%s' "$poll" | grep -q 'stepAsideForMoveCode()'; then
  echo "FAIL: open_tool_cmd 2 no longer calls stepAsideForMoveCode()" >&2
  exit 1
fi

# ---- 3. the shim raises the shadow UI only for 1 ----
if ! grep -q 'shadow_control->open_tool_cmd == 1 && !shadow_display_mode' src/schwung_shim.c; then
  echo "FAIL: the shim must raise the shadow UI only for open_tool_cmd 1; for 2 it would cover Move's code" >&2
  exit 1
fi

echo "PASS: test_step_aside_for_move_code"
