#!/usr/bin/env bash
# Check the probe against a stand-in Move built on Ableton's real Link queue,
# with the tracks committed on time, one block early, and one block late.
# Linux only (process_vm_readv). Needs: git submodule update --init --recursive libs/link
set -euo pipefail
cd "$(dirname "$0")/../.."
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
L=libs/link
gcc -O2 -Wall -Wextra -Werror -o "$W/probe" tools/link-tap/link_tap_probe.c -lm
echo 'static unsigned char b[4096] __attribute__((aligned(4096))); unsigned char *global_mmap_addr = b;' > "$W/s.c"
gcc -shared -fPIC -o "$W/schwung-shim.so" "$W/s.c"
g++ -std=c++17 -O2 -Wno-multichar -DLINK_PLATFORM_LINUX=1 -I$L/include -I$L/modules/asio-standalone/asio/include \
    -o "$W/MoveOriginal" tools/link-tap/fake_move.cpp "$W/schwung-shim.so" -Wl,-rpath,"$W" -lpthread
check() { # lag, expected verdict
    "$W/MoveOriginal" "$1" 9 > "$W/pid$1" & local m=$!
    sleep 1.5
    "$W/probe" --pid "$m" --seconds 4 --out "$W/out$1" > "$W/res$1" 2>&1 || true
    wait "$m" || true
    if grep -q "5 of 5 queues" "$W/res$1" && grep -q "VERDICT: $2" "$W/res$1"; then echo "PASS lag $1: $2"
    else echo "FAIL lag $1: wanted $2"; cat "$W/res$1"; return 1; fi
}
check 0 "SAME BLOCK" & a=$!
check 1 "EARLY" & b=$!
check -1 "LATE" & c=$!
r=0; wait $a || r=1; wait $b || r=1; wait $c || r=1; exit $r
