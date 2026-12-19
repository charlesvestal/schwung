#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# Issue #711: a metadata miss on a key past MAX_CHAIN_PARAMS (or one never
# declared) re-parsed the module's whole chain_params on the SPI callback every
# MOD_PARAM_CACHE_REFRESH_MS -- ~23 ms each on the Move for 309 keys. Runs the
# real chain_mod.c / chain_params.c against a fake 309-key synth and FX
# (tests/host/test_chain_params_overflow_miss.c).

bin="build/tests/test_chain_params_overflow_miss"
mkdir -p "$(dirname "$bin")"

# chain_internal.h includes <malloc.h>, which is glibc-only; one shim header
# lets this compile on macOS too and changes nothing about the code under test.
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
printf '#include <stdlib.h>\n' > "$work/malloc.h"

cc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
  -Wno-sign-compare \
  -I"$work" -Isrc -Isrc/host -Isrc/modules/chain/dsp \
  tests/host/test_chain_params_overflow_miss.c \
  src/modules/chain/dsp/chain_mod.c \
  src/modules/chain/dsp/chain_params.c \
  src/modules/chain/dsp/chain_json.c \
  -lm -o "$bin"

"$bin"

# The hash must never outlive the table it describes. Every site that replaces
# a position's table resets the whole chain_param_refresh_t; a field-wise write
# anywhere but the refresh itself is how the two would drift apart.
if grep -rn 'json_hash *=' src/modules/chain/dsp --include='*.c' | grep -v 'chain_mod.c' | grep -q .; then
    echo "FAIL: json_hash written outside chain_mod.c's refresh -- reset the whole chain_param_refresh_t"
    exit 1
fi
if grep -rn 'mod_param_refresh_ms_' src/modules/chain/dsp | grep -q .; then
    echo "FAIL: a bare refresh timestamp is back -- use chain_param_refresh_t so the hash resets with it"
    exit 1
fi
grep -q 'PERM_FIELD(inst->mod_param_refresh_fx)' src/modules/chain/dsp/chain_reorder.c \
    || { echo "FAIL: fx refresh state is not permuted with fx_params"; exit 1; }
grep -q 'PERM_FIELD(inst->mod_param_refresh_midi_fx)' src/modules/chain/dsp/chain_reorder.c \
    || { echo "FAIL: midi_fx refresh state is not permuted with midi_fx_params"; exit 1; }
echo "PASS: refresh state resets and permutes as one unit"
