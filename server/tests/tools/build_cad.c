// The CAD tools with stand-ins for the CAD program: the golden stub of the transcripts, and the PROCESSes below.
#include "tools/_build_replay.h"

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct Cad {
    Kit *k;
    ToolRegistry *r;
} Cad;

static Str write_file(Kit *k, Str path, const char *text, mode_t mode) {
    Err err = {};
    if (!file_write(k->a, path, str_from(text), mode, &err)) die("%.*s", STR_ARG(err.msg));
    return path;
}

static Str project(Kit *k, const char *name, const char *text) { return write_file(k, kit_path(k, name), text, 0644); }

// A CAD program that is one of the PROCESSes here.
static Cad cad_new(const char *process) {
    Cad c = {.k = kit_new()};
    c.k->deps.cad_program = stand_in_process(c.k->a, path_join(c.k->a, c.k->dir, S("cad-program")), process);
    c.r = tools_new();
    add_cad_tools(c.r, &c.k->deps);
    return c;
}

static void cad_free(Cad *c) {
    tools_free(c->r);
    kit_free(c->k);
}

static Json call(Cad *c, const char *tool, Json input, Str *error) {
    return build_call(c->k, c->r, &c->k->ctx, tool, &input, error);
}

static Json obj(Cad *c, const char *key, Str value) {
    Json o = json_obj();
    json_set(c->k->a, &o, key, json_from_str(value));
    return o;
}

static bool says(Str error, const char *part) { return str_is_some(error) && str_has(error, str_from(part)); }

TEST(the_golden_transcript) {
    Kit *k = kit_new();
    Arena *a = k->a;
    Err err = {};
    Str home = path_join(a, k->dir, S("home")), script = path_real(a, golden(a, "server/stubs/cad.py"));
    if (!make_dirs(a, home, 0755, &err)) die("%.*s", STR_ARG(err.msg));
    setenv("HOME", str_c(a, home), 1); // its log is beside it
    if (!make_dirs(a, kit_path(k, "ro"), 0755, &err)) die("%.*s", STR_ARG(err.msg));
    k->deps.cad_program = stand_in_python(a, path_join(a, k->dir, S("cad-stub")), script);
    ToolRegistry *r = tools_new();
    add_cad_tools(r, &k->deps);

    project(k, "part.c", "# behave:ok\n");
    project(k, "ro/part.c", "# behave:ok\n");
    project(k, "notes.txt", "x");
    project(k, "a.step", "behave:ok\n");
    project(k, "b.STP", "behave:ok\n");
    static const char *const behaves[] = {"assembly",   "no_stl",  "lost_stl", "error",
                                          "bare_error", "garbage", "silent",   "exit1"};
    for (size_t i = 0; i < COUNT_OF(behaves); i++) {
        Str text = str_fmt(a, "# behave:%s\n", behaves[i]);
        project(k, str_c(a, str_fmt(a, "%s.c", behaves[i])), str_c(a, text));
        if (i >= 3) project(k, str_c(a, str_fmt(a, "%s.step", behaves[i])), str_c(a, str_from_pos(text, 2)));
    }
    Str ro = kit_path(k, "ro");
    chmod(str_c(a, ro), 0555);

    BuildReplay replay = {.registry = r, .kit = k};
    strmap_set(a, &replay.renames, S("is not a .py file. `cad_build` builds build123d Python sources only."),
               S("is not a .c file. Parts are written in C with `cad.h`: `cad_guide` shows how. (A build123d .py file "
                 "has to be written again; its .step still works in the other tools.)"));
    strmap_set(a, &replay.renames, S(".py`"), S(".c`"));
#ifdef _WIN32
    list_push(a, &replay.skip, S("build in a read-only folder")); // there are no modes
    CHECK_INT(build_replay(&replay, "tool_cad"), 34);
#else
    CHECK_INT(build_replay(&replay, "tool_cad"), 35);
#endif
    chmod(str_c(a, ro), 0755);
    tools_free(r);
    kit_free(k);
}

PROCESS(builds) {
    size_t n = args->len;
    if (n < 5) return 1;
    CHECK_STR(args->items[0], S("build"));
    CHECK_STR(args->items[1], S("--source"));
    CHECK_STR(args->items[n - 2], S("--timeout-s"));
    CHECK_STR(args->items[n - 1], S("180"));
    Str stl = path_join(a, path_dir(args->items[2]), S("part.stl"));
    fprintf(stderr, "building\n");
    CHECK(file_write(a, stl, S("solid x\n"), 0644, nullptr));
    printf("{\"ok\": true, \"name\": \"part\", \"stl\": \"%.*s\", \"volume_mm3\": 2400.0, \"solids\": 1}\n",
           STR_ARG(stl));
    return 0;
}

