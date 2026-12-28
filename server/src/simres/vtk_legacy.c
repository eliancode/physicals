// Legacy .vtk files: ASCII or BINARY, UNSTRUCTURED_GRID or POLYDATA. Text is read as words and lines; in a binary file
// the data blocks are big-endian values right where the cursor is.
#include "base/text.h"
#include "simres/vtk.h"

typedef struct Lex {
    Arena *s; // temporaries, and where failures are written
    Arena *a; // the caller's: names and values that are kept
    Str bytes;
    size_t pos;
    bool binary;
    Err *err;
} Lex;

#define BAD(...) VTK_FAIL(lx->s, lx->err, 0, __VA_ARGS__)

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

static size_t skip_space(const Lex *lx, size_t at) {
    while (at < lx->bytes.len && is_space(lx->bytes.ptr[at])) at++;
    return at;
}

// The next word, without moving past it. Empty at the end of the file and where the bytes are not text.
static Str peek_word(const Lex *lx) {
    size_t start = skip_space(lx, lx->pos), end = start;
    while (end < lx->bytes.len && !is_space(lx->bytes.ptr[end])) end++;
    Str word = str_sub(lx->bytes, start, end);
    return utf8_valid(word) ? word : S("");
}

static bool next_is(const Lex *lx, Str keyword) { return str_eq_nocase(peek_word(lx), keyword); }

static Str trim_end(Str s) {
    Str t = str_trim(s);
    return t.len ? str_sub(s, 0, (size_t)(t.ptr - s.ptr) + t.len) : S("");
}

// The next line as it is, possibly empty, without trailing blanks. Moves past the newline.
static bool raw_line(Lex *lx, Str *out) {
    if (lx->pos >= lx->bytes.len) return BAD("the file ends early");
    Str rest = str_from_pos(lx->bytes, lx->pos);
    const char *newline = memchr(rest.ptr, '\n', rest.len);
    size_t len = newline ? (size_t)(newline - rest.ptr) : rest.len;
    *out = trim_end(utf8_lossy(lx->s, str_sub(rest, 0, len)));
    lx->pos += MIN(len + 1, rest.len);
    return true;
}

// The next line that is not blank, without leading blanks.
static bool line(Lex *lx, Str *out) {
    lx->pos = skip_space(lx, lx->pos);
    return raw_line(lx, out);
}

// The `n`th white-space separated field of a line, STR_NONE when there are fewer.
static Str field(Str text, size_t n) {
    Str rest = text, word;
    for (size_t i = 0; str_next_word(&rest, &word); i++)
        if (i == n) return word;
    return STR_NONE;
}

typedef struct Ty {
    bool bit; // packed, one per value
    VtkNum num;
} Ty;

static bool data_type(Lex *lx, Str name, Ty *out) {
    if (!name.ptr) return BAD("a data type is missing");
    *out = (Ty){str_eq_nocase(name, S("bit")), vtk_num_legacy(name)};
    if (!out->bit && out->num == VTK_NONE) return BAD("`%.*s` is not a VTK data type", STR_ARG(name));
    return true;
}

static bool count_word(Lex *lx, Str word, size_t *out) {
    if (!word.ptr) return BAD("a count is missing");
    uint64_t v;
    if (!str_to_u64(word, &v)) return BAD("`%.*s` is not a count", STR_ARG(word));
    *out = v;
    return true;
}

// `count` values of type `ty`, into `keep`.
static bool values(Lex *lx, Arena *keep, size_t count, Ty ty, double **out) {
    if (lx->binary) {
        size_t len;
        if (ty.bit)
            len = count / 8 + (count % 8 != 0);
        else if (!vtk_mul(lx->s, count, vtk_num_size(ty.num), &len, lx->err))
            return false;
        if (!vtk_within(lx->s, lx->bytes.len, lx->pos, len, lx->err)) return false;
        const uint8_t *block = (const uint8_t *)lx->bytes.ptr + lx->pos;
        lx->pos += len;
        double *v = NEW_N(keep, double, count);
        if (ty.bit)
            for (size_t i = 0; i < count; i++) v[i] = (double)((block[i / 8] >> (7 - i % 8)) & 1);
        else
            vtk_decode(block, count, ty.num, true, v);
        *out = v;
        return true;
    }
    // Each word takes at least a byte and a separator, so a count beyond this fails before it is filled.
    size_t fits = (lx->bytes.len - lx->pos + 1) / 2;
    double *v = NEW_N(keep, double, MIN(count, fits));
    for (size_t i = 0; i < count; i++) {
        Str word = peek_word(lx);
        if (!word.len) return BAD("the values end early");
        lx->pos = skip_space(lx, lx->pos) + word.len;
        double value;
        if (!vtk_number(word.ptr, word.len, &value)) return BAD("`%.*s` is not a number", STR_ARG(word));
        v[i] = value;
    }
    *out = v;
    return true;
}

