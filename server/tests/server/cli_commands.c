// The command line against the recorded transcripts cli_*: help and argument errors, `health`, `doctor`, `print-log`,
// `print-schema`, `allow-roots` (with the stub systemctl only) and the ways `run` refuses to start.
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "server/_cli_run.h"
#include "server/server.h"

static bool is_file_step(World *w, const char *transcript, const char *step, const char *rel) {
    const Json *entry = transcript_step(w->a, transcript, step);
    CHECK_TEXT(world_scrub(w, world_text(w, rel)), json_str(json_get(entry, "text")));
    return true;
}

// ---- help and arguments ---------------------------------------------------------------------------------------------

// The commands that only the other systems have; on Linux systemctl and the scripts in deploy/ do that.
static Str without_install(Arena *a, Str text) {
#ifndef __linux__
    static const char *const names[] = {"install", "uninstall", "start",    "stop",
                                        "restart", "status",    "ask-hook", "keep-running"};
    if (!str_has(text, S("\n  allow-roots "))) return text;
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        ptrdiff_t at = str_find(text, str_fmt(a, "\n  %s ", names[i]));
        if (at < 0) continue;
        Str rest = str_from_pos(text, (size_t)at + 1);
        ptrdiff_t end = str_find_char(rest, '\n');
        text = str_fmt(a, "%.*s%.*s", STR_ARG(str_sub(text, 0, (size_t)at)),
                       STR_ARG(str_from_pos(rest, (size_t)MAX(end, 0))));
    }
#endif
    (void)a;
    return text;
}

TEST(help_and_arguments) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    static const char *const steps[] = {
        "version",
        "(no arguments)",
        "help",
        "--help",
        "-h",
        "run --help",
        "health --help",
        "doctor --help",
        "allow-roots --help",
        "print-schema --help",
        "print-log --help",
        "sim --help",
        "help run",
        "help nope",
        "nope",
        "--nope",
        "run --nope",
        "run --config",
        "run extra",
        "doctor --config",
        "print-log --json=1",
        "print-schema x",
        "health --url",
        "sim",
        "sim nope",
        "sim info",
        "sim install",
    };
    for (size_t i = 0; i < COUNT_OF(steps); i++) {
        Run got = world_step(&w, "cli_help_and_arguments", steps[i]);
        got.out = without_install(a, got.out);
        got.err = without_install(a, got.err);
        CHECK_STEP(&w, "cli_help_and_arguments", steps[i], got);
    }
    world_end(&w);
}

// What clap answered for these (run against the Rust binary in an empty environment).
TEST(odd_arguments) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    struct {
        const char *args;
        int code;
        const char *err_has;
    } cases[] = {
        {"run\n--config=", 2, "a value is required for '--config <CONFIG>'"},
        {"run\n--config\n--help", 2, "a value is required for '--config <CONFIG>'"},
        {"run\n--config\n-x", 2, "unexpected argument '-x'"},
        {"doctor\n--config\na\n--config\nb", 2, "cannot be used multiple times"},
        {"run\n--confg\nx", 2, "Usage: physical-server run --config <CONFIG>"},
        {"sim\nrun\na\nb\n--nope", 2, "<ARGS>..."},
        {"sim\nrun\n--nope\na\nb", 2, "unexpected argument '--nope'"},
        {"doctor\n--config", 2, "a value is required"},
        {"health\nextra", 2, "unexpected argument 'extra'"},
        {"print-log\n--json\n--json", 2, "cannot be used multiple times"},
        {"", 2, "Usage: physical-server <COMMAND>"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].args;
        Run got = world_run(&w, cases[i].args);
        CHECK_INT(got.code, cases[i].code);
        CHECK(str_find(got.err, str_from(cases[i].err_has)) >= 0);
    }
    // Any bytes as arguments end with an answer, never a crash. Nothing here can name `run`, so nothing serves.
    static const char *const words[] = {"-",        "--",    "---",        "--=",       "=",         "-h=1",
                                        "--help=",  "-V",    "--version",  "help",      "sim",       "doctor",
                                        "health",   "--url", "--config",   "--config=", "print-log", "--json",
#ifndef _WIN32 // where arguments are text
                                        "\xff\xfe", "-\xc3",
#endif
                                        "ü",        "a b",   "--\xc3\xa9", "info"};
    uint32_t seed = 7;
    for (int round = 0; round < 250; round++) {
        StrList argv = {};
        size_t n = 1 + (seed = seed * 1103515245 + 12345) % 4;
        for (size_t i = 0; i < n; i++) {
            seed = seed * 1103515245 + 12345;
            list_push(a, &argv, str_from(words[(seed >> 16) % COUNT_OF(words)]));
        }
        // `health` without a URL would ask the default address; give it a closed one.
        bool health = false;
        for (size_t i = 0; i < argv.len; i++) health |= str_eq(argv.items[i], S("health"));
        if (health) continue;
        Run got = world_run_argv(&w, &argv);
        CHECK(got.code == 0 || got.code == 1 || got.code == 2);
        CHECK(str_find(got.err, S("Sanitizer")) < 0);
        CHECK(str_find(got.err, S("runtime error")) < 0);
    }
    world_end(&w);
}

