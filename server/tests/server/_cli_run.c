#include "server/_cli_run.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
#define NO_PROGRAM "C:/Windows/System32/where.exe" // ends at once, with an error
#else
#define NO_PROGRAM "/usr/bin/false"
#endif

#define main physical_server_main
#include "server/main.c" // NOLINT(bugprone-suspicious-include)
#undef main

#include "workers/internal.h"

// Before the test's own main: this process was started to be the server's program.
[[gnu::constructor(65535)]] static void maybe_be_the_server(int argc, char **argv) {
#ifdef _WIN32
    argc = __argc, argv = __argv; // a constructor gets no arguments there
#endif
    if (!getenv("PHYSICAL_TEST_AS_SERVER") || (argc > 1 && strcmp(argv[1], "--process") == 0)) return;
    be_stand_in(argc, argv);
    int code = physical_server_main(argc, argv);
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

static uint16_t free_port(void) {
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t len = sizeof at;
        if (fd < 0 || bind(fd, (struct sockaddr *)&at, len) || getsockname(fd, (struct sockaddr *)&at, &len))
            die("no free port");
        close(fd);
        if (ntohs(at.sin_port) != 7878) return ntohs(at.sin_port);
    }
}

Str world_path(World *w, const char *rel) { return path_join(w->a, w->tmp, str_from(rel)); }

Str world_write(World *w, const char *rel, Str text) {
    Str path = world_path(w, rel);
    Err err = {};
    if (!make_dirs(w->a, path_dir(path), 0777, &err) || !file_write(w->a, path, text, 0666, &err))
        die("%.*s", STR_ARG(err.msg));
    return path;
}

Str world_text(World *w, const char *rel) {
    Str out = S("");
    Err err = {};
    return file_read(w->a, world_path(w, rel), SIZE_MAX, &out, &err) ? out : S("");
}

World world_new_cli(Arena *a) {
    World w = {.a = a, .port = free_port()};
    w.tmp = path_real(a, temp_dir(a, "physical-cli"));
    const Str recorded = path_join(a, S(PHYSICAL_ROOT), S("tests/golden/server/stubs"));
    static const char *const dirs[] = {"home", "xdg", "data", "project", "bin", "tmp"};
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(dirs); i++)
        if (!make_dirs(a, world_path(&w, dirs[i]), 0777, &err)) die("%.*s", STR_ARG(err.msg));
    static const char *const stubs[] = {"notify-send", "systemctl", "tailscale"};
    for (size_t i = 0; i < COUNT_OF(stubs); i++)
        stand_in_python(a, world_path(&w, str_c(a, str_fmt(a, "bin/%s", stubs[i]))),
                        path_join(a, recorded, str_from(stubs[i])));
    StrList python = {};
    list_push(a, &python, find_program(a, S("python3"), env_get("PATH")));
    stand_in(a, world_path(&w, "bin/python3"), python);
    w.orca = path_join(a, recorded, S("orca")), w.cad = path_join(a, recorded, S("cad.py"));
#ifdef _WIN32 // where a script is no program
    w.orca = stand_in_python(a, world_path(&w, "stubs/orca"), w.orca);
    w.cad = stand_in_python(a, world_path(&w, "stubs/cad.py"), w.cad);
#endif
    strmap_set(a, &w.env, S("HOME"), world_path(&w, "home"));
#ifdef _WIN32
    strmap_set(a, &w.env, S(HOME_VAR), world_path(&w, "home"));
    strmap_set(a, &w.env, S("TEMP"), world_path(&w, "tmp"));
    strmap_set(a, &w.env, S("SystemRoot"), env_get("SystemRoot")); // Windows's own libraries need it
#endif
    strmap_set(a, &w.env, S("XDG_CONFIG_HOME"), world_path(&w, "xdg"));
    strmap_set(a, &w.env, S("PATH"), world_path(&w, "bin"));
    strmap_set(a, &w.env, S("TMPDIR"), world_path(&w, "tmp"));
    strmap_set(a, &w.env, S("TZ"), S("UTC"));
    strmap_set(a, &w.env, S("LANG"), S("C.UTF-8"));
    strmap_set(a, &w.env, S("RUST_LOG"), S("error"));
    strmap_set(a, &w.env, S("PYTHONDONTWRITEBYTECODE"), S("1"));
    strmap_set(a, &w.env, S("PHYSICAL_TEST_AS_SERVER"), S("1"));
    strmap_set(a, &w.env, S("ASAN_OPTIONS"), S("detect_leaks=0:detect_stack_use_after_return=1"));
    strmap_set(a, &w.env, S("UBSAN_OPTIONS"), S("print_stacktrace=1"));
    return w;
}

void world_end(World *w) {
    Err err = {};
    remove_tree(w->a, w->tmp, &err);
}

