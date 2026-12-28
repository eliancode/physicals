// `physical-server sim` against tests/golden/sims/cli.json (crates/physical-sims/examples/golden_cli.py), and Ctrl-C.
// Nothing here installs a simulator or uses the network: the stores hold stand-ins.
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "server/_cli_run.h"

// Replaces every match of `pattern` by `with`, where "\1" stands for the first group.
static Str replace_all(Arena *a, Str text, const char *pattern, const char *with) {
    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED)) die("bad pattern %s", pattern);
    const char *at = str_c(a, text);
    Buf b = {};
    regmatch_t m[3];
    while (regexec(&re, at, COUNT_OF(m), m, 0) == 0 && m[0].rm_eo > m[0].rm_so) {
        buf_str(&b, (Str){at, (size_t)m[0].rm_so});
        for (const char *w = with; *w; w++) {
            if (*w == '\\' && w[1] == '1') {
                buf_str(&b, (Str){at + m[1].rm_so, (size_t)(m[1].rm_eo - m[1].rm_so)});
                w++;
            } else {
                buf_char(&b, *w);
            }
        }
        at += m[0].rm_eo;
    }
    buf_str(&b, str_from(at));
    regfree(&re);
    return buf_take(&b, a);
}

static Str scrub(World *w, Str text) {
    Arena *a = w->a;
    text = str_replace(a, text, w->tmp, S("{ROOT}"));
    text = replace_all(a, text, "run_[0-9a-f]{12}", "run_<id>");
    // The stand-in installs are dated 2026-12-08 and keep their date.
    text = str_replace(a, text, S("2026-12-08"), S("@STAND_IN@"));
    text = replace_all(a, text, "[0-9]{4}-[0-9]{2}-[0-9]{2}[T ][0-9]{2}:[0-9]{2}(:[0-9]{2}(\\.[0-9]+)?(Z|\\+00:00)?)?",
                       "<time>");
    text = str_replace(a, text, S("@STAND_IN@"), S("2026-12-08"));
    text = replace_all(a, text, "(duration +)[^[:space:]]+ s", "\\1<secs> s");
    text = replace_all(a, text, "\"pid\": [0-9.]+", "\"pid\": \"<pid>\"");
    text = replace_all(a, text, "\"pid_start_time\": [0-9.]+", "\"pid_start_time\": \"<pid_start_time>\"");
    text = replace_all(a, text, "\"duration_s\": [0-9.]+", "\"duration_s\": \"<duration_s>\"");
    return replace_all(a, text, "[0-9]+\\.[0-9] s(  \\{ROOT\\})", "<secs> s\\1");
}

static World sim_world(Arena *a) {
    World w = world_new_cli(a);
    Err err = {};
    if (!make_dirs(a, world_path(&w, "nopath"), 0777, &err) || !make_dirs(a, world_path(&w, "work"), 0777, &err))
        die("%.*s", STR_ARG(err.msg));
    w.cwd = world_path(&w, "work");
    strmap_set(a, &w.env, S("XDG_CONFIG_HOME"), world_path(&w, "home/.config"));
    strmap_set(a, &w.env, S("PATH"), world_path(&w, "nopath"));
    world_write(&w, "server.toml", str_fmt(a, "data_dir = \"%.*s\"\n", STR_ARG(world_path(&w, "data"))));
    return w;
}

static void script(World *w, const char *sim, const char *text) {
    Str rel = str_fmt(w->a, "data/sims/envs/%s/bin/ccx", sim);
    Str path = world_write(w, str_c(w->a, rel), str_from(text));
    if (chmod(str_c(w->a, path), 0755)) die("chmod");
}

static void fake_install(World *w, const char *sim, const char *version, const char *specs) {
    script(w, sim, "#!/bin/sh\necho 'This is Version 2.24'\n");
    Str receipt = str_fmt(w->a,
                          "{\n  \"id\": \"%s\",\n  \"catalog_version\": \"%s\",\n  \"specs\": [\n    \"%s\"\n  ],\n"
                          "  \"packages\": [],\n  \"installed_at\": \"2026-12-08T10:00:00+00:00\",\n"
                          "  \"check_output\": \"x\",\n  \"size_bytes\": 90000000,\n  \"exclusive_bytes\": 30000\n}",
                          sim, version, specs);
    Str rel = str_fmt(w->a, "data/sims/envs/%s/.physical-sim.json", sim);
    world_write(w, str_c(w->a, rel), receipt);
}