TEST(print_schema_command) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    CHECK_RECORDED(&w, "cli_print_schema", "print-schema");
    world_end(&w);
}

// ---- health ---------------------------------------------------------------------------------------------------------

typedef struct Fake {
    int fd;
    uint16_t port;
    const char *health; // the body of GET /health
    _Atomic bool stop;
    Thread *thread;
} Fake;

static void fake_server(void *arg) {
    Fake *f = arg;
    for (;;) {
        int c = accept(f->fd, nullptr, nullptr);
        if (c < 0) return;
        if (f->stop) {
            close(c);
            return;
        }
        struct timeval limit = {.tv_sec = 5};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        char request[4096] = {};
        size_t have = 0;
        while (have < sizeof request - 1 && !strstr(request, "\r\n\r\n")) {
            ssize_t n = recv(c, request + have, sizeof request - 1 - have, 0);
            if (n <= 0) break;
            have += (size_t)n;
        }
        const char *status = "200 OK", *body = f->health;
        if (strncmp(request, "GET /api/versions ", 18) == 0)
            body = "{\"api\":1}";
        else if (strncmp(request, "GET /health ", 12) != 0) {
            status = "404 Not Found";
            body = "not found";
        }
        char reply[4096];
        int len = snprintf(reply, sizeof reply, "HTTP/1.1 %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                           status, strlen(body), body);
        CHECK_INT(send(c, reply, (size_t)len, MSG_NOSIGNAL), len);
        close(c);
    }
}

static int listen_on(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), yes = 1;
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (fd < 0 || bind(fd, (struct sockaddr *)&at, sizeof at) || listen(fd, 8)) die("cannot listen on %u", port);
    return fd;
}

#define HEALTH(seq, devices, warnings)                                                                                 \
    "{\"ok\":true,\"server_version\":\"" PHYSICAL_VERSION "\",\"uptime_s\":3,\"event_seq\":" seq                       \
    ",\"devices\":[" devices "],\"print_requests_waiting\":0,\"disk_free_bytes\":5000000000,\"warnings\":[" warnings   \
    "]}"
#define MOCK(reachable) "{\"device_id\":\"dev_mock\",\"name\":\"Mock\",\"reachable\":" reachable "}"

static void fake_start(Fake *f, World *w, const char *health) {
    *f = (Fake){.fd = listen_on(w->port), .port = w->port, .health = health};
    f->thread = thread_start("fake", fake_server, f);
}

