#!/usr/bin/env bash

# Detect quiet mode early (for screen reader users)
quiet_mode=false
for arg in "$@"; do
  case "$arg" in
    --enable-screen-reader) enable_screen_reader_arg=true ;;
    --disable-shadow-ui) disable_shadow_ui_arg=true ;;
  esac
done
if [ "${enable_screen_reader_arg:-false}" = true ] && \
   [ "${disable_shadow_ui_arg:-false}" = true ]; then
  quiet_mode=true
fi

# Skip ASCII art in quiet mode (screen reader friendly)
if [ "$quiet_mode" = false ]; then
  cat << 'EOM'
 ____       _
/ ___|  ___| |____      ___   _ _ __   __ _
\___ \ / __| '_ \ \ /\ / / | | | '_ \ / _` |
 ___) | (__| | | \ V  V /| |_| | | | | (_| |
|____/ \___|_| |_|\_/\_/  \__,_|_| |_|\__, |
                                      |___/
EOM
else
  echo "Schwung installer (screen reader mode)"
fi

# uncomment to debug
# set -x

set -euo pipefail

fail() {
  echo
  echo "Error: $*"
  exit 1
}

# Echo only if not in quiet mode (for screen reader friendly output)
qecho() {
  if [ "$quiet_mode" = false ]; then
    echo "$@"
  fi
}

# Echo always (for important messages even in quiet mode)
iecho() {
  echo "$@"
}

# ═══════════════════════════════════════════════════════════════════════════════
# Retry wrapper for scp (network operations can be flaky)
# ═══════════════════════════════════════════════════════════════════════════════

scp_with_retry() {
  local src="$1"
  local dest="$2"
  # A bare IPv6 --host needs brackets for scp ("user@[addr]:path") and must
  # NOT have them for ssh, which rejects "[addr]" as a hostname. So --host
  # stays bare and the bracket is added here, the one place every copy goes.
  case "$hostname" in
    *:*) case "$dest" in "$username@$hostname:"*) dest="$username@[$hostname]:${dest#"$username@$hostname:"}" ;; esac ;;
  esac
  local max_retries=3
  local retry=0
  while [ $retry -lt $max_retries ]; do
    if $scp_ableton "$src" "$dest" 2>/dev/null; then
      return 0
    fi
    retry=$((retry + 1))
    if [ $retry -lt $max_retries ]; then
      qecho "    Retry $retry/$max_retries..."
      sleep 2
    fi
  done
  qecho "    Failed to copy after $max_retries attempts"
  return 1
}

# ═══════════════════════════════════════════════════════════════════════════════
# Retry wrapper for SSH commands (Windows mDNS can be flaky)
# ═══════════════════════════════════════════════════════════════════════════════

# Retry only on SSH transport failures (exit 255). A non-zero exit from the
# remote command (e.g. `test -d` returning 1 because a dir doesn't exist)
# is propagated immediately — it's a real result, not a connection problem.
ssh_root_with_retry() {
  local cmd="$1"
  local max_retries=3
  local retry=0
  local rc
  while [ $retry -lt $max_retries ]; do
    $ssh_root "$cmd" 2>/dev/null
    rc=$?
    if [ $rc -ne 255 ]; then
      return $rc
    fi
    retry=$((retry + 1))
    if [ $retry -lt $max_retries ]; then
      qecho "  Connection retry $retry/$max_retries..."
      sleep 2
    fi
  done
  qecho "  SSH command failed after $max_retries attempts"
  return 255
}

ssh_ableton_with_retry() {
  local cmd="$1"
  local max_retries=3
  local retry=0
  local rc
  while [ $retry -lt $max_retries ]; do
    $ssh_ableton "$cmd" 2>/dev/null
    rc=$?
    if [ $rc -ne 255 ]; then
      return $rc
    fi
    retry=$((retry + 1))
    if [ $retry -lt $max_retries ]; then
      qecho "  Connection retry $retry/$max_retries..."
      sleep 2
    fi
  done
  qecho "  SSH command failed after $max_retries attempts"
  return 255
}

# ═══════════════════════════════════════════════════════════════════════════════
# SSH Setup Wizard
# ═══════════════════════════════════════════════════════════════════════════════

ssh_test_ableton() {
  if [ "${password_mode:-false}" = true ]; then
    sshpass -f "$ableton_pw_file" ssh $ssh_port_opt -o ConnectTimeout=5 -o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -n "$username@$hostname" true 2>&1
  else
    ssh $ssh_identity_opt -o ConnectTimeout=5 -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -n "${username:-ableton}@${hostname:-move.local}" true 2>&1
  fi
}

ssh_test_root() {
  if [ "${password_mode:-false}" = true ]; then
    sshpass -f "$root_pw_file" ssh $ssh_port_opt -o ConnectTimeout=5 -o PreferredAuthentications=password -o PubkeyAuthentication=no -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -n "$root_user@$hostname" true 2>&1
  else
    ssh ${ssh_port_opt:-} $ssh_identity_opt -o ConnectTimeout=5 -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -n "${root_user:-root}@${hostname:-move.local}" true 2>&1
  fi
}

ssh_get_configured_key() {
  # Return the IdentityFile configured for the target host. Checks the block for
  # the actual target first (e.g. a bare IP passed via --host), then falls back
  # to the move.local block. Matching the target is what makes custom-host and
  # IP-based installs work; the old code only ever looked at "Host move.local".
  [ -f "$HOME/.ssh/config" ] || return 0
  _target="${1:-${hostname:-move.local}}"
  for _h in "$_target" "move.local"; do
    _key=$(awk -v want="$_h" '
      BEGIN{found=0}
      /^[ \t]*[Hh]ost[ \t]/{
        found=0
        line=$0; sub(/^[ \t]*[Hh]ost[ \t]+/,"",line)
        n=split(line, pats, /[ \t]+/)
        for(i=1;i<=n;i++) if(pats[i]==want){found=1}
        next
      }
      found && /^[ \t]*[Ii]dentity[Ff]ile[ \t]/{
        sub(/^[ \t]*[Ii]dentity[Ff]ile[ \t]+/,""); gsub(/[ \t]*$/,"")
        print; exit
      }' "$HOME/.ssh/config" | sed "s|~|$HOME|g")
    if [ -n "$_key" ]; then
      echo "$_key"
      return 0
    fi
  done
}

# Resolve an explicit identity file (-i) so SSH does not rely solely on
# ~/.ssh/config inference, which silently fails for bare-IP hosts that have no
# matching "Host <ip>" block. Returns an "-i <path>" fragment, or empty.
resolve_ssh_identity() {
  _k=$(ssh_get_configured_key)
  if [ -z "$_k" ]; then
    for _cand in "$HOME/.ssh/move_key" "$HOME/.ssh/id_ed25519" "$HOME/.ssh/id_rsa" "$HOME/.ssh/id_ecdsa"; do
      if [ -f "$_cand" ]; then _k="$_cand"; break; fi
    done
  fi
  # Only emit -i when the path has NO whitespace. These command strings are
  # expanded unquoted (e.g. `$ssh_ableton "$cmd"`), so a space in the key path
  # (Git Bash $HOME can be "/c/Users/First Last") would split the argument and
  # corrupt the ssh command. In that case we emit nothing and let ssh use its
  # own ~/.ssh/config handling, which IS space-safe — matching prior behavior.
  case "$_k" in
    '')           ;;  # no key found
    *[[:space:]]*|*[*?[]*) ;; # whitespace OR glob chars unsafe to inline; rely on ssh config
    *) [ -f "$_k" ] && printf -- '-i %s' "$_k" ;;
  esac
  return 0
}

ssh_find_public_key() {
  # First check if SSH config specifies a key for move.local
  configured_key=$(ssh_get_configured_key)
  if [ -n "$configured_key" ]; then
    # Check that BOTH private and public key exist
    if [ -f "$configured_key" ] && [ -f "${configured_key}.pub" ]; then
      echo "${configured_key}.pub"
      return 0
    fi
    # Config specifies a key but it doesn't exist - return empty to trigger generation
    return 1
  fi

  # No config entry - check for default keys (check private key exists too)
  for keyfile in "$HOME/.ssh/id_ed25519" "$HOME/.ssh/id_rsa" "$HOME/.ssh/id_ecdsa"; do
    if [ -f "$keyfile" ] && [ -f "${keyfile}.pub" ]; then
      echo "${keyfile}.pub"
      return 0
    fi
  done
  return 1
}

ssh_generate_key() {
  # Check if SSH config specifies a key path for move.local
  configured_key=$(ssh_get_configured_key)
  if [ -n "$configured_key" ]; then
    keypath="$configured_key"
    echo "Generating SSH key at configured path: $keypath"
  else
    keypath="$HOME/.ssh/id_ed25519"
    echo "No SSH key found. Generating one now..."
  fi
  echo
  ssh-keygen -t ed25519 -N "" -f "$keypath" -C "$(whoami)@$(hostname)"
  echo
  echo "SSH key generated successfully."
}

ssh_copy_to_clipboard() {
  pubkey="$1"
  # Try macOS clipboard
  if command -v pbcopy >/dev/null 2>&1; then
    cat "$pubkey" | pbcopy
    return 0
  fi
  # Try Windows clipboard (Git Bash)
  if command -v clip >/dev/null 2>&1; then
    cat "$pubkey" | clip
    return 0
  fi
  # Try Linux clipboard (xclip)
  if command -v xclip >/dev/null 2>&1; then
    cat "$pubkey" | xclip -selection clipboard
    return 0
  fi
  # Try Linux clipboard (xsel)
  if command -v xsel >/dev/null 2>&1; then
    cat "$pubkey" | xsel --clipboard
    return 0
  fi
  return 1
}

ssh_remove_known_host() {
  echo "Removing old entry for ${hostname:-move.local}..."
  ssh-keygen -R "${hostname:-move.local}" 2>/dev/null || true
  # Also remove by IP if we can resolve it (getent not available on Windows)
  if command -v getent >/dev/null 2>&1; then
    move_ip=$(getent hosts "${hostname:-move.local}" 2>/dev/null | awk '{print $1}')
    if [ -n "$move_ip" ]; then
      ssh-keygen -R "$move_ip" 2>/dev/null || true
    fi
  fi
}

ssh_fix_permissions() {
  echo "Updating /data/authorized_keys permissions..."
  ssh ${ssh_port_opt:-} $ssh_identity_opt -o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -n "${root_user:-root}@${hostname:-move.local}" "chmod 644 /data/authorized_keys"
}

ssh_wizard() {
  echo
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo "  SSH Setup Wizard for Ableton Move"
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo

  # Step 1: Find or generate SSH key
  echo "Checking for existing SSH keys..."
  echo
  if pubkey=$(ssh_find_public_key); then
    echo "Found: $pubkey"
    echo "Using your existing SSH key."
  else
    ssh_generate_key
    # Use configured key path if set, otherwise default
    configured_key=$(ssh_get_configured_key)
    if [ -n "$configured_key" ]; then
      pubkey="${configured_key}.pub"
    else
      pubkey="$HOME/.ssh/id_ed25519.pub"
    fi
  fi
  echo

  # Step 2: Display and copy the key
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo "  Step 1: Copy your public key"
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo
  echo "Your public SSH key is:"
  echo
  cat "$pubkey"
  echo
  if ssh_copy_to_clipboard "$pubkey"; then
    echo "(The key has been copied to your clipboard)"
  else
    echo "(Copy the key above - clipboard copy not available)"
  fi
  echo

  # Step 3: Guide them to add it
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo "  Step 2: Add the key to your Move"
  echo "═══════════════════════════════════════════════════════════════════════════════"
  echo
  echo "1. Open your web browser to:  http://move.local/development/ssh"
  echo "2. Paste the key into the text area"
  echo "3. Click 'Save'"
  echo
  printf "Press ENTER when you've added the key..."
  read -r dummy </dev/tty
  echo
}

ssh_ensure_connection() {
  max_retries=3
  retry_count=0

  while [ $retry_count -lt $max_retries ]; do
    echo "Testing SSH connection..."
    ssh_result=$(ssh_test_ableton) || true

    # Check for success
    if [ -z "$ssh_result" ]; then
      echo "✓ SSH connection successful!"
      echo
      return 0
    fi

    # Check for host key verification failure
    if echo "$ssh_result" | grep -qi "host key verification failed\|known_hosts\|REMOTE HOST IDENTIFICATION HAS CHANGED"; then
      echo
      echo "Your Move's fingerprint has changed (this happens after firmware updates)."
      printf "Remove old fingerprint and retry? (y/N): "
      read -r fix_hosts </dev/tty
      if [ "$fix_hosts" = "y" ] || [ "$fix_hosts" = "Y" ]; then
        ssh_remove_known_host
        echo
        retry_count=$((retry_count + 1))
        continue
      fi
    fi

    # Check if root works but ableton doesn't (permissions issue)
    echo
    echo "Connection as 'ableton' failed. Checking root access..."
    root_result=$(ssh_test_root) || true

    if [ -z "$root_result" ] || echo "$root_result" | grep -qi "authenticity"; then
      # Root works (or just needs host key acceptance)
      echo
      echo "Connection as 'ableton' failed, but 'root' works."
      echo "This is usually a permissions issue with the authorized_keys file."
      printf "Fix it automatically? (y/N): "
      read -r fix_perms </dev/tty
      if [ "$fix_perms" = "y" ] || [ "$fix_perms" = "Y" ]; then
        ssh_fix_permissions
        echo
        retry_count=$((retry_count + 1))
        continue
      fi
    fi

    # Connection failed - offer setup wizard or retry
    echo
    echo "SSH connection failed."
    echo
    echo "Troubleshooting:"
    echo "  - Make sure you clicked 'Save' after pasting the key"
    echo "  - Try refreshing http://move.local/development/ssh and adding again"
    echo "  - Verify your Move is connected: can you reach http://move.local ?"
    echo
    printf "Retry connection? (y/N): "
    read -r do_retry </dev/tty
    if [ "$do_retry" = "y" ] || [ "$do_retry" = "Y" ]; then
      retry_count=$((retry_count + 1))
      continue
    else
      return 1
    fi
  done

  echo "Maximum retries reached."
  return 1
}

# ═══════════════════════════════════════════════════════════════════════════════

remote_filename=schwung.tar.gz
hostname=move.local
username=ableton
root_user=root
password_mode=false
ssh_port_opt=""
scp_port_opt=""
ableton_pw_file=""
root_pw_file=""
ssh_identity_opt=""

# Optional overrides for custom Move images. Supports --host=IP / --host IP,
# --user, --password, --root-user, --root-password, --port (= or space form).
# When a password is supplied, sshpass is used and pubkey auth is disabled.
_prev_flag=""
for arg in "$@"; do
  if [ -n "$_prev_flag" ]; then
    case "$_prev_flag" in
      --host)          hostname="$arg" ;;
      --user)          username="$arg" ;;
      --password)      _ableton_pw="$arg" ;;
      --root-user)     root_user="$arg" ;;
      --root-password) _root_pw="$arg" ;;
      --port)          ssh_port_opt="-p $arg"; scp_port_opt="-P $arg" ;;
    esac
    _prev_flag=""
    continue
  fi
  case "$arg" in
    --host=*)          hostname="${arg#--host=}" ;;
    --user=*)          username="${arg#--user=}" ;;
    --password=*)      _ableton_pw="${arg#--password=}" ;;
    --root-user=*)     root_user="${arg#--root-user=}" ;;
    --root-password=*) _root_pw="${arg#--root-password=}" ;;
    --port=*)          ssh_port_opt="-p ${arg#--port=}"; scp_port_opt="-P ${arg#--port=}" ;;
    --host|--user|--password|--root-user|--root-password|--port) _prev_flag="$arg" ;;
  esac
done
unset _prev_flag

if [ -n "${_ableton_pw:-}" ] || [ -n "${_root_pw:-}" ]; then
  password_mode=true
  : "${_root_pw:=$_ableton_pw}"
  : "${_ableton_pw:=$_root_pw}"
  command -v sshpass >/dev/null 2>&1 || fail "sshpass is required for --password. Install it (e.g. 'sudo pacman -S sshpass', 'sudo apt install sshpass', 'brew install hudochenkov/sshpass/sshpass')."
  ableton_pw_file=$(mktemp)
  chmod 600 "$ableton_pw_file"
  printf '%s' "$_ableton_pw" > "$ableton_pw_file"
  root_pw_file=$(mktemp)
  chmod 600 "$root_pw_file"
  printf '%s' "$_root_pw" > "$root_pw_file"
  unset _ableton_pw _root_pw
  trap 'rm -f "$ableton_pw_file" "$root_pw_file"' EXIT
fi

# Keepalive options for the working ssh/scp commands. ConnectTimeout only covers
# the TCP handshake; once a session establishes and the path silently stalls
# (e.g. a stale USB-ethernet route lingering after the Move was plugged into the
# computer), ssh waits forever with no further bytes. The GUI installer then kills
# the whole script after its 5-minute timeout ("exit code null"). ServerAlive*
# makes a stalled session die in ~15s so the retry wrappers can recover instead.
ssh_keepalive_opts="-o ServerAliveInterval=5 -o ServerAliveCountMax=3"

# (Re)build the ssh/scp command strings. Called once now and again after the
# SSH wizard, since the wizard may generate the key that resolve_ssh_identity
# needs to find.
build_ssh_commands() {
  if [ "$password_mode" = true ]; then
    ssh_ableton="sshpass -f $ableton_pw_file ssh $ssh_port_opt -o PreferredAuthentications=password -o PubkeyAuthentication=no -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $username@$hostname"
    scp_ableton="sshpass -f $ableton_pw_file scp $scp_port_opt -o PreferredAuthentications=password -o PubkeyAuthentication=no -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new"
    ssh_root="sshpass -f $root_pw_file ssh $ssh_port_opt -o PreferredAuthentications=password -o PubkeyAuthentication=no -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $root_user@$hostname"
  else
    ssh_identity_opt=$(resolve_ssh_identity)
    ssh_ableton="ssh $ssh_port_opt $ssh_identity_opt -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $username@$hostname"
    scp_ableton="scp $scp_port_opt $ssh_identity_opt -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new"
    ssh_root="ssh $ssh_port_opt $ssh_identity_opt -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $root_user@$hostname"
  fi
}
build_ssh_commands

wait_for_move_shim_mapping() {
  local attempts="${1:-30}"
  local i

  for i in $(seq 1 "$attempts"); do
    ssh_ableton_with_retry "sleep 1" || true
    # Verify both env and actual mapped shim (env alone can be present while loader ignores preload).
    if $ssh_root "pid=\$(pidof MoveOriginal 2>/dev/null | awk '{print \$1}'); test -n \"\$pid\" && tr '\\0' '\\n' < /proc/\$pid/environ | grep -q 'LD_PRELOAD=schwung-shim.so' && grep -q 'schwung-shim.so' /proc/\$pid/maps" 2>/dev/null; then
      return 0
    fi
  done

  return 1
}

# Reboot the device and wait for it to come back up over SSH with the
# new shim mapped into MoveOriginal. The previous su+nohup fallback
# (when /etc/init.d/move start failed) left an orphaned process that
# froze in 100% of observed cases — a real reboot is the only reliable
# way back to a known-good state. Visible progress messages each step
# so users don't think the install hung during the 30-45s wait.
reboot_and_wait_for_shim() {
  local fail_msg="$1"
  local boot_attempts="${2:-60}"

  # Best-effort: ask schwung-manager to draw "Rebooting Move..." on the
  # device's display so the user sees something during the ~30s blank
  # period instead of assuming a freeze. Non-fatal if the endpoint isn't
  # available (older host without the route, manager down, etc.).
  case "$hostname" in *:*) _url_host="[$hostname]" ;; *) _url_host="$hostname" ;; esac
  # On the device: a request from 127.0.0.1 passes the manager's CSRF check
  # and its sign-in, which a POST from this computer does not.
  $ssh_ableton "wget -q -T 3 -O /dev/null --post-data='' http://127.0.0.1:7700/api/show-rebooting" >/dev/null 2>&1 || true

  # Background the reboot so the SSH connection doesn't block on it.
  ssh_root_with_retry "(sync; (sleep 1; reboot) &) >/dev/null 2>&1" || true

  # Wait for the device to actually go down. Without this we may catch
  # the still-running pre-reboot SSH and falsely conclude it came back.
  iecho "  Waiting for device to go down..."
  local i
  for i in $(seq 1 30); do
    sleep 1
    if ! $ssh_ableton "echo ok" >/dev/null 2>&1; then
      iecho "  Device down after ${i}s, waiting for boot..."
      break
    fi
  done

  # Wait for SSH to come back.
  for i in $(seq 1 "$boot_attempts"); do
    sleep 1
    if $ssh_ableton "echo ok" >/dev/null 2>&1; then
      iecho "  SSH up after ${i}s, waiting for shim mapping..."
      break
    fi
  done

  # Now wait for MoveOriginal to be loaded with our shim.
  if wait_for_move_shim_mapping 60; then
    iecho "  Shim mapped — Move is up with the new install."
    return 0
  fi
  fail "$fail_msg"
}

restart_move_with_fallback() {
  local fail_msg="$1"
  local init_attempts="${2:-30}"

  ssh_root_with_retry "/etc/init.d/move start >/dev/null 2>&1" || fail "Failed to restart Move service"

  if wait_for_move_shim_mapping "$init_attempts"; then
    return 0
  fi

  # Init service didn't bring Move up cleanly. Don't try the legacy
  # su+nohup fallback — it produced orphaned processes that froze the
  # device every time. Reboot is more reliable and matches what users
  # had to do manually anyway.
  reboot_and_wait_for_shim "$fail_msg"
}

# Parse arguments
use_local=false
skip_modules=false
skip_confirmation=false
use_reenable=false
enable_screen_reader=false
disable_shadow_ui=false
screen_reader_runtime_available=true
for arg in "$@"; do
  case "$arg" in
    local) use_local=true ;;
    reenable) use_reenable=true ;;
    -skip-modules|--skip-modules) skip_modules=true ;;
    -skip-confirmation|--skip-confirmation) skip_confirmation=true ;;
    --enable-screen-reader) enable_screen_reader=true ;;
    --disable-shadow-ui) disable_shadow_ui=true ;;
    uninstall-module) module_action="uninstall" ;;
    install-module) module_action="install-local" ;;
    install-module-github) module_action="install-github" ;;
    -h|--help)
      echo "Usage: install.sh [options]"
      echo ""
      echo "Options:"
      echo "  local                    Use local build instead of GitHub release"
      echo "  reenable                 Re-enable after firmware update (root partition only)"
      echo "  --skip-modules           Skip module installation prompt"
      echo "  --skip-confirmation      Skip unsupported/liability confirmation prompt"
      echo "  --enable-screen-reader   Enable screen reader (TTS) by default"
      echo "  --disable-shadow-ui      Disable shadow UI (slot configuration interface)"
      echo ""
      echo "Custom SSH target (e.g. for non-stock Move images):"
      echo "  --host=IP|HOSTNAME       Override target host (default: move.local)"
      echo "  --user=NAME              SSH user for ableton-level ops (default: ableton)"
      echo "  --root-user=NAME         SSH user for root-level ops (default: root)"
      echo "  --password=PASS          Password for --user (requires sshpass installed)"
      echo "  --root-password=PASS     Password for --root-user (defaults to --password)"
      echo "  --port=N                 SSH port (default: 22)"
      echo ""
      echo "Module management:"
      echo "  uninstall-module <id>              Remove an installed module"
      echo "  install-module <tarball>           Install a module from a local .tar.gz"
      echo "  install-module-github <owner/repo[/branch]>"
      echo "                                         Install a module from a GitHub repo"
      echo ""
      echo "Examples:"
      echo "  install.sh                                    # Install from GitHub, all features enabled"
      echo "  install.sh local --enable-screen-reader       # Install local build with screen reader on"
      echo "  install.sh uninstall-module dexed              # Remove the Dexed module"
      echo "  install.sh install-module ./dexed-module.tar.gz  # Install from local tarball"
      echo "  install.sh install-module-github charlesvestal/move-anything-dx7"
      echo "                                                # Install from GitHub repo"
      echo "  install.sh install-module-github charlesvestal/move-anything-dx7/dev"
      echo "                                                # Install from specific branch"
      echo ""
      exit 0
      ;;
  esac
done

# Collect positional arguments for module subcommands
module_action="${module_action:-}"
module_arg=""
if [ -n "$module_action" ]; then
  # Find the argument after the subcommand
  found_cmd=false
  for arg in "$@"; do
    if [ "$found_cmd" = true ]; then
      module_arg="$arg"
      break
    fi
    case "$arg" in
      uninstall-module|install-module|install-module-github) found_cmd=true ;;
    esac
  done
  if [ -z "$module_arg" ]; then
    case "$module_action" in
      uninstall) fail "Usage: install.sh uninstall-module <module-id>" ;;
      install-local) fail "Usage: install.sh install-module <tarball-path>" ;;
      install-github) fail "Usage: install.sh install-module-github <owner/repo[/branch]>" ;;
    esac
  fi
fi

if [ -n "$module_action" ]; then
  # Module management subcommands skip the host install confirmation and download
  skip_confirmation=true
fi

if [ "$skip_confirmation" = false ]; then
  echo
  echo "**************************************************************"
  echo "*                                                            *"
  echo "*   WARNING:                                                 *"
  echo "*                                                            *"
  echo "*   Are you sure you want to install Schwung on your *"
  echo "*   Move? This is UNSUPPORTED by Ableton.                    *"
  echo "*                                                            *"
  echo "*   The authors of this project accept no liability for      *"
  echo "*   any damage you incur by proceeding.                      *"
  echo "*                                                            *"
  echo "**************************************************************"
  echo
  echo "Type 'yes' to proceed: "
  read -r response </dev/tty
  if [ "$response" != "yes" ]; then
    echo "Installation aborted."
    exit 1
  fi
fi

if [ "$use_reenable" = false ] && [ -z "$module_action" ]; then
  if [ "$use_local" = true ]; then
    SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
    REPO_ROOT="$(dirname "$SCRIPT_DIR")"
    local_file="$REPO_ROOT/$remote_filename"
    echo "Using local build: $local_file"
    if [ ! -f "$local_file" ]; then
      fail "Local build not found. Run ./scripts/build.sh first."
    fi
  else
    # Find latest binary release (v* tag, not installer-v*)
    tag=$(curl -fsSL https://api.github.com/repos/charlesvestal/schwung/releases \
      | grep '"tag_name"' | grep -v installer | head -1 | sed 's/.*"tag_name": "//;s/".*//' ) \
      || fail "Failed to query GitHub releases API"
    if [ -z "$tag" ]; then
      fail "Could not find a binary release. Check https://github.com/charlesvestal/schwung/releases"
    fi
    url="https://github.com/charlesvestal/schwung/releases/download/${tag}/"
    qecho "Downloading release $tag from $url$remote_filename"
    # Use silent curl in quiet mode (screen reader friendly)
    if [ "$quiet_mode" = true ]; then
      curl -fsSLO "$url$remote_filename" || fail "Failed to download release. Check https://github.com/charlesvestal/schwung/releases"
    else
      curl -fLO "$url$remote_filename" || fail "Failed to download release. Check https://github.com/charlesvestal/schwung/releases"
    fi
    local_file="$remote_filename"
  fi
  if [ "$quiet_mode" = false ]; then
    if command -v md5sum >/dev/null 2>&1; then
      echo "Build MD5: $(md5sum "$local_file")"
    elif command -v md5 >/dev/null 2>&1; then
      echo "Build MD5: $(md5 -q "$local_file")"
    fi
  fi
fi

# Check SSH connection, run setup wizard if needed
qecho "Checking SSH connection to $hostname..."
ssh_result=$(ssh_test_ableton) || true

if [ -n "$ssh_result" ]; then
  # SSH failed - check if it's a network issue first
  if echo "$ssh_result" | grep -qi "Could not resolve\|No route to host\|Connection timed out\|Network is unreachable"; then
    echo
    echo "Cannot reach $hostname on the network."
    echo
    echo "Please check that:"
    echo "  - Your Move is powered on"
    echo "  - Your Move is connected to the same network as this computer"
    if [ "$hostname" = "move.local" ]; then
      echo "  - You can access http://move.local in your browser"
    else
      echo "  - You can reach $hostname (e.g. 'ping $hostname')"
    fi
    echo "  Detail: $ssh_result"
    echo
    fail "Network connection to Move failed"
  fi

  # SSH failed for auth/key reasons - offer wizard (interactive only)
  echo
  echo "SSH connection failed."
  echo "  Detail: $ssh_result"

  if [ "$password_mode" = true ]; then
    # Explicit credentials were supplied; wizard can't help. Fail with detail.
    fail "SSH connection to $username@$hostname failed with the supplied password."
  fi

  if [ "$skip_confirmation" = true ]; then
    # Non-interactive mode (GUI installer) - fail immediately
    fail "SSH connection to $hostname failed (non-interactive mode)"
  fi

  printf "Would you like help setting up SSH access? (y/N): "
  read -r run_wizard </dev/tty

  if [ "$run_wizard" = "y" ] || [ "$run_wizard" = "Y" ]; then
    ssh_wizard
    # The wizard may have just generated a key. Prefer it directly: if we fell
    # through to resolve_ssh_identity's candidate list, a stale ~/.ssh/move_key
    # from a previous attempt would shadow the wizard's freshly-generated key
    # and cause "Permission denied (publickey)" right after the wizard.
    _pinned=""
    if [ -n "${pubkey:-}" ] && [ -f "${pubkey%.pub}" ]; then
      _wk="${pubkey%.pub}"
      case "$_wk" in
        *[[:space:]]*|*[*?[]*) ;;  # whitespace or glob chars unsafe to inline
        *) _pinned="-i $_wk" ;;
      esac
    fi
    if [ -n "$_pinned" ]; then
      ssh_identity_opt="$_pinned"
      ssh_ableton="ssh $ssh_port_opt $ssh_identity_opt -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $username@$hostname"
      scp_ableton="scp $scp_port_opt $ssh_identity_opt -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new"
      ssh_root="ssh $ssh_port_opt $ssh_identity_opt -o LogLevel=QUIET -o ConnectTimeout=5 $ssh_keepalive_opts -o StrictHostKeyChecking=accept-new -n $root_user@$hostname"
    else
      build_ssh_commands
    fi
    if ! ssh_ensure_connection; then
      fail "Could not establish SSH connection to Move"
    fi
  else
    iecho ""
    iecho "To set up SSH manually:"
    iecho "  1. Generate a key: ssh-keygen -t ed25519"
    iecho "  2. Add your public key at: http://move.local/development/ssh"
    iecho "  3. Run this install script again"
    fail "SSH connection required for installation"
  fi
else
  qecho "✓ SSH connection OK"
  if [ -n "$module_action" ]; then
    : # Module subcommand will handle its own messaging
  elif [ "$use_reenable" = true ]; then
    iecho "Re-enabling Schwung..."
  else
    iecho "Installing Schwung..."
  fi
fi

# Most install steps run as root. Root reads keys from /data/authorized_keys
# (written by http://move.local/development/ssh), not from ableton's
# ~/.ssh/authorized_keys, so the two can drift apart (e.g. after rotating a
# key). Check root up front so that case gets a clear error instead of a
# misleading failure deep in the install.
root_ok=false
root_check=""
for _attempt in 1 2 3; do
  if root_check=$(ssh_test_root); then
    root_ok=true
    break
  fi
  # Auth failures won't fix themselves; only retry transport blips (flaky mDNS).
  if echo "$root_check" | grep -qi "Permission denied"; then
    break
  fi
  if [ "$_attempt" -lt 3 ]; then
    qecho "  Connection retry $_attempt/3..."
    sleep 2
  fi
done
if [ "$root_ok" = false ]; then
  echo
  echo "SSH as '$username' works, but SSH as '$root_user' failed."
  echo "  Detail: $root_check"
  echo
  if [ "$password_mode" = true ]; then
    echo "The installer needs root access. Check the password given with --root-password"
    echo "(or --password, if no separate root password was given)."
  else
    echo "The installer needs root access. Root uses the keys in /data/authorized_keys,"
    echo "which is separate from ableton's ~/.ssh/authorized_keys."
    echo "Add your current public key at http://move.local/development/ssh, then run"
    echo "this script again."
  fi
  fail "SSH as $root_user failed"
fi

# ═══════════════════════════════════════════════════════════════════════════════
# Module management subcommands (early exit)
# ═══════════════════════════════════════════════════════════════════════════════

# Helper: map component_type to install subdirectory
component_type_to_subdir() {
  case "$1" in
    sound_generator) echo "sound_generators" ;;
    audio_fx) echo "audio_fx" ;;
    midi_fx) echo "midi_fx" ;;
    utility) echo "utilities" ;;
    overtake) echo "overtake" ;;
    tool) echo "tools" ;;
    *) echo "other" ;;
  esac
}

if [ "$module_action" = "uninstall" ]; then
  mod_id="$module_arg"
  echo "Searching for module '$mod_id' on device..."

  # Search all category subdirectories for the module
  mod_path=$($ssh_ableton "for subdir in sound_generators audio_fx midi_fx utilities overtake tools other; do
    if [ -d /data/UserData/schwung/modules/\$subdir/$mod_id ]; then
      echo \"modules/\$subdir/$mod_id\"
      exit 0
    fi
  done" 2>/dev/null)

  if [ -z "$mod_path" ]; then
    # Also check root-level modules (legacy location)
    if $ssh_ableton "test -d /data/UserData/schwung/modules/$mod_id" 2>/dev/null; then
      mod_path="modules/$mod_id"
    else
      fail "Module '$mod_id' not found on device"
    fi
  fi

  echo "Found: $mod_path"
  if [ "$skip_confirmation" = false ]; then
    printf "Remove module '$mod_id'? [y/N] "
    read -r confirm </dev/tty
    if [ "$confirm" != "y" ] && [ "$confirm" != "Y" ]; then
      echo "Cancelled."
      exit 0
    fi
  fi

  ssh_root_with_retry "rm -rf /data/UserData/schwung/$mod_path" || fail "Failed to remove module"
  echo "Module '$mod_id' has been removed."
  echo "Restart Move or reload modules for the change to take effect."
  exit 0
fi

if [ "$module_action" = "install-local" ]; then
  tarball="$module_arg"
  if [ ! -f "$tarball" ]; then
    fail "File not found: $tarball"
  fi

  echo "Inspecting tarball: $tarball"

  # Extract module.json from tarball to determine module ID and component_type
  # Find module.json path inside tarball (cross-platform: works on macOS and Linux)
  mod_json_path=$(tar -tzf "$tarball" 2>/dev/null | grep '/module\.json$' | head -1)
  if [ -z "$mod_json_path" ]; then
    fail "No module.json found in tarball"
  fi
  mod_json=$(tar -xzf "$tarball" -O "$mod_json_path" 2>/dev/null) || fail "Could not read module.json from tarball"
  mod_id=$(echo "$mod_json" | grep '"id"' | head -1 | sed 's/.*"id": *"//;s/".*//')
  ctype=$(echo "$mod_json" | grep '"component_type"' | head -1 | sed 's/.*"component_type": *"//;s/".*//')

  if [ -z "$mod_id" ]; then
    fail "Could not determine module ID from module.json in tarball"
  fi

  subdir=$(component_type_to_subdir "$ctype")
  dest="modules/$subdir"
  echo "Module: $mod_id (type: ${ctype:-unknown})"
  echo "Install to: $dest/$mod_id/"

  # Copy tarball to device and extract (use root for mkdir/extract since parent dirs may not be ableton-owned)
  tarball_name=$(basename "$tarball")
  scp_with_retry "$tarball" "$username@$hostname:./schwung/$tarball_name" || fail "Failed to copy tarball to device"
  ssh_root_with_retry "cd /data/UserData/schwung && mkdir -p $dest && tar -xzf $tarball_name -C $dest/ && rm $tarball_name" || fail "Failed to extract module on device"

  # Fix ownership
  ssh_root_with_retry "chown -R ableton:users /data/UserData/schwung/$dest/$mod_id" || true

  echo "Module '$mod_id' installed to $dest/$mod_id/"
  echo "Restart Move or reload modules for the change to take effect."
  exit 0
fi

if [ "$module_action" = "install-github" ]; then
  github_input="$module_arg"

  # Validate format: owner/repo or owner/repo/branch
  if ! echo "$github_input" | grep -q '/'; then
    fail "Expected format: owner/repo[/branch] (e.g., charlesvestal/move-anything-dx7)"
  fi

  # Parse owner/repo and optional branch
  # Count slashes: 1 = owner/repo, 2+ = owner/repo/branch
  slash_count=$(echo "$github_input" | tr -cd '/' | wc -c | tr -d ' ')
  if [ "$slash_count" -ge 2 ]; then
    # Extract owner/repo (first two segments) and branch (rest)
    github_repo=$(echo "$github_input" | cut -d'/' -f1-2)
    github_branch=$(echo "$github_input" | cut -d'/' -f3-)
    echo "Fetching release.json from $github_repo (branch: $github_branch)..."
    release_json=$(curl -fsSL "https://raw.githubusercontent.com/${github_repo}/${github_branch}/release.json" 2>/dev/null) || \
      fail "Could not fetch release.json from $github_repo branch $github_branch"
  else
    github_repo="$github_input"
    echo "Fetching release.json from $github_repo..."
    release_json=$(curl -fsSL "https://raw.githubusercontent.com/${github_repo}/main/release.json" 2>/dev/null) || \
      release_json=$(curl -fsSL "https://raw.githubusercontent.com/${github_repo}/master/release.json" 2>/dev/null) || \
      fail "Could not fetch release.json from $github_repo (tried main and master branches)"
  fi

  version=$(echo "$release_json" | grep '"version"' | head -1 | sed 's/.*"version": *"//;s/".*//')
  download_url=$(echo "$release_json" | grep '"download_url"' | head -1 | sed 's/.*"download_url": *"//;s/".*//')

  if [ -z "$download_url" ]; then
    fail "No download_url found in release.json"
  fi

  echo "Version: ${version:-unknown}"
  echo "Download URL: $download_url"

  # Download the tarball
  tarball_name=$(basename "$download_url")
  echo "Downloading $tarball_name..."
  curl -fsSLO "$download_url" || fail "Failed to download release tarball"

  # Extract module.json to determine install location
  # Find module.json path inside tarball (cross-platform: works on macOS and Linux)
  mod_json_path=$(tar -tzf "$tarball_name" 2>/dev/null | grep '/module\.json$' | head -1)
  if [ -z "$mod_json_path" ]; then
    rm -f "$tarball_name"
    fail "No module.json found in tarball"
  fi
  mod_json=$(tar -xzf "$tarball_name" -O "$mod_json_path" 2>/dev/null) || { rm -f "$tarball_name"; fail "Could not read module.json from tarball"; }
  mod_id=$(echo "$mod_json" | grep '"id"' | head -1 | sed 's/.*"id": *"//;s/".*//')
  ctype=$(echo "$mod_json" | grep '"component_type"' | head -1 | sed 's/.*"component_type": *"//;s/".*//')

  if [ -z "$mod_id" ]; then
    fail "Could not determine module ID from module.json in tarball"
  fi

  subdir=$(component_type_to_subdir "$ctype")
  dest="modules/$subdir"
  echo "Module: $mod_id (type: ${ctype:-unknown})"
  echo "Install to: $dest/$mod_id/"

  # Copy tarball to device and extract (use root for mkdir/extract since parent dirs may not be ableton-owned)
  scp_with_retry "$tarball_name" "$username@$hostname:./schwung/$tarball_name" || fail "Failed to copy tarball to device"
  ssh_root_with_retry "cd /data/UserData/schwung && mkdir -p $dest && tar -xzf $tarball_name -C $dest/ && rm $tarball_name" || fail "Failed to extract module on device"

  # Clean up local tarball
  rm -f "$tarball_name"

  # Fix ownership
  ssh_root_with_retry "chown -R ableton:users /data/UserData/schwung/$dest/$mod_id" || true

  echo "Module '$mod_id' (v${version:-unknown}) installed to $dest/$mod_id/"
  echo "Restart Move or reload modules for the change to take effect."
  exit 0
fi

# ═══════════════════════════════════════════════════════════════════════════════
# Re-enable mode: root partition operations only (after firmware update)
# ═══════════════════════════════════════════════════════════════════════════════
boot_selector_state=""   # set by the rule below; read under `set -u`

# ---- Boot-selector payload rule (BOOT_SELECTOR_PAYLOAD_RULE) --------------
#
# The boot selector adds three files to the payload. Asserting all three
# unconditionally made this installer unable to install ANY release older than
# the selector: install.sh on a v1.2.0 tarball died with
# "Payload missing: schwung-entry.sh" -- and died AFTER extraction, so it left
# a half-installed tree whose /opt/move/Move was still the newer selector with
# no boot_target_lib.sh under /data, i.e. the lib-missing fallback: Schwung up,
# no sidecars, no manager on :7700. Rolling back to a known-good release is
# exactly what you want an installer for when a release goes bad.
#
# A pre-selector tarball legitimately has NONE of the three and brings its own
# shim-entrypoint.sh, which is the launcher of its era and self-consistent. So
# the rule is all-or-nothing: none = an older payload, install it; all = a
# selector payload; SOME = genuinely corrupt, and that is the case worth
# failing on. The state is computed from the TARBALL LISTING and checked
# BEFORE extraction, so a bad payload never lands half-written.
BOOT_SELECTOR_FILES="schwung-entry.sh host/boot_target_lib.sh bin/boot-select"

# boot_selector_payload_state <present-path>... -> "full" | "none" | "partial <missing>..."
# Paths are relative to the tarball's schwung/ root (or to /data/UserData/schwung).
boot_selector_payload_state() {
  bsp_present=" $* "
  bsp_missing=""
  bsp_found=0
  for bsp_f in $BOOT_SELECTOR_FILES; do
    case "$bsp_present" in
      *" $bsp_f "*) bsp_found=$((bsp_found + 1)) ;;
      *) bsp_missing="$bsp_missing $bsp_f" ;;
    esac
  done
  if [ "$bsp_found" -eq 0 ]; then
    echo "none"
  elif [ -z "$bsp_missing" ]; then
    echo "full"
  else
    echo "partial$bsp_missing"
  fi
}
# ---- end BOOT_SELECTOR_PAYLOAD_RULE ---------------------------------------

if [ "$use_reenable" = true ]; then
  echo
  echo "Re-enable mode: restoring root partition hooks..."
  echo

  # Verify data partition payload is intact
  if ! $ssh_ableton "test -f /data/UserData/schwung/schwung-shim.so" 2>/dev/null; then
    fail "Shim not found on data partition. Run a full install instead."
  fi
  if ! $ssh_ableton "test -f /data/UserData/schwung/shim-entrypoint.sh" 2>/dev/null; then
    fail "Entrypoint not found on data partition. Run a full install instead."
  fi
  # Boot-selector trio: all three, or none (a pre-selector payload on disk).
  # Some-but-not-all is the corrupt case. See BOOT_SELECTOR_PAYLOAD_RULE.
  reenable_present=""
  for f in $BOOT_SELECTOR_FILES; do
    if $ssh_ableton "test -f /data/UserData/schwung/$f" 2>/dev/null; then
      reenable_present="$reenable_present $f"
    fi
  done
  boot_selector_state=$(boot_selector_payload_state $reenable_present)
  case "$boot_selector_state" in
    partial*)
      fail "Incomplete boot-selector payload on data partition (missing:${boot_selector_state#partial}). Run a full install instead."
      ;;
    none)
      iecho "No boot-selector payload on the data partition — re-enabling the pre-selector entrypoint it shipped with."
      ;;
  esac

  # Clean stale ld.so.preload entries
  ssh_root_with_retry "if [ -f /etc/ld.so.preload ] && grep -q 'schwung-shim.so' /etc/ld.so.preload; then ts=\$(date +%Y%m%d-%H%M%S); cp /etc/ld.so.preload /etc/ld.so.preload.bak-schwung-\$ts; grep -v 'schwung-shim.so' /etc/ld.so.preload > /tmp/ld.so.preload.new || true; if [ -s /tmp/ld.so.preload.new ]; then cat /tmp/ld.so.preload.new > /etc/ld.so.preload; else rm -f /etc/ld.so.preload; fi; rm -f /tmp/ld.so.preload.new; fi" || true

  # Install shim to /usr/lib/ + setuid.
  # Use cp (with ln fallback): glibc 2.35+ rejects symlinked .so under
  # AT_SECURE (MoveOriginal has file capabilities → secure-exec), so a real
  # copy is required on newer images. Mirrors post-update.sh.
  ssh_root_with_retry "rm -f /usr/lib/schwung-shim.so && (cp /data/UserData/schwung/schwung-shim.so /usr/lib/schwung-shim.so 2>/dev/null || ln -sf /data/UserData/schwung/schwung-shim.so /usr/lib/schwung-shim.so)" || fail "Failed to install shim"
  ssh_root_with_retry "chmod u+s /usr/lib/schwung-shim.so" || true
  ssh_root_with_retry "chmod u+s /data/UserData/schwung/schwung-shim.so" || fail "Failed to set shim permissions"
  ssh_root_with_retry "test -u /data/UserData/schwung/schwung-shim.so" || fail "Shim setuid bit missing"

  # Remove web shim symlink (no longer used as of 0.9.2)
  ssh_root_with_retry "rm -f /usr/lib/schwung-web-shim.so" || true

  # TTS library symlinks if present
  if $ssh_ableton "test -d /data/UserData/schwung/lib" 2>/dev/null; then
    qecho "Restoring TTS library symlinks..."
    ssh_root_with_retry "cd /data/UserData/schwung/lib && for lib in *.so.*; do rm -f /usr/lib/\$lib && ln -s /data/UserData/schwung/lib/\$lib /usr/lib/\$lib; done" || echo "Warning: Failed to restore TTS libraries"
  fi

  # Ensure entrypoint is executable
  ssh_root_with_retry "chmod +x /data/UserData/schwung/shim-entrypoint.sh" || fail "Failed to set entrypoint permissions"
  if [ "$boot_selector_state" = "full" ]; then
  ssh_root_with_retry "chmod +x /data/UserData/schwung/schwung-entry.sh" || fail "Failed to set entry permissions"
fi

  # Install schwung-heal as setuid root (re-enable path mirror of full
  # install). Without this the entrypoint's boot-time heal silently
  # no-ops and /usr/lib drift never recovers.
  iecho "[heal] Installing schwung-heal setuid helper..."
  if ssh_ableton_with_retry "test -f /data/UserData/schwung/bin/schwung-heal"; then
    ssh_root_with_retry "chown root:root /data/UserData/schwung/bin/schwung-heal && chmod 4755 /data/UserData/schwung/bin/schwung-heal" || fail "Failed to set schwung-heal setuid"
    ssh_root_with_retry "test -u /data/UserData/schwung/bin/schwung-heal" || fail "schwung-heal setuid bit missing after install"
    iecho "[heal] schwung-heal setuid bit set"
  else
    iecho "[heal] WARNING: /data/UserData/schwung/bin/schwung-heal not found in payload — self-heal will not work"
  fi

  # Backup original Move binary if MoveOriginal doesn't exist yet
  if $ssh_root "test ! -f /opt/move/MoveOriginal" 2>/dev/null; then
    ssh_root_with_retry "test -f /opt/move/Move" || fail "Missing /opt/move/Move"
    ssh_root_with_retry "mv /opt/move/Move /opt/move/MoveOriginal" || fail "Failed to backup original Move"
    ssh_ableton_with_retry "cp /opt/move/MoveOriginal ~/" || true
  fi

  # Install shimmed entrypoint
  ssh_root_with_retry "cp /data/UserData/schwung/shim-entrypoint.sh /opt/move/Move" || fail "Failed to install shim entrypoint"

  # Restore stock MoveWebService if previously wrapped
  web_svc_path=$($ssh_root "grep 'service_path=' /etc/init.d/move-web-service 2>/dev/null | head -n 1 | sed 's/.*service_path=//' | tr -d '[:space:]'" 2>/dev/null || echo "")
  if [ -n "$web_svc_path" ] && $ssh_root "test -f ${web_svc_path}Original" 2>/dev/null; then
    qecho "Restoring stock MoveWebService..."
    ssh_root_with_retry "killall MoveWebService MoveWebServiceOriginal 2>/dev/null; sleep 1; cp ${web_svc_path}Original $web_svc_path && chmod +x $web_svc_path && /etc/init.d/move-web-service start >/dev/null 2>&1" || echo "Warning: Failed to restore MoveWebService"
  fi

  # Stop and restart Move service
  iecho "Restarting Move..."
  ssh_root_with_retry "/etc/init.d/move stop >/dev/null 2>&1 || true" || true
  ssh_root_with_retry "for name in MoveOriginal Move MoveLauncher MoveMessageDisplay shadow_ui schwung link-subscriber schwung-tts display-server schwung-manager; do pids=\$(pidof \$name 2>/dev/null || true); if [ -n \"\$pids\" ]; then kill -9 \$pids 2>/dev/null || true; fi; done" || true
  # Also remove Link Audio ring SHMs — these persist wp/rp across restarts
  # and can leave one slot stuck at a stale offset after an in-flight upgrade.
  ssh_root_with_retry "rm -f /dev/shm/move-shadow-* /dev/shm/move-display-* /dev/shm/schwung-link-in /dev/shm/schwung-pub-audio" || true
  ssh_root_with_retry "pids=\$(fuser /dev/ablspi0.0 2>/dev/null || true); if [ -n \"\$pids\" ]; then kill -9 \$pids || true; fi" || true
  ssh_ableton_with_retry "sleep 2" || true

  restart_move_with_fallback "Move started without active shim (LD_PRELOAD check failed)"

  iecho ""
  iecho "Schwung has been re-enabled!"
  iecho "All your modules, patches, and settings are intact."
  exit 0
fi

# Migrate from move-anything if needed (skip if already a symlink from prior migration)
if ssh_ableton_with_retry "test -d /data/UserData/move-anything && ! test -L /data/UserData/move-anything" 2>/dev/null; then
  if ssh_ableton_with_retry "test -d /data/UserData/schwung" 2>/dev/null; then
    iecho "Warning: Both /data/UserData/move-anything and /data/UserData/schwung exist."
    iecho "  Keeping schwung, old data left at move-anything/."
  else
    iecho "Migrating data from move-anything → schwung..."
    ssh_root_with_retry "mv /data/UserData/move-anything /data/UserData/schwung" || fail "Failed to migrate data directory"
    iecho "  Done. Patches, slot state, and settings preserved."
  fi
fi

# Migrate UserLibrary folders from old "Move Everything" name
if ssh_ableton_with_retry "test -d '/data/UserData/UserLibrary/Samples/Move Everything'" 2>/dev/null; then
  if ! ssh_ableton_with_retry "test -d '/data/UserData/UserLibrary/Samples/Schwung'" 2>/dev/null; then
    ssh_ableton_with_retry "mv '/data/UserData/UserLibrary/Samples/Move Everything' '/data/UserData/UserLibrary/Samples/Schwung'" || true
    iecho "Migrated samples folder → Schwung"
  fi
fi
if ssh_ableton_with_retry "test -d '/data/UserData/UserLibrary/Track Presets/Move Everything'" 2>/dev/null; then
  if ! ssh_ableton_with_retry "test -d '/data/UserData/UserLibrary/Track Presets/Schwung'" 2>/dev/null; then
    ssh_ableton_with_retry "mv '/data/UserData/UserLibrary/Track Presets/Move Everything' '/data/UserData/UserLibrary/Track Presets/Schwung'" || true
    iecho "Migrated track presets folder → Schwung"
  fi
fi

# Create backwards-compat symlink so modules with old import paths still work
# (e.g., import from '/data/UserData/move-anything/shared/constants.mjs')
ssh_root_with_retry "if [ ! -L /data/UserData/move-anything ] && [ ! -d /data/UserData/move-anything ]; then ln -s /data/UserData/schwung /data/UserData/move-anything; fi" || true

# Rebuild schwung-manager before upload so static files are always current,
# then re-run package.sh — the single packaging authority — instead of
# injecting into the existing tarball (the old gunzip/append/gzip dance was
# the third copy of that logic; see the 2026-06-11 cleanup review C-8).
#
# THE `go` GUARD WAS THE BUG. This was `command -v go && ...`, so on a machine
# with Docker but no local Go the whole block evaluated to false and was
# skipped IN SILENCE -- the only warning sat on the build-failed branch INSIDE
# an if that never ran. `install.sh local` then uploaded whatever
# schwung-manager happened to be in the existing tarball and reported success,
# so a manager fix could be deployed, confirmed deployed, and still not be
# running. Same defect the link sidecar already has a war story for: a build
# step that can be skipped silently defeats every bisect that follows.
#
# scripts/build-manager.sh is the shared builder (go, else Docker, else a hard
# failure). SCHWUNG_ALLOW_STALE_MANAGER=1 opts out deliberately and says so.
#
# The `build/` guard is the LAST silent skip in this block, and it is kept
# deliberately rather than dropped: `install.sh local` needs only
# schwung.tar.gz (see the local_file check above), so a tarball-only checkout
# has no build/ tree for package.sh to re-package from. But it says so now --
# an unexplained skip here is the whole bug in miniature.
if [ "$use_local" = true ] && [ -d "$REPO_ROOT/schwung-manager" ] && [ ! -d "$REPO_ROOT/build" ]; then
    echo "No build/ tree — shipping the schwung-manager already in the tarball (run ./scripts/build.sh for a fresh one)"
fi
if [ "$use_local" = true ] && [ -d "$REPO_ROOT/schwung-manager" ] && [ -d "$REPO_ROOT/build" ]; then
    if [ "${SCHWUNG_ALLOW_STALE_MANAGER:-0}" = "1" ]; then
        echo "SCHWUNG_ALLOW_STALE_MANAGER=1 — shipping the schwung-manager already in the tarball"
    elif "$REPO_ROOT/scripts/build-manager.sh"; then
        "$REPO_ROOT/scripts/package.sh" && echo "Repackaged tarball with fresh schwung-manager"
    else
        fail "schwung-manager build failed — refusing to ship a stale one (SCHWUNG_ALLOW_STALE_MANAGER=1 to override)"
    fi
fi

# Copy and extract main tarball with retry (Windows mDNS can be flaky)
scp_with_retry "$local_file" "$username@$hostname:./$remote_filename" || fail "Failed to copy tarball to device"
# Validate tar payload layout before extraction.
# Some host-side tar variants can encode large files under GNUSparseFile.0 paths
# that BusyBox tar on Move does not restore correctly.
ssh_ableton_with_retry "tar -tzf ./$remote_filename | grep -qx 'schwung/schwung-shim.so'" || \
    fail "Invalid tar payload: missing schwung/schwung-shim.so entry"
# BusyBox tar extracts GNU-sparse entries to literal GNUSparseFile.0/<name>
# paths, silently leaving the real file stale. The device-side listing shows
# the raw (mangled) names, so this catches what host-side bsdtar hides.
ssh_ableton_with_retry "! tar -tzf ./$remote_filename | grep -q 'GNUSparseFile'" || \
    fail "Invalid tar payload: contains GNU sparse entries BusyBox cannot extract (repackage with sparse-safe tar)"
# Boot-selector trio, judged from the tarball and BEFORE extraction so a
# corrupt payload never half-lands. See BOOT_SELECTOR_PAYLOAD_RULE.
# `|| true`: a pre-selector tarball makes grep exit 1, and under `set -e` a
# failing command substitution in an assignment aborts the script -- which
# would kill the installer on precisely the payload this rule exists to accept.
tarball_present=$($ssh_ableton "tar -tzf ./$remote_filename | sed -n 's|^schwung/||p' | grep -x -e schwung-entry.sh -e host/boot_target_lib.sh -e bin/boot-select" 2>/dev/null | tr '\n' ' ' || true)
boot_selector_state=$(boot_selector_payload_state $tarball_present)
case "$boot_selector_state" in
  partial*)
    fail "Invalid tar payload: incomplete boot-selector payload (missing:${boot_selector_state#partial})"
    ;;
  none)
    iecho "This payload predates the boot selector — installing it as-is (its own shim-entrypoint.sh becomes /opt/move/Move)."
    ;;
esac

# Use verbose tar only in non-quiet mode (screen reader friendly)
if [ "$quiet_mode" = true ]; then
    ssh_ableton_with_retry "tar -xzof ./$remote_filename" || fail "Failed to extract tarball"
else
    ssh_ableton_with_retry "tar -xzvof ./$remote_filename" || fail "Failed to extract tarball"
fi

# Verify expected payload exists before making system changes
ssh_ableton_with_retry "test -f /data/UserData/schwung/schwung-shim.so" || fail "Payload missing: schwung-shim.so"
ssh_ableton_with_retry "test -f /data/UserData/schwung/shim-entrypoint.sh" || fail "Payload missing: shim-entrypoint.sh"
if [ "$boot_selector_state" = "full" ]; then
  ssh_ableton_with_retry "test -f /data/UserData/schwung/schwung-entry.sh" || fail "Payload missing: schwung-entry.sh"
  ssh_ableton_with_retry "test -f /data/UserData/schwung/host/boot_target_lib.sh" || fail "Payload missing: host/boot_target_lib.sh"
  ssh_ableton_with_retry "test -f /data/UserData/schwung/bin/boot-select" || fail "Payload missing: bin/boot-select"
fi

# Verify modules directory exists
if ssh_ableton_with_retry "test -d /data/UserData/schwung/modules"; then
  qecho "Modules directory found"
  if [ "$quiet_mode" = false ]; then
    ssh_ableton_with_retry "ls /data/UserData/schwung/modules/" || true
  fi
else
  echo "Warning: No modules directory found"
fi

# Legacy v0.3.0 migration removed — directory restructuring is long complete.
# All installs since v0.3.0 already use the modules/<type>/<id>/ layout.
deleted_modules=""

# Preflight: clean stale debug/tmp artifacts that can fill root on dev-heavy setups.
# Keep runtime sockets and only remove known one-off files/directories.
ssh_root_with_retry "rm -rf /var/volatile/tmp/_MEI* 2>/dev/null || true; rm -f /var/volatile/tmp/*.pcm /var/volatile/tmp/*.out /var/volatile/tmp/*.err /var/volatile/tmp/yt* /var/volatile/tmp/ytdlp* /var/volatile/tmp/ytmod* /var/volatile/tmp/ytsearch* /var/volatile/tmp/clap_* /var/volatile/tmp/chain_* /var/volatile/tmp/lddebug_* /var/volatile/tmp/preload_* /var/volatile/tmp/verify-* /var/volatile/tmp/auxv_* /var/volatile/tmp/test_shadow.js /var/volatile/tmp/trigger /var/volatile/tmp/surge_debug.log /var/volatile/tmp/multipart-* 2>/dev/null || true; rm -rf /data/UserData/schwung/.tmp 2>/dev/null || true" || true


# Safety: check root partition has enough free space (< 10MB free = danger zone)
# A failed SSH read must not be treated as 0KB free: that reports a full disk
# when the real problem is the connection. Retries cover flaky mDNS.
read_root_avail() {
  local root_avail _try
  for _try in 1 2 3; do
    root_avail=$($ssh_root "df / | tail -1 | awk '{print \$4}'" 2>/dev/null || true)
    case "$root_avail" in
      ''|*[!0-9]*) ;;
      *) echo "$root_avail"; return 0 ;;
    esac
    if [ "$_try" -lt 3 ]; then
      sleep 2
    fi
  done
  return 1
}
root_avail=$(read_root_avail) || fail "Could not read free space on the root partition (SSH as $root_user failed)"
if [ "$root_avail" -lt 10240 ] 2>/dev/null; then
  echo
  echo "Warning: Root partition has less than 10MB free (${root_avail}KB available)"
  echo "Cleaning up any stale backup files..."
  $ssh_root "rm -f /opt/move/Move.bak /opt/move/Move.shim /opt/move/Move.orig 2>/dev/null || true" || true
  root_avail=$(read_root_avail) || fail "Could not read free space on the root partition (SSH as $root_user failed)"
  if [ "$root_avail" -lt 1024 ] 2>/dev/null; then
    fail "Root partition critically low (${root_avail}KB free). Cannot safely proceed."
  fi
  echo "Root partition now has ${root_avail}KB free"
fi

# Ensure shim isn't globally preloaded (breaks XMOS firmware check and causes communication error)
ssh_root_with_retry "if [ -f /etc/ld.so.preload ] && grep -q 'schwung-shim.so' /etc/ld.so.preload; then ts=\$(date +%Y%m%d-%H%M%S); cp /etc/ld.so.preload /etc/ld.so.preload.bak-schwung-\$ts; grep -v 'schwung-shim.so' /etc/ld.so.preload > /tmp/ld.so.preload.new || true; if [ -s /tmp/ld.so.preload.new ]; then cat /tmp/ld.so.preload.new > /etc/ld.so.preload; else rm -f /etc/ld.so.preload; fi; rm -f /tmp/ld.so.preload.new; fi" || true

# Install shim to /usr/lib/ + setuid.
# Use cp (with ln fallback): glibc 2.35+ rejects symlinked .so under
# AT_SECURE (MoveOriginal has file capabilities → secure-exec), so a real
# copy is required on newer images. Mirrors post-update.sh.
ssh_root_with_retry "rm -f /usr/lib/schwung-shim.so && (cp /data/UserData/schwung/schwung-shim.so /usr/lib/schwung-shim.so 2>/dev/null || ln -sf /data/UserData/schwung/schwung-shim.so /usr/lib/schwung-shim.so)" || fail "Failed to install shim after retries"
ssh_root_with_retry "chmod u+s /usr/lib/schwung-shim.so" || true
ssh_root_with_retry "chmod u+s /data/UserData/schwung/schwung-shim.so" || fail "Failed to set shim permissions"
ssh_root_with_retry "test -u /data/UserData/schwung/schwung-shim.so" || fail "Shim setuid bit missing after install"

# Remove web shim symlink (no longer used as of 0.9.2)
ssh_root_with_retry "rm -f /usr/lib/schwung-web-shim.so" || true

# Keep POSIX shared memory alive across ableton login sessions.
# MoveOriginal runs as user 'ableton' and creates every /dev/shm/schwung-*
# segment under that uid. systemd-logind's default RemoveIPC=yes purges a
# regular user's IPC (including POSIX shm) when their LAST login session ends,
# so any ssh/scp-as-ableton disconnect (deploy scripts do this constantly)
# silently unlinks all schwung segments while the stack runs on. Early mmap
# holders keep working via stale maps, but any LATER open() gets ENOENT
# forever -- e.g. schwung-manager's lazily-opened remote-UI web-set ring can
# never connect. A logind drop-in disables the purge; applied on the reboot
# below.
ssh_root_with_retry "mkdir -p /etc/systemd/logind.conf.d && printf '[Login]\nRemoveIPC=no\n' > /etc/systemd/logind.conf.d/schwung-removeipc.conf" || true

# Deploy TTS libraries (eSpeak-NG + Flite) from /data to /usr/lib via symlink.
# Root partition is nearly full, so symlink libraries instead of copying.
# Use direct predicate checks so expected test failures don't print misleading
# "Connection retry" messages from the retry wrapper.
if $ssh_ableton "test ! -d /data/UserData/schwung/lib" 2>/dev/null; then
  screen_reader_runtime_available=false
  iecho "Screen reader runtime not bundled; skipping TTS library deployment."
elif $ssh_ableton "test -d /data/UserData/schwung/lib" 2>/dev/null; then
  qecho "Deploying TTS libraries (eSpeak-NG + Flite)..."
  # Symlink all bundled TTS libraries to /usr/lib
  ssh_root_with_retry "cd /data/UserData/schwung/lib && for lib in *.so.*; do rm -f /usr/lib/\$lib && ln -s /data/UserData/schwung/lib/\$lib /usr/lib/\$lib; done" || fail "Failed to install TTS libraries"
  # eSpeak-NG data directory
  if $ssh_ableton "test -d /data/UserData/schwung/espeak-ng-data" 2>/dev/null; then
    qecho "eSpeak-NG data directory present"
  else
    qecho "Warning: eSpeak-NG data directory not found (eSpeak engine may not work)"
  fi
else
  fail "Failed to check TTS runtime payload on device (SSH error)"
fi

# Ensure the replacement Move script exists and is executable
ssh_root_with_retry "chmod +x /data/UserData/schwung/shim-entrypoint.sh" || fail "Failed to set entrypoint permissions"
if [ "$boot_selector_state" = "full" ]; then
  ssh_root_with_retry "chmod +x /data/UserData/schwung/schwung-entry.sh" || fail "Failed to set entry permissions"
fi

# Install schwung-heal as setuid root. This is the only privileged code
# path on the device for ableton-context callers (entrypoint, schwung-
# manager) to refresh /usr/lib/schwung-shim.so and /opt/move/Move when
# they drift. Hardcoded paths, no CLI input — see src/schwung-heal.c.
iecho "[heal] Installing schwung-heal setuid helper..."
if ssh_ableton_with_retry "test -f /data/UserData/schwung/bin/schwung-heal"; then
  ssh_root_with_retry "chown root:root /data/UserData/schwung/bin/schwung-heal && chmod 4755 /data/UserData/schwung/bin/schwung-heal" || fail "Failed to set schwung-heal setuid"
  ssh_root_with_retry "test -u /data/UserData/schwung/bin/schwung-heal" || fail "schwung-heal setuid bit missing after install"
  iecho "[heal] schwung-heal setuid bit set"
else
  iecho "[heal] WARNING: /data/UserData/schwung/bin/schwung-heal not found in payload — self-heal will not work"
fi

# Backup original only once, and only if current Move exists
# IMPORTANT: Use mv (not cp) on root partition — it's nearly full (~460MB, <25MB free).
# Never create extra copies of large files under /opt/move/ or anywhere on /.
if $ssh_root "test ! -f /opt/move/MoveOriginal" 2>/dev/null; then
  ssh_root_with_retry "test -f /opt/move/Move" || fail "Missing /opt/move/Move; refusing to proceed"
  ssh_root_with_retry "mv /opt/move/Move /opt/move/MoveOriginal" || fail "Failed to backup original Move"
  ssh_ableton_with_retry "cp /opt/move/MoveOriginal ~/" || true
elif ! $ssh_root "test -f /opt/move/MoveOriginal" 2>/dev/null; then
  fail "Failed to verify /opt/move/MoveOriginal on device (SSH error)"
fi

# Install the shimmed Move entrypoint
ssh_root_with_retry "cp /data/UserData/schwung/shim-entrypoint.sh /opt/move/Move" || fail "Failed to install shim entrypoint"

# Restore stock MoveWebService if previously wrapped (pre-0.9.2 cleanup)
web_svc_path=$($ssh_root "grep 'service_path=' /etc/init.d/move-web-service 2>/dev/null | head -n 1 | sed 's/.*service_path=//' | tr -d '[:space:]'" 2>/dev/null || echo "")
if [ -n "$web_svc_path" ] && $ssh_root "test -f ${web_svc_path}Original" 2>/dev/null; then
  qecho "Restoring stock MoveWebService..."
  ssh_root_with_retry "killall MoveWebService MoveWebServiceOriginal 2>/dev/null; sleep 1; cp ${web_svc_path}Original $web_svc_path && chmod +x $web_svc_path" || echo "Warning: Failed to restore MoveWebService"
fi

# Remove web shim symlink (no longer used)
ssh_root_with_retry "rm -f /usr/lib/schwung-web-shim.so" || true

# Create feature configuration file
qecho ""
qecho "Configuring features..."
ssh_ableton_with_retry "mkdir -p /data/UserData/schwung/config" || true

# Link Audio enabled by default (harmless on 1.x, activates on 2.0+ with Link)
link_audio_val="true"

# Read existing features.json from device (if any) to preserve user settings
existing_features=$(ssh_ableton_with_retry "cat /data/UserData/schwung/config/features.json 2>/dev/null" || echo "")

# Helper: extract a JSON bool value from existing config, with fallback
get_existing_feature() {
    local key="$1"
    local fallback="$2"
    if [ -n "$existing_features" ]; then
        local val=$(echo "$existing_features" | grep "\"$key\"" | grep -o 'true\|false' | head -1)
        if [ -n "$val" ]; then
            echo "$val"
            return
        fi
    fi
    echo "$fallback"
}

# Determine feature values: CLI flags override, otherwise preserve existing, otherwise default
if [ "$disable_shadow_ui" = true ]; then
    shadow_ui_val="false"
else
    shadow_ui_val=$(get_existing_feature "shadow_ui_enabled" "true")
fi

existing_link_audio=$(get_existing_feature "link_audio_enabled" "$link_audio_val")
existing_display_mirror=$(get_existing_feature "display_mirror_enabled" "false")
existing_ext_midi_remap=$(get_existing_feature "ext_midi_remap_enabled" "true")
# "Stay in Schwung" (Global Settings -> Display -> Track Tap). Preserved across
# installs: this file is REWRITTEN from the keys listed below, so a key that is
# not carried over here is silently reset to its default on every deploy.
existing_stay_in_shadow=$(get_existing_feature "stay_in_shadow" "true")

# Shadow UI trigger: prefer the new "shadow_ui_trigger" string key. If only the
# legacy bool "long_press_shadow" exists, migrate (true→both, false→shift_vol).
existing_trigger=""
if [ -n "$existing_features" ]; then
    existing_trigger=$(echo "$existing_features" | grep -o '"shadow_ui_trigger"[[:space:]]*:[[:space:]]*"[a-z_]*"' | grep -o '"[a-z_]*"$' | tr -d '"' | head -1 || true)
fi
if [ -z "$existing_trigger" ]; then
    legacy_long_press=$(get_existing_feature "long_press_shadow" "")
    if [ "$legacy_long_press" = "false" ]; then
        existing_trigger="shift_vol"
    else
        existing_trigger="both"
    fi
fi

# Carry over every OTHER key the existing file holds.
#
# This file is REWRITTEN from the keys named above, so until now a key that was
# not on that list was silently reset to its default on every single deploy.
# That was not hypothetical and it was not one key: set_pages_enabled,
# midi_indicator_enabled, skipback_require_volume, skipback_seconds,
# recall_quantize, metronome_mode and metronome_level are all written to this
# file by features_json_set() in src/shadow/shadow_ui.c and none of them were
# listed, so all seven reverted whenever the user installed an update. The
# symptom is a settings page that has quietly gone back to its defaults after
# an upgrade -- which reads as "the update reset my settings" rather than as a
# bug in the installer, and so never gets reported as one.
#
# Enumerating the missing keys would fix it once and re-break it the next time
# somebody adds a setting, which is exactly how it got to seven. So the rule is
# inverted: the block above owns the keys the INSTALLER decides (it can be
# overridden by a CLI flag, or migrated from a legacy name), and everything else
# in the file is preserved verbatim without the installer needing to know what
# it is. A new setting is carried across from the day it is first written.
#
# sed rather than a JSON parser because this runs on whatever the user's Mac
# has; the file is written by features_json_set() one key per line, which is
# what makes a line-oriented pass sufficient here.
managed_keys="shadow_ui_enabled link_audio_enabled display_mirror_enabled ext_midi_remap_enabled shadow_ui_trigger stay_in_shadow long_press_shadow"
carried_features=""
if [ -n "$existing_features" ]; then
    while IFS= read -r line; do
        # _-prefixed: this block is a plain run of statements in the installer's
        # own scope, so a generic `key` here would clobber the caller's.
        _fkey=$(echo "$line" | sed -n 's/^[[:space:]]*"\([A-Za-z0-9_]*\)"[[:space:]]*:.*/\1/p')
        [ -z "$_fkey" ] && continue
        case " $managed_keys " in *" $_fkey "*) continue ;; esac
        # Normalise: strip a trailing comma, keep the value exactly as written.
        _fentry=$(echo "$line" | sed 's/^[[:space:]]*//; s/,[[:space:]]*$//')
        carried_features="$carried_features,
  $_fentry"
    done <<< "$existing_features"
fi

# Build features.json content
features_json="{
  \"shadow_ui_enabled\": $shadow_ui_val,
  \"link_audio_enabled\": $existing_link_audio,
  \"display_mirror_enabled\": $existing_display_mirror,
  \"ext_midi_remap_enabled\": $existing_ext_midi_remap,
  \"shadow_ui_trigger\": \"$existing_trigger\",
  \"stay_in_shadow\": $existing_stay_in_shadow$carried_features
}"

# Write features.json
ssh_ableton_with_retry "cat > /data/UserData/schwung/config/features.json << 'EOF'
$features_json
EOF" || echo "Warning: Failed to create features.json"

# Create screen reader state file if --enable-screen-reader was passed
if [ "$enable_screen_reader" = true ]; then
    if [ "$screen_reader_runtime_available" = true ]; then
      qecho "Enabling screen reader..."
      ssh_ableton_with_retry "echo '1' > /data/UserData/schwung/config/screen_reader_state.txt" || true
    else
      iecho "Screen reader requested, but this build does not include TTS runtime support."
      enable_screen_reader=false
    fi
fi

if [ "$quiet_mode" = false ]; then
    echo "Features configured:"
    echo "  Shadow UI: $([ "$shadow_ui_val" = "true" ] && echo "enabled" || echo "disabled")"
    echo "  Screen Reader: $([ "$enable_screen_reader" = true ] && echo "enabled" || echo "disabled (toggle with Shift+Menu)")"
fi

# Optional: Install modules from the Module Store (before restart so they're available immediately)
echo
install_mode=""
deleted_modules=$(echo "$deleted_modules" | xargs)  # trim whitespace

if [ "$disable_shadow_ui" = true ]; then
    echo "Skipping module installation (shadow UI disabled)"
    skip_modules=true
elif [ "$skip_modules" = true ]; then
    echo "Skipping module installation (--skip-modules)"
elif [ -n "$deleted_modules" ]; then
    # Migration happened - offer three choices
    echo "Module installation options:"
    echo "  (a) Install ALL available modules"
    echo "  (m) Install only MIGRATED modules: $deleted_modules"
    echo "  (n) Install NONE (use Module Store later)"
    echo
    printf "Choice [a/m/N]: "
    read -r install_choice </dev/tty
    case "$install_choice" in
        a|A) install_mode="all" ;;
        m|M) install_mode="missing" ;;
        *) install_mode="" ;;
    esac
else
    # No migration - offer yes/no for all
    echo "Would you like to install all available modules from the Module Store?"
    echo "(Sound Generators, Audio FX, MIDI FX, and Utilities)"
    printf "Install modules? [y/N] "
    read -r install_choice </dev/tty
    if [ "$install_choice" = "y" ] || [ "$install_choice" = "Y" ]; then
        install_mode="all"
    fi
fi

if [ -n "$install_mode" ]; then
    echo
    echo "Fetching module catalog..."
    catalog_url="https://raw.githubusercontent.com/charlesvestal/schwung/main/module-catalog.json"
    catalog=$(curl -fsSL "$catalog_url") || { echo "Failed to fetch module catalog"; exit 1; }

    # Parse catalog with awk (no Python needed, works on Windows Git Bash)
    echo "$catalog" | awk '
BEGIN { id=""; name=""; repo=""; asset=""; ctype="" }
/"id":/ { gsub(/.*"id": *"|".*/, ""); id=$0 }
/"name":/ { gsub(/.*"name": *"|".*/, ""); name=$0 }
/"github_repo":/ { gsub(/.*"github_repo": *"|".*/, ""); repo=$0 }
/"asset_name":/ { gsub(/.*"asset_name": *"|".*/, ""); asset=$0 }
/"component_type":/ { gsub(/.*"component_type": *"|".*/, ""); ctype=$0 }
/\}/ {
  if (length(id) > 0 && length(repo) > 0 && length(asset) > 0) {
    if (ctype == "sound_generator") subdir = "sound_generators"
    else if (ctype == "audio_fx") subdir = "audio_fx"
    else if (ctype == "midi_fx") subdir = "midi_fx"
    else if (ctype == "utility") subdir = "utilities"
    else if (ctype == "overtake") subdir = "overtake"
    else if (ctype == "tool") subdir = "tools"
    else subdir = "other"
    print id "|" repo "|" asset "|" name "|" subdir
  }
  id=""; name=""; repo=""; asset=""; ctype=""
}
' | while IFS='|' read -r id repo asset name subdir; do
        # If mode is "missing", only install modules that were deleted
        if [ "$install_mode" = "missing" ]; then
            case " $deleted_modules " in
                *" $id "*) ;;  # Module was deleted, continue to install
                *) continue ;; # Module wasn't deleted, skip
            esac
        fi

        echo
        if [ -n "$subdir" ]; then
            dest="modules/$subdir"
            echo "Installing $name ($id) to $dest/..."
        else
            dest="modules"
            echo "Installing $name ($id)..."
        fi
        url="https://github.com/${repo}/releases/latest/download/${asset}"
        if curl -fsSLO "$url"; then
            # Use retry for scp/ssh because Windows mDNS can be flaky
            if scp_with_retry "$asset" "$username@$hostname:./schwung/"; then
                ssh_root_with_retry "cd /data/UserData/schwung && mkdir -p $dest && tar -xzf $asset -C $dest/ && rm $asset && chown -R ableton:users $dest/$id" || echo "  Warning: Failed to extract $name"
            else
                echo "  Warning: Failed to copy $name to device"
            fi
            rm -f "$asset"
            echo "  Installed: $name"
        else
            echo "  Failed to download $name (may not have a release yet)"
        fi
    done

    echo
    echo "========================================"
    echo "Module Installation Complete"
    echo "========================================"
fi

# Offer to copy assets for modules that need them (skip if --skip-modules was used)
if [ "$skip_modules" = false ]; then
    echo
    echo "Some modules require or benefit from additional assets:"
    echo "  - Mini-JV: ROM files + optional SR-JV80 expansions"
    echo "  - SF2: SoundFont files (.sf2)"
    echo "  - Dexed: Additional .syx patch banks (optional - defaults included)"
    echo "  - NAM: .nam model files (free models at tonehunt.org and tone3000.com)"
    echo "  - REX Player: .rx2/.rex loop files (created with Propellerhead ReCycle)"
    echo "  - HUSH ONE: .vstpreset or .bassline presets (TAL-BassLine-101 format)"
    echo "  - CLAP: .clap audio effect plugins (ARM64 Linux)"
    echo "  - Osirus: Virus ROM files (.mid or .BIN)"
    echo
    printf "Would you like to copy assets to your Move now? (y/N): "
    read -r copy_assets </dev/tty
else
    copy_assets="n"
fi

if [ "$copy_assets" = "y" ] || [ "$copy_assets" = "Y" ]; then
    echo
    echo "═══════════════════════════════════════════════════════════════════════════════"
    echo "  Asset Copy"
    echo "═══════════════════════════════════════════════════════════════════════════════"

    # Track if any copy failed
    asset_copy_failed=false

    # JV880 ROMs
    echo
    echo "Mini-JV ROMs: Enter the folder containing your JV880 ROM files."
    echo "Expected structure:"
    echo "  your_folder/"
    echo "    jv880_rom1.bin"
    echo "    jv880_rom2.bin        (must be v1.0.0)"
    echo "    jv880_waverom1.bin"
    echo "    jv880_waverom2.bin"
    echo "    jv880_nvram.bin"
    echo "    expansions/           (optional SR-JV80 expansion .bin files)"
    echo
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r rom_path </dev/tty

    if [ -n "$rom_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        rom_path=$(echo "$rom_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$rom_path" ]; then
            rom_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/minijv/roms" || true
            for rom in jv880_rom1.bin jv880_rom2.bin jv880_waverom1.bin jv880_waverom2.bin jv880_nvram.bin; do
                if [ -f "$rom_path/$rom" ]; then
                    echo "  Copying $rom..."
                    if scp_with_retry "$rom_path/$rom" "$username@$hostname:./schwung/modules/sound_generators/minijv/roms/"; then
                        rom_count=$((rom_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            # Copy expansion ROMs if present
            if [ -d "$rom_path/expansions" ]; then
                exp_count=0
                ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/minijv/roms/expansions" || true
                for exp in "$rom_path/expansions"/*.bin "$rom_path/expansions"/*.BIN; do
                    if [ -f "$exp" ]; then
                        echo "  Copying expansion: $(basename "$exp")..."
                        if scp_with_retry "$exp" "$username@$hostname:./schwung/modules/sound_generators/minijv/roms/expansions/"; then
                            exp_count=$((exp_count + 1))
                        else
                            asset_copy_failed=true
                        fi
                    fi
                done
                if [ $exp_count -gt 0 ]; then
                    echo "  Copied $exp_count expansion ROM(s)"
                fi
            fi
            if [ $rom_count -gt 0 ]; then
                echo "  Copied $rom_count base ROM file(s)"
            else
                echo "  No ROM files found in $rom_path"
            fi
        else
            echo "  Directory not found: $rom_path"
        fi
    fi

    # SoundFonts
    echo
    echo "SF2 SoundFonts: Enter the folder containing your .sf2 files."
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r sf2_path </dev/tty

    if [ -n "$sf2_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        sf2_path=$(echo "$sf2_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$sf2_path" ]; then
            sf2_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/sf2/soundfonts" || true
            for sf2 in "$sf2_path"/*.sf2 "$sf2_path"/*.SF2; do
                if [ -f "$sf2" ]; then
                    echo "  Copying $(basename "$sf2")..."
                    if scp_with_retry "$sf2" "$username@$hostname:./schwung/modules/sound_generators/sf2/soundfonts/"; then
                        sf2_count=$((sf2_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $sf2_count -gt 0 ]; then
                echo "  Copied $sf2_count SoundFont file(s)"
            else
                echo "  No .sf2 files found in $sf2_path"
            fi
        else
            echo "  Directory not found: $sf2_path"
        fi
    fi

    # DX7 patches
    echo
    echo "Dexed (DX7): Enter the folder containing your .syx patch banks."
    echo "(Defaults are included - this adds additional banks. Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r syx_path </dev/tty

    if [ -n "$syx_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        syx_path=$(echo "$syx_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$syx_path" ]; then
            syx_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/dexed/banks" || true
            for syx in "$syx_path"/*.syx "$syx_path"/*.SYX; do
                if [ -f "$syx" ]; then
                    echo "  Copying $(basename "$syx")..."
                    if scp_with_retry "$syx" "$username@$hostname:./schwung/modules/sound_generators/dexed/banks/"; then
                        syx_count=$((syx_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $syx_count -gt 0 ]; then
                echo "  Copied $syx_count patch bank(s)"
            else
                echo "  No .syx files found in $syx_path"
            fi
        else
            echo "  Directory not found: $syx_path"
        fi
    fi

    # REX loops
    echo
    echo "REX Player: Enter the folder containing your .rx2/.rex loop files."
    echo "Free loops available at: https://rhythm-lab.com/breakbeats/"
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r rex_path </dev/tty

    if [ -n "$rex_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        rex_path=$(echo "$rex_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$rex_path" ]; then
            rex_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/rex/loops" || true
            for rex in "$rex_path"/*.rx2 "$rex_path"/*.RX2 "$rex_path"/*.rex "$rex_path"/*.REX "$rex_path"/*.rcy "$rex_path"/*.RCY; do
                if [ -f "$rex" ]; then
                    echo "  Copying $(basename "$rex")..."
                    if scp_with_retry "$rex" "$username@$hostname:./schwung/modules/sound_generators/rex/loops/"; then
                        rex_count=$((rex_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $rex_count -gt 0 ]; then
                echo "  Copied $rex_count REX loop(s)"
            else
                echo "  No .rx2/.rex files found in $rex_path"
            fi
        else
            echo "  Directory not found: $rex_path"
        fi
    fi

    # NAM models
    echo
    echo "NAM: Enter the folder containing your .nam model files."
    echo "Free models available at: https://tonehunt.org and https://tone3000.com"
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r nam_path </dev/tty

    if [ -n "$nam_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        nam_path=$(echo "$nam_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$nam_path" ]; then
            nam_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/audio_fx/nam/models" || true
            for nam in "$nam_path"/*.nam "$nam_path"/*.NAM; do
                if [ -f "$nam" ]; then
                    echo "  Copying $(basename "$nam")..."
                    if scp_with_retry "$nam" "$username@$hostname:./schwung/modules/audio_fx/nam/models/"; then
                        nam_count=$((nam_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $nam_count -gt 0 ]; then
                echo "  Copied $nam_count NAM model(s)"
            else
                echo "  No .nam files found in $nam_path"
            fi
        else
            echo "  Directory not found: $nam_path"
        fi
    fi

    # HUSH ONE presets
    echo
    echo "HUSH ONE: Enter the folder containing your .vstpreset or .bassline preset files."
    echo "(TAL-BassLine-101 format. Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r hush1_path </dev/tty

    if [ -n "$hush1_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        hush1_path=$(echo "$hush1_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$hush1_path" ]; then
            hush1_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/hush1/presets" || true
            for preset in "$hush1_path"/*.vstpreset "$hush1_path"/*.bassline "$hush1_path"/*.VSTPRESET "$hush1_path"/*.BASSLINE; do
                if [ -f "$preset" ]; then
                    echo "  Copying $(basename "$preset")..."
                    if scp_with_retry "$preset" "$username@$hostname:./schwung/modules/sound_generators/hush1/presets/"; then
                        hush1_count=$((hush1_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $hush1_count -gt 0 ]; then
                echo "  Copied $hush1_count preset file(s)"
            else
                echo "  No .vstpreset/.bassline files found in $hush1_path"
            fi
        else
            echo "  Directory not found: $hush1_path"
        fi
    fi

    # CLAP plugins
    echo
    echo "CLAP: Enter the folder containing your .clap audio effect plugins (ARM64 Linux)."
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r clap_path </dev/tty

    if [ -n "$clap_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        clap_path=$(echo "$clap_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$clap_path" ]; then
            clap_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/audio_fx/clap/plugins" || true
            for clap in "$clap_path"/*.clap "$clap_path"/*.CLAP; do
                if [ -f "$clap" ]; then
                    echo "  Copying $(basename "$clap")..."
                    if scp_with_retry "$clap" "$username@$hostname:./schwung/modules/audio_fx/clap/plugins/"; then
                        clap_count=$((clap_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $clap_count -gt 0 ]; then
                echo "  Copied $clap_count CLAP plugin(s)"
            else
                echo "  No .clap files found in $clap_path"
            fi
        else
            echo "  Directory not found: $clap_path"
        fi
    fi

    # Osirus ROMs
    echo
    echo "Osirus (Virus): Enter the folder containing your Virus ROM files."
    echo "Accepts .mid or .BIN ROM files."
    echo "(Press ENTER to skip)"
    printf "Enter or drag folder path: "
    read -r osirus_path </dev/tty

    if [ -n "$osirus_path" ]; then
        # Expand ~ to home directory and handle escaped spaces/quotes from drag-and-drop
        osirus_path=$(echo "$osirus_path" | sed "s|^~|$HOME|" | sed "s/\\\\ / /g; s/\\\\'/'/g" | sed "s/^['\"]//;s/['\"]$//")
        if [ -d "$osirus_path" ]; then
            osirus_count=0
            ssh_ableton_with_retry "mkdir -p schwung/modules/sound_generators/osirus/roms" || true
            for rom in "$osirus_path"/*.mid "$osirus_path"/*.MID "$osirus_path"/*.bin "$osirus_path"/*.BIN; do
                if [ -f "$rom" ]; then
                    echo "  Copying $(basename "$rom")..."
                    if scp_with_retry "$rom" "$username@$hostname:./schwung/modules/sound_generators/osirus/roms/"; then
                        osirus_count=$((osirus_count + 1))
                    else
                        asset_copy_failed=true
                    fi
                fi
            done
            if [ $osirus_count -gt 0 ]; then
                echo "  Copied $osirus_count Virus ROM file(s)"
            else
                echo "  No .mid/.bin ROM files found in $osirus_path"
            fi
        else
            echo "  Directory not found: $osirus_path"
        fi
    fi

    echo
    if [ "$asset_copy_failed" = true ]; then
        echo "Asset copy completed with some errors. You may need to copy failed files manually."
    else
        echo "Asset copy complete."
    fi
    if [ -z "$install_mode" ]; then
        echo "Note: Install the modules via the Module Store to use these assets."
    fi
fi

# Deploy track presets to UserLibrary/Schwung subfolder
qecho "Installing track presets..."
ssh_ableton_with_retry "mkdir -p '/data/UserData/UserLibrary/Track Presets/Schwung'" || true
ssh_ableton_with_retry "cp /data/UserData/schwung/presets/track_presets/*.json '/data/UserData/UserLibrary/Track Presets/Schwung/' 2>/dev/null" || true
# Clean up old underscore-named presets from root Track Presets folder
ssh_ableton_with_retry "rm -f '/data/UserData/UserLibrary/Track Presets/ME_Slot_'*.json" || true

# Fetch fresh Move Manual on the installing computer and deploy to device cache
qecho "Fetching Move Manual..."
if [ -f "scripts/fetch_move_manual.sh" ] && scripts/fetch_move_manual.sh 2>/dev/null && [ -f ".cache/move_manual.json" ]; then
    ssh_ableton_with_retry "mkdir -p /data/UserData/schwung/cache" || true
    scp_with_retry ".cache/move_manual.json" "$username@$hostname:./schwung/cache/move_manual.json" || true
    qecho "Move Manual deployed ($(wc -c < .cache/move_manual.json | tr -d ' ') bytes)"
else
    qecho "Manual fetch skipped (requires node + curl)"
fi

# Install JACK shadow driver to RNBO lib path (where jackd looks for drivers)
echo "  Setting up JACK shadow driver symlinks..."
ssh_ableton_with_retry "mkdir -p /data/UserData/rnbo/lib/jack && \
    ln -sf /data/UserData/schwung/lib/jack/jack_shadow.so /data/UserData/rnbo/lib/jack/jack_shadow.so" || true

# Install display_ctl to RNBO scripts path (used by RNBO Runner module)
ssh_ableton_with_retry "mkdir -p /data/UserData/rnbo/scripts && \
    ln -sf /data/UserData/schwung/bin/display_ctl /data/UserData/rnbo/scripts/display_ctl" || true

# Install RNBO shadow config (used by RNBO Runner to launch without its own JACK)
ssh_ableton_with_retry "mkdir -p /data/UserData/rnbo/config && \
    ln -sf /data/UserData/schwung/modules/overtake/rnbo-runner/control-startup-shadow.json \
    /data/UserData/rnbo/config/control-startup-shadow.json" || true

# Enable RNBO MIDI auto-connect (required for pad MIDI to reach patcher instances)
ssh_ableton_with_retry "python3 -c \"
import json, os
p='/data/UserData/.config/rnbo/runner.json'
if os.path.exists(p):
    with open(p) as f: cfg=json.load(f)
    if not cfg.get('instance_auto_connect_midi'):
        cfg['instance_auto_connect_midi']=True
        with open(p,'w') as f: json.dump(cfg,f,indent=4)
\"" || true

# Fix ownership of all files under UserData.
# The shim runs as root (setuid), so any files it creates (recordings, config,
# skipback, sets, etc.) end up root-owned. Move's UI runs as ableton and can't
# see root-owned files. Fix everything we touch.
qecho "Fixing file ownership..."
ssh_root_with_retry "chown -R ableton:users /data/UserData/schwung" || true
ssh_root_with_retry "chown -R ableton:users '/data/UserData/UserLibrary/Samples/Schwung' 2>/dev/null" || true
ssh_root_with_retry "chown -R ableton:users '/data/UserData/UserLibrary/Track Presets/Schwung' 2>/dev/null" || true
# Restore setuid on shim (chown clears it)
ssh_root_with_retry "chmod u+s /data/UserData/schwung/schwung-shim.so" || true

# Restore root:root + setuid on schwung-heal helper. The chown -R above
# changes its owner from root to ableton, which clears the setuid bit;
# without it the helper can't escalate when invoked from the entrypoint
# or schwung-manager (both run as ableton). Must come AFTER the chown.
if ssh_ableton_with_retry "test -f /data/UserData/schwung/bin/schwung-heal"; then
  ssh_root_with_retry "chown root:root /data/UserData/schwung/bin/schwung-heal && chmod 4755 /data/UserData/schwung/bin/schwung-heal" || fail "Failed to set schwung-heal setuid (post-chown restore)"
  ssh_root_with_retry "test -u /data/UserData/schwung/bin/schwung-heal" || fail "schwung-heal setuid bit missing after restore"
  iecho "[heal] schwung-heal setuid bit restored after recursive chown"
fi

qecho ""
iecho "Rebooting Move (~30-45s)..."

# Truncate oversized logs (cleanup for pre-0.9.6 installs with runaway logging)
# in-place before reboot — keep the same inode so any open FILE* survives.
ssh_root_with_retry "for f in /data/UserData/schwung/schwung-manager.log /data/UserData/schwung/debug.log; do if [ -f \"\$f\" ]; then sz=\$(wc -c < \"\$f\" 2>/dev/null || echo 0); if [ \"\$sz\" -gt 102400 ]; then tail -c 102400 \"\$f\" > \"\$f.keep\" && dd if=\"\$f.keep\" of=\"\$f\" conv=notrunc bs=102400 count=1 2>/dev/null && kept_sz=\$(wc -c < \"\$f.keep\") && truncate -s \"\$kept_sz\" \"\$f\" && rm -f \"\$f.keep\"; fi; fi; done" || true

# Reboot. We previously did /etc/init.d/move stop && start with a su+nohup
# fallback when init failed, but the fallback produced an orphaned process
# that froze the device every time, requiring a hard power cycle. A real
# reboot re-runs init from scratch and reliably loads the new shim — same
# thing users were doing manually anyway.
ssh_ableton_with_retry "test -x /opt/move/Move" || fail "Missing /opt/move/Move"
# The shim-mapped check assumes the device boots Schwung — false when the boot
# selector's default is a third-party target (the device then boots that
# target, no MoveOriginal, no shim, and the check reports a phantom failure;
# hit in the field with default=dronage). Payload verification happened above;
# skip the shim probe and say why.
# Pre-selector payloads do not create boot-targets/default.  With pipefail,
# the expected non-zero `head` status must not abort the installer here.
boot_default=$($ssh_ableton "head -n 1 /data/UserData/boot-targets/default 2>/dev/null" 2>/dev/null | tr -d '[:space:]' || true)
if [ -n "$boot_default" ] && [ "$boot_default" != "schwung" ]; then
  iecho "Boot default is '$boot_default' (not Schwung) — rebooting without the shim check."
  iecho "  The update is installed; it activates next time Schwung boots."
  ssh_root_with_retry "reboot" || true
else
  reboot_and_wait_for_shim "Move came back up but the new shim isn't mapped — install incomplete?"
fi
qecho "  Web UI available at http://move.local:7700"

iecho ""
iecho "Installation complete!"

# Concise output in quiet mode (screen reader friendly)
if [ "$quiet_mode" = true ]; then
    iecho ""
    iecho "Screen reader enabled. Press Shift+Menu on Move to toggle on/off."
    iecho "Visit http://move.local for web interface."
else
    # Verbose output for visual users
    echo
    echo "Schwung is now installed with the modular plugin system."
    echo "Modules are located in: /data/UserData/schwung/modules/"
    echo

    # Show active features
    if [ "$disable_shadow_ui" = false ]; then
        echo "Active features:"
        echo "  Shift+Vol+Track or Shift+Menu: Access slot configurations and Master FX"
        echo
    fi

    # Show screen reader shortcut based on shadow UI state
    if [ "$disable_shadow_ui" = true ]; then
        echo "Screen Reader:"
        echo "  Shift+Menu: Toggle screen reader on/off"
        echo
    else
        echo "Screen Reader:"
        echo "  Toggle via Shadow UI settings menu"
        echo
    fi

    echo "Web Manager:"
    echo "  http://move.local:7700"
    echo
    echo "Logging commands:"
    echo "  Enable:  ssh ableton@move.local 'touch /data/UserData/schwung/debug_log_on'"
    echo "  Disable: ssh ableton@move.local 'rm -f /data/UserData/schwung/debug_log_on'"
    echo "  View:    ssh ableton@move.local 'tail -f /data/UserData/schwung/debug.log'"
    echo
fi
