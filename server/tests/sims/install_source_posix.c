// Source builds against tests/golden/sims/source-build.json: the steps, the log, the errors and the receipt line.
#include "_install_support.h"

#include <sched.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct Fixture {
    SimStore store;
    Str prefix;
    Simulator entry;
    SimSource source;
    StrMap env;
} Fixture;

static Str archive_of(Arena *a, Str name) {
    ItFile files[] = {{.name = "demo-1.0/hello.sh", .content = S("echo hi\n"), .mode = 0755},
                      {.name = "demo-1.0/README", .content = S("x"), .mode = 0644}};
    return str_ends(name, S(".zip")) ? it_zip(a, files, 2) : it_gzip(a, it_tar(a, files, 2));
}

// `cached`: the archive is put into the package cache, so that nothing is downloaded.
static void fixture(Arena *a, Fixture *f, Str name, Str archive, bool cached) {
    Str root = it_scratch(a, "source");
    *f = (Fixture){.store = {path_join(a, root, S("store"))}};
    Err err = {};
    if (!sim_store_prepare(a, &f->store, &err)) die("%.*s", STR_ARG(err.msg));
    f->prefix = sim_env_dir(a, &f->store, S("demo"));
    Str tool = path_join(a, f->prefix, S("bin/mytool"));
    make_dirs(a, path_dir(tool), 0755, &err);
    file_write(a, tool, S("#!/bin/sh\necho mytool $@\n"), 0755, &err);
    f->source =
        (SimSource){.url = str_fmt(a, "https://example.invalid/%.*s", STR_ARG(name)), .sha256 = sha256_hex(a, archive)};
    f->entry = (Simulator){.id = S("demo"), .version = S("1.0"), .source = &f->source};
    strmap_set(a, &f->env, S("PATH"), S("/usr/bin:/bin"));
    if (cached)
        it_write(a,
                 str_fmt(a, "%.*s/source/%.*s-%.*s", STR_ARG(sim_pkgs_dir(a, &f->store)),
                         STR_ARG(str_sub(f->source.sha256, 0, 12)), STR_ARG(name)),
                 archive);
}

static StrList words(Arena *a, const Json *list) {
    StrList out = {};
    for (size_t i = 0; i < json_len(list); i++) list_push(a, &out, json_str(json_at(list, i)));
    return out;
}

static Str scrubbed(Arena *a, Str text) {
    text = str_replace(a, text, S("/private" IT_SCRATCH), S(IT_SCRATCH)); // on macOS /tmp is a link
    text = str_replace(a, text, S(IT_SCRATCH), S("{SCRATCH}"));
    return str_replace(a, text, str_fmt(a, "jobs=%d", cpu_count()), S("jobs={JOBS}"));
}

TEST(golden_cases) {
    Arena *a = arena_new();
    it_fix_env();
    Json g = it_golden_json(a, "sims/source-build.json");
    const Json *cases = json_get(&g, "cases");
    REQUIRE(json_len(cases) > 0);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        test_context = str_c(a, json_str(json_get(c, "name")));
        Str name = json_str(json_get(c, "archive"));
        Fixture f;
        fixture(a, &f, name, archive_of(a, name), true);
        const Json *build = json_get(c, "build");
        for (size_t k = 0; k < json_len(build); k++) list_push(a, &f.source.build, words(a, json_at(build, k)));
        SimPackage line = {};
        Err err = {};
        bool ok = source_build(a, &f.store, &f.entry, f.prefix, &f.env, nullptr, &line, &err);
        Str want = json_str(json_get(c, "error"));
        CHECK(ok == !str_is_some(want));
        if (!ok && str_is_some(want))
            CHECK_STR(scrubbed(a, err.msg), want);
        else if (!ok)
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
        const Json *receipt = json_get(c, "receipt_package");
        if (ok) {
            CHECK_STR(line.name, json_str(json_get(receipt, "name")));
            CHECK_STR(line.version, json_str(json_get(receipt, "version")));
            CHECK_STR(line.build, json_str(json_get(receipt, "build")));
            CHECK_STR(line.url, json_str(json_get(receipt, "url")));
            CHECK_STR(line.sha256, f.source.sha256);
        }
        Str log;
        CHECK(file_read(a, sim_build_log_path(a, &f.store, S("demo")), SIZE_MAX, &log, &err));
        CHECK_STR(scrubbed(a, log), json_str(json_get(c, "build_log")));
        CHECK(!dir_exists(path_join(a, f.store.root, S("build/demo"))));
        CHECK(dir_exists(path_join(a, f.store.root, S("build"))));
    }
    arena_free(a);
}

