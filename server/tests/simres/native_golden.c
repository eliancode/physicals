// The JSON, CSV and STL readers against the goldens, and against damaged files.
#include "simres/simres.h"
#include "test.h"

#include <unistd.h>

Str cases_root(void);
Json enter_case(Arena *a, Str dir);
void write_generated(Arena *a, const Json *args, Str dir);
void check_error(const Json *want, const Err *err);
void check_same(const char *what, Str got, Str want);
Str damaged(Arena *a, Str data, uint64_t seed);

static Str stored_text(Arena *a, const SimResult *r) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    simres_write(&w, r);
    return buf_take(&b, a);
}

// The object goldens went through a JSON value, so their floats are widened.
static Str widened_text(Arena *a, const SimResult *r) {
    Buf b = {};
    JsonWriter w = jw_text_widened(&b);
    simres_write(&w, r);
    return buf_take(&b, a);
}

// Chooses the reader by the extension and finishes the result as the conversion does.
static bool read_native(Arena *a, Str file, SimResult *r, Err *err) {
    bool csv = str_eq_nocase(path_ext(file), S("csv"));
    if (!(csv ? simres_read_csv(a, file, r, err) : simres_read_json(a, file, r, err))) return false;
    simres_bbox(r);
    size_t n = simres_numbers(r);
    if (n > 6000000)
        return fail(
            a, err, SIMRES_REQUEST,
            "the result holds %zu numbers; the card takes at most 6000000. Write fewer steps, fewer particles or a coarser mesh for the picture",
            n);
    return true;
}

static void run_group(const char *group, size_t at_least) {
    Arena *list = arena_new();
    StrList names = {};
    Err err = {};
    Str root = path_join(list, cases_root(), str_from(group));
    REQUIRE(list_dir(list, root, &names, &err));
    CHECK(names.len >= at_least);
    list_for(Str, name, &names) {
        Arena *a = arena_new();
        test_context = str_c(list, *name);
        Str dir = path_join(a, root, *name);
        Json args = enter_case(a, dir);
        Str tmp = STR_NONE;
        if (json_get(&args, "generate")) {
            tmp = temp_dir(a, "native");
            write_generated(a, &args, tmp);
            CHECK(chdir(str_c(a, tmp)) == 0);
        }
        Str file = json_str(json_path(&args, "request.path"));
        if (!str_is_some(file)) file = json_str(json_get(&args, "file"));
        // Read before leaving the case: a generated case's expectation is in the case folder.
        Str want = {};
        CHECK(file_read(a, path_join(a, dir, S("expected.json")), SIZE_MAX, &want, &err));
        Json expected;
        REQUIRE(json_parse(a, want, &expected, &err));
        const Json *wanted_error = json_get(&expected, "error");
        Err got = {};
        if (str_eq(json_str(json_get(&args, "op")), S("read_stl"))) {
            Object o = {};
            bool ok = simres_read_stl(a, file, &o, &got);
            CHECK(ok == !wanted_error);
            if (ok) {
                SimResult r;
                simres_init(a, &r);
                list_push(a, &r.objects, o);
                Str all = widened_text(a, &r);
                ptrdiff_t from = str_find(all, S("\"objects\":[")), to = str_find(all, S("],\"fields\":"));
                REQUIRE(from >= 0 && to >= 0);
                Str object = str_sub(all, (size_t)from + 11, (size_t)to);
                check_same("object", str_fmt(a, "{\"object\":%.*s}\n", STR_ARG(object)), want);
            } else if (wanted_error) {
                check_error(wanted_error, &got);
            }
        } else {
            SimResult r = {};
            bool ok = read_native(a, file, &r, &got);
            CHECK(ok == !wanted_error);
            if (ok) {
                Str text = stored_text(a, &r);
                if (json_get(&expected, "summary")) {
                    uint64_t numbers = 0, bytes = 0;
                    json_u64(json_path(&expected, "summary.number_count"), &numbers);
                    json_u64(json_path(&expected, "summary.stored_bytes"), &bytes);
                    CHECK_INT(simres_numbers(&r), numbers);
                    CHECK_INT(text.len, bytes);
                } else {
                    check_same("stored result", text, want);
                }
            } else if (wanted_error) {
                check_error(wanted_error, &got);
            }
        }
        if (tmp.ptr) remove_tree(a, tmp, &err);
        arena_free(a);
    }
    arena_free(list);
}

TEST(native_json) { run_group("native_json", 65); }
TEST(csv) { run_group("csv", 34); }
TEST(stl) { run_group("stl", 15); }
TEST(pages_recipes) { run_group("pages", 2); }

static void check_result(const SimResult *r) {
    list_for(Body, b, &r->bodies) {
        CHECK(b->poses.len == r->times.len * 7);
        if (b->shape.kind == SHAPE_MESH) CHECK(b->shape.object < r->objects.len);
    }
    list_for(ParticleSet, p, &r->particles) CHECK(p->positions.len == r->times.len);
    list_for(Plot, s, &r->series) CHECK(s->x.len == s->y.len && s->x.len > 0);
}

// Damages every input of a group in turn. `suffix` picks the reader.
static void damage_group(const char *group, const char *suffix, size_t rounds) {
    Arena *keep = arena_new();
    StrList names = {};
    Err err = {};
    Str root = path_join(keep, cases_root(), str_from(group));
    REQUIRE(list_dir(keep, root, &names, &err));
    Str dir = temp_dir(keep, "damaged"), path = path_join(keep, dir, str_fmt(keep, "x.%s", suffix));
    size_t read = 0, refused = 0;
    list_for(Str, name, &names) {
        Arena *a = arena_new();
        test_context = str_c(keep, *name);
        Json args = enter_case(a, path_join(a, root, *name));
        Str file = json_str(json_path(&args, "request.path"));
        if (!str_is_some(file)) file = json_str(json_get(&args, "file"));
        Str data;
        if (!str_eq_nocase(path_ext(file), str_from(suffix)) || !file_read(a, file, 20000, &data, &err)) {
            arena_free(a);
            continue;
        }
        // The mesh that JSON cases name.
        Str stl;
        if (file_read(a, S("arm.stl"), SIZE_MAX, &stl, &err))
            REQUIRE(file_write(a, path_join(a, dir, S("arm.stl")), stl, 0600, &err));
        Arena *b = arena_new();
        size_t prefixes = data.len <= 600 ? data.len : 0;
        for (size_t i = 0; i < prefixes + rounds; i++) {
            arena_reset(b);
            Str bytes = i < prefixes ? str_sub(data, 0, i) : damaged(b, data, i);
            REQUIRE(file_write(b, path, bytes, 0600, &err));
            Err got = {};
            SimResult r = {};
            Object o = {};
            bool ok;
            if (strcmp(suffix, "stl") == 0) {
                ok = simres_read_stl(b, path, &o, &got);
                if (ok) CHECK(o.positions.len == o.triangles.len * 3 && o.positions.len % 9 == 0);
            } else {
                ok = read_native(b, path, &r, &got);
                if (ok) check_result(&r);
            }
            if (ok) {
                read++;
            } else {
                CHECK(got.msg.len > 0 && got.kind != SIMRES_OTHER);
                refused++;
            }
        }
        arena_free(b);
        arena_free(a);
    }
    CHECK(read > 0 && refused > 0);
    remove_tree(keep, dir, &err);
    arena_free(keep);
}

TEST(damaged_json) { damage_group("native_json", "json", 200); }
TEST(damaged_csv) { damage_group("csv", "csv", 200); }
TEST(damaged_stl) { damage_group("stl", "stl", 200); }

TEST_MAIN
