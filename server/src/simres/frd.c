// CalculiX `.frd` results (ASCII): nodes, elements and the result blocks of every step.
//
// The format is fixed-width, and numbers often touch (`-1.23456E+02-4.56789E+01`), so every field is cut by its column
// and never split on white space. An id is 5 columns wide in the short format (flag 0) and 10 in the long one (flag 1,
// what CalculiX writes now). Binary files (flag 2) are refused.
#include "simres/simres.h"

#include <math.h>

enum {
    VALUE_WIDTH = 12,    // one value (`E12.5`)
    VALUES_PER_LINE = 6, // on one `-1` or `-2` line of a result block
    // Of all result blocks together. A block holds a value for every node, also the ones it does not list, so a small
    // file could otherwise ask for any amount of memory.
    MAX_VALUES = 100000000,
};

// `pos` counts the lines read, so after a line is read it is that line's number, which the messages use.
typedef struct Parser {
    Arena *a, *tmp; // the dataset, and what is only needed while reading
    Str path, rest;
    size_t pos;
    Err *err;
    size_t id_width; // columns per id, 5 or 10; set by each node and element block
    bool saw_nodes;
    Index *point_of; // the point index of each node id: blocks name nodes by id, points are numbered in file order
    size_t values;   // held by the result blocks so far
    Dataset d;
    uint64_t group_step, group_increment; // of the current `1PSTEP` group
    // The group and time of the step the last result block went to. A block with the same key joins that step.
    bool has_key;
    uint64_t key[3];
} Parser;

[[gnu::format(printf, 2, 3)]] static bool format_error(Parser *p, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str detail = str_vfmt(p->a, fmt, args);
    va_end(args);
    fail(p->a, p->err, SIMRES_FORMAT, "`%.*s` could not be read: %.*s", STR_ARG(p->path), STR_ARG(detail));
    return false;
}

// An error that names the line just read.
[[gnu::format(printf, 2, 3)]] static bool line_error(Parser *p, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str detail = str_vfmt(p->a, fmt, args);
    va_end(args);
    format_error(p, "line %zu: %.*s", p->pos, STR_ARG(detail));
    return false; // said outright, so that analyzers know no output is used after it
}

static bool next_line(Parser *p, Str *line) {
    if (!str_next_line(&p->rest, line)) return false;
    p->pos++;
    return true;
}

// The next line inside a block. The file must not end here.
static bool line_in(Parser *p, const char *what, Str *line) {
    return next_line(p, line) || format_error(p, "the file ends in the middle of %s", what);
}

static bool boundary(Str s, size_t at) {
    return at == s.len || (at < s.len && ((unsigned char)s.ptr[at] & 0xc0) != 0x80);
}

// Columns start..end of the line, untrimmed. False when the line is too short or the cut would split a character.
static bool columns(Str line, size_t start, size_t end, Str *out) {
    if (start > end || !boundary(line, start) || !boundary(line, end)) return false;
    *out = (Str){line.ptr + start, end - start};
    return true;
}

// The same, trimmed, and empty when it cannot be cut.
static Str field(Str line, size_t start, size_t end) {
    Str out;
    return columns(line, start, end, &out) ? str_trim(out) : S("");
}

// The `E` number in `text`. Fortran writes an exponent past 99 without the `E` (`1.00000+100`), which is read too.
static bool number(Parser *p, Str text, double *out) {
    if (str_to_f64(text, out)) return true;
    size_t at = text.len;
    while (at > 0 && text.ptr[at - 1] != '+' && text.ptr[at - 1] != '-') at--;
    if (at <= 1) return false; // no sign, or only the leading one
    at--;
    // A value field is 12 columns; a longer step value is rare.
    char with_e[64];
    char *to = text.len < sizeof(with_e) ? with_e : arena_alloc(p->tmp, text.len + 1);
    memcpy(to, text.ptr, at);
    to[at] = 'E';
    memcpy(to + at + 1, text.ptr + at, text.len - at);
    return str_to_f64((Str){to, text.len + 1}, out);
}

// The step number and increment of `1PSTEP <counter> <step> <increment>`. The counter only counts the lines.
static void step_group(Parser *p, Str line) {
    uint64_t numbers[3] = {0, 0, 0};
    size_t n = 0;
    Str word;
    bool first = true;
    while (n < 3 && str_next_word(&line, &word)) {
        uint64_t v;
        if (!first && str_to_u64(word, &v)) numbers[n++] = v;
        first = false;
    }
    p->group_step = numbers[1];
    p->group_increment = numbers[2];
}

