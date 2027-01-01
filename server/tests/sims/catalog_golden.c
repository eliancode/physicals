// The catalog, its validation and every error text against the Rust server's (tests/golden/sims).
#include "sims/internal.h"
#include "test.h"

#include <errno.h>
#include <unistd.h>

static Json golden_json(Arena *a, const char *path) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &v, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
    return v;
}

TEST(builtin_catalog) {
    Arena *a = arena_new();
    Json want = golden_json(a, "sims/catalog.json");
    Catalog c;
    Err err = {};
    REQUIRE(catalog_builtin(a, &c, &err));
    const Json *sims = json_get(&want, "simulators");
    REQUIRE(c.entries.len == json_len(sims));
    for (size_t i = 0; i < c.entries.len; i++) {
        Json got = type_to_json(a, &T_SIMULATOR, &c.entries.items[i]);
        CHECK_STR(json_text(a, &got), json_text(a, json_at(sims, i)));
    }
    for (size_t i = 0; SIM_DOMAINS[i]; i++)
        CHECK_STR(str_from(SIM_DOMAINS[i]), json_str(json_at(json_get(&want, "domains"), i)));
    for (size_t i = 0; SIM_RESULT_FORMATS[i]; i++)
        CHECK_STR(str_from(SIM_RESULT_FORMATS[i]), json_str(json_at(json_get(&want, "result_formats"), i)));
    CHECK(catalog_get(&c, S("calculix")));
    CHECK(!catalog_get(&c, S("nastran")));
    CHECK(catalog_require(a, &c, S("calculix"), &err));
    CHECK(!catalog_require(a, &c, S("nastran"), &err));
    CHECK_INT(err.kind, SIM_UNKNOWN);
    CHECK(simulator_allows(catalog_get(&c, S("calculix")), S("ccx")));
    CHECK(!simulator_allows(catalog_get(&c, S("calculix")), S("rm")));
    CHECK(sim_available(catalog_get(&c, S("calculix")))); // it exists wherever a simulator does
    arena_free(a);
}

TEST(validation) {
    Arena *a = arena_new();
    Json cases = golden_json(a, "sims/validation.json");
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *k = json_at(&cases, i);
        Str name = json_str(json_get(k, "name")), result = json_str(json_get(k, "result"));
        test_context = str_c(a, name);
        StrPair files[2] = {{json_str(json_get(k, "file")), json_str(json_get(k, "toml"))}};
        files[0].key = str_eq(name, S("duplicate_id")) ? S("demo.toml") : files[0].key;
        files[1] = files[0];
        Catalog c;
        Err err = {};
        bool ok = catalog_from(a, files, str_eq(name, S("duplicate_id")) ? 2 : 1, &c, &err);
        CHECK(ok == str_eq(result, S("ok")));
        if (ok && str_eq(result, S("ok"))) {
            Json got = type_to_json(a, &T_SIMULATOR, &c.entries.items[0]);
            CHECK_STR(json_text(a, &got), json_text(a, json_get(k, "parsed")));
        } else if (!ok) {
            CHECK_INT(err.kind, SIM_CATALOG);
            Str want = json_str(json_get(k, "message"));
            if (str_eq(result, S("parse"))) {
                ptrdiff_t at = str_find(want, S("does not parse: "));
                CHECK(str_starts(err.msg, str_sub(want, 0, (size_t)at + 16)));
            } else {
                CHECK_STR(err.msg, want);
            }
        }
    }
    arena_free(a);
}

// Truncated and mutated catalog files are refused or read, never anything worse.
TEST(mutated_toml) {
    Arena *a = arena_new();
    Str text = golden_read(a, "../../sims/elmer.toml");
    for (size_t cut = 0; cut < text.len; cut += 3) {
        Arena *t = arena_new();
        StrPair file = {S("elmer.toml"), str_sub(text, 0, cut)};
        Catalog c;
        Err err = {};
        catalog_from(t, &file, 1, &c, &err);
        char *copy = str_c(t, text);
        copy[cut] = "\"[]={}\n.0\xff"[cut % 11];
        file.value = (Str){copy, text.len};
        catalog_from(t, &file, 1, &c, &err);
        arena_free(t);
    }
    CHECK(true);
    arena_free(a);
}

