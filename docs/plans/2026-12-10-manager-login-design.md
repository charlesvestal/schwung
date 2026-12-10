# schwung-manager login: reuse Move Manager's sign-in

Status: design, approved 2026-12-10. Not implemented.

## Problem

schwung-manager (port 7700) has no login. Its CSRF protection stops other
websites from driving it through a user's browser, but anyone on the same
network can talk to it directly and:

- upload, rename and delete files anywhere under `/data/UserData` (`/files/*`)
- install a module from any URL (`POST /modules/install-custom`)
- change the boot default (`POST /boot/default`)

Together these let anyone on the network run code on the Move: drop in a boot
target and make it the default, or install a module the user later loads. The
planned module services feature would make that faster still, so this comes
first.

## Decision

Use Move Manager's own sign-in instead of adding a password.

Move Manager (port 80) signs a browser in with a 6-digit code shown on the
Move's screen and stores a cookie. schwung-manager accepts that same cookie, and
can run the same code flow itself. No password is stored, there is no default
password, and there is nothing to reset.

Rejected:

- **Default password "schwung" with a forced change on first login.** Every
  device stays open to anyone who knows the default until its owner first logs
  in.
- **Our own code-on-screen flow.** Same user experience as Move's, but more to
  build and a second sign-in to keep track of.

## Move Manager's sign-in, measured

On Move 2.2.0b1, 2026-12-10:

| | |
|---|---|
| Request a code | `POST http://move.local/api/v1/challenge`: 200, and the code appears on the Move's screen |
| Submit it | `POST /api/v1/challenge-response`, JSON `{"secret":"<6 digits>"}`: 200 with `{"token":"<64 hex>"}`, and an `X-Retries-Left` header |
| The cookie | `Ableton-Challenge-Response-Token=<token>; path=/; HttpOnly; SameSite=Strict; Max-Age=2592000` (30 days, no `Domain`) |
| Check a token | `GET /api/v1/system/version` with the cookie, or with an `Ableton-Challenge-Response-Token: <token>` header: 200 when valid, 401 when not |
| No token | every `/api/v1/*` path answers 401, including unknown ones |

Browsers do not separate cookies by port, so a cookie set by `move.local`
is also sent to `move.local:7700`. It belongs to the host name in the address
bar: a cookie set at `move.local` is not sent to `192.168.x.y:7700`.

## Design

### Checking a request

New middleware in `schwung-manager/middleware/` wraps every route.

1. **Exempt:**
   - requests from the device itself (`127.0.0.1` / `::1`): the shadow UI, the
     manager's own calls, and anything running on the Move, which already has
     the files anyway;
   - the login page, its form posts, and the static files it uses.
2. **Token:** taken from the `Ableton-Challenge-Response-Token` cookie, or from
   the header of the same name (for scripts).
3. **Valid:** schwung-manager forwards the token to
   `GET http://127.0.0.1/api/v1/system/version`.
   - 200: allowed. Remember it for 5 minutes.
   - 401: not signed in. Forget any remembered answer for that token.
   - Anything else (no answer, timeout, another status): Move's API is not
     answering the way we expect. Show the "can't check sign-in" page (below).
4. **Not signed in:** a browser request is redirected to `/login?next=<path>`.
   An API request (`/api/*`, or with the header set) gets 401 JSON.

The remembered answers live in memory, keyed by a hash of the token, with a
size cap so a flood of bad tokens cannot grow it.

### The login page

- One button: **Show code on Move**. It posts to the manager, which calls
  Move's `/api/v1/challenge`.
- Then a field for the 6 digits. The manager posts them to
  `/api/v1/challenge-response`, shows the remaining attempts from
  `X-Retries-Left` on a wrong code, and on success sets the same cookie with the
  same attributes and redirects to `next`.
- After that the user is signed in to both managers.
- Plain HTML forms, no JavaScript required, labelled for screen readers.

**Links from other sites.** With `SameSite=Strict`, the first request from a
link on another site (for example the catalog site's install buttons) arrives
without the cookie. Before showing the code button, the login page reloads
itself once from the manager's own address. That request is same-site and
carries the cookie, so a signed-in user goes straight on. A marker in the query
string stops it reloading more than once.

`next` must be a path on this manager (starts with `/`, not `//`), so the login
page cannot be used to redirect elsewhere.

### Getting Schwung's screen out of the way

Once Move has accepted the request for a code, the manager writes
`open_tool_cmd = 2`. Move keeps the code on its screen, so it is there once
Schwung's screen is gone. The shadow UI then parks a running Tool (a
`suspend_keeps_js` one with `suspendOvertakeMode`, any other with
`hideToolOvertake`), suspends an overtake module, or dismisses its own screen,
and announces "Showing Move's screen for a sign-in code". The shim raises the
shadow UI only for value 1.

`/login/challenge` needs no sign-in, so the screen is moved only after Move
says yes, and at most once every 30 seconds. Otherwise anyone on the network
could keep pulling Schwung's screen away.

### Escape hatch

If Move's API changes in a firmware update, nobody could sign in. So:

- `touch /data/UserData/schwung/manager_auth_off` over SSH turns the check off.
  Anyone with SSH already controls the device.
- While it is off, every page shows a banner saying the manager is open to
  anyone on the network.
- The "can't check sign-in" page explains this and names the file.

The file is checked on each request (a stat, cached for a few seconds), so no
restart is needed.

### What changes for users and tools

- **Signed in to Move Manager in the same browser:** no prompt.
- **Otherwise:** one code from the Move's screen, about once every 30 days per
  browser and host name.
- **The Connect screen and its QR code** open the manager by IP address, so
  those users do the code step once for that address.
- **Remote UI pages and their `/ws/remote-ui` socket** go through the same check
  in the browser.
- **Tools on the network** (installers, scripts) send the token as a header.
  They can get one with the same two Move calls.
- **Tools running on the Move** are exempt.
- **When Move's own program is not running** (another boot target), Move's API
  is not there, so the login cannot work. The "can't check sign-in" page covers
  it, and the escape hatch applies.

## Testing

Go tests with a fake Move API:

- a valid token allows a request; an invalid one redirects a browser and gives
  401 JSON to an API request
- the cookie and the header both work
- a remembered answer expires after 5 minutes; a 401 from Move clears it
- the remembered-answer store stays under its cap
- requests from the device are exempt; a forwarded header does not make a
  network request look local
- the login flow: challenge, wrong code (attempts shown), right code (cookie set
  with Move's attributes, redirect to `next`)
- `next` refuses anything that is not a local path
- the one-time reload for links from other sites, and that it cannot loop
- the escape hatch file turns the check off and shows the banner
- Move's API answering something other than 200 or 401 shows the
  "can't check sign-in" page

On the device:

- a fresh browser gets the login page; a code signs it in; Move Manager at
  `move.local` is then signed in too
- a browser already signed in to Move Manager goes straight in
- an install link from the catalog site works for a signed-in user
- opening by IP address asks for a code once
- the escape hatch works without a restart

## Docs

`CLAUDE.md` (Module Install / Update) and the manual
(`../schwung-catalog-site/manual.html`): how signing in works, and the escape
hatch. The Connect screen is unchanged: it shows the address, and the login
page explains the code.

## After this

Module services (a module declares a background service in `module.json`, and
schwung-manager starts and supervises it). Agreed constraints, to be written up
separately: no background rescan for modules installed outside the manager,
those show as "service found, not enabled"; an update that newly adds a service
starts with it off; services run as `ableton`.
