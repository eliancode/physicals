// What the tests of the files about several parts share: a golden case's scene.json with its BREPs gives the kinds,
// where they stand and the checked plans, without running any part.
#pragma once
#include "cad/_near.h"
#include "cad/internal.h"
#include "cad/lib.h"
#include "test.h"
#include <math.h>

static inline Str case_file(Arena *a, const char *name, const char *file) {
    return golden(a, str_fmt(a, "cad/cases/%s/%s", name, file).ptr);
}

static inline bool case_has(Arena *a, const char *name, const char *file) {
    return file_exists(case_file(a, name, file));
}

static inline Str read_text(Arena *a, Str path) {
    Str text;
    Err err = {};
    if (!file_read(a, path, SIZE_MAX, &text, &err)) die("golden: %.*s", STR_ARG(err.msg));
    return text;
}

static inline Json parse_text(Arena *a, Str text) {
    Json out;
    Err err = {};
    if (!json_parse(a, text, &out, &err)) die("golden: %.*s", STR_ARG(err.msg));
    return out;
}

// The recorded answer of a run, with the files of the out folder as bare names.
static inline Json case_answer(Arena *a, const char *name, const char *file) {
    Str text = read_text(a, case_file(a, name, file));
    text = str_replace(a, text, S("{WORK}/out/parts/"), S(""));
    text = str_replace(a, text, S("{WORK}/out/"), S(""));
    Json root = parse_text(a, text);
    const Json *answer = json_get(&root, "answer");
    return answer ? *answer : json_null();
}

static inline StrList case_names(Arena *a) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, golden(a, "cad/cases"), &names, &err)) die("golden: %.*s", STR_ARG(err.msg));
    return names;
}

static inline double number_in(const Json *v) {
    double out = NAN;
    json_f64(v, &out);
    return out;
}

static inline Mat mat_of_pose(const Json *pose) {
    double p[7];
    for (int i = 0; i < 7; i++) p[i] = number_in(json_at(pose, (size_t)i));
    double w = p[3], i = p[4], j = p[5], k = p[6];
    return (Mat){{{1 - 2 * (j * j + k * k), 2 * (i * j - k * w), 2 * (i * k + j * w), p[0]},
                  {2 * (i * j + k * w), 1 - 2 * (i * i + k * k), 2 * (j * k - i * w), p[1]},
                  {2 * (i * k - j * w), 2 * (j * k + i * w), 1 - 2 * (i * i + j * j), p[2]}}};
}

typedef struct Scene {
    Assembly of;
    CheckedPlans plans;
    CadPlans source; // only print_as
    Json root;
} Scene;

static inline Scene scene_load(Arena *a, const char *name) {
    Scene scene = {.root = parse_text(a, read_text(a, case_file(a, name, "model/scene.json")))};
    const Json *kinds = json_get(&scene.root, "kinds"), *instances = json_get(&scene.root, "instances");
    scene.of.several = true;
    for (size_t i = 0; i < json_len(kinds); i++) {
        const Json *kind = json_at(kinds, i);
        Str brep = case_file(a, name, str_fmt(a, "model/clashes/%zu.brep", i).ptr);
        Occ shape = occ_read_brep(brep.ptr);
        if (!shape) die("%.*s: %s", STR_ARG(brep), occ_error());
        list_push(a, &scene.of.kinds,
                  (CadKind){json_str(json_get(kind, "name")), shape, json_str(json_get(kind, "colour")),
                            (int)number_in(json_get(kind, "count"))});
    }
    LIST(Occ) whole = {};
    for (size_t i = 0; i < json_len(instances); i++) {
        const Json *from = json_at(instances, i);
        CadInstance one = {.kind = (int)number_in(json_get(from, "kind")),
                           .place = mat_of_pose(json_get(from, "place"))};
        Occ placed = occ_moved(scene.of.kinds.items[one.kind].shape, one.place);
        one.node = cad_put((CadNode){.kind = CAD_PLAIN,
                                     .occ = placed,
                                     .place = mat_identity(),
                                     .name = scene.of.kinds.items[one.kind].name,
                                     .at = {"scene.c", (int)i + 1}});
        list_push(a, &whole, placed);
        list_push(a, &scene.of.instances, one);
    }
    scene.of.whole = occ_compound(whole.items, (int)whole.len);
    const Json *plans = json_get(&scene.root, "plans");
    scene.plans.moves = *json_get(plans, "moves");
    scene.plans.steps = *json_get(plans, "steps");
    scene.plans.buy = *json_get(plans, "buy");
    scene.plans.tools = *json_get(plans, "tools");
    const Json *warnings = json_get(&scene.root, "plan_warnings");
    for (size_t i = 0; i < json_len(warnings); i++) list_push(a, &scene.plans.warnings, json_str(json_at(warnings, i)));
    // Poses back to the turns about X, then its own Y, then its own Z, that print_as() takes.
    const Json *print_as = json_get(&scene.root, "print_as");
    for (size_t i = 0; i < json_len(print_as); i++) {
        Mat m = mat_of_pose(&print_as->obj.fields[i].value);
        double degrees = 180 / M_PI;
        V turn = {atan2(-m.m[1][2], m.m[2][2]) * degrees, asin(fmax(-1, fmin(1, m.m[0][2]))) * degrees,
                  atan2(-m.m[0][1], m.m[0][0]) * degrees};
        turn = (V){round_to(turn.x, 3), round_to(turn.y, 3), round_to(turn.z, 3)};
        list_push(a, &scene.source.print_as, (CadPrintAs){.name = print_as->obj.fields[i].key, .turn = turn});
    }
    return scene;
}

#define CHECK_NEAR(want, got)                                                                                          \
    do {                                                                                                               \
        Buf why_ = {};                                                                                                 \
        test_checks++;                                                                                                 \
        if (!json_near((want), (got), &why_)) CHECK_FAILED("%.*s", (int)MIN(why_.len, 3000), why_.ptr ? why_.ptr : "");      \
        buf_free(&why_);                                                                                               \
    } while (0)
