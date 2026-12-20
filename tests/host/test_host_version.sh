#!/usr/bin/env bash
# min_host_version in module.json (#643): the C comparator and loader check,
# the JS comparator over the same table, and the wiring at every native load
# path and every shadow UI list / load entry.
set -euo pipefail
cd "$(dirname "$0")/../.."

bin="build/tests/test_host_version"
mkdir -p "$(dirname "$bin")"
cc -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Isrc/host \
  tests/host/test_host_version.c -o "$bin"
"$bin" tests/host/host_version_cases.txt

node --test tests/host/test_host_version.mjs

fail=0
need() {  # need <file> <count> <pattern> <what>
  local n
  n=$(grep -c -- "$3" "$1" || true)
  if [ "$n" -lt "$2" ]; then
    echo "FAIL: $1: $4 (found $n of '$3', want >= $2)" >&2
    fail=1
  fi
}

# Every native load path asks before it dlopens.
need src/modules/chain/dsp/chain_synth_load.c 1 'schwung_module_needs_newer_host(' 'synth loader does not check'
need src/modules/chain/dsp/chain_fx_load.c    2 'refuse_newer_host(inst' 'audio FX and MIDI FX loaders do not both check'
need src/modules/chain/dsp/chain_host.c       1 'schwung_module_needs_newer_host(' 'legacy audio FX loader does not check'
need src/modules/chain/dsp/chain_bus.c        1 'schwung_module_needs_newer_host(' 'bus insert loader does not check'
need src/host/shadow_chain_mgmt.c             1 'schwung_dsp_needs_newer_host(' 'Master/send FX loader does not check'
need src/schwung_shim.c                       1 'schwung_dsp_needs_newer_host(' 'overtake DSP loader does not check'
need src/host/module_manager.c                1 'schwung_module_needs_newer_host(' 'module manager does not check'

# The check comes BEFORE the dlopen in each loader: a module built against a
# newer host can fail inside dlopen or create_instance.
before_dlopen() {  # before_dlopen <file> <check pattern> <dlopen pattern>
  local c d
  c=$(grep -n -- "$2" "$1" | head -1 | cut -d: -f1)
  d=$(awk -v start="$c" -v pat="$3" 'NR > start && index($0, pat) { print NR; exit }' "$1")
  if [ -z "$c" ] || [ -z "$d" ]; then
    echo "FAIL: $1: could not find check ($2) followed by dlopen ($3)" >&2; fail=1
  fi
}
before_dlopen src/modules/chain/dsp/chain_synth_load.c 'schwung_module_needs_newer_host(' 'dlopen(dsp_path'
before_dlopen src/modules/chain/dsp/chain_bus.c        'schwung_module_needs_newer_host(' 'dlopen(path'
before_dlopen src/host/shadow_chain_mgmt.c             'schwung_dsp_needs_newer_host(' 'dlopen(dsp_path'
before_dlopen src/schwung_shim.c                       'schwung_dsp_needs_newer_host(' 'dlopen(path'

# Shadow UI: every list marks the module, and the load entries refuse it.
# synth/FX/MIDI FX rows, their packs, the Master FX list, the overtake list
need src/shadow/shadow_ui.js       4 'needsHostLabel(' 'a shadow UI list does not mark modules'
need src/shadow/shadow_ui_tools.mjs 1 'needsHostLabel(' 'the tools list does not mark modules'
# the definition, two pickers, loadOvertakeModule, launchToolConfirmed
need src/shadow/shadow_ui.js       5 'refuseIfNeedsHost(' 'a load entry does not refuse'

# One JS comparator.
if grep -n 'export function compareVersions' src/shared/*.mjs | grep -v host_compat.mjs; then
  echo "FAIL: a second compareVersions in src/shared" >&2; fail=1
fi

exit $fail
