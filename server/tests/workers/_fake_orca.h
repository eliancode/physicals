// The stand-in for OrcaSlicer, tests/golden/workers/orca/fake-orca.py.
#pragma once
#include "test.h"

// Puts it at `path` (EXE is added) and returns where it is. The script lies next to it, and looks there for `record/`.
static inline Str fake_orca(Arena *a, Str path) {
    Str script = path_join(a, path_dir(path), S("fake-orca.py"));
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0777, &err) ||
        !file_write(a, script, golden_read(a, "workers/orca/fake-orca.py"), 0644, &err))
        die("fake orca: %.*s", STR_ARG(err.msg));
    return stand_in_python(a, path, script);
}