static void fake_stop(Fake *f) {
    f->stop = true;
    // Closing or shutting down the listener wakes the other thread on Linux only; a connection does everywhere.
    struct sockaddr_in at = {
        .sin_family = AF_INET, .sin_port = htons(f->port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK_INT(connect(fd, (struct sockaddr *)&at, sizeof at), 0);
    thread_join(f->thread);
    close(fd);
    close(f->fd);
}

static Run health_against(World *w, const char *body, const char *transcript_name, const char *step) {
    Fake fake;
    fake_start(&fake, w, body);
    Run got = world_step(w, transcript_name, step);
    fake_stop(&fake);
    return got;
}

// The recorded argv holds <PORT>, which world_step must fill in.
static void check_health(World *w, const char *body, const char *step) {
    Fake fake;
    fake_start(&fake, w, body);
    const Json *entry = transcript_step(w->a, "cli_health", step);
    StrList argv = {};
    const Json *args = json_get(entry, "argv");
    for (size_t i = 0; i < json_len(args); i++)
        list_push(w->a, &argv,
                  str_replace(w->a, json_str(json_at(args, i)), S("<PORT>"), str_fmt(w->a, "%u", w->port)));
    CHECK_STEP(w, "cli_health", step, world_run_argv(w, &argv));
    fake_stop(&fake);
}

TEST(health) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_config(&w, "plan", "", "", "");
    check_health(&w, HEALTH("2", MOCK("true"), ""), "from the config");
    check_health(&w, HEALTH("2", MOCK("true"), ""), "with a url");
    check_health(&w, HEALTH("2", MOCK("true"), ""), "not a health report");
    check_health(&w, HEALTH("2", MOCK("true"), ""), "a 404");
    check_health(&w, HEALTH("3", MOCK("false"), "\"device Mock is unreachable\""), "unreachable printer");
    check_health(&w, HEALTH("4", "", ""), "no printers");
    CHECK_RECORDED(&w, "cli_health", "not a url");
    // Nothing listens on the world's port now.
    Run got = world_run(&w, "health\n--config\n@server.toml");
    CHECK_INT(got.code, 1);
    CHECK(str_find(got.out, S("Connection refused. Check: " STATUS_HINT)) >= 0);
    // A health report with a failing status is printed, and fails.
    got = health_against(&w, "{\"ok\":false}", "cli_health", "not a url");
    CHECK_INT(got.code, 1);
    world_end(&w);
}

// ---- doctor ---------------------------------------------------------------------------------------------------------

static void replace_in_config(World *w, const char *from, const char *to) {
    Str text = world_text(w, "server.toml");
    world_write(w, "server.toml", str_replace(w->a, text, str_from(from), str_from(to)));
}

TEST(doctor) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_config(&w, "plan", "", "", "");
    CHECK_RECORDED(&w, "cli_doctor", "all good");
    CHECK_RECORDED(&w, "cli_doctor", "by environment");
    CHECK_RECORDED(&w, "cli_doctor", "no config file: defaults");
    CHECK_RECORDED(&w, "cli_doctor", "explicit file missing");
    CHECK_RECORDED(&w, "cli_doctor", "environment file missing");
    world_write(&w, "server.toml", S("nonsense"));
    CHECK_RECORDED(&w, "cli_doctor", "broken file");
    world_config(&w, "ask", "\"camera\", \"start_print\"", "tailscale = true",
                 "[print_log]\nenabled = true\nphotos = true\nshow_photos_to_agent = true\nagent_summary = true");
    CHECK_RECORDED(&w, "cli_doctor", "tailscale, print log, extras");
    world_write(&w, "tailscale.out", S("nonsense\n"));
    CHECK_RECORDED(&w, "cli_doctor", "tailscale prints nonsense");
    world_write(&w, "tailscale.out", S("0.0.0.0\n"));
    CHECK_RECORDED(&w, "cli_doctor", "tailscale prints every address");
    world_write(&w, "tailscale.fail", S(""));
    CHECK_RECORDED(&w, "cli_doctor", "tailscale fails");
    unlink(str_c(a, world_path(&w, "bin/tailscale" EXE)));
    CHECK_RECORDED(&w, "cli_doctor", "tailscale missing");

    world_config(&w, "plan", "", "", "[print_log]\nenabled = true\nphotos = true\nphoto_every_s = 0");
    CHECK_RECORDED(&w, "cli_doctor", "print log photos=true every=0");
    world_config(&w, "plan", "", "", "[print_log]\nenabled = true\nphotos = false\nphoto_every_s = 10");
    CHECK_RECORDED(&w, "cli_doctor", "print log photos=false every=10");
    Err err = {};
    Str photos = world_path(&w, "data/print-log/2026-01-01_x/photos");
    CHECK(make_dirs(a, photos, 0777, &err));
    struct timespec old[2] = {{.tv_sec = 1}, {.tv_sec = 1}};
    CHECK_INT(utimensat(AT_FDCWD, str_c(a, photos), old, 0), 0);
    world_config(&w, "plan", "", "", "[print_log]\nenabled = true\nphotos = true");
    CHECK_RECORDED(&w, "cli_doctor", "last print has no photos");

    world_config(&w, "plan", "", "", "");
    replace_in_config(&w, str_c(a, w.orca), "/nope/orca");
    replace_in_config(&w, str_c(a, w.cad), "/nope/cad");
    Str roots = str_fmt(a, "roots = [\"%.*s\"]", STR_ARG(world_path(&w, "project")));
    replace_in_config(&w, str_c(a, roots), "roots = [\"/nope/root\"]");
    CHECK_RECORDED(&w, "cli_doctor", "missing tools and roots");
    replace_in_config(&w, "roots = [\"/nope/root\"]", "roots = []");
#ifdef __linux__ // /proc, and a service that may write only where it is allowed to
    replace_in_config(&w, str_c(a, world_path(&w, "data")), "/proc/nope");
    CHECK_RECORDED(&w, "cli_doctor", "no roots, data not writable");

    world_config(&w, "plan", "", "", "");
    world_write(&w, "systemctl.out",
                S("LoadState=loaded\nProtectHome=read-only\nProtectSystem=strict\nReadWritePaths=-/somewhere\n"));
    CHECK_RECORDED(&w, "cli_doctor", "the service may not write the roots");
    world_config(&w, "plan", "", "", "[print_log]\nenabled = true");
    CHECK_RECORDED(&w, "cli_doctor", "the service may not write the print log");
    world_write(&w, "systemctl.out",
                str_fmt(a, "LoadState=loaded\nProtectHome=read-only\nProtectSystem=strict\nReadWritePaths=-%.*s\n",
                        STR_ARG(w.tmp)));
    CHECK_RECORDED(&w, "cli_doctor", "the service may write");
#endif
    world_end(&w);
}

