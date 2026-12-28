// The mesh every reader produces: what must hold for it, lookups, and joining a time series.
#include "simres/simres.h"

int cell_corners(uint8_t kind) {
    switch (kind) {
    case CELL_VERTEX: return 1;
    case CELL_LINE:
    case CELL_QUADRATIC_EDGE: return 2;
    case CELL_TRIANGLE:
    case CELL_QUADRATIC_TRIANGLE: return 3;
    case CELL_PIXEL:
    case CELL_QUAD:
    case CELL_QUADRATIC_QUAD:
    case CELL_BIQUADRATIC_QUAD:
    case CELL_TETRA:
    case CELL_QUADRATIC_TETRA: return 4;
    case CELL_VOXEL:
    case CELL_HEXAHEDRON:
    case CELL_QUADRATIC_HEXAHEDRON:
    case CELL_TRIQUADRATIC_HEXAHEDRON: return 8;
    case CELL_WEDGE:
    case CELL_QUADRATIC_WEDGE: return 6;
    case CELL_PYRAMID:
    case CELL_QUADRATIC_PYRAMID: return 5;
    default: return -1;
    }
}

int cell_dimension(uint8_t kind) {
    switch (kind) {
    case CELL_VERTEX:
    case CELL_POLY_VERTEX: return 0;
    case CELL_LINE:
    case CELL_POLY_LINE:
    case CELL_QUADRATIC_EDGE: return 1;
    case CELL_TRIANGLE:
    case CELL_TRIANGLE_STRIP:
    case CELL_POLYGON:
    case CELL_PIXEL:
    case CELL_QUAD:
    case CELL_QUADRATIC_TRIANGLE:
    case CELL_QUADRATIC_QUAD:
    case CELL_BIQUADRATIC_QUAD: return 2;
    case CELL_TETRA:
    case CELL_VOXEL:
    case CELL_HEXAHEDRON:
    case CELL_WEDGE:
    case CELL_PYRAMID:
    case CELL_QUADRATIC_TETRA:
    case CELL_QUADRATIC_HEXAHEDRON:
    case CELL_QUADRATIC_WEDGE:
    case CELL_QUADRATIC_PYRAMID:
    case CELL_TRIQUADRATIC_HEXAHEDRON:
    case CELL_POLYHEDRON: return 3;
    default: return -1;
    }
}

size_t dataset_cells(const Dataset *d) { return d->cell_types.len; }

const uint32_t *dataset_cell(const Dataset *d, size_t i, size_t *count) {
    size_t from = d->cell_offsets.items[i];
    *count = d->cell_offsets.items[i + 1] - from;
    return d->connectivity.items ? d->connectivity.items + from : nullptr;
}

#define INVALID(...) fail(a, err, SIMRES_INVALID, "the result is not valid: " __VA_ARGS__)

static bool check_arrays(Arena *a, const ArrayList *arrays, size_t count, const char *what, Err *err) {
    list_for(const Array, array, arrays) {
        size_t want;
        if (array->components == 0 || __builtin_mul_overflow(count, array->components, &want) ||
            array->values.len != want)
            return INVALID("array `%.*s` has %zu values for %zu %s with %zu components", STR_ARG(array->name),
                           array->values.len, count, what, array->components);
    }
    return true;
}

bool dataset_validate(Arena *a, const Dataset *d, Err *err) {
    size_t cells = d->cell_types.len, offsets = d->cell_offsets.len, n = d->points.len;
    if (offsets != cells + 1 || d->cell_offsets.items[0] != 0)
        return INVALID("%zu cell types but %zu offsets (need one more than the cells, starting at 0)", cells, offsets);
    bool ordered = d->cell_offsets.items[offsets - 1] == d->connectivity.len;
    for (size_t i = 0; ordered && i < cells; i++) ordered = d->cell_offsets.items[i] <= d->cell_offsets.items[i + 1];
    if (!ordered) return INVALID("the cell offsets do not match the connectivity");
    list_for(const uint32_t, id, &d->connectivity) {
        if (*id >= n) return INVALID("a cell uses point %u, but there are only %zu points", *id, n);
    }
    list_for(const Polyhedron, p, &d->polyhedra) {
        if (p->cell >= cells || d->cell_types.items[p->cell] != CELL_POLYHEDRON)
            return INVALID("faces are given for cell %u, which is not a polyhedron", p->cell);
        list_for(const U32List, face, &p->faces) {
            list_for(const uint32_t, id, face) {
                if (*id >= n)
                    return INVALID("a face of cell %u uses point %u, but there are only %zu points", p->cell, *id, n);
            }
        }
    }
    if (d->steps.len == 0) return INVALID("no time step");
    list_for(const Step, step, &d->steps) {
        if (!check_arrays(a, &step->point_data, n, "points", err)) return false;
        if (!check_arrays(a, &step->cell_data, cells, "cells", err)) return false;
    }
    return true;
}

