// The two time-series wrappers (.pvd collections and .series JSON), and what every VTK reader shares.
#include "base/text.h"
#include "simres/vtk.h"

#include <math.h>

// ---- shared ---------------------------------------------------------------------------------------------------------

VtkNum vtk_num_xml(Str name) {
    static const char *const names[] = {
        "Int8", "UInt8", "Int16", "UInt16", "Int32", "UInt32", "Int64", "UInt64", "Float32", "Float64",
    };
    for (size_t i = 0; i < COUNT_OF(names); i++)
        if (str_eq(name, str_from(names[i]))) return (VtkNum)(i + 1);
    return VTK_NONE;
}

VtkNum vtk_num_legacy(Str name) {
    static const struct {
        const char *name;
        VtkNum num;
    } names[] = {
        {"char", VTK_I8},           {"unsigned_char", VTK_U8},  {"short", VTK_I16}, {"unsigned_short", VTK_U16},
        {"int", VTK_I32},           {"unsigned_int", VTK_U32},  {"long", VTK_I64},  {"vtktypeint64", VTK_I64},
        {"unsigned_long", VTK_U64}, {"vtktypeuint64", VTK_U64}, {"float", VTK_F32}, {"double", VTK_F64},
    };
    for (size_t i = 0; i < COUNT_OF(names); i++)
        if (str_eq_nocase(name, str_from(names[i].name))) return names[i].num;
    return VTK_NONE;
}

size_t vtk_num_size(VtkNum num) {
    static const uint8_t sizes[] = {1, 1, 1, 2, 2, 4, 4, 8, 8, 4, 8};
    return sizes[num];
}

#define DECODE(T, U, swap)                                                                                             \
    for (size_t i = 0; i < count; i++) {                                                                               \
        U bits;                                                                                                        \
        T value;                                                                                                       \
        memcpy(&bits, p + i * sizeof(U), sizeof(U));                                                                   \
        if (big_endian) bits = swap(bits);                                                                             \
        memcpy(&value, &bits, sizeof(T));                                                                              \
        out[i] = (double)value;                                                                                        \
    }                                                                                                                  \
    break

void vtk_decode(const void *src, size_t count, VtkNum num, bool big_endian, double *out) {
    const uint8_t *p = src;
    switch (num) {
    case VTK_NONE: break;
    case VTK_I8:
        for (size_t i = 0; i < count; i++) out[i] = (double)(int8_t)p[i];
        break;
    case VTK_U8:
        for (size_t i = 0; i < count; i++) out[i] = (double)p[i];
        break;
    case VTK_I16: DECODE(int16_t, uint16_t, __builtin_bswap16);
    case VTK_U16: DECODE(uint16_t, uint16_t, __builtin_bswap16);
    case VTK_I32: DECODE(int32_t, uint32_t, __builtin_bswap32);
    case VTK_U32: DECODE(uint32_t, uint32_t, __builtin_bswap32);
    case VTK_I64: DECODE(int64_t, uint64_t, __builtin_bswap64);
    case VTK_U64: DECODE(uint64_t, uint64_t, __builtin_bswap64);
    case VTK_F32: DECODE(float, uint32_t, __builtin_bswap32);
    case VTK_F64: DECODE(double, uint64_t, __builtin_bswap64);
    }
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool vtk_number(const char *p, size_t len, double *out) {
    // Up to 2^53 and 10^22 are exact doubles, so one multiplication or division rounds correctly.
    static const double pow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                   1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    size_t i = 0;
    bool negative = false;
    if (i < len && (p[i] == '+' || p[i] == '-')) negative = p[i++] == '-';
    uint64_t mantissa = 0;
    int digits = 0, exponent = 0;
    bool any = false;
    for (; i < len && is_digit(p[i]); i++, any = true) {
        if (mantissa || p[i] != '0') digits++;
        if (digits > 19) goto slow;
        mantissa = mantissa * 10 + (uint64_t)(p[i] - '0');
    }
    if (i < len && p[i] == '.') {
        for (i++; i < len && is_digit(p[i]); i++, any = true) {
            if (mantissa || p[i] != '0') digits++;
            if (digits > 19 || exponent < -10000) goto slow;
            mantissa = mantissa * 10 + (uint64_t)(p[i] - '0');
            exponent--;
        }
    }
    if (!any) goto slow;
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        bool down = false;
        if (i < len && (p[i] == '+' || p[i] == '-')) down = p[i++] == '-';
        int e = 0;
        bool have = false;
        for (; i < len && is_digit(p[i]); i++, have = true) {
            e = e * 10 + (p[i] - '0');
            if (e > 10000) goto slow;
        }
        if (!have) goto slow;
        exponent += down ? -e : e;
    }
    if (i != len || mantissa > (uint64_t)1 << 53 || exponent < -22 || exponent > 22) goto slow;
    double v = exponent < 0 ? (double)mantissa / pow10[-exponent] : (double)mantissa * pow10[exponent];
    *out = negative ? -v : v;
    return true;
slow:
    return str_to_f64((Str){p, len}, out);
}