TEST(doctor_with_simulators) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_config(&w, "plan", "", "", "");
    Str ccx = world_write(&w, "data/sims/envs/calculix/bin/ccx", S("#!/bin/sh\necho 'Version 2.24'\n"));
    CHECK_INT(chmod(str_c(a, ccx), 0755), 0);
    Str receipt = S("{\"id\": \"calculix\", \"catalog_version\": \"2.24\", \"specs\": [\"calculix ==2.24\"], "
                    "\"packages\": [], \"installed_at\": \"2026-12-01T10:00:00+00:00\", \"check_output\": "
                    "\"Version 2.24\", \"size_bytes\": 1234, \"exclusive_bytes\": 1234}");
    world_write(&w, "data/sims/envs/calculix/.physical-sim.json", receipt);
    Err err = {};
    CHECK(make_dirs(a, world_path(&w, "data/sims/envs/gmsh"), 0777, &err));
    CHECK_RECORDED(&w, "cli_doctor_sims", "one installed, one broken");
    world_write(&w, "data/sims/envs/calculix/.physical-sim.json",
                str_replace(a, receipt, S("\"catalog_version\": \"2.24\""), S("\"catalog_version\": \"2.0\"")));
    CHECK_RECORDED(&w, "cli_doctor_sims", "outdated");
    world_end(&w);
}

// ---- allow-roots ----------------------------------------------------------------------------------------------------

#ifdef __linux__
#define DROP_IN "xdg/systemd/user/physical-server.service.d/roots.conf"

TEST(allow_roots) {
    Arena *a = arena_new();
    World w = world_new_cli(a); // PATH holds only the stubs: the real systemctl cannot be reached
    world_config(&w, "plan", "", "", "");
    CHECK_RECORDED(&w, "cli_allow_roots", "allow-roots");
    is_file_step(&w, "cli_allow_roots", "drop-in", DROP_IN);
    CHECK_TEXT(world_text(&w, "systemctl.log"), S("[\"--user\", \"daemon-reload\"]\n"));

    world_config(&w, "plan", "", "", "[print_log]\nenabled = true\nfolder = \"~/my prints\"");
    Str roots = str_fmt(a, "roots = [\"%.*s\"]", STR_ARG(world_path(&w, "project")));
    replace_in_config(&w, str_c(a, roots), "roots = [\"/a b\", '/q\"uote', '/back\\slash', \"/per%cent\", \"~/x\"]");
    CHECK_RECORDED(&w, "cli_allow_roots", "odd names and the print log folder");
    // The second "drop-in" step of the transcript.
    Str want = golden_read(a, "server/transcripts/cli_allow_roots.json");
    Json doc = {};
    Err err = {};
    CHECK(json_parse(a, want, &doc, &err));
    CHECK_TEXT(world_scrub(&w, world_text(&w, DROP_IN)), json_str(json_get(json_at(&doc, 4), "text")));
    struct stat st = {};
    CHECK_INT(stat(str_c(a, world_path(&w, "home/my prints")), &st), 0);
    CHECK_INT(st.st_mode & 0777, 0700);

    world_write(&w, "systemctl.fail", S(""));
    CHECK_RECORDED(&w, "cli_allow_roots", "daemon-reload fails");
    world_write(&w, "server.toml", S("roots = [\"relative\"]\n"));
    CHECK_RECORDED(&w, "cli_allow_roots", "relative root");
    world_write(&w, "server.toml", S("nonsense"));
    CHECK_RECORDED(&w, "cli_allow_roots", "broken config");
    CHECK_RECORDED(&w, "cli_allow_roots", "missing config");
    world_end(&w);
}

