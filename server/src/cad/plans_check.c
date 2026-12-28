// The moves, steps, things to buy and tools the source recorded, checked against the parts, in the shape the design
// card's file has them.
#include "cad/internal.h"
#include <math.h>

enum { MAX_MOVES = 8, MAX_STEPS = 40, MAX_BUY = 30, MAX_TOOLS = 12, MAX_PLACES = 200 };
enum { MAX_NAME_CHARS = 40, MAX_STEP_CHARS = 160, LABELS_SHOWN = 12, MAX_DEPTH = 64, MAX_VISITS = 200000 };

typedef struct Check {
    Arena *arena;
    Err *err;
    const Assembly *of;
    size_t visits;
} Check;

static Str line_of(Arena *a, Str text) { // its words with one space between them
    Buf out = {};
    Str rest = text, word;
    while (str_next_word(&rest, &word)) {
        if (out.len) buf_char(&out, ' ');
        buf_str(&out, word);
    }
    return buf_take(&out, a);
}

static bool one_line(Check *c, Str value, CadAt at, const char *where, int limit, Str *out) {
    *out = line_of(c->arena, value);
    size_t chars = utf8_count(*out);
    if (chars == 0 || chars > (size_t)limit)
        return plan_fail(c->arena, c->err, at, "%s needs one line of 1 to %d characters, not %zu", where, limit, chars);
    return true;
}

static bool finite_v(V v) { return isfinite(v.x) && isfinite(v.y) && isfinite(v.z); }

static bool triple(Check *c, V v, CadAt at, const char *where, const char *what) {
    if (finite_v(v)) return true;
    return plan_fail(c->arena, c->err, at, "%s: %s needs three numbers (x, y, z), not (%g, %g, %g)", where, what, v.x,
                     v.y, v.z);
}

static Json numbers(Arena *a, V v) {
    Json out = json_arr();
    json_push(a, &out, json_from_f64(v.x));
    json_push(a, &out, json_from_f64(v.y));
    json_push(a, &out, json_from_f64(v.z));
    return out;
}

// ---- which parts an entry means -------------------------------------------------------------------------------------

static Str labels_text(Check *c, int limit) {
    StrList names = assembly_labels(c->arena, c->of);
    size_t count = limit && names.len > (size_t)limit ? (size_t)limit : names.len;
    return str_join(c->arena, names.items, count, S(", "));
}

static bool choose_label(Check *c, Str name, bool *chosen) {
    bool found = false;
    for (size_t i = 0; i < c->of->instances.len; i++) {
        if (!str_eq(c->of->kinds.items[c->of->instances.items[i].kind].name, name)) continue;
        chosen[i] = found = true;
    }
    return found;
}

// The instances that are this shape, or stand in this group.
static bool choose_node(Check *c, Shape wanted, bool *chosen) {
    bool found = false;
    for (size_t i = 0; i < c->of->instances.len; i++) {
        const CadInstance *one = &c->of->instances.items[i];
        bool is = one->node.id == wanted.id;
        for (size_t k = 0; !is && k < one->within.len; k++) is = one->within.items[k] == wanted.id;
        if (is) chosen[i] = found = true;
    }
    return found;
}

// A group made only to name its parts is not in the design itself: what is in it may be.
static bool choose_leaves(Check *c, Shape group, bool *chosen, int depth) {
    const CadNode *node = cad_node(group);
    if (depth > MAX_DEPTH || ++c->visits > MAX_VISITS) return false;
    if (node->kind == CAD_PLAIN) return choose_node(c, group, chosen);
    bool found = false;
    list_for(Shape, child, &node->children) found |= choose_leaves(c, *child, chosen, depth + 1);
    return found;
}

