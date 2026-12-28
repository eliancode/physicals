// A design of several parts: which parts there are, which are the same one, and where each stands. A design of one part
// is an assembly of one. Also the tree of names, colours and places that the STEP file is written from.
#include "base/os.h"
#include "cad/internal.h"
#include <math.h>

enum { MAX_INSTANCES = 300, MAX_NAME_CHARS = 40, MAX_DEPTH = 64, MAX_VISITS = 200000 };

bool plan_fail(Arena *a, Err *err, CadAt at, const char *format, ...) {
    va_list args;
    va_start(args, format);
    Str message = str_vfmt(a, format, args);
    va_end(args);
    Str file = at.file ? path_name(str_from(at.file)) : S("?");
    return fail(a, err, 0, "%.*s:%d: %.*s", STR_ARG(file), at.line, STR_ARG(message));
}

Str repr_text(Arena *a, Str s) {
    char quote = str_find_char(s, '\'') >= 0 && str_find_char(s, '"') < 0 ? '"' : '\'';
    Buf out = {};
    buf_char(&out, quote);
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c == '\\' || c == (unsigned char)quote)
            buf_char(&out, '\\'), buf_char(&out, (char)c);
        else if (c == '\n' || c == '\r' || c == '\t')
            buf_char(&out, '\\'), buf_char(&out, c == '\n' ? 'n' : c == '\r' ? 'r' : 't');
        else if (c < 0x20 || c == 0x7f)
            buf_fmt(&out, "\\x%02x", c);
        else
            buf_char(&out, (char)c);
    }
    buf_char(&out, quote);
    return buf_take(&out, a);
}

void pose_of(Mat m, double out[7]) {
    const double (*r)[4] = m.m;
    double trace = r[0][0] + r[1][1] + r[2][2];
    double w, x, y, z, largest;
    // The branches of gp_Quaternion::SetMatrix: they decide which of the two signs a rotation gets.
    if (trace > 0) {
        largest = trace + 1;
        w = largest, x = r[2][1] - r[1][2], y = r[0][2] - r[2][0], z = r[1][0] - r[0][1];
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        largest = 1 + r[0][0] - r[1][1] - r[2][2];
        w = r[2][1] - r[1][2], x = largest, y = r[0][1] + r[1][0], z = r[0][2] + r[2][0];
    } else if (r[1][1] > r[2][2]) {
        largest = 1 + r[1][1] - r[0][0] - r[2][2];
        w = r[0][2] - r[2][0], x = r[0][1] + r[1][0], y = largest, z = r[1][2] + r[2][1];
    } else {
        largest = 1 + r[2][2] - r[0][0] - r[1][1];
        w = r[1][0] - r[0][1], x = r[0][2] + r[2][0], y = r[1][2] + r[2][1], z = largest;
    }
    double k = 0.5 / sqrt(largest);
    const double values[7] = {r[0][3], r[1][3], r[2][3], w * k, x * k, y * k, z * k};
    for (int i = 0; i < 7; i++) out[i] = round_to(values[i], 6);
}

// ---- the leaves -----------------------------------------------------------------------------------------------------

typedef struct Leaf {
    Shape node;
    Occ occ; // with its own place
    Mat above;
    Str name, color; // the colour may be a group's
    LIST(int) within;
} Leaf;

typedef struct Walk {
    Arena *arena;
    Err *err;
    LIST(Leaf) leaves;
    LIST(int) within;
    size_t visits, count; // count: every leaf, also those beyond the limit
} Walk;

// "#5B8DEF" in lower case; STR_NONE stays.
static bool colour_of(Arena *a, const CadNode *node, Str above, Str *out, Err *err) {
    *out = above;
    if (!str_is_some(node->color)) return true;
    Str color = node->color;
    bool good = color.len == 7 && color.ptr[0] == '#';
    for (size_t i = 1; good && i < color.len; i++)
        good = strchr("0123456789abcdefABCDEF", color.ptr[i]) && color.ptr[i];
    if (!good) return plan_fail(a, err, node->at, "the color %.*s is not \"#rrggbb\"", STR_ARG(repr_text(a, color)));
    *out = str_lower(a, color);
    return true;
}

