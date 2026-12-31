// Whole conversions against the Rust goldens: the exact bytes the server stores, or the error.
#include "_convert_data.c"

#include "test.h"
#include <unistd.h>

// Byte for byte, showing where the two part.
static void data_same(Str got, Str want) {
    size_t at = 0;
    while (at < got.len && at < want.len && got.ptr[at] == want.ptr[at]) at++;
    test_checks++;
    if (at == got.len && at == want.len) return;
    size_t from = at > 80 ? at - 80 : 0;
    Str g = str_sub(got, from, at + 80), w = str_sub(want, from, at + 80);
    CHECK_FAILED("differs at byte %zu (%zu and %zu long)\n   got  %.*s\n   want %.*s", at, got.len, want.len,
                 STR_ARG(g), STR_ARG(w));
}

static Str text_of(const Json *v) { return str_is_some(json_str(v)) ? json_str(v) : STR_NONE; }

static Component component_of(const Json *v) {
    static const char *const names[] = {"auto", "magnitude", "", "von_mises", "max_principal", "min_principal"};
    uint64_t index;
    if (json_u64(json_get(v, "index"), &index)) return (Component){COMP_INDEX, index};
    for (int k = 0; k < 6; k++)
        if (str_eq(json_str(v), str_from(names[k]))) return (Component){(ComponentKind)k, 0};
    die("unknown component");
}

static P3 point_of(const Json *v) {
    P3 p = {};
    for (size_t k = 0; k < 3; k++)
        if (!json_f64(json_at(v, k), &p.v[k])) die("not a point");
    return p;
}

static ConvertRequest request_of(Arena *a, const Json *j) {
    ConvertRequest r = convert_request(json_str(json_get(j, "path")));
    const Json *fields = json_get(j, "fields"), *sections = json_get(j, "sections"), *context = json_get(j, "context");
    for (size_t i = 0; i < json_len(fields); i++) {
        const Json *f = json_at(fields, i);
        FieldRequest one = {.array = json_str(json_get(f, "array")),
                            .component = component_of(json_get(f, "component")),
                            .label = text_of(json_get(f, "label")),
                            .unit = text_of(json_get(f, "unit"))};
        if (!json_f64(json_get(f, "factor"), &one.factor)) die("no factor");
        list_push(a, &r.fields, one);
    }
    r.deform = text_of(json_get(j, "deform"));
    for (size_t i = 0; i < json_len(sections); i++) {
        const Json *s = json_at(sections, i);
        list_push(a, &r.sections, (CutPlane){point_of(json_get(s, "origin")), point_of(json_get(s, "normal"))});
    }
    const Json *stream = json_get(j, "streamlines");
    if (json_is(stream, J_OBJ)) {
        StreamRequest *s = NEW(a, StreamRequest);
        s->array = json_str(json_get(stream, "array"));
        const Json *seeds = json_get(stream, "seeds");
        for (size_t i = 0; i < json_len(seeds); i++) list_push(a, &s->seeds, point_of(json_at(seeds, i)));
        uint64_t steps = 0;
        if (!json_u64(json_get(stream, "max_steps"), &steps)) die("no max_steps");
        s->max_steps = steps;
        r.streamlines = s;
    }
    r.surface = json_bool(json_get(j, "surface"), true);
    for (size_t i = 0; i < json_len(context); i++) {
        const Json *c = json_at(context, i);
        list_push(a, &r.context, (ContextModel){json_str(json_at(c, 0)), json_str(json_at(c, 1))});
    }
    uint64_t max_steps = 0;
    if (!json_u64(json_get(j, "max_steps"), &max_steps)) die("no max_steps");
    r.max_steps = max_steps;
    return r;
}

// Runs the case in `folder` from inside it, so that the paths in messages are the ones the golden has.
static void run_case(Str folder) {
    Arena *a = arena_new();
    Err err = {};
    Str args_text, expected;
    Json args = {};
    char back[4096];
    if (!getcwd(back, sizeof(back))) die("getcwd");
    if (!file_read(a, path_join(a, folder, S("args.json")), SIZE_MAX, &args_text, &err) ||
        !file_read(a, path_join(a, folder, S("expected.json")), SIZE_MAX, &expected, &err) ||
        !json_parse(a, args_text, &args, &err))
        die("%.*s", STR_ARG(err.msg));
    if (!str_eq(json_str(json_get(&args, "op")), S("convert"))) {
        arena_free(a);
        return;
    }
    Str work = folder;
    const Json *generate = json_get(&args, "generate");
    if (json_is(generate, J_OBJ)) {
        work = temp_dir(a, "simres-");
        Buf b = {};
        const Json *parts = json_get(generate, "parts");
        for (size_t i = 0; i < json_len(parts); i++) {
            uint64_t repeat = 0;
            if (!json_u64(json_at(json_at(parts, i), 1), &repeat)) die("no repeat");
            for (uint64_t n = 0; n < repeat; n++) buf_str(&b, json_str(json_at(json_at(parts, i), 0)));
        }
        Str file = path_join(a, work, json_str(json_get(generate, "file")));
        if (!file_write(a, file, buf_view(&b), 0600, &err)) die("%.*s", STR_ARG(err.msg));
        buf_free(&b);
    }
    if (chdir(str_c(a, work)) != 0) die("chdir");

    ConvertRequest r = request_of(a, json_get(&args, "request"));
    SimResult result;
    err = (Err){};
    if (simres_convert(a, &r, &result, &err)) {
        Buf out = {};
        JsonWriter w = jw_text(&out);
        simres_write(&w, &result);
        data_same(buf_view(&out), expected);
        buf_free(&out);
    } else {
        Json want = {};
        if (!json_parse(a, expected, &want, nullptr)) die("expected.json");
        const Json *error = json_get(&want, "error");
        static const char *const kinds[] = {"other", "io", "format", "invalid", "request"};
        if (!error) {
            CHECK_FAILED("unexpected error: %.*s", STR_ARG(err.msg));
        } else {
            CHECK_STR(str_from(kinds[err.kind]), json_str(json_get(error, "kind")));
            Str prefix = json_str(json_get(error, "stable_prefix"));
            if (str_is_some(prefix))
                CHECK(str_starts(err.msg, prefix));
            else
                CHECK_STR(err.msg, json_str(json_get(error, "message")));
        }
    }
    if (chdir(back) != 0) die("chdir");
    if (json_is(generate, J_OBJ)) remove_tree(a, work, &err);
    arena_free(a);
}

static int run_group(Arena *a, const char *group, const char *below) {
    StrList names = {};
    Err err = {};
    Str root = golden(a, group);
    if (!list_dir(a, root, &names, &err)) die("%.*s", STR_ARG(err.msg));
    list_for(Str, name, &names) {
        Str folder = path_join(a, root, *name);
        if (below) folder = path_join(a, folder, str_from(below));
        test_context = str_c(a, *name);
        run_case(folder);
    }
    return (int)names.len;
}

TEST(convert_group) {
    Arena *a = arena_new();
    CHECK(run_group(a, "sim-results/cases/convert", nullptr) >= 33);
    arena_free(a);
}

TEST(mesh_conversions) {
    Arena *a = arena_new();
    CHECK(run_group(a, "sim-results/cases/mesh", "convert") >= 22);
    arena_free(a);
}

TEST_MAIN