TEST(a_build_is_run_with_the_time_limit_and_keeps_the_stl) {
    Cad c = cad_new("builds");
    Str source = project(c.k, "part.c", "int x;\n"), error;
    Json out = call(&c, "cad_build", obj(&c, "source", source), &error);
    CHECK_STR(error, STR_NONE);
    Str sha = json_str(json_get(&out, "stl_sha256")), data = STR_NONE;
    Err err = {};
    CHECK(blob_get(c.k->a, c.k->blobs, sha, &data, &err));
    CHECK_STR(data, S("solid x\n"));
    CHECK_STR(json_str(json_path(&out, "viewer.args.sha256")), sha);
    CHECK_STR(json_str(json_path(&out, "summary.size")), S("unknown"));
    CHECK_STR(json_str(json_path(&out, "summary.volume")), S("2.4 cm3"));
    cad_free(&c);
}

PROCESS(says_it_failed) {
    puts("{\"ok\": false, \"error\": \"AssertionError: slot\", \"traceback_tail\": \"\", \"output\": \"slot is 6.0\"}");
    return 1;
}

TEST(a_failed_build_says_why) {
    Cad c = cad_new("says_it_failed");
    Str error;
    call(&c, "cad_build", obj(&c, "source", project(c.k, "part.c", "")), &error);
    CHECK(says(error, "AssertionError: slot."));
    CHECK(says(error, "The script printed:\nslot is 6.0"));
    CHECK(says(error, "call `cad_build` again"));
    CHECK(!says(error, "Traceback"));
    cad_free(&c);
}

// Reports the arguments it got, and a picture.
PROCESS(echoes) {
    Json out = build_json(a, "{\"ok\":true,\"args\":[],\"image\":{\"mime_type\":\"image/png\",\"data\":\"AAAA\"}}");
    Json list = json_arr();
    list_for(Str, arg, args) json_push(a, &list, json_from_str(*arg));
    json_set(a, &out, "args", list);
    printf("%.*s\n", STR_ARG(json_text(a, &out)));
    return 0;
}

static Str step(Cad *c, const char *name) { return project(c->k, name, "ISO-10303-21;\n"); }

static Json list1(Cad *c, Str s) {
    Json l = json_arr();
    json_push(c->k->a, &l, json_from_str(s));
    return l;
}

TEST(views_and_parts_reach_the_program) {
    Cad c = cad_new("echoes");
    Arena *a = c.k->a;
    Str part = step(&c, "case.step"), phone = step(&c, "phone.STP"), old = step(&c, "old.step"), error;
    Json input = obj(&c, "file", part);
    json_set(a, &input, "views", build_json(a, "[\"iso\",\"y=0\"]"));
    json_set(a, &input, "with", list1(&c, phone));
    json_set(a, &input, "zoom", build_json(a, "{\"at\":[1,2,3.5],\"size\":10}"));
    Json out = call(&c, "cad_look", input, &error);
    CHECK_STR(error, STR_NONE);
    Str want = str_fmt(a,
                       "[\"look\",\"--file\",\"%.*s\",\"--views\",\"[\\\"iso\\\",\\\"y=0\\\"]\",\"--with\",\"%.*s\","
                       "\"--zoom\",\"{\\\"at\\\":[1.0,2.0,3.5],\\\"size\\\":10.0}\",\"--timeout-s\",\"180\"]",
                       STR_ARG(part), STR_ARG(phone));
    CHECK_STR(json_text(a, json_get(&out, "args")), want);

    input = obj(&c, "file", part);
    json_set(a, &input, "against", list1(&c, phone));
    json_set(a, &input, "compare_to", json_from_str(old));
    out = call(&c, "cad_inspect", input, &error);
    want = str_fmt(a,
                   "[\"inspect\",\"--file\",\"%.*s\",\"--against\",\"%.*s\",\"--compare-to\",\"%.*s\",\"--timeout-s\","
                   "\"180\"]",
                   STR_ARG(part), STR_ARG(phone), STR_ARG(old));
    CHECK_STR(json_text(a, json_get(&out, "args")), want);
    cad_free(&c);
}

