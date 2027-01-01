// How macOS asks the person: an alert that stays until it is answered, shown by the system's `osascript`. A
// notification in the corner cannot carry a button for a program without an app bundle, so only plain messages use it.
//
// The texts come from agents. They are handed over as arguments of a fixed script, never as part of the script.
#include "server.h"

#define COMPONENT "server::desktop"

enum { MAX_SAID = 4096 };

// Return and Escape are both "Not now": nothing starts by a key pressed for another window.
static const char ALERT[] = "on run argv\n"
                            "  set answer to display alert (item 1 of argv) message (item 2 of argv) "
                            "buttons {\"Not now\", item 3 of argv} default button 1 cancel button 1\n"
                            "  return button returned of answer\n"
                            "end run";
static const char MESSAGE[] = "on run argv\n"
                              "  display notification (item 2 of argv) with title (item 1 of argv)\n"
                              "end run";

static Str mac_ask(void *ctx, Arena *a, Str title, Str body, const StrPair *actions, size_t count, Cancel *cancel) {
    (void)ctx;
    ProcSpec spec = {
        .cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true, .die_with_parent = true};
    list_push(a, &spec.argv, S("/usr/bin/osascript"));
    list_push(a, &spec.argv, S("-e"));
    list_push(a, &spec.argv, str_from(count ? ALERT : MESSAGE));
    list_push(a, &spec.argv, S("--")); // a title that starts with "-" is no option
    list_push(a, &spec.argv, title);
    list_push(a, &spec.argv, body);
    if (count) list_push(a, &spec.argv, actions[0].value);
    ProcLimits limits = {.max_out = MAX_SAID, .max_err = MAX_SAID, .cancel = cancel};
    ProcResult result = {};
    Err err = {};
    if (!proc_run(a, spec, limits, &result, &err)) {
        log_warn("desktop notification failed: could not run osascript: %.*s", STR_ARG(err.msg));
        return STR_NONE;
    }
    if (result.cancelled) return STR_NONE;
    if (result.exit_code != 0) {
        Str said = str_trim(utf8_lossy(a, result.err));
        // -128 is how a script says that the person pressed the cancel button.
        if (!count || !str_has(said, S("(-128)")))
            log_warn("desktop notification failed: osascript: %.*s", STR_ARG(said));
        return STR_NONE;
    }
    if (count && str_eq(str_trim(result.out), actions[0].value)) return str_dup(a, actions[0].key);
    return STR_NONE;
}

Desktop desktop_system(void) { return (Desktop){.ask = mac_ask}; }