static bool index_values(Lex *lx, size_t count, Ty ty, const char *what, size_t **out) {
    double *v = nullptr;
    if (!values(lx, lx->s, count, ty, &v)) return false;
    size_t *list = NEW_N(lx->s, size_t, count);
    for (size_t i = 0; i < count; i++)
        if (!vtk_index(lx->s, v[i], what, &list[i], lx->err)) return false;
    *out = list;
    return true;
}

// ---- cells ----------------------------------------------------------------------------------------------------------

// One family of cells: point ids, and where each cell's ids end.
typedef struct Cells {
    U32List ids;
    LIST(size_t) ends;
} Cells;

static bool push_cell(Lex *lx, Cells *cells, const size_t *ids, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint32_t id;
        if (!vtk_point_id(lx->s, ids[i], &id, lx->err)) return false;
        list_push(lx->s, &cells->ids, id);
    }
    list_push(lx->s, &cells->ends, cells->ids.len);
    return true;
}

// The newer form: `CELLS nOffsets nConnectivity` with an OFFSETS and a CONNECTIVITY array.
static bool offset_cells(Lex *lx, size_t a, size_t b, Cells *out) {
    Str head;
    if (!line(lx, &head)) return false;
    VtkNum num = vtk_num_legacy(field(head, 1));
    if (num == VTK_NONE) return BAD("the OFFSETS line has no data type");
    Ty ty = {false, num};
    double *offset_values, *conn_values;
    if (!values(lx, lx->s, a, ty, &offset_values) || !line(lx, &head)) return false;
    Str prefix = S("CONNECTIVITY");
    if (!str_eq_nocase(str_sub(head, 0, prefix.len), prefix))
        return BAD("expected CONNECTIVITY after OFFSETS, found `%.*s`", STR_ARG(head));
    if (!values(lx, lx->s, b, ty, &conn_values)) return false;
    if (a == 0) return true;
    size_t *offsets = NEW_N(lx->s, size_t, a), *conn = NEW_N(lx->s, size_t, b);
    for (size_t i = 0; i < a; i++)
        if (!vtk_index(lx->s, offset_values[i], "an offset", &offsets[i], lx->err)) return false;
    for (size_t i = 0; i < b; i++)
        if (!vtk_index(lx->s, conn_values[i], "a point id", &conn[i], lx->err)) return false;
    if (offsets[0] != 0 || offsets[a - 1] != b)
        return BAD("the OFFSETS do not start at 0 and end at the connectivity size");
    for (size_t i = 1; i < a; i++) {
        size_t from = offsets[i - 1], to = offsets[i];
        if (from > to || to > b) return BAD("the OFFSETS are not in order");
        if (!push_cell(lx, out, conn + from, to - from)) return false;
    }
    return true;
}

// The old form: `CELLS n size`, each cell being `count id ...`.
static bool counted_cells(Lex *lx, size_t a, size_t b, Cells *out) {
    size_t *all;
    if (!index_values(lx, b, (Ty){false, VTK_I32}, "a cell entry", &all)) return false;
    size_t at = 0;
    for (size_t i = 0; i < a; i++) {
        if (at >= b) return BAD("the cell list ends early");
        size_t count = all[at], start = at + 1, end;
        if (!vtk_add(lx->s, start, count, &end, lx->err)) return false;
        if (end > b) return BAD("the cell list ends early");
        if (!push_cell(lx, out, all + start, count)) return false;
        at = end;
    }
    if (at != b) return BAD("the cells use %zu of the %zu values in their CELLS line", at, b);
    return true;
}

// ---- attributes -----------------------------------------------------------------------------------------------------

// Skips a METADATA block whose keyword line has been read; it runs to an empty line.
static bool skip_metadata_body(Lex *lx) {
    Str text;
    do {
        if (!raw_line(lx, &text)) return false;
    } while (text.len);
    return true;
}

// Reads the values of one array and adds it.
static bool add_array(Lex *lx, ArrayList *out, Str name, size_t comps, size_t count, Ty ty) {
    size_t len;
    double *v;
    if (!vtk_mul(lx->s, count, comps, &len, lx->err) || !values(lx, lx->a, len, ty, &v)) return false;
    Array array = {str_dup(lx->a, name), comps, {v, len, len}};
    list_push(lx->a, out, array);
    return true;
}