static bool choose(Check *c, Shape wanted, bool *chosen, CadAt at, const char *where, int depth) {
    const CadNode *node = cad_node(wanted);
    if (depth > MAX_DEPTH || ++c->visits > MAX_VISITS)
        return plan_fail(c->arena, c->err, at, "%s: parts() within parts() too deeply", where);
    if (node->kind == CAD_PARTS) {
        list_for(Shape, child, &node->children) {
            if (!choose(c, *child, chosen, at, where, depth + 1)) return false;
        }
        return true;
    }
    if (node->kind == CAD_EVERY) {
        Str name = str_is_some(node->name) ? str_trim(node->name) : S("");
        if (choose_label(c, name, chosen)) return true;
        return plan_fail(
            c->arena, c->err, at,
            "%s: every(%.*s) names no part of the design. Use every(\"label\") with one of its labels (%.*s) "
            "or the shape that is in the group",
            where, STR_ARG(repr_text(c->arena, name)), STR_ARG(labels_text(c, LABELS_SHOWN)));
    }
    if (choose_node(c, wanted, chosen)) return true;
    if (node->kind == CAD_GROUP && choose_leaves(c, wanted, chosen, 0)) return true;
    return plan_fail(
        c->arena, c->err, at,
        "%s: that shape is not a part of the design (one labelled or moved after it was put in the group is "
        "another shape). Use the shape that is in the group, or every(\"label\"); the labels are %.*s",
        where, STR_ARG(labels_text(c, LABELS_SHOWN)));
}

// The instances in ascending order.
static bool select_parts(Check *c, Shape wanted, CadAt at, const char *where, Json *out, int *first, size_t *count) {
    size_t total = c->of->instances.len;
    bool *chosen = NEW_N(c->arena, bool, total);
    c->visits = 0;
    if (!choose(c, wanted, chosen, at, where, 0)) return false;
    *out = json_arr();
    *count = 0;
    for (size_t i = 0; i < total; i++) {
        if (!chosen[i]) continue;
        json_push(c->arena, out, json_from_i64((int64_t)i));
        if (!(*count)++ && first) *first = (int)i;
    }
    return true;
}

// ---- moves ----------------------------------------------------------------------------------------------------------

static bool motion_of(Check *c, const CadMove *move, const char *where, Json *out) {
    Arena *a = c->arena;
    *out = json_obj();
    Json instances;
    int first = 0;
    size_t count = 0;
    if (move->part.id == 0)
        return plan_fail(a, c->err, move->line, "%s needs a part: the shape that is in the group, or every(\"label\")",
                         where);
    if (!select_parts(c, move->part, move->line, where, &instances, &first, &count)) return false;
    json_set(a, out, "instances", instances);
    double start = move->has_during ? move->start : 0, end = move->has_during ? move->end : 1;
    if (!(0 <= start && start < end && end <= 1))
        return plan_fail(a, c->err, move->line,
                         "%s: during() is the share of the move it takes, such as during(0, 0.5), not during(%g, %g)",
                         where, start, end);
    Json during = json_arr();
    json_push(a, &during, json_from_f64(start));
    json_push(a, &during, json_from_f64(end));
    json_set(a, out, "during", during);

    switch (move->kind) {
    case CAD_FOLLOWS: {
        if (count != 1)
            return plan_fail(a, c->err, move->line, "%s: follows() places one part; this names %zu", where, count);
        if (move->places.len < 2 || move->places.len > MAX_PLACES)
            return plan_fail(a, c->err, move->line, "%s: follows() needs 2 to %d places", where, MAX_PLACES);
        Mat rest = mat_inverse(c->of->instances.items[first].place);
        Json frames = json_arr();
        list_for(Place, place, &move->places) {
            if (!finite_v(place->at) || !finite_v(place->turn))
                return plan_fail(a, c->err, move->line, "%s: every place of follows() needs finite numbers", where);
            double pose[7];
            pose_of(mat_mul(mat_place(*place), rest), pose);
            Json frame = json_arr();
            for (int i = 0; i < 7; i++) json_push(a, &frame, json_from_f64(pose[i]));
            json_push(a, &frames, frame);
        }
        json_set(a, out, "frames", frames);
        break;
    }
    case CAD_TURNS: {
        if (!triple(c, move->axis, move->line, where, "the axis of turns()")) return false;
        double length = v_length(move->axis);
        if (length < 1e-9) return plan_fail(a, c->err, move->line, "%s: the axis of turns() must not be zero", where);
        if (!isfinite(move->degrees))
            return plan_fail(a, c->err, move->line, "%s: turns() takes a number of degrees, not %g", where,
                             move->degrees);
        if (!triple(c, move->at, move->line, where, "the point of turns()")) return false;
        json_set(a, out, "turn", json_from_f64(move->degrees));
        json_set(a, out, "at", numbers(a, move->at));
        V axis = {move->axis.x / length, move->axis.y / length, move->axis.z / length};
        json_set(a, out, "axis", numbers(a, axis));
        break;
    }
    case CAD_SLIDES:
        if (!triple(c, move->at, move->line, where, "slides()")) return false;
        json_set(a, out, "slide", numbers(a, move->at));
        break;
    }
    return true;
}