bool vtk_add(Arena *a, size_t x, size_t y, size_t *sum, Err *err) {
    if (__builtin_add_overflow(x, y, sum)) return VTK_FAIL(a, err, 0, "a data offset is too large");
    return true;
}

bool vtk_mul(Arena *a, size_t x, size_t y, size_t *product, Err *err) {
    if (__builtin_mul_overflow(x, y, product)) return VTK_FAIL(a, err, 0, "the file asks for too many values");
    return true;
}

bool vtk_within(Arena *a, size_t total, size_t start, size_t len, Err *err) {
    size_t end;
    if (!vtk_add(a, start, len, &end, err)) return false;
    if (end > total)
        return VTK_FAIL(a, err, 0, "the data ends early: %zu more needed at %zu, but there are %zu in all", len, start,
                        total);
    return true;
}

// A number as Rust's `{}` prints it, for messages.
static Str number_text(Arena *a, double v) {
    Buf b = {};
    buf_f64(&b, v);
    return buf_take(&b, a);
}

bool vtk_index(Arena *a, double v, const char *what, size_t *out, Err *err) {
    if (v >= 0 && v <= 9007199254740992.0 && v == trunc(v)) {
        *out = (size_t)v;
        return true;
    }
    Str text = number_text(a, v);
    return VTK_FAIL(a, err, 0, "%s has the value %.*s, which is not a valid index", what, STR_ARG(text));
}

bool vtk_point_id(Arena *a, size_t v, uint32_t *out, Err *err) {
    if (v > UINT32_MAX) return VTK_FAIL(a, err, 0, "the point id %zu is too large", v);
    *out = (uint32_t)v;
    return true;
}

bool vtk_type_byte(Arena *a, double v, uint8_t *out, Err *err) {
    if (v >= 0 && v <= 255 && v == trunc(v)) {
        *out = (uint8_t)v;
        return true;
    }
    Str text = number_text(a, v);
    return VTK_FAIL(a, err, 0, "`%.*s` is not a VTK cell type", STR_ARG(text));
}

bool vtk_poly_type(Arena *a, VtkPolyKind kind, size_t points, uint8_t *out, Err *err) {
    switch (kind) {
    case VTK_VERTS:
        if (points == 0) return VTK_FAIL(a, err, 0, "a vertex cell has no points");
        *out = points == 1 ? CELL_VERTEX : CELL_POLY_VERTEX;
        break;
    case VTK_LINES:
        if (points < 2) return VTK_FAIL(a, err, 0, "a line cell has %zu points, need at least 2", points);
        *out = points == 2 ? CELL_LINE : CELL_POLY_LINE;
        break;
    case VTK_POLYS:
        if (points < 3) return VTK_FAIL(a, err, 0, "a polygon has %zu points, need at least 3", points);
        *out = points == 3 ? CELL_TRIANGLE : points == 4 ? CELL_QUAD : CELL_POLYGON;
        break;
    case VTK_STRIPS:
        if (points < 3) return VTK_FAIL(a, err, 0, "a triangle strip has %zu points, need at least 3", points);
        *out = CELL_TRIANGLE_STRIP;
        break;
    }
    return true;
}

