// cad.h: the parts of a design and what is said about them. This only records; assembly.c and plans_check.c check it
// against the design once the part is built.
#include "cad/lib.h"
#include <math.h>

static CadPlans plans;

const CadPlans *cad_plans(void) { return &plans; }

static Str kept(const char *text) { return text ? str_dup(lib_arena(), str_from(text)) : STR_NONE; }

static Str named(CadAt line, const char *fn, const char *name) {
    if (!name || !str_trim(str_from(name)).len) cad_fail(line, "%s: it needs a name in quotes", fn);
    return kept(name);
}

static Str color_of(CadAt line, const char *color) {
    if (!color) return STR_NONE;
    bool good = strlen(color) == 7 && color[0] == '#';
    for (int i = 1; good && i < 7; i++) good = strchr("0123456789abcdefABCDEF", color[i]) != nullptr;
    if (!good) cad_fail(line, "label: the color \"%s\" is not like \"#5b8def\"; or give null", color);
    return str_lower(lib_arena(), str_from(color));
}

static void refuse_names_of_parts(CadAt line, const char *fn, const CadNode *node) {
    if (node->kind == CAD_EVERY || node->kind == CAD_PARTS)
        cad_fail(line, "%s: every() and parts() name parts for motion(), step() and such; they are not a shape", fn);
}

Shape cad_label_(CadAt line, Shape s, const char *name, const char *color) {
    lib_enter(line, "label");
    const CadNode *node = lib_get(line, "label", s);
    refuse_names_of_parts(line, "label", node);
    if (node->kind == CAD_PLAIN && !node->occ) cad_fail(line, "label: the shape is empty");
    CadNode out = *node;
    out.name = named(line, "label", name);
    out.color = color_of(line, color);
    out.at = line;
    return cad_put(out);
}

static CadNode listed(CadAt line, const char *fn, CadNodeKind kind, const Shape *items, int count) {
    CadNode node = {.kind = kind, .place = mat_identity(), .at = line};
    for (int i = 0; i < count; i++) {
        const CadNode *one = lib_get(line, fn, items[i]);
        if (kind == CAD_GROUP) refuse_names_of_parts(line, fn, one);
        if (one->kind == CAD_PLAIN && !one->occ) continue;
        list_push(lib_arena(), &node.children, items[i]);
    }
    return node;
}

// How many shapes come before the end mark that the macros of cad.h put behind them.
static int counted(const Shape *items) {
    int count = 0;
    while (items[count].id != -1) count++;
    return count;
}

static Shape grouped(CadAt line, const char *fn, const char *name, const Shape *items, int count) {
    Str called = named(line, fn, name);
    CadNode node = listed(line, fn, CAD_GROUP, items, count);
    node.name = called;
    return cad_put(node);
}

Shape cad_group_(CadAt line, const char *name, const Shape *items) {
    lib_enter(line, "group");
    return grouped(line, "group", name, items, counted(items));
}

Shape cad_group_all_(CadAt line, const char *name, const Shape *shapes, int count) {
    lib_enter(line, "group_all");
    if (count < 0 || (count > 0 && !shapes)) cad_fail(line, "group_all: it needs an array of shapes and their count");
    return grouped(line, "group_all", name, shapes, count);
}

Shape cad_every_(CadAt line, const char *name) {
    lib_enter(line, "every");
    return cad_put(
        (CadNode){.kind = CAD_EVERY, .place = mat_identity(), .name = named(line, "every", name), .at = line});
}

Shape cad_parts_(CadAt line, const Shape *items) {
    lib_enter(line, "parts");
    return cad_put(listed(line, "parts", CAD_PARTS, items, counted(items)));
}

// ---- how it moves ---------------------------------------------------------------------------------------------------
void cad_motion_(CadAt line, const char *name) {
    lib_enter(line, "motion");
    list_push(lib_arena(), &plans.motions, (CadMotion){.name = named(line, "motion", name), .line = line});
}

static void record(CadAt line, const char *fn, CadMove move) {
    if (!plans.motions.len)
        cad_fail(line, "%s: say first which motion this is part of, with motion(\"Open the lid\")", fn);
    lib_get(line, fn, move.part);
    move.line = line;
    list_push(lib_arena(), &plans.motions.items[plans.motions.len - 1].moves, move);
}

