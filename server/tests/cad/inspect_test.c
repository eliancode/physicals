// `inspect` against every golden answer.
// `inspect_test cases N` runs the Nth of four shares of the cases, so they can run at the same time.
#include "cad/_cases.h"

static size_t shard_from, shard_step = 1;

TEST(cases) {
    Arena *a = arena_new();
    RunList runs = cases_runs(a, "inspect", shard_from, shard_step);
    CHECK(runs.len > 0);
    size_t passed = 0;
    list_for(Run, run, &runs) {
        Arena *one = arena_new();
        test_context = str_c(a, str_fmt(a, "%.*s %.*s", STR_ARG(run->name), STR_ARG(run->id)));
        int64_t start = mono_ms();
        StrList against = cases_flags(one, run, "--against");
        Json got;
        Err err = {};
        bool ok = inspect_json(one, cases_flag(run, "--file"), &against, &got, &err);
        Str was = cases_flag(run, "--compare-to");
        if (ok && str_is_some(was)) {
            Occ before, after;
            Json change = json_obj();
            Err why = {};
            // build.c does this in a process of its own; without an answer it leaves a note.
            if (!step_load(one, was, &before, &why) || !step_load(one, cases_flag(run, "--file"), &after, &why) ||
                !compare_json(one, before, after, &change, &why))
                json_set(one, &change, "note",
                         json_from_str(str_fmt(one, "not compared with the last build: %.*s", STR_ARG(why.msg))));
            json_set(one, &got, "change", change);
        }
        const Json *want = json_get(&run->recorded, "answer");
        test_checks++;
        if (!ok) {
            Str said = json_str(json_get(want, "error"));
            if (str_eq(said, err.msg))
                passed++;
            else
                CHECK_FAILED("failed: %.*s (recorded: %.*s)", STR_ARG(err.msg), STR_ARG(said));
        } else {
            Buf why = {};
            if (json_near(want, &got, &why))
                passed++;
            else
                CHECK_FAILED("\n%.*s", (int)MIN(why.len, 3000), why.ptr);
            buf_free(&why);
        }
        if (getenv("CASE_TIMES")) fprintf(stderr, "%s: %lld ms\n", test_context, (long long)(mono_ms() - start));
        arena_free(one);
    }
    printf("%zu of %zu inspect goldens match\n", passed, runs.len);
    arena_free(a);
}

TEST(refusals) {
    Arena *a = arena_new();
    Json got;
    Err err = {};
    CHECK(!inspect_json(a, S("/tmp/x.stl"), nullptr, &got, &err));
    CHECK_STR(err.msg, S("x.stl is not a STEP file; `cad_build` writes one next to the part's source"));
    CHECK(!inspect_json(a, S("/nowhere/x.STEP"), nullptr, &got, &err));
    CHECK_STR(err.msg, S("FileNotFoundError: /nowhere/x.STEP"));
    Str broken = temp_dir(a, "cad-inspect");
    Str file = path_join(a, broken, S("broken.step"));
    CHECK(file_write(a, file, S("ISO-10303-21;\nHEADER;\n"), 0600, &err));
    CHECK(!inspect_json(a, file, nullptr, &got, &err));
    CHECK_STR(err.msg, S("broken.step contains no solid"));
    // The same for a file cut anywhere, and for one that is no STEP at all.
    Str whole;
    REQUIRE(file_read(a, golden(a, "cad/cases/small_box/model/part.step"), SIZE_MAX, &whole, &err));
    for (size_t len = 0; len < whole.len; len += whole.len / 7 + 1) {
        REQUIRE(file_write(a, file, str_sub(whole, 0, len), 0600, &err));
        CHECK(!inspect_json(a, file, nullptr, &got, &err));
        CHECK(err.msg.len > 0);
    }
    REQUIRE(file_write(a, file, S("garbage\n"), 0600, &err));
    CHECK(!inspect_json(a, file, nullptr, &got, &err));
    CHECK_STR(err.msg, S("broken.step contains no solid"));
    remove_tree(a, broken, &err);
    arena_free(a);
}

int main(int argc, char **argv) {
    cad_arena = arena_new();
    if (argc == 3 && strcmp(argv[1], "cases") == 0) {
        shard_from = strtoul(argv[2], nullptr, 10) % 4;
        shard_step = 4;
        argc = 2;
    }
    return test_run(argc, argv);
}
