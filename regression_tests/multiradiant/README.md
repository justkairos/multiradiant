# multiradiant tests

These drive two or three real Radiant processes against each other and compare
what each of them ends up with.

Each instance runs a script given in `MULTIRADIANT_SCRIPT` (one command per
line; the interpreter is `class Script` at the bottom of
`radiant/multiradiant.cpp`). The commands go through the same code paths as the
UI: `paste` is clipboard paste, `move` is a selection translate inside an
undoable command, `delete` is the Delete key, `undo`/`redo` are Edit > Undo/Redo,
`cmd <Name>` runs any registered Radiant command. `touch`/`waitfile` let the
instances wait for each other, `dump` writes the synced state and `dumpscene`
writes what is really in the scene graph.

## Running

    xvfb-run -a ./run_all.sh

Requirements:

- a Linux build in `install/` (override with `MR_RADIANT=/path/to/radiant.x86_64`)
- three Radiant home directories `h1`, `h2`, `h3` under `$MR_HOMES`
  (default `/home/claude`) that have already been through the first-run
  dialogs (game = Quake 3, an engine path). Start Radiant once with
  `MULTIRADIANT_SETTINGS=$MR_HOMES/h1/.netradiant/`, click through, quit, then
  copy `h1` to `h2` and `h3`. (The harness sets that variable per instance.)
- `MR_BIGMAP`: any larger .map for the reconnect test (default: the
  `grabtex.map` Radiant offers to install into `baseq3/maps`)
- `MR_WORK`: scratch directory (default `/tmp/mr`)

## What is covered

- `test_ownership_undo.py`: join snapshot, selection ownership in both
  directions, region claims by host and by client, Manual Texturing Only vs
  find/replace, per-mapper undo/redo, simultaneous creation, entity key
  edits, classname change, two mappers editing the same unlocked brushes at
  the same instant.
- `test_reconnect_restore.py`: a ~1400 object map, bulk edits, clone,
  client drops and rejoins after both sides kept editing, restoring the
  agreed checkpoint, host opening another map mid-session.
- `test_patches_three_mappers.py`: patches, wrong password, three mappers.
- `test_save_as.py`: Save As on client and host during a session.

Not covered: real network latency/packet loss (everything runs over
loopback), Windows, component (vertex/edge/face) dragging by mouse.