static bool walk(Walk *w, Shape shape, Mat above, Str color_above, int depth) {
    const CadNode *node = cad_node(shape);
    if (++w->visits > MAX_VISITS || depth > MAX_DEPTH)
        return plan_fail(w->arena, w->err, node->at, "the groups are nested too deeply or hold too many parts");
    Str color;
    if (!colour_of(w->arena, node, color_above, &color, w->err)) return false;
    switch (node->kind) {
    case CAD_EVERY:
    case CAD_PARTS:
        return plan_fail(
            w->arena, w->err, node->at,
            "every() and parts() name parts for motions, steps and the like; put the shapes themselves into group()");
    case CAD_GROUP: {
        Mat place = mat_mul(above, node->place);
        list_push(w->arena, &w->within, shape.id);
        list_for(Shape, child, &node->children) {
            if (!walk(w, *child, place, color, depth + 1)) return false;
        }
        w->within.len--;
        return true;
    }
    case CAD_PLAIN: break;
    }
    if (!node->occ || occ_empty(node->occ)) return true;
    if (++w->count > MAX_INSTANCES) return true;
    Leaf leaf = {.node = shape, .occ = node->occ, .above = above, .color = color};
    leaf.name = str_is_some(node->name) ? str_trim(node->name) : S("");
    for (size_t i = 0; i < w->within.len; i++) list_push(w->arena, &leaf.within, w->within.items[i]);
    list_push(w->arena, &w->leaves, leaf);
    return true;
}

// Everything where it stands, the groups kept as compounds within compounds. Null when there is nothing.
static Occ whole_of(Arena *a, Shape shape) {
    const CadNode *node = cad_node(shape);
    if (node->kind == CAD_PLAIN) return node->occ;
    LIST(Occ) items = {};
    list_for(Shape, child, &node->children) {
        Occ one = whole_of(a, *child);
        if (one) list_push(a, &items, one);
    }
    Occ compound = occ_compound(items.items, (int)items.len);
    return node->kind == CAD_GROUP ? occ_moved(compound, node->place) : compound;
}

StrList assembly_labels(Arena *a, const Assembly *of) {
    StrList names = {};
    list_for(CadKind, kind, &of->kinds) {
        if (!strlist_has(&names, kind->name)) list_push(a, &names, kind->name);
    }
    return names;
}

// Two shapes under one label must be the same part, built twice.
static bool check_labels(Arena *a, const Assembly *of, Err *err) {
    StrList names = assembly_labels(a, of);
    list_for(Str, name, &names) {
        double least = INFINITY, most = -INFINITY;
        int kind_count = 0, last = 0;
        for (size_t i = 0; i < of->kinds.len; i++) {
            if (!str_eq(of->kinds.items[i].name, *name)) continue;
            double volume = occ_volume(of->kinds.items[i].shape);
            least = MIN(least, volume), most = MAX(most, volume);
            kind_count++, last = (int)i;
        }
        CadAt at = {};
        list_for(CadInstance, one, &of->instances) {
            if (one->kind != last) continue;
            at = cad_node(one->node)->at;
            break;
        }
        if (utf8_count(*name) > MAX_NAME_CHARS)
            return plan_fail(a, err, at, "the label %.*s is over %d characters", STR_ARG(repr_text(a, *name)),
                             MAX_NAME_CHARS);
        if (kind_count > 1 && most - least > 1e-3 * most)
            return plan_fail(
                a, err, at,
                "two different parts are both labelled %.*s: give each its own label, or place copies of one shape with move()",
                STR_ARG(repr_text(a, *name)));
    }
    return true;
}

