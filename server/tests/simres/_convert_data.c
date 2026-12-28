// Data sets built in code, for the geometry and conversion tests. Include it; everything is static, so that compiling
// it as a helper of the folder's tests adds no symbols.
#include "base/base.h"
#include "simres/simres.h"

typedef struct Cell {
    uint8_t kind;
    size_t n;
    uint32_t ids[10];
} Cell;

static Dataset data_new(Arena *a) {
    Dataset d = {};
    list_push(a, &d.cell_offsets, 0);
    list_push(a, &d.steps, (Step){});
    return d;
}

static void data_point(Arena *a, Dataset *d, double x, double y, double z) {
    list_push(a, &d->points, (P3){{x, y, z}});
}

static void data_cell(Arena *a, Dataset *d, uint8_t kind, const uint32_t *ids, size_t n) {
    list_push(a, &d->cell_types, kind);
    for (size_t i = 0; i < n; i++) list_push(a, &d->connectivity, ids[i]);
    list_push(a, &d->cell_offsets, d->connectivity.len);
}

static Dataset data_mesh(Arena *a, const double (*points)[3], size_t np, const Cell *cells, size_t nc) {
    Dataset d = data_new(a);
    for (size_t i = 0; i < np; i++) data_point(a, &d, points[i][0], points[i][1], points[i][2]);
    for (size_t i = 0; i < nc; i++) data_cell(a, &d, cells[i].kind, cells[i].ids, cells[i].n);
    return d;
}

static void data_array(Arena *a, ArrayList *list, const char *name, size_t components, const double *values, size_t n) {
    Array array = {.name = str_from(name), .components = components};
    for (size_t i = 0; i < n; i++) list_push(a, &array.values, values[i]);
    list_push(a, list, array);
}

// A box of n[0] x n[1] x n[2] hexahedra, or of six tetrahedra in each place.
static Dataset data_box(Arena *a, const size_t n[3], const double size[3], bool tets) {
    Dataset d = data_new(a);
    for (size_t k = 0; k <= n[2]; k++)
        for (size_t j = 0; j <= n[1]; j++)
            for (size_t i = 0; i <= n[0]; i++)
                data_point(a, &d, size[0] * (double)i / (double)n[0], size[1] * (double)j / (double)n[1],
                           size[2] * (double)k / (double)n[2]);
#define ID(i, j, k) (uint32_t)((i) + (n[0] + 1) * ((j) + (n[1] + 1) * (k)))
    for (size_t k = 0; k < n[2]; k++) {
        for (size_t j = 0; j < n[1]; j++) {
            for (size_t i = 0; i < n[0]; i++) {
                uint32_t c[8] = {ID(i, j, k),     ID(i + 1, j, k),     ID(i + 1, j + 1, k),     ID(i, j + 1, k),
                                 ID(i, j, k + 1), ID(i + 1, j, k + 1), ID(i + 1, j + 1, k + 1), ID(i, j + 1, k + 1)};
                if (!tets) {
                    data_cell(a, &d, CELL_HEXAHEDRON, c, 8);
                    continue;
                }
                const int split[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                         {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
                for (int t = 0; t < 6; t++) {
                    uint32_t ids[4] = {c[split[t][0]], c[split[t][1]], c[split[t][2]], c[split[t][3]]};
                    data_cell(a, &d, CELL_TETRA, ids, 4);
                }
            }
        }
    }
#undef ID
    return d;
}

// The numbers of the JSON array that follows `"key":` in text, flattened, correctly rounded (json_parse rounds as serde
// does, which is not always). "NaN", "inf" and "-inf" are read too.
static F64List data_numbers(Arena *a, Str text, const char *key) {
    F64List out = {};
    ptrdiff_t at = str_find(text, str_fmt(a, "\"%s\":", key));
    if (at < 0) return out;
    size_t i = (size_t)at + strlen(key) + 3;
    int depth = 0;
    while (i < text.len) {
        char c = text.ptr[i];
        if (c == '[')
            depth++, i++;
        else if (c == ']') {
            i++;
            if (--depth == 0) break;
        } else if (c == ',' || c == '"') {
            i++;
        } else {
            size_t end = i;
            while (end < text.len && !strchr(",]\"", text.ptr[end])) end++;
            double v;
            if (str_to_f64(str_sub(text, i, end), &v)) list_push(a, &out, v);
            i = end;
        }
    }
    return out;
}

// The writers of the hand-made golden shapes: NaN and infinities are strings.
static void data_num(JsonWriter *w, double v) {
    if (__builtin_isnan(v))
        jw_str(w, S("NaN"));
    else if (__builtin_isinf(v))
        jw_str(w, v > 0 ? S("inf") : S("-inf"));
    else
        jw_f64(w, v);
}

static void data_nums(JsonWriter *w, const double *v, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) data_num(w, v[i]);
    jw_arr_end(w);
}

static void data_ids(JsonWriter *w, const uint32_t *v, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) jw_u64(w, v[i]);
    jw_arr_end(w);
}
