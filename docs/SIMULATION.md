# Replay an interaction

The normal test suite includes six deterministic, replayable interaction simulations in
`src/simulation/simulation_tests.blood` (alongside separate HTTP, service, and random-walk
suites in `src/simulation/`). Run just the replayable simulations after building the
platform host as described in the [README](../README.md):

```sh
scripts/test.sh src/simulation/simulation_tests.blood --engine native --show-output
```

Each test runs its named regression sequences, then 64 generated sequences of 48 steps.
To try 1,000 sequences of 200 steps per test, starting at seed 101:

```sh
SB_SIM_SEED=101 SB_SIM_CASES=1000 SB_SIM_STEPS=200 \
  scripts/test.sh src/simulation/simulation_tests.blood --engine native --show-output --timeout 300
```

A failed property prints its name, a short `SB_SIM_REPLAY` value and the original seed.
The runner removes chunks, then single steps, while the same property keeps failing. It
restarts from a clean fixture for every attempt. Replay the short sequence with the
**same test**. For example, `0pxy` queues a card, requests a paste, advances past the
deadline and delivers a success receipt. The card must still be there.

```sh
SB_SIM_REPLAY='0pxy' scripts/test.sh src/simulation/simulation_tests.blood -k 'Simulation deck' --engine native --show-output
```

To replay a generated sequence at full length, set `SB_SIM_SEED` to the printed seed,
`SB_SIM_CASES=1` and `SB_SIM_STEPS` to the original length. Seed zero labels a directed
probe. The short trace works even if the generator changes. A process trap or timeout
can interrupt shrinking; those failures need a separate investigation.

## Reading the traces

Each character is one step. A step whose preconditions are absent does nothing.
For example, typing into a closed menu takes no action. The generator weights common
operations by repeating letters in `sim_alphabet`.

- **Actions:** `k` toggles Actions. `clox` type letters, `a` selects all, `b` deletes,
  `ud` move, `m` hovers the last row, `e` escapes, `!` confirms Close Tab and `w`
  sends ⌘W. `p` clicks Close Tab or sends a queued click after dismissal. `1`–`4` deliver tab lists (original, reversed, one survivor, changed URL).
  `q` and `h` enqueue original and reduced lists; `n` and `f` deliver oldest and newest.
  `.` starts another batch. In `kclo3!` the target disappears just before Return.
- **Navigation:** `d` toggles Paste Deck, `p` previews Paste Together, `k` toggles
  Actions, `x` filters, `uj` move, `st` scroll, `e` escapes, `.` renders a frame.
- **Deck:** `0`–`5` queue cards, `r` rotates, `d` drops the first, `p` requests one
  paste from the front, `b` requests the back card, `t` requests all and `c` clears
  the queue. `y` acknowledges, `n` cancels, `f` reports a partial
  paste, `s` and `i` deliver stale or unrelated receipts. `.` advances a second and
  `x` advances past the deadline.
- **Clipboard:** `i` inserts, `b` copies again, `p` pins or unpins, `x` deletes,
  `f` filters, `jk` scroll, `ud` move, `.` checks the rendered rows and hit boxes.
- **Imports:** `sat` add a snippet, Alfred record or template. Start with `a` for
  an Alfred collection. `lfr` add links with different browsers or a bad URL.
  `kKwebm` change the keyword, `un` change the name, `d` duplicates, `xz` add a bad
  field or NUL, and `c` truncates a record.
- **Storage:** `r` drills or reverses, `m` delivers measurements, `l` sends an old
  reply, `f` toggles a filter and `i` snaps motion. `z.sg`
  advance zero, one 120 Hz interval, 75 ms and 900 ms respectively.

All inputs are synthetic. Key, pointer, wheel and paste events go through the launcher
dispatcher. Browser replies enter after the host read; the native browser and paste
destination are outside the model. Imports exercise decoding, planning and reloading in
memory. The clipboard and deck tests also check redaction on synthetic rows and previews.
Separate migration tests cover writes, stale edits and undo in a temporary
directory. Frame checks audit layout with deterministic text measurements. Allocation
checks cover menu hit testing and warm Storage projection and picking. These tests
cannot measure onscreen frame delivery.