void cad_turns_(CadAt line, Shape part, double degrees, V at, V axis) {
    lib_enter(line, "turns");
    lib_number(line, "turns", "degrees", degrees);
    lib_point(line, "turns", "at", at);
    lib_direction(line, "turns", "axis", axis);
    record(line, "turns", (CadMove){.kind = CAD_TURNS, .part = part, .degrees = degrees, .at = at, .axis = axis});
}

void cad_slides_(CadAt line, Shape part, V by) {
    lib_enter(line, "slides");
    lib_direction(line, "slides", "the way", by);
    record(line, "slides", (CadMove){.kind = CAD_SLIDES, .part = part, .at = by});
}

void cad_follows_(CadAt line, Shape part, const Place *places, int count) {
    lib_enter(line, "follows");
    if (!places || count < 1 || count > 10000) cad_fail(line, "follows: it needs an array of places, and how many");
    CadMove move = {.kind = CAD_FOLLOWS, .part = part};
    for (int i = 0; i < count; i++) {
        lib_point(line, "follows", "a place", places[i].at);
        lib_point(line, "follows", "a turn", places[i].turn);
        list_push(lib_arena(), &move.places, places[i]);
    }
    record(line, "follows", move);
}

void cad_during_(CadAt line, double start, double end) {
    lib_enter(line, "during");
    CadMotion *motion = plans.motions.len ? &plans.motions.items[plans.motions.len - 1] : nullptr;
    if (!motion || !motion->moves.len)
        cad_fail(line, "during: it goes after the turns(), slides() or follows() line that it times");
    CadMove *move = &motion->moves.items[motion->moves.len - 1];
    if (move->has_during) cad_fail(line, "during: that line already has its during()");
    if (!(start >= 0 && start < end && end <= 1))
        cad_fail(line,
                 "during: it is the share of the motion the line takes, such as during(0, 0.5), not during(%g, %g)",
                 start, end);
    move->has_during = true;
    move->start = start;
    move->end = end;
}

// ---- putting it together --------------------------------------------------------------------------------------------
static void add_step(CadAt line, const char *fn, CadStep step) {
    lib_get(line, fn, step.part);
    step.line = line;
    list_push(lib_arena(), &plans.steps, step);
}

static Str told(CadAt line, const char *fn, const char *what) {
    if (!what || !str_trim(str_from(what)).len) cad_fail(line, "%s: say what is done, in quotes", fn);
    return kept(what);
}

void cad_step_(CadAt line, const char *what, Shape part) {
    lib_enter(line, "step");
    add_step(line, "step", (CadStep){.text = told(line, "step", what), .part = part});
}

void cad_step_from_(CadAt line, const char *what, Shape part, V from) {
    lib_enter(line, "step_from");
    lib_point(line, "step_from", "from", from);
    add_step(line, "step_from",
             (CadStep){.text = told(line, "step_from", what), .part = part, .has_from = true, .from = from});
}

void cad_buy_(CadAt line, const char *name, int count, const char *note) {
    lib_enter(line, "buy");
    if (count < 0) cad_fail(line, "buy: the count is %d; 0 means one for every part with that label", count);
    list_push(lib_arena(), &plans.buy,
              (CadBuy){.name = named(line, "buy", name), .note = kept(note), .count = count, .line = line});
}

void cad_tool_(CadAt line, const char *name) {
    lib_enter(line, "tool");
    list_push(lib_arena(), &plans.tools, (CadTool){.name = named(line, "tool", name), .line = line});
}

void cad_print_as_(CadAt line, const char *name, double x, double y, double z) {
    lib_enter(line, "print_as");
    lib_point(line, "print_as", "the turn", (V){x, y, z});
    Str part = named(line, "print_as", name);
    list_for(CadPrintAs, other, &plans.print_as) if (str_eq(other->name, part))
        cad_fail(line, "print_as: \"%s\" already has one", name);
    list_push(lib_arena(), &plans.print_as, (CadPrintAs){.name = part, .turn = {x, y, z}, .line = line});
}