// The count and the id width of a `2C` or `3C` header: the last two numbers on the line are the count and the flag.
static bool block_header(Parser *p, Str header, size_t *count, size_t *width) {
    Str rest = header, word, last = STR_NONE, before = STR_NONE;
    while (str_next_word(&rest, &word)) {
        before = last;
        last = word;
    }
    uint64_t n = 0, flag = 0;
    if (!str_is_some(before) || !str_to_u64(before, &n) || n > SIZE_MAX || !str_to_u64(last, &flag) ||
        flag > UINT32_MAX) {
        Str trimmed = str_trim(header);
        return line_error(p, "this block header has no count and format flag: `%.*s`", STR_ARG(trimmed));
    }
    if (flag == 2)
        return format_error(p, "binary .frd is not supported; configure the solver to write ASCII .frd output");
    if (flag > 1) return line_error(p, "format flag %llu is not known (0 short, 1 long)", (unsigned long long)flag);
    *count = (size_t)n;
    *width = flag == 0 ? 5 : 10;
    return true;
}

// The id in columns 3 onwards of a `-1` line.
static bool id_at(Parser *p, Str line, const char *what, uint64_t *out) {
    Str text;
    if (!columns(line, 3, 3 + p->id_width, &text)) return line_error(p, "%s is too short", what);
    text = str_trim(text);
    return str_to_u64(text, out) || line_error(p, "%s has no id (`%.*s`)", what, STR_ARG(text));
}

// The value that starts at column `start`. All 12 columns must be on the line.
static bool number_at(Parser *p, Str line, size_t start, const char *what, double *out) {
    Str text;
    if (!columns(line, start, start + VALUE_WIDTH, &text)) return line_error(p, "%s is too short", what);
    text = str_trim(text);
    return number(p, text, out) || line_error(p, "`%.*s` in %s is not a number", STR_ARG(text), what);
}

static Str id_key(const uint64_t *id) { return (Str){(const char *)id, sizeof(*id)}; }

static bool find_point(const Parser *p, uint64_t id, uint32_t *out) {
    size_t at;
    if (!index_get(p->point_of, id_key(&id), &at)) return false;
    *out = (uint32_t)at;
    return true;
}

// A `-1` line per node (id, then x, y, z), closed by `-3`.
static bool node_block(Parser *p, Str header) {
    size_t count = 0, width = 0, read = 0;
    if (!block_header(p, header, &count, &width)) return false;
    if (p->d.steps.len) return line_error(p, "a node block comes after the results: a file must have one mesh");
    p->id_width = width;
    p->saw_nodes = true;
    for (;;) {
        Str line;
        if (!line_in(p, "a node block", &line)) return false;
        if (str_starts(line, S(" -3"))) break;
        if (!str_starts(line, S(" -1")))
            return line_error(p, "expected a node line (` -1`) or the end of the block (` -3`)");
        uint64_t id = 0;
        P3 point;
        if (!id_at(p, line, "a node line", &id)) return false;
        for (size_t k = 0; k < 3; k++)
            if (!number_at(p, line, 3 + width + k * VALUE_WIDTH, "a node line", &point.v[k])) return false;
        if (p->d.points.len >= UINT32_MAX)
            return line_error(p, "the mesh has more nodes than a 32-bit point id allows");
        if (!index_put(p->point_of, id_key(&id), p->d.points.len))
            return line_error(p, "node %llu is listed twice", (unsigned long long)id);
        list_push(p->a, &p->d.points, point);
        read++;
    }
    if (read != count) return line_error(p, "the node block says %zu nodes but lists %zu", count, read);
    return true;
}

// The VTK cell type and node count of a CalculiX element type. The corner nodes come first in both numberings, so the
// nodes keep CalculiX's order.
static bool element_type(uint64_t code, size_t *nodes, uint8_t *kind) {
    static const struct {
        uint8_t nodes, kind;
    } TYPES[] = {{8, CELL_HEXAHEDRON},
                 {6, CELL_WEDGE},
                 {4, CELL_TETRA},
                 {20, CELL_QUADRATIC_HEXAHEDRON},
                 {15, CELL_QUADRATIC_WEDGE},
                 {10, CELL_QUADRATIC_TETRA},
                 {3, CELL_TRIANGLE},
                 {6, CELL_QUADRATIC_TRIANGLE},
                 {4, CELL_QUAD},
                 {8, CELL_QUADRATIC_QUAD},
                 {2, CELL_LINE},
                 {3, CELL_QUADRATIC_EDGE}};
    if (code < 1 || code > COUNT_OF(TYPES)) return false;
    *nodes = TYPES[code - 1].nodes;
    *kind = TYPES[code - 1].kind;
    return true;
}

