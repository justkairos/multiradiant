# multiradiant

Co-op mapping for NetRadiant-Custom: several mappers edit the same map at the
same time, each in their own Radiant, and see each other's work in the 2D and
3D views as it happens.

**Download (Windows):** [multiradiant-win64.zip](https://github.com/justkairos/multiradiant/releases/latest/download/multiradiant-win64.zip). Unzip anywhere and run `START MULTIRADIANT.bat`.

This is a fork of [Garux/netradiant-custom](https://github.com/Garux/netradiant-custom).
Everything multiradiant-specific lives in `radiant/multiradiant.cpp` plus a
handful of small hooks (see "For developers" below). Outside a session Radiant
behaves exactly as before.

## Self-contained installs

Every multiradiant install is portable. It keeps all of its settings in a
`settings` folder next to `radiant.exe` and never writes to the per-user
settings folder that ordinary Radiant installs share
(`%APPDATA%\NetRadiantSettings` on Windows, `~/.netradiant` on Linux). Delete
the install folder and nothing is left behind.

On the first start of an install you are asked once whether to copy in the
settings of another Radiant. You can take the ones found in that shared
per-user folder ("Import those", only offered when it has any), pick the
folder of any other Radiant install, portable ones included ("Choose a Radiant
folder..."), or start clean ("Start fresh"). The source is only read. Settings
from a different Radiant version or fork may only partly apply.

To get that question again later, tick **MultiRadiant > Ask to import
settings from another Radiant on next start** and restart. Importing then
replaces this install's current settings.

Only if the install folder is not writable (a read-only location or an
AppImage) does it fall back to the shared per-user folder.

## Using it

Everything is in the **MultiRadiant** menu. All entries are normal Radiant
commands, so you can bind keys to them in the shortcuts editor.

### Starting a session

1. One mapper opens the map and picks **Host session...** (name, TCP port,
   optional password). The console prints the addresses the host can be
   reached on.
2. Everybody else picks **Join session...** and enters `address` or
   `address:port`. Their Radiant drops whatever map it had open (a copy is
   saved first, see "Files") and receives the host's map.

Connections are direct, Radiant to Radiant. There is no server in between, so
the host must be reachable: forward the TCP port (default 39100) on the
host's router, or put everybody on the same VPN (Tailscale, ZeroTier,
Hamachi, a LAN) and use the VPN address.

Everybody needs the same game selected in Radiant, and the same textures,
shaders and models installed, or they will see "shader not found" where the
others see textures. The host refuses a join from a different game.

The traffic is plain TCP and not encrypted. The password only keeps strangers
out of the session; use a VPN if the route between you is not trusted.

### What you see

- Other mappers' selections are outlined with a box in their colour, and the
  box follows live while they drag.
- Their camera is drawn as a small frustum in their colour. **Go to other
  mapper's camera** jumps your camera to theirs.
- Region claims are drawn as a box with a cross on its floor.
- The status bar and console report who joined, what was refused and why.

### Who may edit what

**Selection is ownership.** While you have something selected, nobody else
can select or change it. Selecting an entity also takes its brushes. If
someone else already holds an object, your click on it is undone and the
status bar says who has it. If two mappers grab the same object in the same
instant the host decides, and the loser's change is rolled back.

**Region claims.** Select something and pick **Claim region (bounds of
selection)**: the bounding box of the selection becomes yours. Others cannot
select, change, delete or create anything that reaches into the box. Claims of
different mappers cannot overlap. **Release my region claims** drops all of
yours; only the mapper who made a claim can release it, and claims of a
mapper who disconnects are released automatically. Key/value edits of group
entities such as worldspawn are not restricted by claims, because their
bounds cover half the map.

**Manual Texturing Only.** **Toggle Manual Texturing Only (selection)** marks
brushes and patches so that Find/Replace Textures skips them, whoever runs it.
Texturing them by hand still works. Any mapper can set or clear the mark,
regardless of who set it. **Select Manual Texturing Only objects** shows
which ones are marked. The marks live in the session; they are not written
into the .map file.

### Undo

In a session, undo and redo are per mapper: Ctrl+Z undoes *your* last
operation, not the last thing that happened to the map. If someone else has
changed or currently holds an object your undo would touch, that object is
skipped and the status bar says how many were skipped. Undo history starts
empty when a session starts and is cleared when it ends.

### Files: autosaves and the agreed checkpoint

Each mapper's Radiant writes into its own session folder:

- next to the map, in `<mapname>_multiradiant/`, if the map has a name, or
- in the install's `settings` folder under `<version>/multiradiant/<host's map name>/` if it
  is still `unnamed.map` (the usual case for someone who joined).

**Session info...** shows the exact path. In there:

| File | When |
| --- | --- |
| `autosave_<date>_<time>.map` | every 30 seconds while the map is changing; the newest 30 are kept |
| `disconnect_<date>_<time>.map` | the moment a session ends or the connection drops |
| `peerleft_<date>_<time>.map` | on the host, when a mapper drops |
| `desync_<date>_<time>.map` | if a mismatch with the host was detected, before it is repaired |
| `before_restore_<date>_<time>.map` | on the host, before a restore |
| `synced.map`, `synced_prev.map` | the last two states every mapper verified as identical |

Someone who joins also gets `multiradiant/prejoin/prejoin_<date>_<time>.map`
in the settings folder: the map they had open before joining.

Radiant's own autosave and the normal Save / Save As keep working; saving
your copy under a name does not take you out of the session. The interval
and number of rolling autosaves are the `MultiRadiantAutosaveSeconds` and
`MultiRadiantAutosaveKeep` keys in Radiant's `local.pref`.

**The agreed checkpoint.** Every 10 seconds, if anything changed, the host
sends a checksum of the whole map. Every mapper compares it with their own
copy. When all of them match, that state is "agreed": it is written to
`synced.map` on every machine (at most once a minute) and the host remembers
it. A mapper whose copy does not match saves a `desync_` copy and receives the
map again from the host. **Verify map + save agreed checkpoint now (host)**
runs a thorough version of this check immediately. **Restore last agreed
checkpoint (host)** throws away everything since the last agreed state, for
everybody, after autosaving the current map.

### Send builds to a server

**MultiRadiant > Send builds to...** uploads what a build produces to an FTP
server, for example the game server you test on. Enter the server address
(`host` or `host:port`), a directory, user name and password, tick the box at
the top, and use **Test connection** to check it.

From then on, every time a build started from this Radiant's Build menu
finishes, the files it wrote are uploaded: the map's `.bsp`, and any `.pk3`
written next to the map, in the game folder or in the engine folder (where
`q3map2 -pk3` puts `<map>_autopacked.pk3`). `.pk3` files go into the directory
you entered and `.bsp` files into its `maps/` subfolder, which is the layout a
game folder has; untick that option to put everything in one directory.
Missing directories are created. Each file is uploaded under a temporary
name and renamed when complete, so the server never sees half a file. The
status bar and console say what was sent or why it failed.

It works with or without a co-op session and is a setting of this install
only: whoever compiles is the one whose Radiant uploads. A build with several
steps (bsp, vis, light) uploads once, after the last step. With build
monitoring on, a build that fails, leaks or times out sends nothing. With it
off, Radiant can't see failures, so whatever `.bsp` the build left behind is
sent.

FTP is not encrypted: the password and the files travel in the clear. The
password is kept only until you close Radiant unless you tick "Remember the
password", which stores it unencrypted in this install's `settings` folder.
FTPS and SFTP are not supported.

### If the connection drops

Everybody keeps their copy of the map and can keep working alone. To
continue together, join again: the host's version replaces yours, so if you
made changes while disconnected that you want to keep, copy them out first
(your `disconnect_` and `prejoin_` files have them too).

If the host closes Radiant the session is over; whoever has the best copy
hosts a new one.

## Limits and known gaps

- Layers are not synchronised. Objects made by others land in your current
  layer.
- Only entities, brushes and patches are synchronised. Radiant's view state,
  filters, hidden objects and region mode are per mapper.
- **Misc > Refresh models** and anything else that makes Radiant reload the
  map takes a joined mapper out of the session (join again), and makes a host
  resend the map.
- Pre-agreeing region claims in a dialog before the session, and approving
  other mappers' claims, are not implemented: claims are first come, first
  served.
- Tested on Linux only so far, over loopback with and without artificial
  latency (see `regression_tests/multiradiant`). Not yet tested: Windows
  builds, real internet links, maps much larger than about 1500 objects,
  dragging individual vertices/edges/faces by mouse during a session.

## For developers

The model, in `radiant/multiradiant.cpp`:

- Every entity, brush and patch has a session-wide id. A "shadow" map holds
  the last synced state of each object: parent, map-format text, version.
- Radiant's undo system already knows when an operation ends and which
  objects it touched. `radiant/undo.cpp` reports both. After each operation
  the scene is diffed against the shadow; objects whose text changed, that
  are new, moved to another entity, or gone become records.
- Records the local mapper is not allowed to make (someone else's selection
  or claim, find/replace on a protected object) are reverted on the spot.
  The rest go to the host.
- The host checks each record against the object's version and the
  ownership rules, applies the accepted ones and relays them. For rejected
  ones it answers with the authoritative state of the object. Because one
  machine orders everything, there is nothing to merge.
- Objects are sent whole, as the same text the .map file would contain, and
  parsed with the regular map reader. Existing brushes and patches are
  updated in place, so selections and layer membership survive.
- A joining mapper gets all records as one snapshot. The periodic check
  compares an order-independent hash of all records.

Hooks outside that file:

- `radiant/undo.cpp`: reports changed objects, operation start/end, and
  routes undo/redo to the session while one is active.
- `radiant/map.cpp`: Save As replaces every scene node with a clone; the
  hooks around `Map_RenameAbsolute` carry the ids over.
- `radiant/mainframe.cpp`, `radiant/main.cpp`: menu, setup, teardown.
- `Makefile`: `radiant/multiradiant.o`, Qt5Network.

- `radiant/sendbuilds.cpp`: "Send builds to...", with hooks in `radiant/qe3.cpp`
  (build start) and `radiant/watchbsp.cpp` (build end).
- `radiant/environment.cpp`, `radiant/main.cpp`: settings always live in
  `settings/` inside the install; first-start import prompt.

Environment variables for testing: `MULTIRADIANT_SCRIPT=<file>` runs a
command script at startup, `MULTIRADIANT_LAG_MS=<n>` delays everything the
instance sends, `MULTIRADIANT_SETTINGS=<dir>` puts the settings somewhere else
so several instances of one install can run with separate profiles.

Protocol: length-prefixed frames over TCP, `QDataStream` payloads,
zlib-compressed above 512 bytes. Message types are the `MsgType` enum. The
protocol version is `c_protocol`; hosts refuse other versions.
