// A throwaway world for tests of the command line: a temporary HOME, the golden stubs as the only programs on PATH, and
// the program itself. The test binary is that program too: started with PHYSICAL_TEST_AS_SERVER=1 it runs main.c, so
// `make test-server` needs no other target and never tests a stale build.
#pragma once
#include "test.h"

typedef struct World {
    Arena *a;
    Str tmp;
    Str orca, cad; // the stubs of the slicer and the CAD program
    Str cwd;       // where the program runs; unset: tmp
    uint16_t port; // free when the world was made, never 7878
    StrMap env;
} World;

typedef struct Run {
    int code;
    Str out, err;
} Run;

World world_new_cli(Arena *a);
void world_end(World *w); // removes the folder
Str world_path(World *w, const char *rel);
Str world_write(World *w, const char *rel, Str text);
Str world_text(World *w, const char *rel);
// `args` is split at each '\n'. A word starting with @ is a path below the world.
Run world_run(World *w, const char *args);
Run world_run_argv(World *w, const StrList *argv);
// Runs the command of a transcript's step, with its environment.
Run world_step(World *w, const char *transcript, const char *step);
#define CHECK_RECORDED(w, transcript, step) CHECK_STEP(w, transcript, step, world_step((w), (transcript), (step)))
// The output as tests/golden/server/harness.py normalises it.
Str world_scrub(World *w, Str text);
// The configuration the scenarios write (harness.py, config()), with [cad] program pointing at the stub.
Str world_config(World *w, const char *mode, const char *extra, const char *top, const char *sections);
// The step of a transcript; ends the process when there is none.
const Json *transcript_step(Arena *a, const char *name, const char *step);
// Checks exit code, stderr and stdout against the step. The `cad` line's text is not compared: the Rust server
// described a Python worker there.
void check_step_(World *w, const char *transcript, const char *step, Run got, const char *file, int line);
#define CHECK_STEP(w, transcript, step, run) check_step_((w), (transcript), (step), (run), __FILE__, __LINE__)
#define CHECK_TEXT(got, want) check_text_((got), (want), __FILE__, __LINE__)
void check_text_(Str got, Str want, const char *file, int line);
