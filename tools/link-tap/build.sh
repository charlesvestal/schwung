#!/usr/bin/env bash
# Build link_tap_probe for Move (static aarch64). Uses a local cross compiler
# if there is one, else the project's own Docker image.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build/link-tap
CMD='-O2 -static -Wall -Wextra -o build/link-tap/link_tap_probe tools/link-tap/link_tap_probe.c -lm'
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    aarch64-linux-gnu-gcc $CMD
else
    docker image inspect "schwung-builder" >/dev/null 2>&1 || docker build -t "schwung-builder" .
    docker run --rm --entrypoint "" -v "$PWD:/build" -w /build "schwung-builder" aarch64-linux-gnu-gcc $CMD
fi
ls -l build/link-tap/link_tap_probe