bool vtk_read_file(Arena *scratch, Arena *a, Str path, Str *out, Err *err) {
    Err e = {};
    if (file_read(scratch, path, SIZE_MAX, out, &e)) return true;
    return VTK_FAIL(a, err, SIMRES_IO, "%.*s", STR_ARG(e.msg));
}

bool vtk_bad_file(Arena *a, Str path, Str detail, Err *err) {
    Str shown = utf8_lossy(a, path);
    return VTK_FAIL(a, err, SIMRES_FORMAT, "`%.*s` could not be read: %.*s", STR_ARG(shown), STR_ARG(detail));
}

// ---- time series ----------------------------------------------------------------------------------------------------

typedef struct Entry {
    Str file;
    double time;
    size_t at; // in the list, so that equal times keep their order
} Entry;
typedef LIST(Entry) EntryList;

// Rust's f64::total_cmp for the finite times that get here: -0.0 sorts before 0.0.
static int by_time(const void *x, const void *y) {
    const Entry *a = x, *b = y;
    if (a->time < b->time) return -1;
    if (a->time > b->time) return 1;
    int sa = signbit(a->time) != 0, sb = signbit(b->time) != 0;
    if (sa != sb) return sb - sa;
    return a->at < b->at ? -1 : a->at > b->at;
}

static bool add_entry(Arena *a, EntryList *out, Str file, double time, Err *err) {
    if (!isfinite(time)) return VTK_FAIL(a, err, 0, "`%.*s` has a time that is not finite", STR_ARG(file));
    list_push(a, out, (Entry){file, time, out->len});
    return true;
}

static ArrayList copy_arrays(Arena *a, const ArrayList *from) {
    ArrayList out = {};
    list_for(const Array, array, from) {
        Array copy = {str_dup(a, array->name), array->components, {}};
        copy.values.items = NEW_N(a, double, array->values.len);
        copy.values.len = copy.values.cap = array->values.len;
        if (array->values.len) memcpy(copy.values.items, array->values.items, array->values.len * sizeof(double));
        list_push(a, &out, copy);
    }
    return out;
}

// Reads one file of a series into `part`. Only the first keeps its mesh: of the others just the counts and the values
// stay, so that a long series does not hold its mesh once per step.
static bool read_step(Arena *a, Str file, bool first, double time, Dataset *part, Err *err) {
    Str ext = path_ext(file);
    ext = ext.len ? str_lower(a, ext) : S("");
    bool xml = str_eq(ext, S("vtu")) || str_eq(ext, S("vtp"));
    if (!xml && !str_eq(ext, S("vtk")))
        return vtk_bad_file(a, file, S("only .vtu, .vtp and .vtk files can be steps of a series"), err);
    Arena *own = first ? a : arena_new();
    Dataset d = {};
    Err e = {};
    bool ok = xml ? read_vtk_xml(own, file, &d, &e) : read_vtk_legacy(own, file, &d, &e);
    if (!ok) {
        fail(a, err, e.kind, "%.*s", STR_ARG(e.msg));
    } else if (first) {
        *part = d;
    } else {
        *part = (Dataset){.points.len = d.points.len, .cell_types.len = d.cell_types.len};
        list_for(const Step, step, &d.steps) {
            Step copy = {0, copy_arrays(a, &step->point_data), copy_arrays(a, &step->cell_data)};
            list_push(a, &part->steps, copy);
        }
    }
    if (!first) arena_free(own);
    if (ok) list_for(Step, step, &part->steps) {
            step->time = time;
        }
    return ok;
}

