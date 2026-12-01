# The sc\*2 contract

A program describes its screen in shared memory. A host draws that screen and writes input
back. This file and `sc2.h` are the whole contract. `libsc2/` implements the program's side,
and `host/` (sc2) is one host. Anyone can write another host from these two files.

## How a host starts a program

The host:

1. Creates a memfd of `sizeof(sc2_shared)` bytes, seals it against shrinking and growing,
   maps it, and writes `SC2_MAGIC` and `SC2_VERSION` into the header. Untouched pages cost
   nothing, so the size is mostly address space.
2. Writes the first input into `incoming`: at least `columns`, `rows`, `host_palette`, `host_font_kind`, `host_font_path` for a file, and
   `mouse_node` set to `SC2_MOUSE_OUTSIDE`.
3. Creates two eventfds: one the program writes after each commit, one the host writes after
   input changes.
4. Runs the program with the three fds inherited (close-on-exec cleared) and their numbers in
   `SC2_SHARED_FD`, `SC2_COMMIT_FD` and `SC2_INPUT_FD`.

`sc2_open` returns 0 when those variables are missing, and when the magic or version differs.

## Memory

`sc2_shared` holds a one-page header and three `sc2_screen` regions.

| Region | Written by | Read by |
|---|---|---|
| `header` | the host, once; each sequence by its region's writer | both |
| `screen` | the program, at any time | the host, for `pixels` only |
| `incoming` | the host | the program, at each tick |
| `committed` | the program, at each tick | the host |

In `sc2_screen`, the fields from `key_transitions` up to `nodes` are input. The fields from
`nodes` to the end, the cells of each cell node, `copy` and `drag` belong to the program.

## Sequences

`incoming` and `committed` each have one writer and a sequence in the header. The writer adds
1 to the sequence before it writes, so the sequence is odd while it writes, and adds 1 again
after. A reader reads the sequence, reads what it needs, then reads the sequence again. If the
first value was odd, or the two values differ, the read may be torn, and the reader reads
again. Neither side waits for the other in any other way. `libsc2/contract.h` has this in C.

## Commits

At each tick that changed something, the program copies into `committed`: the fields from
`nodes` to the end, the cells of every cell node, the `drag_length` bytes of `drag`, and `copy`
when `copy_sequence` changed.
Then it writes 1 to the commit eventfd. A tick that changed nothing commits nothing.

The host takes nodes and cells from `committed`. It takes images from `screen.pixels`, which
the program never copies. A node's `sequence` changes when its image changes. `pixels` is at
offset 0 of `screen`, and `screen` starts after the one-page header, so a host can import
`pixels` into the GPU in place.

## Input

The host writes `incoming`, then writes 1 to the input eventfd if any input field changed. At
each tick the program copies `incoming` into `screen`. An idle program sleeps on the input
eventfd, and any write to it runs one tick. The program's own threads call `sc2_wake` to write
it too, to have their work drawn; only the thread calling `sc2_tick` touches the screen.
`sc2_open` takes the three fds as close-on-exec and removes their variables, so a child the
program starts never sees the connection.

- Text: the host writes ring entries, then advances `text_write_index`.
- Paste: the host writes the bytes into `paste`, then `paste_length`, `paste_data` and
  `paste_source`, then bumps `paste_sequence`. Every request and every drop gets exactly one
  answer, and `paste_length` 0 means it failed.

## Drag and drop

A drag is state on both sides, never a request. The host owns the gesture and the serials; the
program only says what a drag would carry and what a drop would do.

- **Our drag.** Each tick the program says what a left drag from the press now held carries:
  `drag_kind` `SC2_DRAG_PATHS`, the paths in `drag`, each absolute and ending in a 0, over
  `drag_length` bytes, and `drag_press` set to the `mouse_transitions[SC2_MOUSE_LEFT]` it saw,
  so the host knows the drag is this press's. `SC2_DRAG_NONE` drags nothing. With
  `drag_icon_shown` at 1, the drag shows by the pointer the image at `drag_icon_offset` in
  `pixels`, `drag_icon_width` by `drag_icon_height`, each at most `SC2_DRAG_ICON_CAPACITY`, its
  top left `drag_icon_left`, `drag_icon_top` pixels from the pointer. The host reads it as the
  drag starts, so it is written by then; one past the pixel area shows nothing. Once the press
  moves half a cell, the host reads the newest whole commit: one from before the program saw
  the press waits for the next commit; one that drags nothing ends that press's chance. Paths
  that are not absolute, or do not end in a 0, drag nothing.
- **While it runs.** The compositor takes the button, so the host releases it in
  `mouse_transitions` as the drag starts and sets `drag_running`, cleared when the drag ends.
  A release seen with `drag_running` set ended no click. The receiver moves or copies the files
  itself; the host deletes nothing after a move.
- **A drag over the window**, any program's, ours too: `dragged_over` is 1, `drag_column`,
  `drag_row` and `drag_node` say where, `drag_offered` what it carries.
- **What a drop does.** `drop_preference` is the action a drop at `drag_column`, `drag_row`
  takes, `SC2_ACTION_COPY` or `SC2_ACTION_MOVE`; the program updates it as the drag moves. The
  compositor may pick the other by its keys. `SC2_ACTION_NONE`, the zeroed default, refuses
  every drop.
- **The drop** arrives as a paste with `paste_source` `SC2_PASTE_DROP`, `drop_column`,
  `drop_row`, `drop_node`, and `drop_action`, the action the compositor chose. A uri-list whose
  every URI is a local `file:` one arrives as `SC2_DATA_PATHS`: the paths, each ending in a 0.
  Any other uri-list arrives as it is.

## Title and app_id

