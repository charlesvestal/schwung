#!/usr/bin/env bash
# DISPLAY-SERVER LISTENS ON THE DEVICE ONLY. With Display Mirror on it streams
# Move's own screen, and Move draws its sign-in code there. Bound to 0.0.0.0
# it let anyone on the network ask the manager for a code (POST
# /login/challenge needs no sign-in) and read it straight off :7681/stream.
# schwung-manager proxies every stream a browser needs, behind the sign-in
# gate, from 127.0.0.1:7681.
#
#   1. Source: the listen address is INADDR_LOOPBACK, and INADDR_ANY is gone.
#   2. Behaviour: a host build answers on 127.0.0.1 and refuses this
#      machine's own network address (skipped when the machine has none).
set -euo pipefail
cd "$(dirname "$0")/../.."
SRC=src/host/display_server.c

grep -q 'sin_addr.s_addr = htonl(INADDR_LOOPBACK);' "$SRC" \
    || { echo "FAIL: $SRC does not bind to INADDR_LOOPBACK" >&2; exit 1; }
if grep -n 'INADDR_ANY' "$SRC" >&2; then
    echo "FAIL: $SRC still names INADDR_ANY" >&2; exit 1
fi

command -v python3 >/dev/null || { echo "PASS (source only): no python3"; exit 0; }
CC=${CC:-cc}
T=$(mktemp -d "${TMPDIR:-/tmp}/ds_loopback.XXXXXX")
trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$T"' EXIT
"$CC" -O1 -Isrc/host \
    -DSHM_PATH="\"$T/live\"" -DNORNS_SHM_PATH="\"$T/norns\"" \
    -DSURFACE_LIVE_SHM_PATH="\"$T/surface\"" -DE16_MIRROR_SHM_PATH="\"$T/e16\"" \
    -DAUDIO_LIVE_SHM_PATH="\"$T/audio\"" \
    -o "$T/ds" "$SRC" src/host/unified_log.c -lpthread

T="$T" python3 - <<'EOF'
import os, socket, subprocess, sys, time
T = os.environ["T"]; PORT = 19000 + os.getpid() % 2000
srv = subprocess.Popen([T + "/ds", str(PORT)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(50):
        try: socket.create_connection(("127.0.0.1", PORT), timeout=1).close(); break
        except OSError: time.sleep(0.1)
    else:
        print("FAIL: display-server never answered on 127.0.0.1"); sys.exit(1)

    # This machine's own address on its default route. A UDP connect sends
    # nothing; it only picks the source address.
    ip = None
    try:
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        u.connect(("192.0.2.1", 9)); ip = u.getsockname()[0]; u.close()
    except OSError:
        pass
    if not ip or ip.startswith("127."):
        print("PASS (loopback answers; no network address to try the other side)")
        sys.exit(0)
    try:
        socket.create_connection((ip, PORT), timeout=1).close()
    except OSError:
        print(f"PASS: answers on 127.0.0.1, refuses {ip}")
        sys.exit(0)
    print(f"FAIL: display-server answered on the network address {ip}")
    sys.exit(1)
finally:
    srv.kill()
EOF
