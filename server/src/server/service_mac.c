// How macOS runs the server: a launch agent of the person's own, which launchd starts when they log in and starts again
// when it fails.
#include "server/install.h"

#include <sys/stat.h>
#include <unistd.h>

#define LABEL "physical-tools.server"

Str service_programs(Arena *a) { return path_join(a, home_dir(a), S(".local/bin")); }

bool service_is_program(Str name) { return str_eq(name, S("physical-server")) || str_eq(name, S("physical-cad")); }

bool service_place(Arena *a, Str from, Str to, Err *err) {
    Str data;
    // A new file takes the old one's place. Writing into the old one would end the program that runs from it: its
    // signature no longer fits.
    return file_read(a, from, 1U << 30U, &data, err) && file_write_atomic(a, to, data, 0755, err);
}

bool service_remove(Arena *a, Str path, Err *err) { return remove_tree(a, path, err); }

// ---- launchctl ------------------------------------------------------------------------------------------------------

static Str agent_file(Arena *a) { return path_join(a, home_dir(a), S("Library/LaunchAgents/" LABEL ".plist")); }
static Str domain(Arena *a) { return str_fmt(a, "gui/%u", (unsigned)getuid()); }

static bool launchctl(Arena *a, const char *what, Str first, Str second, ProcResult *r, Err *err) {
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .die_with_parent = true};
    list_push(a, &spec.argv, S("/bin/launchctl"));
    list_push(a, &spec.argv, str_from(what));
    list_push(a, &spec.argv, first);
    if (str_is_some(second)) list_push(a, &spec.argv, second);
    *r = (ProcResult){};
    if (!proc_run(a, spec, (ProcLimits){}, r, err)) return false;
    if (r->exit_code == 0) return true;
    Str said = str_trim(utf8_lossy(a, r->err));
    return fail(a, err, 0, "launchctl %s failed: %.*s", what, STR_ARG(said));
}

static bool loaded(Arena *a, bool *running) {
    ProcResult r;
    *running = false;
    if (!launchctl(a, "print", str_fmt(a, "%.*s/" LABEL, STR_ARG(domain(a))), STR_NONE, &r, nullptr)) return false;
    *running = str_has(r.out, S("\tstate = running"));
    return true;
}

ServiceState service_state(Arena *a, const Setup *s) {
    (void)s;
    bool running;
    if (loaded(a, &running) && running) return STATE_RUNNING;
    return file_exists(agent_file(a)) ? STATE_STOPPED : STATE_NOT_ENABLED;
}

static void entry(Arena *a, Buf *b, Str text) {
    text = str_replace(a, text, S("&"), S("&amp;"));
    text = str_replace(a, text, S("<"), S("&lt;"));
    buf_fmt(b, "<string>%.*s</string>", STR_ARG(text));
}

bool service_enable(Arena *a, const Setup *s, Err *err) {
    Buf b = {};
    buf_str(&b, S("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                  "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                  "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                  "<!-- Written by `physical-server install`. -->\n"
                  "<plist version=\"1.0\">\n<dict>\n"
                  "  <key>Label</key><string>" LABEL "</string>\n"
                  "  <key>ProgramArguments</key>\n  <array>"));
    entry(a, &b, s->server);
    buf_str(&b, S("<string>run</string><string>--log-file</string>"));
    entry(a, &b, s->log);
    buf_str(&b, S("</array>\n"
                  "  <key>RunAtLoad</key><true/>\n"
                  "  <key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n"
                  "  <key>ThrottleInterval</key><integer>5</integer>\n"
                  "  <!-- Stopping waits until a print start that is being sent has an answer from the printer. -->\n"
                  "  <key>ExitTimeOut</key><integer>330</integer>\n"
                  "  <key>ProcessType</key><string>Interactive</string>\n"
                  "  <!-- launchd gives a bare one. Homebrew's programs, tailscale and claude are here. -->\n"
                  "  <key>EnvironmentVariables</key>\n  <dict><key>PATH</key>"));
    entry(
        a, &b,
        str_fmt(a, "%.*s/.local/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", STR_ARG(s->home)));
    buf_str(&b, S("</dict>\n  <key>StandardErrorPath</key>"));
    entry(a, &b, s->log); // what it says before it opens the log itself
    buf_str(&b, S("\n</dict>\n</plist>\n"));
    Str file = agent_file(a), text = buf_take(&b, a);
    return make_dirs(a, path_dir(file), 0755, err) && file_write_atomic(a, file, text, 0644, err);
}

bool service_disable(Arena *a, const Setup *s, Err *err) {
    return service_stop(a, s, err) && remove_tree(a, agent_file(a), err);
}

bool service_start(Arena *a, const Setup *s, Err *err) {
    (void)s;
    ProcResult r;
    bool running;
    if (!loaded(a, &running)) return launchctl(a, "bootstrap", domain(a), agent_file(a), &r, err);
    return running || launchctl(a, "kickstart", str_fmt(a, "%.*s/" LABEL, STR_ARG(domain(a))), STR_NONE, &r, err);
}

bool service_stop(Arena *a, const Setup *s, Err *err) {
    (void)s;
    ProcResult r;
    bool running;
    if (!loaded(a, &running)) return true;
    // It answers before the server has ended when that takes long, also with an error. What counts is that it is gone.
    Err said = {};
    launchctl(a, "bootout", str_fmt(a, "%.*s/" LABEL, STR_ARG(domain(a))), STR_NONE, &r, &said);
    for (int64_t until = mono_ms() + SERVICE_STOP_MS; mono_ms() < until; sleep_ms(200)) {
        Arena *t = arena_new();
        bool gone = !loaded(t, &running);
        arena_free(t);
        if (gone) return true;
    }
    return fail(a, err, 0, "the server did not end: %.*s", STR_ARG(said.msg));
}
