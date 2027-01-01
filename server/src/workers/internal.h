// Shared between the files of this component and its tests.
#pragma once
#include "workers/workers.h"

// Three corners in plate coordinates: millimetres, z up.
typedef struct Triangle {
    float v[3][3];
} Triangle;
typedef struct Triangles {
    Triangle *items;
    size_t len;
} Triangles;

// The end of the message when there is no OrcaSlicer.
#ifdef _WIN32
#define ORCA_INSTALL_HINT                                                                                              \
    "install OrcaSlicer 2.5.2 or later with its installer, or set the path to orca-slicer.exe in the server config "   \
    "(`slicer.orca_path`), or put its folder on PATH"
#elifdef __APPLE__
#define ORCA_INSTALL_HINT                                                                                              \
    "install OrcaSlicer 2.5.2 or later: put OrcaSlicer.app in /Applications and open it once, or set the path to the " \
    "program inside it in the server config (`slicer.orca_path`)"
#else
#define ORCA_INSTALL_HINT                                                                                              \
    "install OrcaSlicer 2.5.2 or later: put its AppImage in ~/Applications, or set the path to the binary in the "     \
    "server config (`slicer.orca_path`), or put `orca-slicer` on PATH"
#endif

// Every printed triangle of the project 3MF at `path`. err->kind is WORKER_OTHER.
bool project_triangles(Arena *a, Str path, Triangles *out, Err *err);

// Draws the triangles from the front left and above into a transparent width x height RGBA picture. Both sizes must be
// between 1 and RENDER_MAX_SIDE.
#define RENDER_MAX_SIDE 2048
Image render_draw(Arena *a, const Triangle *triangles, size_t count, uint32_t width, uint32_t height);

// Rust's `{:?}` of a string: quoted, with quotes, backslashes and control characters escaped.
Str rust_quoted(Arena *a, Str s);
