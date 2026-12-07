# paperterm

A terminal that behaves like a long sheet of paper.

![paperterm rolling: 40 lines fed one at a time, then chunks of 40 arriving at once](docs/demo.gif)

Two things differ from every other Linux terminal I could find:

1. **Finger drag pans the sheet.** On a touchscreen, dragging scrolls the
   buffer 1:1 with your finger and glides to a stop, instead of selecting text.
   (alacritty, kitty and konsole all turn a touch drag into a selection; Ghostty
   has no touch support on Linux yet.)
2. **Output rolls.** New lines do not teleport the view. The sheet is driven
   up by a constant-speed belt on the frame clock, so printing looks like a
   press feeding paper rather than a pager flipping pages.

Both come from the same fact: the terminal is rendered at sub-row pixel
offsets, so no pixel ever moves in a line-sized jump.

On top of that the surface carries **ink and water**: a shortening trail of the
last frames (old ink glowing back through the new one, `max(current, 0.45 ×
history)` added at 10%) and a light grain that drifts upward at a third of the
sheet's speed, so the whole thing reads as falling water rather than a still
screen. Trails drop after 300 ms of stillness, so a terminal left at a prompt is
not left in a haze.

## Why a new program

The engine is VTE (the widget behind gnome-terminal and mate-terminal), placed
inside a `GtkScrolledWindow` with pixel scroll units. GTK's scrolled window
already has one-finger touch panning and kinetic deceleration built in — it
just has to be an application that listens, and no shipped terminal is built
that way. The output roll is a tick callback that drives the scroll adjustment
itself.

There is no patch to VTE here; `paperterm.c` is ~250 lines of plain GTK3.

## Requirements

- GTK 3, VTE 2.91 (runtime and development headers)
- a compositor, if you want the 0.8 window opacity
- X11; Wayland is untested

```sh
# Arch
sudo pacman -S gtk3 vte3
```

## Build and install

```sh
./build.sh          # compiles and installs to ~/.local/bin/paperterm
```

## Usage

```sh
paperterm                 # login shell
paperterm -e tmux         # run a command instead, like alacritty's -e
```

Ctrl+Shift+C / Ctrl+Shift+V copy and paste.

Debug the roll (one line per animation frame):

```sh
PAPERTERM_DEBUG=1 paperterm
```

Replaying a burst in the debug log is slow, so `tests/roll_sim.c` models the
loop in `on_frame` — VTE's pin included — without needing GTK or a display, and
reports how far the sheet moves inside a single frame:

```sh
gcc -O2 -o /tmp/roll_sim tests/roll_sim.c -lm
/tmp/roll_sim old   # first overflow: 18.20 px in one frame — the whole row
/tmp/roll_sim       # first overflow: 3.79 px per frame — a roll
```

The constants are copies of the ones in `paperterm.c`; keep them in step when
you tune the belt.

## Configuration

There is no config file yet. These environment variables tune it live:

| variable | default | meaning |
|---|---|---|
| `PAPERTERM_TAU` | `0.08` | how fast the belt catches up: seconds of backlog consumed per second of rolling; lower is snappier |
| `PAPERTERM_GHOST` | `0.45` | per-frame trail decay; `0` disables ghosting, `0.9` is a long smear |
| `PAPERTERM_GHOST_GAIN` | `0.10` | how strongly the trail is added back |
| `PAPERTERM_NOISE` | `0.035` | grain opacity; `0` disables it |
| `PAPERTERM_DEBUG` | unset | log every roll frame to stderr |

Everything else is a constant at the top of `paperterm.c`:

| constant | meaning |
|---|---|
| `ROLL_TAU` | seconds of backlog consumed per second of rolling |
| `ROLL_MIN_SPEED` / `ROLL_MAX_SPEED` | belt speed limits, px/s |
| `ROLL_SNAP_PX` | land exactly on the bottom within this distance |
| `FOLLOW_BIAS` | px to rest above the bottom (keeps VTE from re-pinning the view) |
| `NORMAL` / `BRIGHT` | the 16-colour palette |

Font family and size are in `main()` (`Geist Mono 16`).

## Known limits

- A burst larger than the belt can carry still arrives faster than it rolls.
  Output is pulled at up to `ROLL_MAX_SPEED` (3600 px/s — three rows a frame at
  60 Hz), so a 400-line paste reads as a fast scroll rather than a pour.
  Single lines, including the first line that overflows a fresh terminal, roll
  like any other row.
- Scrollback is fixed at 10 000 lines (`-1` for unlimited) and fonts/colours
  are compiled in; a config file is not written yet.
- Touch panning is GTK's, so it inherits GTK's kinetic feel — no custom
  friction.

## Licence

MIT.