// The archive is downloaded once, and only one with the catalog's hash is built.
TEST(downloads) {
    Arena *a = arena_new();
    it_fix_env();
    Str web = it_scratch(a, "source-web"), archive = archive_of(a, S("demo-1.0.tar.gz"));
    it_write(a, path_join(a, web, S("demo-1.0.tar.gz")), archive);
    ItServer *server = it_serve(a, web);
    Fixture f;
    fixture(a, &f, S("demo-1.0.tar.gz"), archive, false);
    StrList step = {};
    list_push(a, &step, S("true"));
    list_push(a, &f.source.build, step);
    SimPackage line;
    Err err = {};
    f.source.url = str_fmt(a, "%s/demo-1.0.tar.gz", it_url(a, server, "wrong"));
    CHECK(!source_build(a, &f.store, &f.entry, f.prefix, &f.env, nullptr, &line, &err));
    CHECK(str_has(err.msg, S("but the catalog pins")));
    CHECK(str_has(err.msg, S("nothing was built from it")));
    CHECK_INT(err.kind, SIM_DOWNLOAD);
    StrList left = {};
    CHECK(list_dir(a, path_join(a, sim_pkgs_dir(a, &f.store), S("source")), &left, &err));
    CHECK_INT(left.len, 0);
    f.source.url = str_fmt(a, "%s/demo-1.0.tar.gz", it_url(a, server, "ok"));
    CHECK(source_build(a, &f.store, &f.entry, f.prefix, &f.env, nullptr, &line, &err));
    int before = it_requests(server);
    CHECK(source_build(a, &f.store, &f.entry, f.prefix, &f.env, nullptr, &line, &err));
    CHECK_INT(it_requests(server), before);
    it_stop(server);
    arena_free(a);
}

static void fire_later(void *arg) {
    sleep_ms(300);
    cancel_fire(arg);
}

TEST(cancel_stops_a_step) {
    Arena *a = arena_new();
    it_fix_env();
    Fixture f;
    fixture(a, &f, S("demo-1.0.zip"), archive_of(a, S("demo-1.0.zip")), true);
    StrList step = {};
    list_push(a, &step, S("sh"));
    list_push(a, &step, S("-c"));
    list_push(a, &step, S("sleep 60 & sleep 60"));
    list_push(a, &f.source.build, step);
    Cancel *cancel = cancel_new();
    Thread *t = thread_start("fire", fire_later, cancel);
    int64_t started = mono_ms();
    SimPackage line;
    Err err = {};
    CHECK(!source_build(a, &f.store, &f.entry, f.prefix, &f.env, cancel, &line, &err));
    CHECK(mono_ms() - started < 10000);
    CHECK(str_has(err.msg, S("the build was cancelled")));
    CHECK(!dir_exists(path_join(a, f.store.root, S("build/demo"))));
    thread_join(t);
    cancel_unref(cancel);
    arena_free(a);
}

TEST(hostile_source_archives) {
    Arena *a = arena_new();
    it_fix_env();
    static const char *const names[] = {"demo-1.0.zip", "demo-1.0.tar.gz", "demo-1.0.tar.xz"};
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        ItFile evil = {.name = "../../escape.txt", .content = S("x"), .mode = 0644};
        Str archive = i == 0 ? it_zip(a, &evil, 1) : it_gzip(a, it_tar(a, &evil, 1));
        Fixture f;
        fixture(a, &f, str_from(names[i]), archive, true);
        SimPackage line;
        Err err = {};
        CHECK(!source_build(a, &f.store, &f.entry, f.prefix, &f.env, nullptr, &line, &err));
        CHECK_INT(err.kind, SIM_DOWNLOAD);
        CHECK(!file_exists(path_join(a, f.store.root, S("build/escape.txt"))));
        CHECK(!file_exists(path_join(a, f.store.root, S("escape.txt"))));
    }
    arena_free(a);
}

TEST_MAIN
