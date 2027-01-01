// `physical-server install`, `uninstall`, `start`, `stop`, `restart` and `status`, on macOS and Windows. How the system
// runs the server is in service_mac.c and service_win.c.
#ifndef __linux__
#include "server/install.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <unistd.h>

enum { STEPS = 6, HEALTH_TRIES = 40 };

static int failed(Arena *a, const Err *err) {
    fflush(stdout);
    fprintf(stderr, "physical-server: %.*s\n", STR_ARG(err->msg));
    arena_free(a);
    return 1;
}

static void step(int number, const char *title) { printf("\n[%d/%d]  %s\n", number, STEPS, title); }

static Setup places(Arena *a) { return setup_places(a, path_join(a, service_programs(a), S("physical-server" EXE))); }

// ---- install --------------------------------------------------------------------------------------------------------

static bool programs(const Setup *s, Err *err) {
    Arena *a = s->a;
    Str from = path_dir(self_exe(a)), to = service_programs(a);
    StrList names = {}, wanted = {};
    if (!list_dir(a, from, &names, err)) return false;
    bool cad = false;
    list_for(Str, name, &names) {
        if (!service_is_program(*name)) continue;
        cad = cad || str_eq(*name, S("physical-cad" EXE));
        list_push(a, &wanted, *name);
    }
    setup_say("from: %.*s", STR_ARG(from));
    setup_say("to:   %.*s", STR_ARG(to));
    Str real = path_real(a, to);
    if (str_is_some(real) && str_eq(real, path_real(a, from))) {
        setup_say("these are the installed programs: nothing to copy");
        return true;
    }
    // make leaves physical-cad out when it finds no OpenCASCADE.
    if (!cad)
        return fail(a, err, 0,
                    "there is no physical-cad" EXE " beside this program: install OpenCASCADE and build again. Nothing "
                    "was installed");
    if (!s->dry && !make_dirs(a, to, 0755, err)) return false;
    list_for(Str, name, &wanted) {
        if (s->dry) continue;
        if (!service_place(a, path_join(a, from, *name), path_join(a, to, *name), err)) return false;
    }
    setup_say("%s %zu files", s->dry ? "[dry-run] would copy" : "copied", wanted.len);
    return true;
}

static bool wait_until_healthy(Arena *a, const Setup *s) {
    LoadedConfig loaded;
    Err ignored = {};
    Str listen = config_load(a, s->config, &loaded, &ignored) ? loaded.config.listen : S("127.0.0.1:7878");
    Str url = str_fmt(a, "http://%.*s/health", STR_ARG(listen));
    // The server answers once the printer link is tried, which takes a second or two after a start.
    for (int i = 0; i < HEALTH_TRIES; i++) {
        HttpClient *client = http_client_new();
        HttpCall call = {.url = url, .timeout_ms = 2000};
        HttpReply reply = {};
        Err err = {};
        bool ok = http_call(a, client, &call, &reply, &err) && reply.status == 200;
        http_client_free(client);
        if (ok) return true;
        sleep_ms(500);
    }
    return false;
}

static bool healthy(const Setup *s, Err *err) {
    if (wait_until_healthy(s->a, s)) {
        setup_say("the server runs and answers");
        return true;
    }
    return fail(s->a, err, 0, "the server does not answer: its log is %.*s", STR_ARG(s->log));
}

static bool service(const Setup *s, bool enable, Err *err) {
    Arena *a = s->a;
    ServiceState state = service_state(a, s);
    if (!enable && state == STATE_NOT_ENABLED) {
        setup_say("not enabled or started (pass --enable to do that)");
        return true;
    }
    if (s->dry) {
        setup_say(enable ? "[dry-run] would start it now, and each time you log in"
                         : "[dry-run] would leave it as it is until you restart it");
        return true;
    }
    if (!enable) {
        if (!service_enable(a, s, err)) return false;
        setup_say(state == STATE_RUNNING ? "it runs the old program until you restart it: " RESTART_HINT
                                         : "it is enabled and does not run: physical-server start");
        return true;
    }
    if (state == STATE_RUNNING) setup_say("stopping the one that runs");
    if (!service_stop(a, s, err) || !service_enable(a, s, err) || !service_start(a, s, err)) return false;
    setup_say("started; it also starts each time you log in");
    return true;
}