bool assembly_of(Arena *a, Shape result, Str name, Assembly *out, Err *err) {
    *out = (Assembly){};
    Walk w = {.arena = a, .err = err};
    if (!walk(&w, result, mat_identity(), STR_NONE, 0)) return false;
    bool several = w.count > 1;
    list_for(Leaf, leaf, &w.leaves) several = several && leaf->name.len > 0;
    out->several = several;
    out->whole = whole_of(a, result);

    if (!several) {
        // One part, or bodies without names: drawn as one, where it stands.
        Str color;
        if (w.count == 1)
            color = w.leaves.items[0].color;
        else if (!colour_of(a, cad_node(result), STR_NONE, &color, err))
            return false;
        list_push(a, &out->kinds, (CadKind){name, out->whole, color, 1});
        list_push(a, &out->instances, (CadInstance){.node = result, .kind = 0, .place = mat_identity()});
        return true;
    }
    if (w.count > MAX_INSTANCES)
        return plan_fail(a, err, cad_node(result)->at, "%zu parts: a design may have %d", w.count, MAX_INSTANCES);

    list_for(Leaf, leaf, &w.leaves) {
        size_t kind = 0;
        for (; kind < out->kinds.len; kind++) {
            if (str_eq(out->kinds.items[kind].name, leaf->name) && occ_partner(out->kinds.items[kind].shape, leaf->occ))
                break;
        }
        if (kind == out->kinds.len)
            list_push(a, &out->kinds, (CadKind){leaf->name, occ_unplaced(leaf->occ), leaf->color, 0});
        out->kinds.items[kind].count++;
        CadInstance one = {.node = leaf->node, .kind = (int)kind, .place = mat_mul(leaf->above, occ_place(leaf->occ))};
        for (size_t i = 0; i < leaf->within.len; i++) list_push(a, &one.within, leaf->within.items[i]);
        list_push(a, &out->instances, one);
    }
    return check_labels(a, out, err);
}

// ---- the STEP file --------------------------------------------------------------------------------------------------

typedef struct Tree {
    Arena *arena;
    Err *err;
    size_t visits;
} Tree;

// False on a mistake; `*used` is false for a shape with nothing in it, which the file leaves out.
static bool tree_of(Tree *t, Shape shape, Str color_above, int depth, OccTree *out, bool *used) {
    const CadNode *node = cad_node(shape);
    if (++t->visits > MAX_VISITS || depth > MAX_DEPTH)
        return plan_fail(t->arena, t->err, node->at, "the groups are nested too deeply or hold too many parts");
    Str color;
    if (!colour_of(t->arena, node, color_above, &color, t->err)) return false;
    *out = (OccTree){.place = mat_identity()};
    if (str_is_some(node->name) && node->name.len) out->name = str_c(t->arena, node->name);
    if (str_is_some(color)) out->color = str_c(t->arena, color);
    if (node->kind == CAD_PLAIN) {
        out->shape = node->occ;
        *used = node->occ && !occ_empty(node->occ);
        return true;
    }
    OccTree *children = NEW_N(t->arena, OccTree, node->children.len);
    int count = 0;
    list_for(Shape, child, &node->children) {
        bool kept = false;
        if (!tree_of(t, *child, color, depth + 1, &children[count], &kept)) return false;
        if (kept) count++;
    }
    if (node->kind == CAD_GROUP) out->place = node->place;
    out->children = children;
    out->count = count;
    *used = count > 0;
    return true;
}

bool assembly_write_step(Arena *a, Shape result, Str path, Err *err) {
    Tree t = {.arena = a, .err = err};
    OccTree root;
    bool used = false;
    if (!tree_of(&t, result, STR_NONE, 0, &root, &used)) return false;
    if (!used) return fail(a, err, 0, "the result is empty: there is nothing to write");
    if (!occ_write_step(&root, str_c(a, path))) return fail(a, err, 0, "cannot write the STEP file: %s", occ_error());
    return true;
}
