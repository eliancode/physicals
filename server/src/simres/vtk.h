// What the VTK readers (XML, legacy, time series) share. Internal to simres.
//
// Failures inside a reader carry only the detail ("`p`: 3 bytes are not ..."); vtk_bad_file puts the file's path in
// front.
#pragma once
#include "simres/simres.h"

// fail() that the analyzers can see returns false, so they know which outputs are set after a success.
#define VTK_FAIL(...) ((void)fail(__VA_ARGS__), false)

typedef enum VtkNum {
    VTK_NONE,
    VTK_I8,
    VTK_U8,
    VTK_I16,
    VTK_U16,
    VTK_I32,
    VTK_U32,
    VTK_I64,
    VTK_U64,
    VTK_F32,
    VTK_F64,
} VtkNum;
VtkNum vtk_num_xml(Str name);    // "Float32"; VTK_NONE for String and anything else
VtkNum vtk_num_legacy(Str name); // "float", "unsigned_char", ...
size_t vtk_num_size(VtkNum num);
// Converts `count` values at `src` to doubles.
void vtk_decode(const void *src, size_t count, VtkNum num, bool big_endian, double *out);

// A number as Rust's f64::from_str reads it, with a fast path for the short ones that fill large files.
bool vtk_number(const char *p, size_t len, double *out);

// `len` items from `start` must lie within `total`.
bool vtk_within(Arena *a, size_t total, size_t start, size_t len, Err *err);
bool vtk_add(Arena *a, size_t x, size_t y, size_t *sum, Err *err);     // of offsets
bool vtk_mul(Arena *a, size_t x, size_t y, size_t *product, Err *err); // of value counts

bool vtk_index(Arena *a, double v, const char *what, size_t *out, Err *err); // whole, 0 .. 2^53
bool vtk_point_id(Arena *a, size_t v, uint32_t *out, Err *err);
bool vtk_type_byte(Arena *a, double v, uint8_t *out, Err *err);

typedef enum VtkPolyKind { VTK_VERTS, VTK_LINES, VTK_POLYS, VTK_STRIPS } VtkPolyKind;
bool vtk_poly_type(Arena *a, VtkPolyKind kind, size_t points, uint8_t *out, Err *err);

// The whole file, in `scratch`. The message of a failure lives in `a`.
bool vtk_read_file(Arena *scratch, Arena *a, Str path, Str *out, Err *err);
// "`path` could not be read: detail", always false.
bool vtk_bad_file(Arena *a, Str path, Str detail, Err *err);

// Every DataSet of a .pvd, in document order, with the attributes it has (STR_NONE when absent). Part of the XML
// reader.
typedef void VtkDataSetFn(void *ctx, Str file, Str timestep, Str part);
bool vtk_pvd_datasets(Arena *a, Str xml, VtkDataSetFn *each, void *ctx, Err *err);