// The arrays of a FIELD section, after its `FIELD name narrays` line: each has a line `name ncomp ntuples type` and
// then its values. `tuples` gets each array's tuple count.
static bool read_field(Lex *lx, Str header, ArrayList *out, SizeList *tuples) {
    size_t count;
    if (!count_word(lx, field(header, 2), &count)) return false;
    for (size_t i = 0; i < count; i++) {
        Str text;
        if (!line(lx, &text)) return false;
        Str name = field(text, 0), type = field(text, 3);
        if (!type.ptr)
            return BAD("the FIELD array line `%.*s` needs a name, components, tuples and a type", STR_ARG(text));
        size_t comps = 0, n = 0, len = 0;
        Ty ty = {};
        if (!count_word(lx, field(text, 1), &comps) || !count_word(lx, field(text, 2), &n)) return false;
        if (comps == 0) return BAD("FIELD array `%.*s` has no components", STR_ARG(name));
        if (!vtk_mul(lx->s, n, comps, &len, lx->err) || !data_type(lx, type, &ty)) return false;
        if (!add_array(lx, out, name, comps, n, ty)) return false;
        list_push(lx->s, tuples, n);
    }
    return true;
}

static bool scalars(Lex *lx, size_t count, ArrayList *out) {
    Str text;
    if (!line(lx, &text)) return false;
    Str name = field(text, 1), lanes = field(text, 3);
    if (!name.ptr) return BAD("SCALARS has no name");
    Ty ty = {};
    size_t comps = 1;
    if (!data_type(lx, field(text, 2), &ty)) return false;
    if (lanes.ptr && !count_word(lx, lanes, &comps)) return false;
    if (comps == 0) return BAD("SCALARS `%.*s` has no components", STR_ARG(name));
    if (next_is(lx, S("METADATA")) && (!line(lx, &text) || !skip_metadata_body(lx))) return false;
    if (next_is(lx, S("LOOKUP_TABLE")) && !line(lx, &text)) return false;
    return add_array(lx, out, name, comps, count, ty);
}

static bool vectors(Lex *lx, size_t count, size_t comps, ArrayList *out) {
    Str text;
    if (!line(lx, &text)) return false;
    Str name = field(text, 1);
    Ty ty = {};
    if (!name.ptr) return BAD("an attribute has no name");
    return data_type(lx, field(text, 2), &ty) && add_array(lx, out, name, comps, count, ty);
}

static bool texture_coordinates(Lex *lx, size_t count, ArrayList *out) {
    Str text;
    if (!line(lx, &text)) return false;
    Str name = field(text, 1), lanes = field(text, 2);
    if (!name.ptr) return BAD("TEXTURE_COORDINATES has no name");
    if (!lanes.ptr) return BAD("TEXTURE_COORDINATES has no dimension");
    size_t comps;
    Ty ty = {};
    if (!count_word(lx, lanes, &comps) || !data_type(lx, field(text, 3), &ty)) return false;
    if (comps == 0) return BAD("texture coordinates `%.*s` have dimension 0", STR_ARG(name));
    return add_array(lx, out, name, comps, count, ty);
}

// Colours are not drawn, so the values are read past and dropped.
static bool color_scalars(Lex *lx, size_t count) {
    Str text;
    if (!line(lx, &text)) return false;
    Str lanes = field(text, 2);
    if (!lanes.ptr) return BAD("COLOR_SCALARS has no count");
    size_t comps, len;
    double *dropped;
    return count_word(lx, lanes, &comps) && vtk_mul(lx->s, count, comps, &len, lx->err) &&
           values(lx, lx->s, len, (Ty){false, VTK_U8}, &dropped);
}

static bool field_attributes(Lex *lx, size_t count, ArrayList *out) {
    Str text;
    ArrayList arrays = {};
    SizeList tuples = {};
    if (!line(lx, &text) || !read_field(lx, text, &arrays, &tuples)) return false;
    for (size_t i = 0; i < arrays.len; i++) {
        if (tuples.items[i] != count)
            return BAD("FIELD array `%.*s` has %zu tuples, need %zu", STR_ARG(arrays.items[i].name), tuples.items[i],
                       count);
        list_push(lx->a, out, arrays.items[i]);
    }
    return true;
}

