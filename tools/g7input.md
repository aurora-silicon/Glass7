# Glass7 built-in input check

Build with `make lab-x64`. Use [the offline desktop recipe](../docs/j516c.md#built-in-keyboard-and-trackpad)
with `--input-check`. The verifier runs in its own foreground window for up
to 150 seconds. Use only the J516c built-in keyboard and trackpad.

1. Press and release Space once. The window ignores autorepeat and clears
   a pending press on focus loss.
2. Move one finger across the window. The test ignores initial cursor
   placement and duplicate positions. After a 300 ms settling interval,
   it requires three position changes and at least 32 pixels of travel
   from the anchor.
3. Press down near the center, slide the same finger sideways while
   pressing, then release inside the window. Windows must deliver a button
   down, two distinct moves with the left button held, at least 16 pixels
   of displacement on one axis, and a button up. A stationary click earns
   the click marker alone. Leaving the window or losing focus cancels a
   pending drag.
4. Slide two fingers up, then down, without pressing. Each direction must
   produce at least two wheel detents (240 units) in the focused window.
   The test accumulates partial deltas and ignores horizontal wheel events,
   button drags, Shift and Control. The fourth bar fills halfway when one
   direction is complete.

The window closes one second after all four checks pass. Exit codes are
0 for success, 1 for timeout, 3 for unsupported OS or architecture,
4 for an early close, and 5 for a window or timer error.

The program emits fixed milestones on COM1 and standard output. It ignores
other key values and never records text or pointer coordinates. It uses
ordinary window messages, with no input injection or global hooks. A
foreground app cannot distinguish external or emulated devices. Use
`receipt.py --require-scroll` to require both Windows milestones and
matching vertical gesture activity in both directions from the same
firmware session. Earlier three-check runs still qualify for
`--require-input` alone. Record who performed the physical test separately.