// The node ids of one element, on `-2` lines, read until it has all its type needs.
static bool element_nodes(Parser *p, uint64_t id, size_t width, size_t needed) {
    size_t got = 0;
    while (got < needed) {
        Str line;
        if (!line_in(p, "the node list of an element", &line)) return false;
        if (!str_starts(line, S(" -2")))
            return line_error(p, "element %llu needs %zu nodes: expected a node line (` -2`)", (unsigned long long)id,
                              needed);
        for (size_t k = 0; got < needed && 3 + (k + 1) * width <= line.len; k++, got++) {
            Str text = field(line, 3 + k * width, 3 + (k + 1) * width);
            uint64_t node;
            uint32_t point;
            if (!str_to_u64(text, &node))
                return line_error(p, "element %llu has a node id that is not a number (`%.*s`)", (unsigned long long)id,
                                  STR_ARG(text));
            if (!find_point(p, node, &point))
                return line_error(p, "element %llu uses node %llu, which is not in the node block",
                                  (unsigned long long)id, (unsigned long long)node);
            list_push(p->a, &p->d.connectivity, point);
        }
    }
    return true;
}

// A `-1` line per element (id, type, group, material), then its node ids. Group and material are not used.
static bool element_block(Parser *p, Str header) {
    size_t count = 0, width = 0, read = 0;
    if (!block_header(p, header, &count, &width)) return false;
    p->id_width = width;
    for (;;) {
        Str line;
        if (!line_in(p, "an element block", &line)) return false;
        if (str_starts(line, S(" -3"))) break;
        if (!str_starts(line, S(" -1")))
            return line_error(p, "expected an element line (` -1`) or the end of the block (` -3`)");
        uint64_t id = 0, code = 0;
        size_t needed = 0;
        uint8_t kind = 0;
        if (!id_at(p, line, "an element line", &id)) return false;
        if (!str_to_u64(field(line, 3 + width, 3 + width + 5), &code) || code > UINT32_MAX)
            return line_error(p, "element %llu has no type", (unsigned long long)id);
        if (!element_type(code, &needed, &kind))
            return line_error(p, "element %llu has type %llu, which is not a CalculiX element type",
                              (unsigned long long)id, (unsigned long long)code);
        if (!element_nodes(p, id, width, needed)) return false;
        list_push(p->a, &p->d.cell_types, kind);
        list_push(p->a, &p->d.cell_offsets, p->d.connectivity.len);
        read++;
    }
    if (read != count) return line_error(p, "the element block says %zu elements but lists %zu", count, read);
    return true;
}

// The name and components of a result block (`-4` and `-5` lines). Components named `ALL` are computed by CalculiX and
// have no values, so they are not counted.
static bool result_name(Parser *p, Str *name, size_t *per_node) {
    Str line;
    if (!line_in(p, "a result block", &line)) return false;
    if (!str_starts(line, S(" -4"))) return line_error(p, "expected a result name line (` -4`)");
    *name = field(line, 5, 13);
    Str rest, word;
    uint64_t components = 0;
    if (!columns(line, 13, line.len, &rest) || !str_next_word(&rest, &word) || !str_to_u64(word, &components))
        return line_error(p, "result `%.*s` has no component count", STR_ARG(*name));
    *per_node = 0;
    for (uint64_t i = 0; i < components; i++) {
        if (!line_in(p, "a result block", &line)) return false;
        if (!str_starts(line, S(" -5")))
            return line_error(p, "result `%.*s`: expected a component line (` -5`)", STR_ARG(*name));
        if (!str_eq(field(line, 5, 13), S("ALL"))) (*per_node)++;
    }
    return true;
}

// The value lines of a result block, up to `-3`. `values` is null when the block has no components.
static bool result_values(Parser *p, Str name, size_t per_node, double *values) {
    for (;;) {
        Str line;
        if (!line_in(p, "a result block", &line)) return false;
        if (str_starts(line, S(" -3"))) return true;
        if (!str_starts(line, S(" -1")))
            return line_error(p, "result `%.*s`: expected a value line (` -1`) or the end of the block (` -3`)",
                              STR_ARG(name));
        uint64_t id = 0;
        uint32_t point = 0;
        if (!id_at(p, line, "a value line", &id)) return false;
        if (!find_point(p, id, &point))
            return line_error(p, "result `%.*s` has node %llu, which is not in the node block", STR_ARG(name),
                              (unsigned long long)id);
        // The first values are on the `-1` line; the rest of a node's values are on `-2` lines.
        for (size_t got = 0; got < per_node;) {
            for (size_t k = 0; got < per_node && k < VALUES_PER_LINE; k++, got++) {
                double value = 0;
                if (!number_at(p, line, 3 + p->id_width + k * VALUE_WIDTH, "a value line", &value)) return false;
                if (values) values[(size_t)point * per_node + got] = value; // null only without any node
            }
            if (got < per_node) {
                if (!line_in(p, "a result block", &line)) return false;
                if (!str_starts(line, S(" -2")))
                    return line_error(p, "node %llu of `%.*s` has %zu values: expected a continuation line (` -2`)",
                                      (unsigned long long)id, STR_ARG(name), per_node);
            }
        }
    }
}

