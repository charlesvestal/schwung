#!/usr/bin/env bash
# What the LCXL3 owns on the wire is decided twice: by the shim (lcxl3_claim.h)
# and by shadow_ui (lcxl3_protocol.mjs claims). Disagreeing is silent: a knob
# that also plays Move, or one that never arrives. So both are run over every
# status and data byte and compared. Also pinned: the cables, and that the shim
# and the UI select the LCXL3's map rather than the E16's.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/t.c" <<'C'
#include <stdio.h>
#include "lcxl3_claim.h"
int main(void) {
    for (int s = 0x80; s < 0x100; s++) for (int d = 0; d < 128; d++)
        if (lcxl3_claims_msg(1, s, d)) printf("%d %d\n", s, d);
    for (int s = 0x80; s < 0x100; s++) for (int d = 0; d < 128; d++)
        if (lcxl3_claims_msg(0, s, d)) { puts("claims while off"); return 1; }
    for (int c = 0; c < 16; c++) {
        if (surface_cable_ok(SURFACE_CLAIM_NONE, c)) return 2;
        if (surface_cable_ok(SURFACE_CLAIM_E16, c) != (c == 2)) return 3;
        if (surface_cable_ok(SURFACE_CLAIM_LCXL3, c) != (c == 2 || c == 3)) return 4;
    }
    return 0;
}
C
cc -I src/host "$tmp/t.c" -o "$tmp/t"
"$tmp/t" > "$tmp/c.txt"
node --input-type=module -e '
import { claims } from "./src/shared/lcxl3_protocol.mjs";
for (let s = 0x80; s < 0x100; s++) for (let d = 0; d < 128; d++) if (claims(s, d)) console.log(s + " " + d);
' > "$tmp/js.txt"
[ -s "$tmp/c.txt" ] || { echo "FAIL: the header claims nothing"; exit 1; }
diff "$tmp/c.txt" "$tmp/js.txt" || { echo "FAIL: the shim and the UI claim different messages"; exit 1; }
grep -q 'lcxl3_claims_msg(1, st, e_d1)' src/schwung_shim.c || { echo "FAIL: the shim never consults lcxl3_claims_msg"; exit 1; }
grep -q 'surface_cable_ok(shadow_control->external_surface, cable)' src/schwung_shim.c || { echo "FAIL: the shim does not gate on the surface cables"; exit 1; }
grep -q 'host_external_surface(externalSurfaceMode === 3 ? 2' src/shadow/shadow_ui.js || { echo "FAIL: the UI never selects the LCXL3 claim"; exit 1; }
# shadow_ui sends every cable but 2 to the INTERNAL handler.
[ "$(grep -c 'shadow_ui_midi_publish(e_head, st, e_d1, e_d2)' src/schwung_shim.c)" = 2 ] && grep -q 'e_head = (uint8_t)(0x20 | cin)' src/schwung_shim.c \
  || { echo "FAIL: a surface on cable 3 would be dispatched as Move's own controls"; exit 1; }
echo "PASS: shim and UI claim the same $(wc -l < "$tmp/c.txt" | tr -d ' ') messages"