// The words of one call, with `--config` where golden_cli.py put it.
static StrList words_of(World *w, const Json *args, const char *config, Str run_id) {
    Arena *a = w->a;
    StrList argv = {};
    size_t n = json_len(args), at = n;
    bool help = false;
    for (size_t i = n; i-- > 0;) {
        Str word = json_str(json_at(args, i));
        help |= str_eq(word, S("--help"));
        if (str_eq(word, S("--")) || str_eq(word, S("--supervise"))) at = i;
    }
    if (n > 1 && str_eq(json_str(json_at(args, 1)), S("run"))) at = 2;
    for (size_t i = 0; i <= n; i++) {
        if (i == at && config && !help) {
            list_push(a, &argv, S("--config"));
            list_push(a, &argv, world_path(w, config));
        }
        if (i == n) break;
        Str word = json_str(json_at(args, i));
        if (str_starts(word, S("run_")) && !str_eq(word, S("run_nothere0001"))) word = run_id;
        list_push(a, &argv, word);
    }
    return argv;
}

static void collect(World *w, Str dir, Str prefix, StrList *out) {
    StrList names = {};
    Err err = {};
    if (!list_dir(w->a, dir, &names, &err)) return;
    list_for(Str, name, &names) {
        Str rel = str_fmt(w->a, "%.*s/%.*s", STR_ARG(prefix), STR_ARG(*name));
        list_push(w->a, out, rel);
        Str path = path_join(w->a, dir, *name);
        if (dir_exists(path)) collect(w, path, rel, out);
    }
}

static int by_text(const void *a, const void *b) { return str_cmp(*(const Str *)a, *(const Str *)b); }

static void check_call(World *w, const Json *call, Run got) {
    test_checks++;
    int64_t code = -1;
    json_i64(json_get(call, "exit"), &code);
    if (code != got.code && test_failures++ < 30)
        fprintf(stderr, "[%s] exit %d, want %lld\n%.*s%.*s\n", test_context, got.code, (long long)code,
                STR_ARG(got.out), STR_ARG(got.err));
    CHECK_TEXT(scrub(w, got.out), json_str(json_get(call, "stdout")));
    CHECK_TEXT(scrub(w, got.err), json_str(json_get(call, "stderr")));
}

TEST(recorded_calls) {
    Arena *a = arena_new();
    World w = sim_world(a);
    Json calls = {};
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "sims/cli.json"), &calls, &err));
    CHECK_INT(json_len(&calls), 69);
    Str run_id = S("run_none"), detached = S("run_none");
    for (size_t i = 0; i < json_len(&calls); i++) {
        const Json *call = json_at(&calls, i);
        const char *name = str_c(a, json_str(json_get(call, "name")));
        test_context = name;
        if (strcmp(name, "files_in_data_dir_after_all_of_the_above") == 0) {
            StrList found = {};
            collect(&w, world_path(&w, "data"), S("data"), &found);
            if (found.len) qsort(found.items, found.len, sizeof *found.items, by_text);
            const Json *files = json_get(call, "files");
            CHECK_INT(found.len, json_len(files));
            for (size_t k = 0; k < MIN(found.len, json_len(files)); k++)
                CHECK_TEXT(found.items[k], json_str(json_at(files, k)));
            continue;
        }
        const char *config = strcmp(name, "unknown_subcommand") == 0 ? nullptr : "server.toml";
        if (strcmp(name, "config_missing_file") == 0) config = "absent.toml";
        if (strncmp(name, "config_", 7) == 0 && strcmp(name, "config_missing_file") != 0) {
            const char *text = strcmp(name, "config_bad_parallel") == 0   ? "[sims]\nmax_parallel_runs = 0\n"
                               : strcmp(name, "config_relative_dir") == 0 ? "[sims]\ndir = \"rel\"\n"
                                                                          : "[sims]\nnope = 1\n";
            world_write(&w, "bad.toml", str_from(text));
            config = "bad.toml";
        }
        if (strcmp(name, "fake_list") == 0) { // a new world in the same place
            CHECK(remove_tree(a, world_path(&w, "data"), &err));
            fake_install(&w, "calculix", "2.24", "calculix ==2.24");
            fake_install(&w, "su2", "8.4.0", "su2 ==8.4.0");
            CHECK(make_dirs(a, world_path(&w, "data/sims/envs/gmsh"), 0777, &err));
        }
        if (strcmp(name, "fake_status") == 0) {
            StrList runs = {};
            CHECK(list_dir(a, world_path(&w, "data/sims/runs"), &runs, &err));
            REQUIRE(runs.len > 0);
            run_id = runs.items[0];
        }
        if (strcmp(name, "fake_run_fails") == 0)
            script(&w, "calculix", "#!/bin/sh\necho partial; echo oops >&2; exit 2\n");
        if (strcmp(name, "fake_run_times_out") == 0) script(&w, "calculix", "#!/bin/sh\nsleep 30\n");
        bool running = strcmp(name, "fake_status_running") == 0 || strcmp(name, "fake_cancel_running") == 0;
        StrList argv = words_of(&w, json_get(call, "args"), config, running ? detached : run_id);
        Run got = world_run_argv(&w, &argv);
        check_call(&w, call, got);
        if (strcmp(name, "fake_run_detach") == 0) {
            Str rest = got.out, part = {};
            str_next_split(&rest, ' ', &part);
            str_next_split(&rest, ' ', &detached);
        }
    }
    world_end(&w);
}

