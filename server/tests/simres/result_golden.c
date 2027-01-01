// The stored form and the pages. Every golden case with pages holds a result as the server stored it: it is read back,
// written again and paged.
#include "simres/simres.h"
#include "test.h"

#include <math.h>
#include <unistd.h>

Str cases_root(void);
Json enter_case(Arena *a, Str dir);
void check_same(const char *what, Str got, Str want);
Str damaged(Arena *a, Str data, uint64_t seed);

static Str stored_text(Arena *a, const SimResult *r) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    simres_write(&w, r);
    return buf_take(&b, a);
}

typedef void (*CaseFn)(Arena *a, Str stored, bool has_pages, bool pages_failed);

// Cases are folders with args.json, at any depth.
static size_t walk_cases(Str dir, CaseFn fn) {
    Arena *a = arena_new();
    size_t count = 0;
    Err err = {};
    test_context = str_c(a, dir);
    if (file_exists(path_join(a, dir, S("args.json")))) {
        Json args = enter_case(a, dir);
        bool pages = file_exists(S("pages.jsonl")), failed = file_exists(S("pages_error.txt"));
        Str stored;
        if (!json_get(&args, "generate") && (pages || failed) &&
            file_read(a, S("expected.json"), SIZE_MAX, &stored, &err)) {
            // Kept for the messages: the context points into the arena.
            fn(a, stored, pages, failed);
            count++;
        }
    } else {
        StrList names = {};
        CHECK(list_dir(a, dir, &names, &err));
        list_for(Str, name, &names) {
            Str sub = path_join(a, dir, *name);
            if (dir_exists(sub)) count += walk_cases(sub, fn);
        }
    }
    test_context = "";
    arena_free(a);
    return count;
}

static size_t each_stored(CaseFn fn) { return walk_cases(cases_root(), fn); }

static bool nearly(const Json *a, const Json *b) {
    if (a->type != b->type) return false;
    if (a->type == J_FLOAT) return fabs(a->f - b->f) <= 4e-16 * fabs(a->f);
    if (a->type != J_ARR && a->type != J_OBJ) return json_eq(a, b);
    if (json_len(a) != json_len(b)) return false;
    for (size_t i = 0; i < json_len(a); i++) {
        bool same = a->type == J_ARR ? nearly(&a->arr.items[i], &b->arr.items[i])
                                     : str_eq(a->obj.fields[i].key, b->obj.fields[i].key) &&
                                           nearly(&a->obj.fields[i].value, &b->obj.fields[i].value);
        if (!same) return false;
    }
    return true;
}

static void same_pages(Arena *a, Str stored, bool has_pages, bool pages_failed) {
    SimResult r;
    Err err = {};
    bool ok = simres_read(a, stored, &r, &err);
    if (!ok) CHECK_FAILED("cannot read: %.*s", STR_ARG(err.msg));
    CHECK(ok);
    if (!ok) return;
    // Numbers are read as serde_json reads them, which is not always correctly rounded: a rewrite may differ in the
    // last digit of a double, and in nothing else.
    Json was, is;
    REQUIRE(json_parse(a, stored, &was, &err) && json_parse(a, stored_text(a, &r), &is, &err));
    CHECK(nearly(&was, &is));
    StrList pages = {};
    simres_pages(a, &r, &pages);
    CHECK(pages.len >= 1);
    if (!has_pages) return; // Rust could not read these back; here null is NaN again.
    Str want;
    REQUIRE(file_read(a, S("pages.jsonl"), SIZE_MAX, &want, &err));
    Buf b = {};
    list_for(Str, page, &pages) buf_str(&b, *page), buf_char(&b, '\n');
    check_same("pages", buf_view(&b), want);
    buf_free(&b);
}

TEST(stored_results_page_as_before) { CHECK(each_stored(same_pages) >= 70); }

static void null_round_trip(Arena *a, Str stored, bool has_pages, bool pages_failed) {
    if (!pages_failed) return;
    SimResult r;
    Err err = {};
    REQUIRE(simres_read(a, stored, &r, &err));
    check_same("rewritten", stored_text(a, &r), stored);
}