static const Array *find_array(const ArrayList *arrays, Str name) {
    list_for(const Array, array, arrays) {
        if (str_eq(array->name, name)) return array;
    }
    return nullptr;
}

const Array *dataset_point_array(const Dataset *d, size_t step, Str name) {
    return step < d->steps.len ? find_array(&d->steps.items[step].point_data, name) : nullptr;
}

const Array *dataset_cell_array(const Dataset *d, size_t step, Str name) {
    return step < d->steps.len ? find_array(&d->steps.items[step].cell_data, name) : nullptr;
}

static void add_names(Arena *a, const ArrayList *arrays, StrList *out) {
    list_for(const Array, array, arrays) {
        list_push(a, out, str_fmt(a, "%.*s (%zu)", STR_ARG(array->name), array->components));
    }
}

void dataset_array_names(Arena *a, const Dataset *d, StrList *out) {
    *out = (StrList){};
    if (d->steps.len == 0) return;
    add_names(a, &d->steps.items[0].point_data, out);
    add_names(a, &d->steps.items[0].cell_data, out);
}

// The steps are moved, not copied: their arrays must live as long as `out`. Of the parts after the first, only the
// point and cell counts and the steps are read.
bool dataset_concat_steps(Arena *a, Dataset *parts, size_t count, Dataset *out, Err *err) {
    if (count == 0) return INVALID("the series lists no files");
    Dataset first = parts[0];
    for (size_t i = 1; i < count; i++) {
        const Dataset *p = &parts[i];
        if (p->points.len != first.points.len || p->cell_types.len != first.cell_types.len)
            return INVALID("step %zu has %zu points and %zu cells, but the first step has %zu and %zu: a series must "
                           "keep one mesh",
                           i, p->points.len, p->cell_types.len, first.points.len, first.cell_types.len);
        list_for(const Step, step, &p->steps) { list_push(a, &first.steps, *step); }
    }
    *out = first;
    return true;
}

// "a file without an extension is not ..." for what no reader takes.
static bool unknown_format(Arena *a, Str path, Str ext, Err *err) {
    Buf known = {};
    for (size_t i = 0; RESULT_EXTENSIONS[i]; i++) buf_fmt(&known, "%s.%s", i ? ", " : "", RESULT_EXTENSIONS[i]);
    Str what = ext.len ? str_fmt(a, "`.%.*s`", STR_ARG(ext)) : S("a file without an extension");
    Str shown = utf8_lossy(a, path);
    fail(a, err, SIMRES_FORMAT,
         "`%.*s` could not be read: %.*s is not a result format the card reads. It reads %.*s; convert other formats "
         "to .vtu with the meshio simulator",
         STR_ARG(shown), STR_ARG(what), (int)known.len, known.ptr ? known.ptr : "");
    buf_free(&known);
    return false;
}

bool read_dataset(Arena *a, Str path, Dataset *out, Err *err) {
    Str ext = path_ext(path);
    ext = ext.len ? str_lower(a, ext) : S("");
    if (str_eq(ext, S("vtu")) || str_eq(ext, S("vtp"))) return read_vtk_xml(a, path, out, err);
    if (str_eq(ext, S("vtk"))) return read_vtk_legacy(a, path, out, err);
    if (str_eq(ext, S("pvd"))) return read_pvd(a, path, out, err);
    if (str_eq(ext, S("series"))) return read_series(a, path, out, err);
    if (str_eq(ext, S("frd"))) return read_frd(a, path, out, err);
    return unknown_format(a, path, utf8_lossy(a, ext), err);
}
