#!/usr/bin/env bash
# The "Rebooting Move..." overlay must be requested ON the device: from the
# computer the POST has no CSRF token and no sign-in, so it is refused.
set -euo pipefail
cd "$(dirname "$0")/../.."
f=scripts/install.sh

if grep -nE 'curl[^#]*:7700/api/show-rebooting' "$f"; then
  echo "FAIL: install.sh still POSTs show-rebooting from the computer"
  exit 1
fi
if ! grep -qE 'ssh_ableton[^#]*127\.0\.0\.1:7700/api/show-rebooting' "$f"; then
  echo "FAIL: install.sh does not request show-rebooting on the device"
  exit 1
fi
echo "PASS"