Run world_run_argv(World *w, const StrList *argv) {
    ProcSpec spec = {.cwd = str_is_some(w->cwd) ? w->cwd : w->tmp,
                     .env = &w->env,
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .die_with_parent = true};
    list_push(w->a, &spec.argv, self_exe(w->a));
    for (size_t i = 0; i < argv->len; i++) {
        Str word = argv->items[i];
        if (word.len && word.ptr[0] == '@') word = path_join(w->a, w->tmp, str_from_pos(word, 1));
        list_push(w->a, &spec.argv, word);
    }
    ProcResult r;
    Err err = {};
    if (!proc_run(w->a, spec, (ProcLimits){.timeout_ms = 60000}, &r, &err)) die("%.*s", STR_ARG(err.msg));
    if (r.timed_out) die("the program did not end");
    return (Run){r.signal ? 128 + r.signal : r.exit_code, r.out, r.err};
}

Run world_run(World *w, const char *args) {
    StrList argv = {};
    Str rest = str_from(args), part;
    while (args[0] && str_next_split(&rest, '\n', &part)) list_push(w->a, &argv, part);
    return world_run_argv(w, &argv);
}

// Replaces "<digits>.<digit> GiB" by "<N> GiB".
static Str scrub_free_space(Arena *a, Str text) {
    Buf b = {};
    size_t done = 0;
    ptrdiff_t at;
    while ((at = str_find(str_from_pos(text, done), S(" GiB"))) >= 0) {
        size_t end = done + (size_t)at, start = end;
        while (start > done && (isdigit((unsigned char)text.ptr[start - 1]) || text.ptr[start - 1] == '.')) start--;
        buf_str(&b, str_sub(text, done, start));
        buf_str(&b, start < end ? S("<N> GiB") : S(" GiB"));
        done = end + 4;
    }
    buf_str(&b, str_from_pos(text, done));
    return buf_take(&b, a);
}

// "/  up 1h 02m" at the end of a line to "/  up <UPTIME>".
static Str scrub_uptime(Arena *a, Str text) {
    ptrdiff_t at = str_find(text, S("  /  up "));
    if (at < 0) return text;
    size_t start = (size_t)at + 8, end = start;
    while (end < text.len && text.ptr[end] != '\n') end++;
    return str_fmt(a, "%.*s<UPTIME>%.*s", STR_ARG(str_sub(text, 0, start)), STR_ARG(str_from_pos(text, end)));
}

// The harness records a float as the string "f:<as written>".
static void tag_floats(Arena *a, Json *v) {
    if (v->type == J_FLOAT) *v = json_from_str(str_fmt(a, "f:%.*s", STR_ARG(json_text(a, v))));
    for (size_t i = 0; v->type == J_ARR && i < v->arr.len; i++) tag_floats(a, &v->arr.items[i]);
    for (size_t i = 0; v->type == J_OBJ && i < v->obj.len; i++) tag_floats(a, &v->obj.fields[i].value);
}

Str world_scrub(World *w, Str text) {
    Arena *a = w->a;
    Str golden_dir = path_join(a, S(PHYSICAL_ROOT), S("tests/golden/server"));
    text = str_replace(a, text, golden_dir, S("<GOLDEN>"));
    text = str_replace(a, text, w->tmp, S("<TMP>"));
#ifndef __linux__ // what the person is told to type there
    text = str_replace(a, text, S(RESTART_HINT), S("systemctl --user restart physical-server"));
    text = str_replace(a, text, S(LOG_HINT), S("journalctl --user -u physical-server | grep photo"));
    text =
        str_replace(a, text, S(ORCA_INSTALL_HINT),
                    S("install OrcaSlicer 2.5.2 or later: put its AppImage in ~/Applications, or set the path to the "
                      "binary in the server config (`slicer.orca_path`), or put `orca-slicer` on PATH"));
    text = str_replace(a, text, S("<TMP>/bin/tailscale.exe"), S("<TMP>/bin/tailscale"));
    text = str_replace(a, text, S("<TMP>/stubs/orca.exe"), S("<GOLDEN>/stubs/orca"));
    text = str_replace(a, text, S("<TMP>/stubs/cad.py.exe"), S("<GOLDEN>/stubs/cad.py"));
#endif
    text = str_replace(a, text, str_fmt(a, "127.0.0.1:%u", w->port), S("127.0.0.1:<PORT>"));
    text = str_replace(a, text, S("v" PHYSICAL_VERSION "  /  "), S("v<VERSION>  /  "));
    text = str_replace(a, text, S("physical-server " PHYSICAL_VERSION "\n"), S("physical-server <VERSION>\n"));
    return scrub_uptime(a, scrub_free_space(a, text));
}

