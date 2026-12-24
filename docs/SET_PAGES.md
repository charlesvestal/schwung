# Set Pages in Schwung Manager

The Set Pages editor (`schwung-manager/set_pages.go`) arranges Sets on the seven
inactive pages; the loaded page is read-only. It reads and writes the same
`set_pages/` files as `src/host/shadow_set_pages.c` and does not touch
`UserLibrary/Sets/`.

## Locking with the device

Both sides take an exclusive `flock` on `schwung/.set-pages.lock`:

- The device's switch thread takes it before it publishes the new page and
  holds it until the switch is recorded in `set_pages/pending_switch.txt`.
- The shim's constructor takes it again while it carries the switch out.
- The manager takes it for a load and for the whole of a save, and refuses
  both while `pending_switch.txt` exists.

Without that shared lock, a manager save that started during the device's
D-Bus save window still saw the target page as inactive: it moved the page's
Sets into `.manager-edit-*` while the device was restoring the same page, and
the next page change rewrote `xattrs.txt` without them.

The manager refuses a load or save while the device holds the lock, and the
device waits (in its background thread, never the MIDI thread) for a manager
save. A save whose revision no longer matches is rejected with
`pages changed; refresh and try again`.

## A switch moves folders only after Move has exited

Move saves its open song when it gets SIGTERM, and again about 10 s after it
loads a song, to whichever folder sits at that song's slot. The switch used to
move the folders and then restart Move, so a save in that window wrote the old
page's song into the new page's Set at the same slot (#764 -- three Sets lost
on one device; reproduced on hardware by switching back 4 s after a load).

The switch thread now saves via D-Bus, writes `pending_switch.txt`
(`OLD NEW PHASE`) and restarts Move. It moves nothing. The shim's constructor
runs `set_pages_apply_pending_switch()` before Move's `main()`, so the previous
Move has exited and the new one has not read `Sets/` yet. It only acts inside
`MoveOriginal`: `LD_PRELOAD` is inherited by every shell Move starts.

`PHASE` is rewritten before each step that cannot be repeated: 0 nothing moved,
1 old page's xattrs saved, 2 old page's folders stashed. A power cut mid-swap
resumes where it stopped; re-saving xattrs from a half-empty `Sets/` would drop
the slots of the Sets already stashed. The constructor runs before the host
callbacks exist, so this path uses no `host.*` call: `chown` and `mkdir -p` are
done in C, and log lines are held until `set_pages_init()`.
`tests/host/test_set_page_pending_switch.sh` runs the swap against a scratch
tree (Linux) and pins that the thread moves no folders.

## Metadata

`xattrs.txt` lines are `SET_ID ATTR VALUE`, matching what
`shadow_set_pages.c` writes. Only `user.song-index` is rewritten when a Set
changes slot; the other four Set-folder attributes are preserved.

Metadata is read per page and is tolerant of what a failed device move leaves
behind:

- A line with no matching Set directory is ignored and dropped when the page's
  `xattrs.txt` is regenerated on save.
- A Set directory with no slot line falls back to the `user.song-index` xattr,
  then to the first free slot on the page, and heals the metadata on save.
- A malformed line is ignored.

## Copies of the same Set

One Set can be on two pages, probably from page changes before 1.11 (#764). Every copy is
shown and can be moved, and the page lists which Sets have copies. The first
copy's `id` is its folder name; a further copy on an inactive page has the `id`
`folder/page`. A save refuses to put two copies on one page, because their
folders have the same name, and never deletes a copy.

## Revision and recovery

The snapshot's revision hashes `current_page.txt` plus file metadata (path,
mode, size, mtime) under each inactive stash, so a draft is rejected after any
change without reading every Set's contents.

A save stages every moved Set in `.manager-edit-*`, writes a journal plus new
`xattrs.txt`/`manifest.txt` files, then swaps the live files. If a move fails,
the manager reverses the moves and removes the staging directory when every
rename succeeds. The directory (and its recovery files) is left only when a
rollback rename failed; `readSetPages` then blocks further edits until it is
resolved.