// The attribute sections of POINT_DATA or CELL_DATA, up to the first word that is not one.
static bool attributes(Lex *lx, size_t count, ArrayList *out) {
    for (;;) {
        bool ok;
        Str text;
        if (next_is(lx, S("METADATA")))
            ok = line(lx, &text) && skip_metadata_body(lx);
        else if (next_is(lx, S("SCALARS")))
            ok = scalars(lx, count, out);
        else if (next_is(lx, S("VECTORS")) || next_is(lx, S("NORMALS")))
            ok = vectors(lx, count, 3, out);
        else if (next_is(lx, S("TENSORS")))
            ok = vectors(lx, count, 9, out);
        else if (next_is(lx, S("TEXTURE_COORDINATES")))
            ok = texture_coordinates(lx, count, out);
        else if (next_is(lx, S("COLOR_SCALARS")))
            ok = color_scalars(lx, count);
        else if (next_is(lx, S("FIELD")))
            ok = field_attributes(lx, count, out);
        else
            return true;
        if (!ok) return false;
    }
}

// ---- the file -------------------------------------------------------------------------------------------------------

typedef struct Legacy {
    bool grid;
    bool has_points, has_cells, has_types;
    double *points;
    size_t point_count;
    Cells cells;
    Cells poly[4]; // vertices, lines, polygons, strips: the order in which poly-data cells are stored
    LIST(uint8_t) types;
    ArrayList point_data, cell_data;
} Legacy;

static bool header(Lex *lx, bool *grid) {
    Str text;
    if (!raw_line(lx, &text)) return false;
    if (!str_starts(text, S("# vtk DataFile")))
        return BAD("it does not start with `# vtk DataFile`, so it is not a legacy VTK file");
    for (int i = 0; i < 2; i++) // the title, then the format
        if (!raw_line(lx, &text)) return false;
    lx->binary = str_eq_nocase(text, S("BINARY"));
    if (!lx->binary && !str_eq_nocase(text, S("ASCII"))) {
        char *upper = str_c(lx->s, text);
        for (size_t i = 0; i < text.len; i++)
            if (upper[i] >= 'a' && upper[i] <= 'z') upper[i] = (char)(upper[i] - 'a' + 'A');
        return BAD("the format line says `%.*s`, not ASCII or BINARY", (int)text.len, upper);
    }
    if (!raw_line(lx, &text)) return false;
    Str kind = field(text, 1);
    if (!kind.ptr) return BAD("the DATASET line is missing");
    *grid = str_eq_nocase(kind, S("UNSTRUCTURED_GRID"));
    if (!*grid && !str_eq_nocase(kind, S("POLYDATA"))) {
        char *upper = str_c(lx->s, kind);
        for (size_t i = 0; i < kind.len; i++)
            if (upper[i] >= 'a' && upper[i] <= 'z') upper[i] = (char)(upper[i] - 'a' + 'A');
        return BAD("it is a %.*s, and only UNSTRUCTURED_GRID and POLYDATA are read; convert it to .vtu or .vtp first, "
                   "for example with meshio",
                   (int)kind.len, upper);
    }
    return true;
}

static bool section(Lex *lx, Str text, Legacy *f) {
    Str key = field(text, 0), first = field(text, 1), second = field(text, 2);
    if (!key.ptr) key = S("");
    size_t n, b;
    if (str_eq_nocase(key, S("POINTS"))) {
        Ty ty = {};
        size_t len;
        if (!count_word(lx, first, &n) || !data_type(lx, second, &ty) || !vtk_mul(lx->s, n, 3, &len, lx->err) ||
            !values(lx, lx->a, len, ty, &f->points))
            return false;
        f->point_count = n;
        f->has_points = true;
        return true;
    }
    static const char *const cell_keys[] = {"VERTICES", "LINES", "POLYGONS", "TRIANGLE_STRIPS", "CELLS"};
    for (size_t k = 0; k < COUNT_OF(cell_keys); k++) {
        if (!str_eq_nocase(key, str_from(cell_keys[k]))) continue;
        if (!count_word(lx, first, &n) || !count_word(lx, second, &b)) return false;
        Cells cells = {};
        if (!(next_is(lx, S("OFFSETS")) ? offset_cells(lx, n, b, &cells) : counted_cells(lx, n, b, &cells)))
            return false;
        if (k < 4)
            f->poly[k] = cells;
        else
            f->cells = cells, f->has_cells = true;
        return true;
    }
    if (str_eq_nocase(key, S("CELL_TYPES"))) {
        double *v;
        if (!count_word(lx, first, &n) || !values(lx, lx->s, n, (Ty){false, VTK_I32}, &v)) return false;
        f->types.len = 0;
        for (size_t i = 0; i < n; i++) {
            uint8_t type;
            if (!vtk_type_byte(lx->s, v[i], &type, lx->err)) return false;
            list_push(lx->s, &f->types, type);
        }
        f->has_types = true;
        return true;
    }
    bool points = str_eq_nocase(key, S("POINT_DATA"));
    if (points || str_eq_nocase(key, S("CELL_DATA")))
        return count_word(lx, first, &n) && attributes(lx, n, points ? &f->point_data : &f->cell_data);
    if (str_eq_nocase(key, S("FIELD"))) { // field data that belongs to neither points nor cells
        ArrayList dropped = {};
        SizeList tuples = {};
        return read_field(lx, text, &dropped, &tuples);
    }
    if (str_eq_nocase(key, S("LOOKUP_TABLE"))) { // a colour table: a name, a size, then size RGBA entries
        size_t len;
        double *dropped;
        return count_word(lx, second, &n) && vtk_mul(lx->s, n, 4, &len, lx->err) &&
               values(lx, lx->s, len, (Ty){false, VTK_F32}, &dropped);
    }
    if (str_eq_nocase(key, S("METADATA"))) return skip_metadata_body(lx);
    Str lower = str_lower(lx->s, key);
    return BAD("the file has an unexpected `%.*s` section", STR_ARG(lower));
}