// Ctrl-C ends the run this command waits for, and the command reports it.
TEST(interrupt_cancels_the_run) {
    Arena *a = arena_new();
    World w = sim_world(a);
    fake_install(&w, "calculix", "2.24", "calculix ==2.24");
    script(&w, "calculix", "#!/bin/sh\necho started > started\nsleep 30\n");
    ProcSpec spec = {.cwd = w.cwd,
                     .env = &w.env,
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true,
                     .die_with_parent = true};
    const char *const words[] = {"/proc/self/exe", "sim", "run",           "--config", "",         "--question", "q",
                                 "--decision",     "d",   "--assumptions", "a",        "calculix", "ccx"};
    for (size_t i = 0; i < COUNT_OF(words); i++)
        list_push(a, &spec.argv, i == 4 ? world_path(&w, "server.toml") : str_from(words[i]));
    Proc p;
    Err err = {};
    REQUIRE(proc_start(a, &spec, &p, &err));
    Str mark = S("");
    for (int i = 0; i < 1000 && !mark.len; i++) {
        usleep(10 * 1000);
        mark = world_text(&w, "work/started");
    }
    CHECK(mark.len > 0);
    CHECK_INT(kill(p.pid, SIGINT), 0);
    CHECK(proc_wait(&p, 20000, nullptr));
    char out[4096] = {};
    ssize_t n = read(p.out, out, sizeof out - 1);
    CHECK(n > 0);
    CHECK(str_find(str_from(out), S("cancelled")) >= 0);
    CHECK(WIFEXITED(p.status) && WEXITSTATUS(p.status) == 1);
    proc_close(&p);
    Run runs = world_run(&w, "sim\nruns\n--config\n@server.toml");
    CHECK(str_find(runs.out, S("cancelled")) >= 0);
    world_end(&w);
}

// Compared against the Rust binary by hand; the recorded calls hold only the help of `sim result`.
TEST(result_of_a_file_that_is_not_there) {
    Arena *a = arena_new();
    World w = sim_world(a);
    Run got = world_run(&w, "sim\nresult\n@work/nope.vtk");
    CHECK_INT(got.code, 1);
    Str gone = S("No such file or directory (os error 2)");
    CHECK_TEXT(world_scrub(&w, got.err),
               str_fmt(a, "cannot read `<TMP>/work/nope.vtk`: %.*s: %.*s\n", STR_ARG(gone), STR_ARG(gone)));
    world_write(&w, "work/one.vtk",
                S("# vtk DataFile Version 3.0\none\nASCII\nDATASET POLYDATA\nPOINTS 3 float\n0 0 0 1 0 0 0 1 0\n"
                  "POLYGONS 1 4\n3 0 1 2\n"));
    got = world_run(&w, "sim\nresult\n@work/one.vtk");
    CHECK_INT(got.code, 0);
    CHECK(str_starts(got.out, S("1 step(s), t = 0 to 0 ")));
    got = world_run(&w, "sim\nresult\n--json\n@work/one.vtk");
    CHECK_INT(got.code, 0);
    CHECK(str_starts(got.out, S("{\n  \"times\": [")));
    world_end(&w);
}

TEST_MAIN