`title` and `app_id` are UTF-8 and end at the first 0 byte. The host applies them after each
commit, so a program can change its title while it runs. An empty `title` leaves the naming to
the host; sc2 shows the program's file name.

The host shows no window until the first commit, so a compositor sees the first commit's
`app_id` before the window maps; window rules match on it. Set `app_id` before the first tick.

## Placement

The program asks where it shows with `surface_kind`, read at its first commit, with
`surface_position`, `surface_columns`, `surface_rows` and `surface_close_on_leave`. Set them
before the first tick.

## Exit

The window outlives the program. `exit_kind` in the program's last commit says what follows its
exit:

- `SC2_EXIT_RETURN` (0): back to the host's prompt.
- `SC2_EXIT_HAND_OFF`: the host runs `exit_command` in the same window. It holds
  `exit_command_length` bytes: at most `SC2_EXIT_WORD_CAPACITY` words, each ending in a 0, the
  first the program, looked up in `PATH`. One that breaks this is a return.
- `SC2_EXIT_CLOSE`: the window closes and the host exits.

`sc2_hand_off` and `sc2_close_window` set these and commit; the program then exits as it likes.
The next program starts as the first did: the host zeroes all but the header and drains both
eventfds, so it sees no input, paste or output from the one before. It takes the host's working
folder and environment, not the last program's. The host places the surface again at its first
commit: the same role keeps the surface, and a panel or popup takes its new cells; another kind,
or a panel or popup at another position or under another `app_id`, gets a new surface, which
the compositor sees as a new window.

- `SC2_SURFACE_WINDOW`: an ordinary window. The other fields are not read.
- `SC2_SURFACE_PANEL`: runs the full length of one edge (`SC2_POSITION_TOP`, `_BOTTOM`, `_LEFT`
  or `_RIGHT`), `surface_rows` thick on the top or bottom, `surface_columns` on the left or right.
  Windows keep clear of it. It takes no keyboard.
- `SC2_SURFACE_POPUP`: `surface_columns` by `surface_rows`, at any `SC2_POSITION_`, over
  everything. It takes the keyboard when the compositor gives it. With `surface_close_on_leave`
  at 1 the host closes it when it loses the keyboard; at 0 it stays.

A panel or popup keeps its cells when the font size changes. A host shows a window in place of
a panel or popup it cannot make, or one that asks for no cells or for a position its kind does
not take. sc2 makes panels and popups with wlr layer-shell, named by the program's `app_id`,
and holds their cells to 1000 a side.

## Font and size

The host owns the font, the text size and the colors; the program names none of them. The host
works out how many cells fit and reports `columns` and `rows`, and the program lays out in that
grid. A zoom changes the grid of a window, and the size of a panel or popup.

The host also reports `cell_width` and `cell_height`: one cell in device pixels. An image node
whose `content_width` and `content_height` are its `columns` and `rows` times these draws one
image pixel per screen pixel, so a program can draw its own glyphs, lines and fills sharp.
`host_font_kind` says which font the host draws its cells in, so glyphs a program draws as
images match them: `SC2_FONT_FILE`, the file `host_font_path` names, or `SC2_FONT_BUILT_IN`, the
Go Mono in sc2's `host/fonts/go-mono.ttf`, which has no path. Both are read only, and change with
the host's config.

## Reserved keys

These keys are the host's. It acts on them, and the program never sees them: no text in the
ring, and no transitions for the key, pressed or released.

- Ctrl+= (or Ctrl++) and Ctrl+-: zoom one step bigger or smaller.
- Ctrl+0: zoom back to the host's own size.
- Ctrl+Shift+Q: end the guest. The host bumps `end_sequence`, and `sc2_tick` returns 0 once it
  differs from what it was at `sc2_open`.

## Styles

A cell names one of the program's `styles`: a foreground and a background in RGBA, with bold,
italic and underline. A background with alpha 0 shows whatever is under the cell. A wide cell
draws its glyph across itself and the next cell, in its own style; the next cell's own bits are
not drawn. The host reports its colors in `host_palette`, in base16 order, and a program that
follows the host's theme builds its styles from them each tick, so a theme change reaches it.
Under every node is the window background, the host's color 0.

## Closing

The host sets `closed` in `incoming`, or bumps `end_sequence` (Reserved keys). `sc2_tick` then
returns 0 and the program exits. The
host learns of the exit from the process itself; sc2 watches a pidfd.

The contract does not tell a program that its host died. sc2 sets `PR_SET_PDEATHSIG`, so
the program gets `SIGTERM` when sc2 exits.

## What a host must not trust

Everything the program writes may be wrong, by accident or on purpose. A host keeps working
whatever the program does:

- It seals the memfd, so the program cannot shrink the memory under the host's reads.
- It reads only the cells and bytes the node rules allow (`libsc2/contract.h`), clamps
  `copy_length` and `drag_length`, ends `title` and `app_id` itself, and replaces bytes that
  are not valid UTF-8. It drags only well formed paths, from its own copy of one whole commit.
- It gives up on a read when the program keeps `commit_sequence` odd, and tries again at the
  next commit. sc2 waits 100 ms.
- It bounds its own work per frame. sc2 packs at most `SC2_CELL_CAPACITY` cells, however
  many nodes share them.
- It kills a program that has not exited some time after `closed`. sc2 waits 2 s.

`tests/hostile.c` breaks the contract on purpose, and `tests/run.sh` runs it under sc2.

## What the contract leaves to the host

Its font, size and colors, the scale, which keys beyond the reserved ones reach the program,
how the clipboard is reached,
and how many programs it shows. sc2 shows one program in one Wayland surface.

## Versions

`SC2_VERSION` changes whenever the layout of `sc2_shared` or a rule in this file changes.
