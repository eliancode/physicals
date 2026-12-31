// What the VTK golden test uses: running a case, and the dataset text the goldens hold. A header, because test.h counts
// failures per source file.
#pragma once
#include "simres/simres.h"
#include "test.h"

#include <math.h>
#include <unistd.h>

// NaN and infinities are strings in the goldens' hand-written shapes.
static void number(JsonWriter *w, double v) {
    if (isnan(v))
        jw_str(w, S("NaN"));
    else if (isinf(v))
        jw_str(w, v > 0 ? S("inf") : S("-inf"));
    else
        jw_f64(w, v);
}

static void arrays(JsonWriter *w, const ArrayList *list) {
    jw_arr(w);
    list_for(const Array, array, list) {
        jw_obj(w);
        jw_key(w, S("name"));
        jw_str(w, array->name);
        jw_key(w, S("components"));
        jw_u64(w, array->components);
        jw_key(w, S("values"));
        jw_arr(w);
        list_for(const double, v, &array->values) { number(w, *v); }
        jw_arr_end(w);
        jw_obj_end(w);
    }
    jw_arr_end(w);
}

static inline void vtk_dataset_json(const Dataset *d, Buf *out) {
    JsonWriter w = jw_text(out);
    jw_obj(&w);
    jw_key(&w, S("dataset"));
    jw_obj(&w);
    jw_key(&w, S("points"));
    jw_arr(&w);
    list_for(const P3, p, &d->points) {
        jw_arr(&w);
        for (int i = 0; i < 3; i++) number(&w, p->v[i]);
        jw_arr_end(&w);
    }
    jw_arr_end(&w);
    jw_key(&w, S("cell_types"));
    jw_arr(&w);
    list_for(const uint8_t, t, &d->cell_types) { jw_u64(&w, *t); }
    jw_arr_end(&w);
    jw_key(&w, S("cell_offsets"));
    jw_arr(&w);
    list_for(const size_t, o, &d->cell_offsets) { jw_u64(&w, *o); }
    jw_arr_end(&w);
    jw_key(&w, S("connectivity"));
    jw_arr(&w);
    list_for(const uint32_t, c, &d->connectivity) { jw_u64(&w, *c); }
    jw_arr_end(&w);
    jw_key(&w, S("polyhedra"));
    jw_obj(&w);
    list_for(const Polyhedron, p, &d->polyhedra) {
        char key[16];
        snprintf(key, sizeof(key), "%u", p->cell);
        jw_key(&w, str_from(key));
        jw_arr(&w);
        list_for(const U32List, face, &p->faces) {
            jw_arr(&w);
            list_for(const uint32_t, id, face) { jw_u64(&w, *id); }
            jw_arr_end(&w);
        }
        jw_arr_end(&w);
    }
    jw_obj_end(&w);
    jw_key(&w, S("steps"));
    jw_arr(&w);
    list_for(const Step, step, &d->steps) {
        jw_obj(&w);
        jw_key(&w, S("time"));
        number(&w, step->time);
        jw_key(&w, S("point_data"));
        arrays(&w, &step->point_data);
        jw_key(&w, S("cell_data"));
        arrays(&w, &step->cell_data);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    jw_obj_end(&w);
}

static const char *kind_name(int kind) {
    switch (kind) {
    case SIMRES_IO: return "io";
    case SIMRES_FORMAT: return "format";
    case SIMRES_INVALID: return "invalid";
    case SIMRES_REQUEST: return "request";
    default: return "other";
    }
}

static void run_case(Arena *a, Str dir) {
    Err err = {};
    Str args_text, want;
    Json args, expected;
    REQUIRE(file_read(a, path_join(a, dir, S("args.json")), SIZE_MAX, &args_text, &err));
    REQUIRE(json_parse(a, args_text, &args, &err));
    if (!str_eq(json_str(json_get(&args, "op")), S("read"))) return;
    REQUIRE(file_read(a, path_join(a, dir, S("expected.json")), SIZE_MAX, &want, &err));
    REQUIRE(chdir(str_c(a, dir)) == 0);
    Dataset d = {};
    bool ok = read_dataset(a, json_str(json_get(&args, "file")), &d, &err);
    Str want_trimmed = str_trim(want);
    if (str_starts(want_trimmed, S("{\"error\""))) {
        CHECK(!ok);
        if (ok) return;
        REQUIRE(json_parse(a, want, &expected, &err) || !"the golden parses");
        const Json *error = json_get(&expected, "error");
        CHECK_STR(str_from(kind_name(err.kind)), json_str(json_get(error, "kind")));
        Str prefix = json_str(json_get(error, "stable_prefix"));
        if (prefix.ptr)
            CHECK_STR(str_sub(err.msg, 0, prefix.len), prefix);
        else
            CHECK_STR(err.msg, json_str(json_get(error, "message")));
    } else {
        if (!ok) {
            CHECK_FAILED("failed: %.*s", STR_ARG(err.msg));
            return;
        }
        Buf got = {};
        vtk_dataset_json(&d, &got);
        CHECK_STR(buf_view(&got), want_trimmed);
        buf_free(&got);
    }
}

// Runs every "read" case of tests/golden/sim-results/cases/<group> except `skip`; returns how many ran.
static inline int vtk_golden_group(const char *group, const char *skip) {
    Arena *a = arena_new();
    char here[4096];
    if (!getcwd(here, sizeof(here))) die("getcwd");
    Str root = path_real(a, golden(a, str_c(a, str_fmt(a, "sim-results/cases/%s", group))));
    StrList names = {};
    Err err = {};
    if (!root.ptr || !list_dir(a, root, &names, &err)) die("no goldens for %s", group);
    int ran = 0;
    const char *outer = test_context;
    list_for(const Str, name, &names) {
        if (skip && str_eq(*name, str_from(skip))) continue;
        Arena *one = arena_new();
        test_context = str_c(a, str_fmt(a, "%s/%.*s", group, STR_ARG(*name)));
        run_case(one, path_join(one, root, *name));
        if (chdir(here) != 0) die("chdir");
        arena_free(one);
        ran++;
    }
    test_context = outer;
    arena_free(a);
    return ran;
}