static bool install(const Setup *s, bool enable, Err *err) {
    step(1, "Install the server and the CAD program");
    if (!programs(s, err)) return false;
    step(2, "Configure the server");
    if (!setup_config(s, err)) return false;
    step(3, "Store the printer access code privately");
    if (!setup_access_code(s, err)) return false;
    step(4, "Set up approval prompts in Claude Code");
    if (!setup_ask_hook(s, err)) return false;
    step(5, "Run it as a service");
    if (!service(s, enable, err)) return false;
    if (enable && !s->dry && !healthy(s, err)) return false;
    step(6, "Connect Claude Code and T3 Code");
    setup_say("Run this command yourself to register the server:");
    setup_say("claude mcp add --transport http --scope user physical http://127.0.0.1:7878/mcp");
    setup_say("T3 Code runs Claude Code, so the same registration serves it. Details: docs/install.md");
    setup_say("The program is %.*s", STR_ARG(s->server));
    return true;
}

int command_install(bool dry, bool enable) {
    Arena *a = arena_new();
    Err err = {};
    Setup s = places(a);
    s.dry = dry;
    puts("Physical tools / Installation");
    if (dry) puts("Dry run: nothing will be changed.");
    int guard = -1;
    if (!dry) {
        if (!make_dirs(a, s.data, 0777, &err)) return failed(a, &err);
        guard = open(str_c(a, path_join(a, s.data, S("update.lock"))), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (guard >= 0 && flock(guard, LOCK_EX | LOCK_NB) != 0) {
            close(guard);
            fail(a, &err, 0, "another install is running");
            return failed(a, &err);
        }
    }
    bool ok = install(&s, enable, &err);
    if (guard >= 0) close(guard);
    if (!ok) return failed(a, &err);
    puts(dry ? "\nDry run complete. No changes made." : "\nDone.");
    arena_free(a);
    return 0;
}

// ---- uninstall ------------------------------------------------------------------------------------------------------

int command_uninstall(void) {
    Arena *a = arena_new();
    Err err = {};
    Setup s = places(a);
    Str folder = service_programs(a);
    puts("Physical tools / Uninstall");
    if (!service_stop(a, &s, &err) || !service_disable(a, &s, &err)) return failed(a, &err);
    setup_say("stopped, and it no longer starts when you log in");
    if (!setup_remove_hook(&s, &err)) return failed(a, &err);
    StrList names = {};
    if (dir_exists(folder) && !list_dir(a, folder, &names, &err)) return failed(a, &err);
    size_t removed = 0;
    list_for(Str, name, &names) {
        if (!service_is_program(*name)) continue;
        if (!service_remove(a, path_join(a, folder, *name), &err)) return failed(a, &err);
        removed++;
    }
    setup_say("removed %zu files from %.*s", removed, STR_ARG(folder));
    puts("\nKept for later use:");
    setup_say("%.*s and the access code beside it", STR_ARG(s.config));
    setup_say("%.*s (events, files, slicer work)", STR_ARG(s.data));
    setup_say("the MCP registration: claude mcp remove --scope user physical");
    arena_free(a);
    return 0;
}

// ---- the running service --------------------------------------------------------------------------------------------

static bool enabled(const Setup *s, Err *err) {
    return service_state(s->a, s) != STATE_NOT_ENABLED ||
           fail(s->a, err, 0, "the service is not installed: physical-server install --enable");
}

static int change(bool stop, bool start) {
    Arena *a = arena_new();
    Err err = {};
    Setup s = places(a);
    bool ok = enabled(&s, &err) && (!stop || service_stop(a, &s, &err)) && (!start || service_start(a, &s, &err));
    if (ok && start) ok = healthy(&s, &err);
    if (!ok) return failed(a, &err);
    if (!start) setup_say("stopped; it starts again when you log in, or with: physical-server start");
    arena_free(a);
    return 0;
}

int command_start(void) { return change(false, true); }
int command_stop(void) { return change(true, false); }
int command_restart(void) { return change(true, true); }

int command_status(void) {
    Arena *a = arena_new();
    Setup s = places(a);
    ServiceState state = service_state(a, &s);
    puts(state == STATE_RUNNING   ? "running"
         : state == STATE_STOPPED ? "stopped: start it with `physical-server start`"
                                  : "not installed: physical-server install --enable");
    printf("log: %.*s\n", STR_ARG(s.log));
    arena_free(a);
    return state == STATE_RUNNING ? 0 : 1;
}

// ---- what only systemd's sandbox needs ------------------------------------------------------------------------------

// The service runs as the person, without a sandbox of the system's: every folder they can write to is open.
void closed_folders(Arena *a, const StrList *folders, StrList *out) { (void)a, (void)folders, (void)out; }

int command_allow_roots(Str config_path) {
    (void)config_path;
    puts("Nothing to do: only on Linux does the service need to be let into a folder.");
    return 0;
}
#endif