#else
TEST(allow_roots_is_for_systemd) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_config(&w, "plan", "", "", "");
    Run got = world_run(&w, "allow-roots\n--config\n@server.toml");
    CHECK_INT(got.code, 0);
    CHECK(str_starts(got.out, S("Nothing to do")));
    CHECK_TEXT(world_text(&w, "systemctl.log"), S(""));
    world_end(&w);
}
#endif

// ---- print-log ------------------------------------------------------------------------------------------------------

TEST(print_log_command) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    Str data = world_path(&w, "data");
    world_write(&w, "server.toml", str_fmt(a, "data_dir = \"%.*s\"\n", STR_ARG(data)));
    CHECK_RECORDED(&w, "cli_print_log", "off");
    CHECK_RECORDED(&w, "cli_print_log", "off, json");
    CHECK_RECORDED(&w, "cli_print_log", "no config file");
    CHECK_RECORDED(&w, "cli_print_log", "missing config");
    world_write(&w, "server.toml", str_fmt(a, "data_dir = \"%.*s\"\n[print_log]\nenabled = true\n", STR_ARG(data)));
    CHECK_RECORDED(&w, "cli_print_log", "on and empty");
    world_write(&w, "data/print-log.jsonl",
                S("junk\n{\"kind\": \"outcome\", \"request_id\": \"preq_gone\", \"text\": \"ok\", \"at\": "
                  "1767323045000}\n"));
    CHECK_RECORDED(&w, "cli_print_log", "junk lines");
    CHECK_RECORDED(&w, "cli_print_log", "junk lines, json");
    unlink(str_c(a, world_path(&w, "data/print-log.jsonl")));
    Err err = {};
    CHECK(make_dirs(a, world_path(&w, "data/print-log.jsonl"), 0777, &err));
    CHECK_RECORDED(&w, "cli_print_log", "unreadable");
    world_end(&w);
}

// ---- run that does not start ----------------------------------------------------------------------------------------

// Never without a configuration naming the world's port: the default is 7878, where the live server listens.
TEST(run_failures) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_config(&w, "plan", "", "", "");
    int busy = listen_on(w.port);
    CHECK_RECORDED(&w, "cli_run_failures", "port in use");
    // The listener stays: should a config below be wrongly accepted, `run` fails on the port instead of serving.
    world_config(&w, "plan", "", "tailscale = true", "");
    world_write(&w, "tailscale.out", S("nonsense\n"));
    CHECK_RECORDED(&w, "cli_run_failures", "tailscale nonsense");
    world_write(&w, "tailscale.fail", S(""));
    CHECK_RECORDED(&w, "cli_run_failures", "tailscale fails");
    unlink(str_c(a, world_path(&w, "bin/tailscale" EXE)));
    CHECK_RECORDED(&w, "cli_run_failures", "tailscale missing");
    CHECK_RECORDED(&w, "cli_run_failures", "missing config");
    CHECK_RECORDED(&w, "cli_run_failures", "missing config by environment");
    CHECK_RECORDED(&w, "cli_run_failures", "config is a folder");
#ifdef __linux__
    world_write(&w, "server.toml", str_fmt(a, "listen = \"127.0.0.1:%u\"\ndata_dir = \"/proc/nope\"\n", w.port));
    CHECK_RECORDED(&w, "cli_run_failures", "data folder not writable");
#endif
    close(busy);
    world_write(
        &w, "server.toml",
        str_fmt(a, "listen = \"127.0.0.1:%u\"\ndata_dir = \"%.*s\"\n", w.port, STR_ARG(world_path(&w, "data"))));
    world_write(&w, "data/events.sqlite",
                S("this is not a database, it only looks like one, over and over and over "
                  "and over and over and over and over and over and over and over again"));
    Str garbage = world_text(&w, "data/events.sqlite");
    for (int i = 0; i < 5; i++) garbage = str_fmt(a, "%.*s%.*s", STR_ARG(garbage), STR_ARG(garbage));
    world_write(&w, "data/events.sqlite", garbage);
    unlink(str_c(a, world_path(&w, "data/events.sqlite-wal")));
    CHECK_RECORDED(&w, "cli_run_failures", "event log is not a database");
    world_end(&w);
}

TEST_MAIN
