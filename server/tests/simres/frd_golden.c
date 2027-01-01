// The CalculiX reader against the goldens, and against damaged files.
#include "simres/simres.h"
#include "test.h"

#include <math.h>
#include <unistd.h>

Str cases_root(void);
Json enter_case(Arena *a, Str dir);
void check_error(const Json *want, const Err *err);
void check_same(const char *what, Str got, Str want);
Str damaged(Arena *a, Str data, uint64_t seed);

// The hand-written shape of the goldens: NaN and infinities are strings.
static void number(JsonWriter *w, double v) {
    if (isnan(v))
        jw_str(w, S("NaN"));
    else if (isinf(v))
        jw_str(w, v > 0 ? S("inf") : S("-inf"));
    else
        jw_f64(w, v);
}

static void arrays(JsonWriter *w, const char *name, const ArrayList *list) {
    jw_key(w, str_from(name));
    jw_arr(w);
    list_for(Array, x, list) {
        jw_obj(w);
        jw_key(w, S("name"));
        jw_str(w, x->name);
        jw_key(w, S("components"));
        jw_u64(w, x->components);
        jw_key(w, S("values"));
        jw_arr(w);
        list_for(double, v, &x->values) number(w, *v);
        jw_arr_end(w);
        jw_obj_end(w);
    }
    jw_arr_end(w);
}

#define NUMBERS(name, list)                                                                                            \
    do {                                                                                                               \
        jw_key(&w, S(name));                                                                                           \
        jw_arr(&w);                                                                                                    \
        for (size_t i = 0; i < (list).len; i++) jw_u64(&w, (list).items[i]);                                           \
        jw_arr_end(&w);                                                                                                \
    } while (0)

static Str dataset_text(Arena *a, const Dataset *d) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("dataset"));
    jw_obj(&w);
    jw_key(&w, S("points"));
    jw_arr(&w);
    list_for(P3, p, &d->points) {
        jw_arr(&w);
        for (int i = 0; i < 3; i++) number(&w, p->v[i]);
        jw_arr_end(&w);
    }
    jw_arr_end(&w);
    NUMBERS("cell_types", d->cell_types);
    NUMBERS("cell_offsets", d->cell_offsets);
    NUMBERS("connectivity", d->connectivity);
    jw_key(&w, S("polyhedra"));
    jw_obj(&w);
    jw_obj_end(&w);
    jw_key(&w, S("steps"));
    jw_arr(&w);
    list_for(Step, s, &d->steps) {
        jw_obj(&w);
        jw_key(&w, S("time"));
        number(&w, s->time);
        arrays(&w, "point_data", &s->point_data);
        arrays(&w, "cell_data", &s->cell_data);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    jw_obj_end(&w);
    buf_char(&b, '\n');
    return buf_take(&b, a);
}

TEST(golden) {
    Arena *list = arena_new();
    StrList names = {};
    Err err = {};
    Str root = path_join(list, cases_root(), S("frd"));
    REQUIRE(list_dir(list, root, &names, &err));
    CHECK(names.len >= 69);
    list_for(Str, name, &names) {
        Arena *a = arena_new();
        test_context = str_c(list, *name);
        Json args = enter_case(a, path_join(a, root, *name));
        Str want = {};
        CHECK(file_read(a, S("expected.json"), SIZE_MAX, &want, &err));
        Dataset d = {};
        Err got = {};
        bool ok = read_frd(a, json_str(json_get(&args, "file")), &d, &got);
        Json expected;
        REQUIRE(json_parse(a, want, &expected, &err));
        const Json *wanted_error = json_get(&expected, "error");
        CHECK(ok == !wanted_error);
        if (ok)
            check_same("dataset", dataset_text(a, &d), want);
        else if (wanted_error)
            check_error(wanted_error, &got);
        arena_free(a);
    }
    arena_free(list);
}

// What a reader returns must hold together whatever the file said.
static void check_consistent(const Dataset *d) {
    CHECK(d->cell_offsets.len == d->cell_types.len + 1);
    CHECK(d->cell_offsets.items[d->cell_offsets.len - 1] == d->connectivity.len);
    for (size_t i = 0; i < d->connectivity.len; i++)
        if (d->connectivity.items[i] >= d->points.len) CHECK_FAILED("point out of range");
    CHECK(d->steps.len >= 1);
    list_for(Step, s, &d->steps) list_for(Array, x, &s->point_data)
        CHECK(x->values.len == x->components * d->points.len);
}

TEST(damaged_files) {
    Arena *keep = arena_new();
    StrList names = {};
    Err err = {};
    Str root = path_join(keep, cases_root(), S("frd"));
    REQUIRE(list_dir(keep, root, &names, &err));
    Str dir = temp_dir(keep, "frd"), path = path_join(keep, dir, S("x.frd"));
    size_t read = 0, refused = 0;
    list_for(Str, name, &names) {
        Str data;
        Arena *a = arena_new();
        test_context = str_c(keep, *name);
        Json args = enter_case(a, path_join(a, root, *name));
        if (!file_read(a, json_str(json_get(&args, "file")), SIZE_MAX, &data, &err)) {
            arena_free(a);
            continue;
        }
        Arena *b = arena_new();
        // Every prefix of the small files, then random damage.
        size_t prefixes = data.len <= 1500 ? data.len : 0;
        for (size_t i = 0; i < prefixes + 300; i++) {
            arena_reset(b);
            Str bytes = i < prefixes ? str_sub(data, 0, i) : damaged(b, data, i);
            REQUIRE(file_write(b, path, bytes, 0600, &err));
            Dataset d = {};
            Err got = {};
            if (read_frd(b, path, &d, &got)) {
                check_consistent(&d);
                read++;
            } else {
                CHECK(got.msg.len > 0);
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

// A block holds a value for every node, so many empty blocks over many nodes must not take all memory.
TEST(too_many_values) {
    Arena *a = arena_new();
    Buf b = {};
    buf_fmt(&b, "    2C%30d%6d\n", 20000, 1);
    for (int i = 1; i <= 20000; i++) buf_fmt(&b, " -1%10d 0.00000E+00 0.00000E+00 0.00000E+00\n", i);
    buf_str(&b, S(" -3\n"));
    for (int block = 0; block < 2000; block++) {
        buf_fmt(&b, "  100CL  101 %d.000000000\n -4  DISP        3    1\n", block);
        for (int c = 0; c < 3; c++) buf_str(&b, S(" -5  D1          1    2    1    0\n"));
        buf_str(&b, S(" -3\n"));
    }
    buf_str(&b, S(" 9999\n"));
    Str dir = temp_dir(a, "frd"), path = path_join(a, dir, S("x.frd"));
    Err err = {};
    REQUIRE(file_write(a, path, buf_view(&b), 0600, &err));
    buf_free(&b);
    Dataset d = {};
    CHECK(!read_frd(a, path, &d, &err));
    CHECK_INT(err.kind, SIMRES_FORMAT);
    CHECK(str_has(err.msg, S("more than 100000000 values")));
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST_MAIN