// What Rust wrote with null for NaN reads again, and is written the same way.
TEST(nulls_read_back) { CHECK(each_stored(null_round_trip) > 0); }

static void damage(Arena *a, Str stored, bool has_pages, bool pages_failed) {
    if (stored.len > 6000) return;
    Arena *b = arena_new();
    size_t prefixes = stored.len <= 900 ? stored.len : 0;
    for (size_t i = 0; i < prefixes + 100; i++) {
        arena_reset(b);
        Str bytes = i < prefixes ? str_sub(stored, 0, i) : damaged(b, stored, i);
        SimResult r;
        Err err = {};
        if (simres_read(b, bytes, &r, &err)) {
            StrList pages = {};
            simres_pages(b, &r, &pages);
            simres_bbox(&r);
            simres_ranges(b, &r);
            CHECK(stored_text(b, &r).len > 0);
        } else {
            CHECK(err.msg.len > 0);
        }
        if (i < prefixes && i + 1 < stored.len) CHECK(err.msg.len > 0);
    }
    arena_free(b);
}

TEST(damaged_stored_results) { CHECK(each_stored(damage) >= 70); }

TEST(derived_numbers) {
    Arena *a = arena_new();
    SimResult r;
    simres_init(a, &r);
    list_push(a, &r.times, 1.0);
    float positions[] = {0, 0, 0, 1, 0, 0, 0, 1, 0}, first[] = {1, 2, NAN}, second[] = {-1, 5, 0};
    float moved[] = {0, 3, 4, NAN, 0, 0, 0, 0, 0};
    Object o = {.name = S("part"), .positions = {positions, 9, 9}};
    FieldValues t = {.key = S("T")};
    list_push(a, &t.steps, (F32List){first, 3, 3});
    list_push(a, &t.steps, (F32List){second, 3, 3});
    list_push(a, &o.values, t);
    list_push(a, &o.displacement, (F32List){moved, 9, 9});
    list_push(a, &r.objects, o);
    list_push(a, &r.fields, (FieldInfo){.name = S("T"), .label = S("Temperature"), .unit = S("K")});
    list_push(a, &r.fields, (FieldInfo){.name = S("none")});
    simres_ranges(a, &r);
    CHECK(r.fields.items[0].range.v[0] == -1 && r.fields.items[0].range.v[1] == 5);
    CHECK(r.fields.items[0].step_ranges.items[0].v[0] == 1 && r.fields.items[0].step_ranges.items[0].v[1] == 2);
    CHECK(r.fields.items[1].range.v[0] == 0 && r.fields.items[1].range.v[1] == 0);
    simres_bbox(&r);
    CHECK(r.bbox.max.v[0] == 1 && r.bbox.max.v[1] == 1 && r.bbox.max.v[2] == 0);
    CHECK(simres_max_displacement(&r) == 5);
    CHECK_INT(simres_numbers(&r), 9 + 6 + 9);
    simres_init(a, &r);
    simres_bbox(&r);
    CHECK(r.bbox.min.v[0] == 0 && r.bbox.max.v[2] == 1);
    arena_free(a);
}

// A long array is split at the page budget, and every chunk says where it starts.
TEST(long_arrays_are_split) {
    Arena *a = arena_new();
    SimResult r;
    simres_init(a, &r);
    size_t n = PAGE_NUMBERS * 3;
    Object o = {.name = S("part"), .positions = {NEW_N(a, float, n), n, n}};
    list_push(a, &r.objects, o);
    StrList pages = {};
    simres_pages(a, &r, &pages);
    CHECK_INT(pages.len, 4);
    for (size_t i = 1; i < pages.len; i++) {
        Json page;
        Err err = {};
        REQUIRE(json_parse(a, pages.items[i], &page, &err));
        uint64_t start = 0;
        CHECK(json_u64(json_path(&page, "chunks.0.start"), &start));
        CHECK_INT(start, (i - 1) * PAGE_NUMBERS);
        CHECK_INT(json_len(json_path(&page, "chunks.0.data")), PAGE_NUMBERS);
    }
    arena_free(a);
}

TEST_MAIN