static bool check_moves(Check *c, const CadPlans *plans, Json *out) {
    Arena *a = c->arena;
    *out = json_arr();
    if (plans->motions.len > MAX_MOVES)
        return plan_fail(a, c->err, plans->motions.items[MAX_MOVES].line, "%zu motions: at most %d", plans->motions.len,
                         MAX_MOVES);
    list_for(CadMotion, motion, &plans->motions) {
        Str name;
        if (!one_line(c, motion->name, motion->line, "motion(): the name", MAX_NAME_CHARS, &name)) return false;
        Str where = str_fmt(a, "motion \"%.*s\"", STR_ARG(name));
        if (motion->moves.len == 0)
            return plan_fail(a, c->err, motion->line,
                             "%.*s: no part moves in it; say which with turns(), slides() or follows() after it",
                             STR_ARG(where));
        Json parts = json_arr();
        list_for(CadMove, move, &motion->moves) {
            Json one;
            if (!motion_of(c, move, where.ptr, &one)) return false;
            json_push(a, &parts, one);
        }
        Json entry = json_obj();
        json_set(a, &entry, "name", json_from_str(name));
        json_set(a, &entry, "parts", parts);
        json_push(a, out, entry);
    }
    return true;
}

// ---- steps, things to buy, tools ------------------------------------------------------------------------------------

// `placed` gets for every instance the number of the step that adds it, or 0.
static bool check_steps(Check *c, const CadPlans *plans, int *placed, Json *out) {
    Arena *a = c->arena;
    *out = json_arr();
    if (plans->steps.len > MAX_STEPS)
        return plan_fail(a, c->err, plans->steps.items[MAX_STEPS].line, "%zu steps: at most %d", plans->steps.len,
                         MAX_STEPS);
    for (size_t i = 0; i < plans->steps.len; i++) {
        const CadStep *step = &plans->steps.items[i];
        int number = (int)i + 1;
        Str where = str_fmt(a, "step %d", number), text;
        if (!one_line(c, step->text, step->line, str_fmt(a, "step %d: the text", number).ptr, MAX_STEP_CHARS, &text))
            return false;
        Json instances = json_arr();
        if (step->part.id != 0) {
            size_t count = 0;
            if (!select_parts(c, step->part, step->line, where.ptr, &instances, nullptr, &count)) return false;
            for (size_t k = 0; k < instances.arr.len; k++) {
                int64_t one = instances.arr.items[k].i;
                if (placed[one]) {
                    Str name = c->of->kinds.items[c->of->instances.items[one].kind].name;
                    return plan_fail(a, c->err, step->line, "step %d: %.*s was already added in step %d", number,
                                     STR_ARG(repr_text(a, name)), placed[one]);
                }
                placed[one] = number;
            }
        }
        Json entry = json_obj();
        json_set(a, &entry, "text", json_from_str(text));
        json_set(a, &entry, "instances", instances);
        if (step->has_from) {
            if (!triple(c, step->from, step->line, where.ptr, "where the part comes from")) return false;
            json_set(a, &entry, "from", numbers(a, step->from));
        }
        json_push(a, out, entry);
    }
    return true;
}

static int used_count(const Assembly *of, Str name) {
    int used = 0;
    if (!of->several) return 0;
    list_for(CadKind, kind, &of->kinds) {
        if (str_eq(kind->name, name)) used += kind->count;
    }
    return used;
}