// A `  100C` line starts a result block: its step value, the array's name and components, a value line per node.
static bool result_block(Parser *p, Str header) {
    if (!p->saw_nodes) return line_error(p, "a result block comes before the node block");
    // The step value follows the 5-character code after `100CL`: `  100CL  101 1.000000000 ...`.
    Str after, word;
    double time;
    if (!columns(header, 12, header.len, &after) || !str_next_word(&after, &word) || !number(p, word, &time))
        return line_error(p, "this result block has no step value");
    uint64_t key[3] = {p->group_step, p->group_increment, 0};
    memcpy(&key[2], &time, sizeof(time));
    if (!p->has_key || memcmp(key, p->key, sizeof(key)) != 0) {
        list_push(p->a, &p->d.steps, (Step){.time = time});
        memcpy(p->key, key, sizeof(key));
        p->has_key = true;
    }

    Str name = S("");
    size_t per_node = 0;
    if (!result_name(p, &name, &per_node)) return false;

    // Nodes the block does not list keep NaN.
    F64List values = {};
    if (per_node && p->d.points.len) {
        if (per_node > (MAX_VALUES - p->values) / p->d.points.len)
            return line_error(p, "the results hold more than %d values", MAX_VALUES);
        values.len = values.cap = p->d.points.len * per_node;
        p->values += values.len;
        values.items = NEW_N(p->a, double, values.len);
        for (size_t i = 0; i < values.len; i++) values.items[i] = NAN;
    }
    if (!result_values(p, name, per_node, values.items)) return false;

    if (per_node) {
        // A block with the same name replaces an earlier one in the same step.
        ArrayList *arrays = &p->d.steps.items[p->d.steps.len - 1].point_data;
        for (size_t i = 0; i < arrays->len; i++) {
            if (str_eq(arrays->items[i].name, name)) {
                list_remove(arrays, i);
                break;
            }
        }
        list_push(p->a, arrays, (Array){.name = str_dup(p->a, name), .components = per_node, .values = values});
    }
    return true;
}

// Reads the blocks in order until the end line. Lines that start no block this reader uses (the `1C` and `1U` header
// lines, anything unknown) are skipped.
static bool parse(Parser *p) {
    list_push(p->a, &p->d.cell_offsets, 0);
    Str line;
    while (next_line(p, &line)) {
        if (str_eq(str_trim(line), S("9999"))) {
            if (!p->saw_nodes)
                return format_error(p, "there is no node block (2C): this is not a CalculiX result file");
            // A mesh without results is still useful: one step at time 0, with no arrays.
            if (!p->d.steps.len) list_push(p->a, &p->d.steps, (Step){});
            return true;
        }
        if (str_starts(line, S("    2C"))) {
            if (!node_block(p, line)) return false;
        } else if (str_starts(line, S("    3C"))) {
            if (!element_block(p, line)) return false;
        } else if (str_starts(line, S("    1PSTEP"))) {
            step_group(p, line);
        } else if (str_starts(line, S("  100C"))) {
            if (!result_block(p, line)) return false;
        }
    }
    return format_error(p, "the file has no end line (9999): it is truncated");
}

// The mesh comes from the node and element blocks. Result blocks that share a `1PSTEP` step number, increment number
// and time become one step of the dataset, in file order.
bool read_frd(Arena *a, Str path, Dataset *out, Err *err) {
    Arena *tmp = arena_new();
    Str data;
    bool ok = file_read(tmp, path, SIZE_MAX, &data, err);
    if (!ok && err) *err = (Err){SIMRES_IO, str_dup(a, err->msg)};
    if (ok) {
        Parser p = {.a = a, .tmp = tmp, .path = path, .err = err, .id_width = 10, .point_of = index_new(tmp, 1024)};
        // Lossy, so that a binary file reaches the header check instead of failing on its first byte that is not text.
        p.rest = utf8_lossy(tmp, data);
        ok = parse(&p);
        if (ok) *out = p.d;
    }
    arena_free(tmp);
    return ok && dataset_validate(a, out, err);
}
