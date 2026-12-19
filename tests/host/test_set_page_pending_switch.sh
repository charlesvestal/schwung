#!/usr/bin/env bash
# A Set Page switch must move folders only after Move has exited (#764).
# Runs test_set_page_pending_switch.c (Linux: getxattr/setxattr) and pins the
# two source facts it cannot see: the switch THREAD moves no folders, and the
# shim's constructor carries out the recorded switch.
set -euo pipefail
cd "$(dirname "$0")/../.."
src=src/host/shadow_set_pages.c

thread=$(awk '/^static void \*set_page_change_thread\(void \*arg\)/,/^}/' "$src")
[ -n "$thread" ] || { echo "FAIL: set_page_change_thread not found"; exit 1; }
if echo "$thread" | grep -qE 'set_page_move_dirs|set_page_restore_xattrs|set_page_update_song_index|set_pages_run_swap'; then
  echo "FAIL: the switch thread moves folders while Move is still running"
  exit 1
fi
echo "$thread" | grep -q 'set_page_write_pending' ||
  { echo "FAIL: the switch thread does not record the pending switch"; exit 1; }

init=$(awk '/^static void shim_spi_init\(void\)/,/^}/' src/schwung_shim.c)
echo "$init" | grep -q 'set_pages_apply_pending_switch()' ||
  { echo "FAIL: the shim constructor does not apply a pending page switch"; exit 1; }

grep -q 'SET_PAGES_PENDING_NAME "pending_switch.txt"' src/host/shadow_set_pages.h ||
  { echo "FAIL: pending file name changed"; exit 1; }
grep -q '"pending_switch.txt"' schwung-manager/set_pages.go ||
  { echo "FAIL: the manager does not check the pending switch file"; exit 1; }

if [ "$(uname -s)" != Linux ]; then
  echo "test_set_page_pending_switch: source pins pass; swap test skipped (Linux only)"
  exit 0
fi
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
  -Isrc/host -Isrc -o "$out/t" tests/host/test_set_page_pending_switch.c "$src" -lpthread
"$out/t"