static bool check_buy(Check *c, const CadPlans *plans, Json *out) {
    Arena *a = c->arena;
    *out = json_arr();
    if (plans->buy.len > MAX_BUY)
        return plan_fail(a, c->err, plans->buy.items[MAX_BUY].line, "%zu calls of buy(): at most %d", plans->buy.len,
                         MAX_BUY);
    list_for(CadBuy, buy, &plans->buy) {
        Str name;
        if (!one_line(c, buy->name, buy->line, "buy(): the name", 2 * MAX_NAME_CHARS, &name)) return false;
        Str where = str_fmt(a, "buy(\"%.*s\")", STR_ARG(name));
        int used = used_count(c->of, name);
        int count = buy->count ? buy->count : used ? used : 1;
        if (count < MAX(1, used)) {
            Str uses = used ? str_fmt(a, "%d", used) : S("at least one");
            return plan_fail(a, c->err, buy->line, "%.*s: the count is %d, and the design uses %.*s", STR_ARG(where),
                             count, STR_ARG(uses));
        }
        Json entry = json_obj();
        json_set(a, &entry, "name", json_from_str(name));
        json_set(a, &entry, "count", json_from_i64(count));
        if (str_is_some(buy->note) && buy->note.len) {
            Str note;
            if (!one_line(c, buy->note, buy->line, str_fmt(a, "%.*s: the note", STR_ARG(where)).ptr, 2 * MAX_NAME_CHARS,
                          &note))
                return false;
            json_set(a, &entry, "note", json_from_str(note));
        }
        json_push(a, out, entry);
    }
    return true;
}

static bool check_tools(Check *c, const CadPlans *plans, Json *out) {
    Arena *a = c->arena;
    *out = json_arr();
    if (plans->tools.len > MAX_TOOLS)
        return plan_fail(a, c->err, plans->tools.items[MAX_TOOLS].line, "%zu calls of tool(): at most %d",
                         plans->tools.len, MAX_TOOLS);
    list_for(CadTool, tool, &plans->tools) {
        Str name;
        if (!one_line(c, tool->name, tool->line, "tool(): the name", 2 * MAX_NAME_CHARS, &name)) return false;
        json_push(a, out, json_from_str(name));
    }
    return true;
}

// "in no step: 2 x arm, 1 x rod", in the order the parts stand in.
static void warn_left_over(Check *c, const int *placed, StrList *warnings) {
    Arena *a = c->arena;
    StrList names = {};
    LIST(int) counts = {};
    for (size_t i = 0; i < c->of->instances.len; i++) {
        if (placed[i]) continue;
        Str name = c->of->kinds.items[c->of->instances.items[i].kind].name;
        size_t at = 0;
        while (at < names.len && !str_eq(names.items[at], name)) at++;
        if (at == names.len) {
            list_push(a, &names, name);
            list_push(a, &counts, 0);
        }
        counts.items[at]++;
    }
    if (!names.len) return;
    Buf out = {};
    buf_str(&out, S("in no step: "));
    for (size_t i = 0; i < names.len; i++)
        buf_fmt(&out, "%s%d x %.*s", i ? ", " : "", counts.items[i], STR_ARG(names.items[i]));
    list_push(a, warnings, buf_take(&out, a));
}

static bool check_print_as(Check *c, const CadPlans *plans) {
    Arena *a = c->arena;
    StrList names = assembly_labels(a, c->of);
    list_for(CadPrintAs, turned, &plans->print_as) {
        Str name = str_is_some(turned->name) ? turned->name : S("");
        if (!strlist_has(&names, name))
            return plan_fail(a, c->err, turned->line, "print_as(): %.*s is not a label in the design (%.*s)",
                             STR_ARG(repr_text(a, name)), STR_ARG(labels_text(c, LABELS_SHOWN)));
        Str where = str_fmt(a, "print_as(\"%.*s\")", STR_ARG(name));
        if (!triple(c, turned->turn, turned->line, where.ptr, "the turn")) return false;
    }
    return true;
}

bool plans_check(Arena *a, const CadPlans *plans, const Assembly *of, CheckedPlans *out, Err *err) {
    *out = (CheckedPlans){};
    Check c = {.arena = a, .err = err, .of = of};
    int *placed = NEW_N(a, int, of->instances.len);
    if (!check_moves(&c, plans, &out->moves) || !check_steps(&c, plans, placed, &out->steps) ||
        !check_buy(&c, plans, &out->buy) || !check_tools(&c, plans, &out->tools))
        return false;
    if (plans->steps.len) warn_left_over(&c, placed, &out->warnings);
    return check_print_as(&c, plans);
}