Str world_config(World *w, const char *mode, const char *extra, const char *top, const char *sections) {
    Arena *a = w->a;
    Str data = world_path(w, "data"), project = world_path(w, "project");
    Str text = str_fmt(a,
                       "listen = \"127.0.0.1:%u\"\ndata_dir = \"%.*s\"\nroots = [\"%.*s\"]\n%s\n[permissions]\n"
                       "mode = \"%s\"\nextra = [%s]\n[slicer]\norca_path = \"%.*s\"\n[cad]\nprogram = "
                       "\"%.*s\"\n%s\n[[plugins]]\nid = \"mock\"\ncommand = [\"" NO_PROGRAM "\"]\n"
                       "[[devices]]\nid = \"dev_mock\"\nname = \"Mock\"\ndriver = \"mock\"\n[devices.config]\n",
                       w->port, STR_ARG(data), STR_ARG(project), top, mode, extra, STR_ARG(w->orca), STR_ARG(w->cad),
                       sections);
    return world_write(w, "server.toml", text);
}

const Json *transcript_step(Arena *a, const char *name, const char *step) {
    Str path = str_fmt(a, "server/transcripts/%s.json", name);
    Str text = golden_read(a, str_c(a, path));
    Json *doc = NEW(a, Json);
    Err err = {};
    if (!json_parse(a, text, doc, &err)) die("%s: %.*s", name, STR_ARG(err.msg));
    for (size_t i = 0; i < json_len(doc); i++) {
        const Json *entry = json_at(doc, i);
        if (str_eq(json_str(json_get(entry, "step")), str_from(step))) return entry;
    }
    die("%s has no step `%s`", name, step);
}

// The text of the `cad` check is our own, and only Linux needs python3.
static Str without_cad_detail(Arena *a, Str text) {
    Buf b = {};
    Str rest = text, line;
    while (str_next_split(&rest, '\n', &line)) {
        if (str_starts(line, S("  WARN  cad "))) line = S("  WARN  cad");
#ifndef __linux__
        if (str_starts(line, S("   OK   python3 "))) continue;
#endif
        if (b.len) buf_char(&b, '\n');
        buf_str(&b, line);
    }
    // str_next_split gives a last empty part for a final newline, so the newlines come out as they went in.
    return buf_take(&b, a);
}

void check_text_(Str got, Str want, const char *file, int line) {
    test_checks++;
    if (str_eq(got, want)) return;
    if (test_failures++ < 30)
        fprintf(stderr, "%s:%d: [%s]\n--- got\n%.*s\n--- want\n%.*s\n---\n", file, line, test_context, STR_ARG(got),
                STR_ARG(want));
}

void check_step_(World *w, const char *transcript, const char *step, Run got, const char *file, int line) {
    Arena *a = w->a;
    const Json *entry = transcript_step(a, transcript, step);
    test_context = step;
    int64_t code = -1;
    json_i64(json_get(entry, "exit"), &code);
    test_checks++;
    if (code != got.code && test_failures++ < 30)
        fprintf(stderr, "%s:%d: [%s] exit %d, want %lld\n%.*s%.*s\n", file, line, step, got.code, (long long)code,
                STR_ARG(got.out), STR_ARG(got.err));
    const Json *out = json_get(entry, "stdout");
    const Json *as_json = json_get(out, "$json");
    if (as_json) {
        Json printed = {};
        Err err = {};
        test_checks++;
        bool parsed = json_parse(a, str_trim(world_scrub(w, got.out)), &printed, &err);
        if (parsed) tag_floats(a, &printed);
        if ((!parsed || !json_eq(&printed, as_json)) && test_failures++ < 30)
            fprintf(stderr, "%s:%d: [%s] the JSON on stdout differs:\n%.*s\n", file, line, step,
                    (int)MIN(got.out.len, (size_t)2000), got.out.ptr);
    } else if (out && out->type == J_STR)
        check_text_(without_cad_detail(a, world_scrub(w, got.out)), without_cad_detail(a, out->s), file, line);
    check_text_(world_scrub(w, got.err), json_str(json_get(entry, "stderr")), file, line);
}

Run world_step(World *w, const char *transcript, const char *step) {
    Arena *a = w->a;
    const Json *entry = transcript_step(a, transcript, step);
    StrList argv = {};
    const Json *args = json_get(entry, "argv");
    for (size_t i = 0; i < json_len(args); i++)
        list_push(a, &argv, str_replace(a, json_str(json_at(args, i)), S("<TMP>"), w->tmp));
    const Json *env = json_get(entry, "env");
    StrMap saved = w->env;
    StrMap with = {};
    for (size_t i = 0; i < saved.len; i++) strmap_set(a, &with, saved.items[i].key, saved.items[i].value);
    for (size_t i = 0; i < json_len(env); i++)
        strmap_set(a, &with, env->obj.fields[i].key,
                   str_replace(a, json_str(&env->obj.fields[i].value), S("<TMP>"), w->tmp));
    w->env = with;
    Run got = world_run_argv(w, &argv);
    w->env = saved;
    return got;
}
