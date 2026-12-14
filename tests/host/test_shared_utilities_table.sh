#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."

# docs/MODULES.md lists the shared helpers a module can import. Two files stayed
# in that table for six months after they were deleted, and an import of a
# missing .mjs stops the whole module from loading.

doc="docs/MODULES.md"
files="$(awk '/^## /{on=0} /^## Shared Utilities$/{on=1} on' "$doc" \
  | sed -n 's/^| `\([a-z0-9_/]*\.mjs\)` |.*/\1/p')"

count="$(printf '%s\n' "$files" | sed '/^$/d' | wc -l | tr -d ' ')"
if [ "$count" -lt 10 ]; then
  echo "FAIL: read only $count files from the Shared Utilities table in $doc" >&2
  exit 1
fi

fail=0
for f in $files; do
  if [ ! -f "src/shared/$f" ]; then
    echo "FAIL: $doc lists $f, but src/shared/$f does not exist" >&2
    fail=1
  fi
done
[ "$fail" = 0 ] || exit 1

echo "PASS: all $count files in the Shared Utilities table exist"