TEST(errors) {
    Arena *a = arena_new();
    Catalog c;
    Err e = {};
    REQUIRE(catalog_builtin(a, &c, &e));
    Json want = golden_json(a, "sims/errors.json");
    StrList two = {}, ab = {}, bc = {}, platforms = {}, none = {};
    list_push(a, &two, S("run_a"));
    list_push(a, &two, S("run_b"));
    list_push(a, &ab, S("a"));
    list_push(a, &ab, S("b"));
    list_push(a, &bc, S("b"));
    list_push(a, &bc, S("c"));
    list_push(a, &platforms, S("linux-64"));
    list_push(a, &platforms, S("osx-64"));
    SimStore store = {temp_dir(a, "sim-errors")};
    for (size_t i = 0; i < json_len(&want); i++) {
        const Json *k = json_at(&want, i);
        Str v = json_str(json_get(k, "variant"));
        test_context = str_c(a, v);
        Err err = {};
        Str x = S("x"), d = S("DETAIL");
        int kind = SIM_OTHER;
#define IS(n, k_, call)                                                                                                \
    if (str_eq(v, S(n))) {                                                                                             \
        CHECK(!(call));                                                                                                \
        kind = (k_);                                                                                                   \
    }
        IS("unknown_simulator", SIM_UNKNOWN, err_unknown_simulator(a, &err, S("nastran"), &c))
        IS("not_installed", SIM_NOT_INSTALLED, err_not_installed(a, &err, S("calculix"), 100))
        IS("broken", SIM_BROKEN, err_broken(a, &err, x, S("REASON")))
        IS("busy", SIM_BUSY, err_busy(a, &err, x, S("WHAT")))
        if (str_eq(v, S("busy_generic_lock"))) {
            int held, second;
            CHECK(sim_lock(a, &store, x, true, &held, &err) == LOCK_TAKEN);
            CHECK(sim_lock(a, &store, x, false, &second, &err) == LOCK_BUSY);
            close(held);
            kind = SIM_BUSY;
        }
        IS("not_enough_disk", SIM_NO_DISK, err_no_disk(a, &err, 200, 5))
        IS("unsupported_platform", SIM_PLATFORM, err_platform(a, &err, x, S("unknown"), &platforms))
        IS("already_installed", SIM_ALREADY_INSTALLED, err_already_installed(a, &err, x))
        IS("check_failed", SIM_CHECK_FAILED, err_check_failed(a, &err, x, S("L1\nL2")))
        IS("solve", SIM_RESOLVE, err_resolve(a, &err, d))
        IS("download", SIM_DOWNLOAD, err_download(a, &err, d))
        IS("pypi", SIM_PYPI, err_pypi(a, &err, d))
        IS("build", SIM_BUILD, err_build(a, &err, x, 2, S("make -j8"), S("T"), S("/l")))
        IS("invalid_request", SIM_INVALID_REQUEST, err_invalid_request(a, &err, d))
        IS("program_not_allowed", SIM_PROGRAM_NOT_ALLOWED, err_program_not_allowed(a, &err, x, S("rm"), &ab))
        IS("program_not_found", SIM_PROGRAM_NOT_FOUND, err_program_not_found(a, &err, x, S("a"), &bc))
        IS("program_not_found_empty", SIM_PROGRAM_NOT_FOUND, err_program_not_found(a, &err, x, S("a"), &none))
        IS("too_many_runs", SIM_TOO_MANY_RUNS, err_too_many_runs(a, &err, 2, &two))
        IS("run_not_found", SIM_RUN_NOT_FOUND, err_run_not_found(a, &err, S("run_a")))
        IS("run_not_running", SIM_RUN_NOT_RUNNING, err_run_not_running(a, &err, S("run_a"), S("failed")))
        IS("catalog", SIM_CATALOG, err_catalog(a, &err, d))
        IS("data", SIM_DATA, err_data(a, &err, S("WHAT"), d))
        IS("io", SIM_IO, err_io(a, &err, S("WHAT"), EACCES))
        IS("io_at", SIM_IO, err_io_at(a, &err, S("/a/b"), EACCES))
#undef IS
#ifdef _WIN32 // where they are in several folders
        err.msg = str_replace(a, err.msg, S("Its programs are:"), S("Its bin/ has:"));
#endif
        CHECK_INT(err.kind, kind);
        CHECK_STR(err.msg, json_str(json_get(k, "message")));
    }
    CHECK(sim_err_is_failure(SIM_IO));
    CHECK(!sim_err_is_failure(SIM_BUSY));
    CHECK_STR(tail_lines(S("a\nb\nc\n"), 2), S("b\nc"));
    CHECK_STR(tail_lines(S("a\n\n"), 2), S("a\n"));
    CHECK_STR(tail_lines(S("a"), 5), S("a"));
    CHECK_STR(tail_lines(S(""), 5), S(""));
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

TEST_MAIN
