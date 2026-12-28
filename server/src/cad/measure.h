// What measure.c, inspect.c and compare.c share beyond internal.h.
#pragma once
#include "cad/internal.h"

// The kernel's reason, as an error. Always false, and visibly so to the analyzer, which cannot see into fail().
static inline bool kernel_failed(Arena *a, Err *err) {
    fail(a, err, 0, "%s", occ_error());
    return false;
}

// Up to n x n points spread over a face, on its exact surface (`_samples`). Returns how many, or -1.
int face_samples(Arena *a, Occ face, int n, OccPoint **out);
// The sum as numpy adds an array (in pairs), so that rounded results come out the same.
double pairwise_sum(const double *x, size_t n);
// A part read from a STEP file, with the refusals `inspect` and `look` answer with (`load_step`).
bool step_load(Arena *a, Str path, Occ *out, Err *err);

// Counts by name in the order first seen, like Python's Counter.
typedef LIST(Corner) Counter;
void counter_add(Arena *a, Counter *counter, Str name, int count);
int counter_get(const Counter *counter, Str name);