static bool series_steps(Arena *a, Str base, EntryList *entries, Dataset *out, Err *err) {
    if (entries->len == 0) return dataset_concat_steps(a, nullptr, 0, out, err);
    qsort(entries->items, entries->len, sizeof(Entry), by_time);
    LIST(Dataset) parts = {};
    list_for(const Entry, entry, entries) {
        Str file = path_join(a, base, entry->file);
        Dataset part = {};
        if (!read_step(a, file, parts.len == 0, entry->time, &part, err)) return false;
        list_push(a, &parts, part);
    }
    return dataset_concat_steps(a, parts.items, parts.len, out, err);
}

static Str folder_of(Str path) {
    Str dir = path_dir(path);
    return dir.ptr ? dir : S("");
}

// ---- .pvd
// -------------------------------------------------------------------------------------------------------------

typedef struct Pvd {
    Arena *a;
    EntryList entries;
    Err err;
    bool failed;
} Pvd;

static void add_dataset(void *ctx, Str file, Str timestep, Str part) {
    Pvd *p = ctx;
    if (p->failed || (part.ptr && !str_eq(str_trim(part), S("0")))) return;
    if (!file.ptr) {
        p->failed = !fail(p->a, &p->err, 0, "a DataSet has no file attribute");
        return;
    }
    if (!timestep.ptr) {
        p->failed = !fail(p->a, &p->err, 0, "DataSet `%.*s` has no timestep", STR_ARG(file));
        return;
    }
    double time;
    if (!str_to_f64(str_trim(timestep), &time)) {
        p->failed = !fail(p->a, &p->err, 0, "DataSet `%.*s` has the timestep `%.*s`, which is not a number",
                          STR_ARG(file), STR_ARG(timestep));
        return;
    }
    p->failed = !add_entry(p->a, &p->entries, str_dup(p->a, file), time, &p->err);
}

bool read_pvd(Arena *a, Str path, Dataset *out, Err *err) {
    Arena *scratch = arena_new();
    Str bytes;
    bool ok = vtk_read_file(scratch, a, path, &bytes, err);
    if (ok) {
        Pvd pvd = {.a = scratch};
        Err e = {};
        ok = vtk_pvd_datasets(scratch, bytes, add_dataset, &pvd, &e);
        if (ok && pvd.failed) e = pvd.err, ok = false;
        if (ok && pvd.entries.len == 0) ok = fail(scratch, &e, 0, "it lists no part-0 DataSet");
        if (!ok)
            vtk_bad_file(a, path, e.msg, err);
        else
            ok = series_steps(a, folder_of(path), &pvd.entries, out, err);
    }
    arena_free(scratch);
    return ok;
}

// ---- .series
// ----------------------------------------------------------------------------------------------------------

static bool series_entries(Arena *a, Str text, EntryList *out, Err *err) {
    Json doc;
    Err e = {};
    if (!json_parse(a, text, &doc, &e)) return VTK_FAIL(a, err, 0, "it is not JSON: %.*s", STR_ARG(e.msg));
    const Json *files = json_get(&doc, "files");
    if (!json_is(files, J_ARR)) return VTK_FAIL(a, err, 0, "it has no `files` list");
    for (size_t i = 0; i < files->arr.len; i++) {
        const Json *f = &files->arr.items[i];
        Str name = json_str(json_get(f, "name"));
        if (!name.ptr) return VTK_FAIL(a, err, 0, "a file entry has no `name`");
        double time;
        if (!json_f64(json_get(f, "time"), &time))
            return VTK_FAIL(a, err, 0, "`%.*s` has no numeric `time`", STR_ARG(name));
        if (!add_entry(a, out, name, time, err)) return false;
    }
    return true;
}

bool read_series(Arena *a, Str path, Dataset *out, Err *err) {
    Arena *scratch = arena_new();
    Str bytes;
    bool ok = vtk_read_file(scratch, a, path, &bytes, err);
    if (ok) {
        EntryList entries = {};
        Err e = {};
        ok = series_entries(scratch, bytes, &entries, &e);
        if (!ok)
            vtk_bad_file(a, path, e.msg, err);
        else
            ok = series_steps(a, folder_of(path), &entries, out, err);
    }
    arena_free(scratch);
    return ok;
}