TEST(reading_tools_refuse_files_outside_the_project_and_other_kinds) {
    Cad c = cad_new("echoes");
    Arena *a = c.k->a;
    Str part = step(&c, "part.step"), outside = path_join(a, c.k->dir, S("outside.step")),
        link = kit_path(c.k, "link.step");
    write_file(c.k, outside, "", 0644);
    CHECK_INT(symlink(str_c(a, outside), str_c(a, link)), 0);
    const Str bad[] = {outside, link, kit_path(c.k, "part.stl")};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        Json inputs[5];
        for (int j = 0; j < 5; j++) {
            inputs[j] = obj(&c, "file", j == 0 || j == 2 ? bad[i] : part);
            if (j < 2) json_set(a, &inputs[j], "views", build_json(a, "[\"iso\"]"));
        }
        json_set(a, &inputs[1], "with", list1(&c, bad[i]));
        json_set(a, &inputs[3], "against", list1(&c, bad[i]));
        json_set(a, &inputs[4], "compare_to", json_from_str(bad[i]));
        for (int j = 0; j < 5; j++) {
            Str error;
            call(&c, j < 2 ? "cad_look" : "cad_inspect", inputs[j], &error);
            CHECK(says(error, "outside") || says(error, "not a STEP file"));
        }
    }
    cad_free(&c);
}

PROCESS(crashes) {
    for (int i = 0; i < 10000; i++) fputc('a', stderr);
    fprintf(stderr, "segfault in OCC\n");
    return 139;
}

TEST(a_crash_shows_the_end_of_stderr_only) {
    Cad c = cad_new("crashes");
    Str error;
    call(&c, "cad_build", obj(&c, "source", project(c.k, "part.c", "")), &error);
    CHECK(says(error, "exit status: 139"));
    CHECK(says(error, "segfault in OCC"));
    CHECK(error.len < 4096 + 200);
    cad_free(&c);
}

#ifndef _WIN32 // which has no signals
PROCESS(is_killed) { return raise(SIGKILL); }

TEST(a_signal_is_named) {
    Cad c = cad_new("is_killed");
    Str error;
    call(&c, "cad_build", obj(&c, "source", project(c.k, "part.c", "")), &error);
    CHECK(says(error, "(exit status signal: 9 (SIGKILL))"));
    cad_free(&c);
}
#endif

PROCESS(sleeps) {
    sleep_ms(30000);
    return 0;
}

PROCESS(waits_for_a_child) {
    Proc child = process_start(a, "sleeps", (StrList){}, FD_INHERIT);
    return process_end(&child, -1);
}

TEST(a_build_over_the_time_limit_is_killed_and_says_so) {
    // The grandchild holds the pipes: only killing the whole group ends the call.
    Cad c = cad_new("waits_for_a_child");
    c.k->deps.cad_timeout_ms = 300;
    int64_t started = mono_ms();
    Str error;
    call(&c, "cad_build", obj(&c, "source", project(c.k, "part.c", "")), &error);
    CHECK(mono_ms() - started < 10000);
    CHECK(says(error, "was killed"));
    cad_free(&c);
}

TEST(a_missing_program_says_how_to_fix_it) {
    Cad c = cad_new("sleeps");
    c.k->deps.cad_program = S("/nonexistent/physical-cad");
    Str error;
    call(&c, "cad_build", obj(&c, "source", project(c.k, "part.c", "")), &error);
    CHECK(says(error,
               "Could not start the CAD worker (/nonexistent/physical-cad): No such file or directory (os error 2)."));
    CHECK(says(error, "`physical-server doctor`"));
    cad_free(&c);
}

TEST(sources_must_be_c_files_in_the_project) {
    Cad c = cad_new("sleeps");
    Arena *a = c.k->a;
    Str error;
    call(&c, "cad_build", obj(&c, "source", kit_path(c.k, "part.py")), &error);
    CHECK(says(error, "is not a .c file"));
    call(&c, "cad_build", obj(&c, "source", S("part.c")), &error);
    CHECK(says(error, "ABSOLUTE"));
    Str evil = path_join(a, c.k->dir, S("evil.c"));
    write_file(c.k, evil, "", 0644);
    call(&c, "cad_build", obj(&c, "source", evil), &error);
    CHECK(says(error, "outside"));
    Json input = obj(&c, "source", project(c.k, "part.c", ""));
    json_set(a, &input, "name", json_lit("../x"));
    call(&c, "cad_build", input, &error);
    CHECK(str_is_some(error));
    cad_free(&c);
}

TEST_MAIN
