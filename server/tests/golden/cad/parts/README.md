# The recorded parts, in C

The sources of `../corpus.py`, ported from build123d to `cad.h`. `python3 ../compare.py --parts <physical-cad>` builds
them in place of the Python ones and holds the answers to the same recording.

- `<case>.c`, or `<case>/part.c` with its other files. `<case>/before0.c` is what an earlier run of the case builds.
- `*.h` are shared by several cases. They are copied beside every part that is built.
- `example_bracket` and `example_hinged_box` build `server/examples/*.c`.
- `expect.json` holds only what the C program answers differently: a run's keys replace the recorded answer's (null
  removes one). `design`, `stl` and `read_back` do the same for the files a build writes.

With `--parts`, products nobody named are compared by number only: the recording's `COMPOUND` or `SOLID` says which
class of build123d a shape was wrapped in.

Why the answers differ:

- Errors and advice are C's: a file and a line, `print_as("rod", 0, 90, 0);` for a Python dict.
- `bowtie_invalid`: `polygon()` refuses an outline that crosses itself.
- `arm_then_single`: the comparison finds the two arms that went, where the Python worker gave up.
- `cylinder()` stands on z = 0 of its own coordinates, build123d's has its middle there (the hinged box's pin and
  magnets).
- `part_round`, `overhangs`: a half circle counted as 179 degrees, and another of two equally thin places. Both are
  within what the measuring can tell apart.

Not ported, because a part in C cannot make them: `inside_out`, `inside_out_beside_good`, `open_solid` (broken solids),
`plan_bad_slide`, `plan_entry_not_dict`, `plan_frames_and_turn`, `plan_frames_type`, `plan_parts_not_list` and
`plan_unknown_key` (mistakes in a Python dict).
