# Module services: a background process for a module

Status: design, approved 2026-12-10. Implemented on feat/module-services, not yet checked on a device. Builds on the
schwung-manager sign-in (`docs/plans/2026-12-10-manager-login-design.md`,
PR #747), and ships with it or after it, never before.

## Problem

A module sometimes needs a process that runs all the time: a sync service, a
network bridge, a watcher. Schwung has no supported way to start one. A module
has no autostart, and an init script on the root partition is wiped by Move
firmware updates. The one thing on `/data` that runs at boot is the boot
selector, so a third party (Pung Sync) registers its own boot target, makes it
the default, starts its service from it and then hands over to Schwung.

That costs users:

- an extra entry in the boot picker, and a boot default that is not `schwung`
- the sync silently stops when someone picks plain "Schwung"
- Schwung's installer skips its shim check when the default is not `schwung`
- any change to the selector or `boot.json` lands on someone else's boot chain

## Decision

A module declares a service in `module.json`, and schwung-manager starts,
limits and supervises it. The manager already runs at every boot, parses
`module.json` properly, knows about installs and uninstalls, and owns the web
UI where the switch lives.

Rejected:

- **The boot script scans `module.json` files and starts services.** JSON
  parsing in BusyBox shell is fragile, nothing restarts a crashed service, and
  an install or uninstall needs a reboot.
- **A registry like boot targets, started by the boot script.** Cleaner for
  the shell, but still no supervision.

## Security

Before sign-in, anyone on the network could already write files and install
modules through the manager, so a service starting on its own within a minute
would have made that worse. The sign-in closes the manager itself; these rules
make sure services add no new way in:

- A service starts automatically only for a module installed **through the
  manager**, on its first install.
- **An update that newly adds a service** records it as off. A routine update
  from a compromised author account cannot quietly add an always-on process.
- **A module that appears on disk any other way** is shown as "Service found,
  not enabled" and never started automatically. There is no background rescan.
- Enabling is a manager action: it needs sign-in from the network, and works
  from the device itself (an installer over SSH).
- Services run as `ableton`, never root.

## Design

### Declaring a service

```json
"service": { "exec": "service.sh" }
```

- `exec` is relative to the module folder, checked with `resolveBootExec`
  (the boot-target check), so it cannot point outside the folder.
- No arguments or other options. The script sets up anything else.

### Which services may run

`/data/UserData/schwung/services.json`, written only by schwung-manager:

```json
{ "pung": { "enabled": true } }
```

| Event | Result |
|---|---|
| First install through the manager, module declares a service | recorded on, started |
| Installed as a dependency of another module (`requires_modules`), first install or update | no record: "Service found, not enabled" |
| Update through the manager, the old version had no service, the new one has | recorded off; the module page says "This update adds a background service" with Enable |
| Update through the manager, service already recorded | keeps its setting; stopped before the files change, started after if on |
| Module with a service, no record (copied in, another installer) | "Service found, not enabled"; found when the manager starts or lists modules |
| User disables | stopped, stays off across reboots |
| User enables | recorded on, started |
| Uninstall | stopped, record removed |
| Module removed from disk by other means | stopped if running, record kept until uninstall or the user removes it |

### How a service runs

- Started by schwung-manager, as `ableton`, in its own session (`setsid`).
- Working directory: the module folder. Environment: a minimal `PATH`,
  `SCHWUNG_MODULE_DIR`, `SCHWUNG_MODULE_ID`.
- Limits, set by the manager, not the module: normal scheduling (never
  realtime), nice 10, CPU affinity cores 0-2 (core 3 is the audio callback's),
  idle I/O priority.
- stdout and stderr go to `/data/UserData/schwung/services/<id>.log`
  (append). Past 1 MB the manager cuts it to its last 256 KB.

### Supervision

- Exit code 0: finished on purpose, not restarted. State "exited".
- Any other exit, or a signal: restarted after 1 s, then 2, 4, ... up to 60 s.
- Five crashes in a row, each within 30 s of starting: state "failed", left
  alone until the user restarts it, toggles it, or the module is updated.
- A run longer than 5 minutes resets the backoff.
- Stop: SIGTERM to the process group, SIGKILL after 10 s.

### When the manager restarts

Services keep running (own session). The manager writes
`services/<id>.pid` and, on start, adopts a running service whose PID is alive
and whose `/proc/<pid>/cmdline` names the service's exec path, so a manager
update never starts a second copy. An adopted service is not the manager's
child, so its exit is noticed by checking every 2 seconds.

`restart-move.sh` does not restart the manager, so services keep running.

### Manager pages and API

- **Module page:** a "Background service" section: state (running since,
  stopped, exited, failed, not enabled, update adds a service), Enable or
  Disable, Restart, and the last 50 log lines.
- **System → Services:** every service with its state and restart count.
- **After install:** the message says the module runs a background service.
- **API**, behind sign-in from the network, open from the device:
  - `GET /api/services`
  - `POST /api/services/{id}/enable`, `/disable`, `/restart`

An installer working over SSH enables its service with one request on the
device:

```sh
wget -q -O /dev/null --post-data='' http://127.0.0.1:7700/api/services/<id>/enable
```

### Pung

Once this ships, Pung can declare `service` in its tool's `module.json`, drop
its boot target, and enable the service from its installer as above. Charles
tells Rainer when it is released, not before.

## Testing

Go:

- parsing and path checks for the `service` block
- the `services.json` rules in the table above
- supervision with real throwaway scripts and a fake clock: exit 0 not
  restarted, backoff, crash loop to failed, backoff reset after a long run,
  stop escalates TERM to KILL, adoption by PID file, log trimming
- the limits read back from `/proc` (Linux only, so CI; skipped on a Mac)
- the API handlers and the module-page states

A test module, `tests/fixtures/service-module/` (not shipped): a service that
writes a heartbeat line every second.

On a Move:

- installs and runs as `ableton`, nice 10, cores 0-2
- survives `restart-move.sh`; a manager restart adopts it, no second copy
- Disable and uninstall stop it
- a crash-looping version ends as failed
- an update that adds a service starts it off
- enabling from the device with `wget` works without sign-in

## Docs

`docs/MODULES.md` (Background services: the block, the environment, the
limits, exit 0, logs, enabling from an installer, never realtime),
`docs/BOOT_TARGETS.md` (use a service, not a boot target, for a background
process), `CLAUDE.md` (a bullet), and the manual.