static bool assemble(Lex *lx, Legacy *f, Dataset *out) {
    Arena *a = lx->a;
    if (!f->has_points) return BAD("it has no POINTS section");
    Cells all = f->cells;
    LIST(uint8_t) types = {f->types.items, f->types.len, f->types.cap};
    if (f->grid) {
        if (!f->has_cells) return BAD("it has no CELLS section");
        if (!f->has_types) return BAD("it has no CELL_TYPES section");
        if (types.len != all.ends.len) return BAD("it has %zu cell types for %zu cells", types.len, all.ends.len);
    } else {
        all = (Cells){};
        types.len = types.cap = 0;
        types.items = nullptr;
        for (size_t k = 0; k < 4; k++) {
            const Cells *part = &f->poly[k];
            size_t prev = 0;
            list_for(const size_t, end, &part->ends) {
                uint8_t type;
                if (!vtk_poly_type(lx->s, (VtkPolyKind)k, *end - prev, &type, lx->err)) return false;
                list_push(lx->s, &types, type);
                for (size_t i = prev; i < *end; i++) list_push(lx->s, &all.ids, part->ids.items[i]);
                list_push(lx->s, &all.ends, all.ids.len);
                prev = *end;
            }
        }
    }
    Dataset d = {};
    d.points.items = (P3 *)f->points; // a P3 is three doubles
    d.points.len = d.points.cap = f->point_count;
    size_t cells = all.ends.len, links = all.ids.len;
    d.cell_types.items = NEW_N(a, uint8_t, cells);
    d.cell_types.len = d.cell_types.cap = cells;
    d.cell_offsets.items = NEW_N(a, size_t, cells + 1);
    d.cell_offsets.len = d.cell_offsets.cap = cells + 1;
    d.connectivity.items = NEW_N(a, uint32_t, links);
    d.connectivity.len = d.connectivity.cap = links;
    if (cells) {
        memcpy(d.cell_types.items, types.items, cells);
        memcpy(d.cell_offsets.items + 1, all.ends.items, cells * sizeof(size_t));
    }
    if (links) memcpy(d.connectivity.items, all.ids.items, links * sizeof(uint32_t));
    Step step = {0, f->point_data, f->cell_data};
    list_push(a, &d.steps, step);
    *out = d;
    return true;
}

static bool parse_file(Lex *lx, Dataset *out) {
    Legacy *f = NEW(lx->s, Legacy);
    if (!header(lx, &f->grid)) return false;
    for (;;) {
        lx->pos = skip_space(lx, lx->pos);
        if (lx->pos >= lx->bytes.len) break;
        Str text;
        if (!line(lx, &text) || !section(lx, text, f)) return false;
    }
    return assemble(lx, f, out);
}

bool read_vtk_legacy(Arena *a, Str path, Dataset *out, Err *err) {
    Arena *scratch = arena_new();
    Str bytes;
    bool ok = vtk_read_file(scratch, a, path, &bytes, err);
    if (ok) {
        Err e = {};
        Lex lx = {.s = scratch, .a = a, .bytes = bytes, .err = &e};
        ok = parse_file(&lx, out);
        if (!ok) vtk_bad_file(a, path, e.msg, err);
    }
    arena_free(scratch);
    return ok && dataset_validate(a, out, err);
}
