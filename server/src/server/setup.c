// The files around the installed programs: the config, the printer's access code, and the hook that makes Claude Code
// ask the person. `physical-server install` writes them; deploy/install.sh does the same on Linux.
#include "server/install.h"

#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define MATCHER "mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse)"

void setup_say(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fputs("    ", stdout);
    vprintf(fmt, args);
    putchar('\n');
    va_end(args);
}

Setup setup_places(Arena *a, Str server) {
    Str home = home_dir(a), folder = path_join(a, config_folder(a), S("physical-tools"));
    Str data = path_join(a, home, S(".local/share/physical-tools"));
    return (Setup){.a = a,
                   .home = home,
                   .config = path_join(a, folder, S("server.toml")),
                   .access_code = path_join(a, folder, S("cc2.access_code")),
                   .printer_env = path_join(a, folder, S("printer.env")),
                   .data = data,
                   .log = path_join(a, data, S("server.log")),
                   .settings = path_join(a, home, S(".claude/settings.json")),
                   .server = server};
}

// A new file beside the old one takes its place, so nobody ever reads half of it.
static bool write_new(Arena *a, Str path, Str text, mode_t mode, Err *err) {
    return make_dirs(a, path_dir(path), 0777, err) && file_write_atomic(a, path, text, mode, err);
}

// ---- printer.env ----------------------------------------------------------------------------------------------------

// The value of the last `KEY=` line, without its quotes. The file is read, not run. An empty value counts as absent.
static Str env_value(Str text, const char *key) {
    Str rest = text, line, found = STR_NONE;
    while (str_next_line(&rest, &line)) {
        Str name, value;
        if (str_cut(str_trim(line), S("="), &name, &value) && str_eq(name, str_from(key))) found = value;
    }
    if (found.len >= 2 && (found.ptr[0] == '"' || found.ptr[0] == '\'') && found.ptr[found.len - 1] == found.ptr[0])
        found = str_sub(found, 1, found.len - 1);
    return found.len ? found : STR_NONE;
}

static bool only(Str text, const char *allowed) {
    for (size_t i = 0; i < text.len; i++) {
        char c = text.ptr[i];
        bool plain = (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z');
        if (!plain && (!c || !strchr(allowed, c))) return false;
    }
    return text.len > 0;
}

typedef struct PrinterEnv {
    Str host, serial, code; // host: STR_NONE when the printer cannot be set up
} PrinterEnv;

static PrinterEnv read_printer(const Setup *s) {
    Str text = S("");
    if (!file_read(s->a, s->printer_env, 1 << 16, &text, nullptr)) return (PrinterEnv){};
    PrinterEnv p = {.host = env_value(text, "PHYSICAL_PRINTER_HOST"),
                    .serial = env_value(text, "PHYSICAL_PRINTER_SN"),
                    .code = env_value(text, "PHYSICAL_PRINTER_ACCESS_CODE")};
    if (!only(p.host, "._:-") || !str_is_some(p.code)) p.host = STR_NONE;
    if (!only(p.serial, "_-")) p.serial = STR_NONE;
    return p;
}

// ---- server.toml ----------------------------------------------------------------------------------------------------

static void toml_text(Buf *b, Str s) {
    buf_char(b, '"');
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == '"' || s.ptr[i] == '\\') buf_char(b, '\\');
        buf_char(b, s.ptr[i]);
    }
    buf_char(b, '"');
}

static Str config_text(const Setup *s, const PrinterEnv *printer) {
    Arena *a = s->a;
    Buf b = {};
    Str today = time_local(a, now_ms(), "%Y-%m-%d");
    buf_fmt(&b,
            "# Written by `physical-server install` on %.*s. It never overwrites this file: edit it by hand.\n"
            "# Every field is listed in src/server/server.h of the source (struct Config). Write paths with `/`, or in "
            "'single\n# quotes' when they have a `\\`.\n\nlisten = \"127.0.0.1:7878\"\ndata_dir = ",
            STR_ARG(today));
    toml_text(&b, s->data);
    buf_str(&b, S("\nroots = ["));
    toml_text(&b, path_join(a, s->home, S("Repos")));
    // T3 Code's threads without a project work there.
    Str scratch = path_join(a, s->home, S(".t3/scratch"));
    if (dir_exists(scratch)) {
        buf_str(&b, S(", "));
        toml_text(&b, scratch);
    }
    buf_str(&b, S("]\n\n[permissions]\nmode = \"plan\"\nextra = [\"start_print\", \"camera\"]\n"
                  "\n# A record of each print, with photos if you want them. Off by default, and only ever written to "
                  "this computer's disk:\n# nobody collects it. See docs/print-log.md.\n# [print_log]\n# enabled = "
                  "true\n# photos = true\n"));
    if (str_is_some(printer->host)) {
        buf_str(&b, S("\n[[devices]]\nid = \"cc2\"\nname = \"Centauri Carbon 2\"\ndriver = \"elegoo-cc2\"\n"
                      "\n[devices.config]\nhost = "));
        toml_text(&b, printer->host);
        if (str_is_some(printer->serial)) {
            buf_str(&b, S("\nserial = "));
            toml_text(&b, printer->serial);
        }
        buf_str(&b, S("\naccess_code_file = "));
        toml_text(&b, s->access_code);
        buf_char(&b, '\n');
    }
    return buf_take(&b, a);
}

bool setup_config(const Setup *s, Err *err) {
    PrinterEnv printer = read_printer(s);
    setup_say("%.*s", STR_ARG(s->config));
    if (file_exists(s->config)) {
        setup_say("exists: leaving it unchanged");
    } else if (s->dry) {
        setup_say("[dry-run] would create it with the content below (the access code is never in the config)");
        Str rest = config_text(s, &printer), line;
        while (str_next_line(&rest, &line)) printf("        | %.*s\n", STR_ARG(line));
    } else {
        if (!write_new(s->a, s->config, config_text(s, &printer), 0644, err)) return false;
        setup_say("wrote it");
    }
    if (!str_is_some(printer.host)) {
        setup_say("note: no usable printer settings in %.*s (it needs", STR_ARG(s->printer_env));
        setup_say("      PHYSICAL_PRINTER_HOST and PHYSICAL_PRINTER_ACCESS_CODE), so add your printer to the config by "
                  "hand");
    }
    return true;
}

bool setup_access_code(const Setup *s, Err *err) {
    PrinterEnv printer = read_printer(s);
    setup_say("%.*s", STR_ARG(s->access_code));
    if (!str_is_some(printer.code)) {
        setup_say("no PHYSICAL_PRINTER_ACCESS_CODE in %.*s: skipped", STR_ARG(s->printer_env));
        return true;
    }
    if (s->dry) {
        setup_say("[dry-run] would write the access code from printer.env there, for you alone (value not shown)");
        return true;
    }
    // On Windows a file in the person's own folder is theirs alone already.
    if (!write_new(s->a, s->access_code, str_fmt(s->a, "%.*s\n", STR_ARG(printer.code)), 0600, err)) return false;
    setup_say("wrote it, readable by you alone");
    return true;
}

// ---- the ask hook ---------------------------------------------------------------------------------------------------
// start_print, cancel_print and the two camera tools always ask the person, through a PreToolUse hook that answers
// "ask", also when Claude Code asks about nothing else. It is no `permissions.ask` rule because with any such rule for
// an `mcp__` tool T3 Code asks about every one of them, down to the layers of the viewer.

// The hook's line in settings.json: the program itself with an argument and no shell in between, so no shell can read
// the path in another way. If it cannot start or answer, the tool is not run (Claude Code 2.1.295 and newer).
static Json our_hook(Arena *a, Str server) {
    Json hook = json_obj(), args = json_arr(), hooks = json_arr(), group = json_obj();
    json_push(a, &args, json_lit("ask-hook"));
    json_set(a, &hook, "type", json_lit("command"));
    json_set(a, &hook, "command", json_from_str(server));
    json_set(a, &hook, "args", args);
    json_set(a, &hook, "timeout", json_from_i64(10));
    json_set(a, &hook, "onFailure", json_lit("block"));
    json_push(a, &hooks, hook);
    json_set(a, &group, "matcher", json_lit(MATCHER));
    json_set(a, &group, "hooks", hooks);
    return group;
}

static bool is_ours(const Json *hook) { return str_eq(json_str(json_at(json_get(hook, "args"), 0)), S("ask-hook")); }

static Json *member(Json *obj, const char *key) { return (Json *)json_get(obj, key); }

static void drop(Json *obj, const char *key) { // json_remove would move the last field into its place
    for (size_t i = 0; json_is(obj, J_OBJ) && i < obj->obj.len; i++)
        if (str_eq(obj->obj.fields[i].key, str_from(key))) {
            list_remove_(obj->obj.fields, &obj->obj.len, i, sizeof *obj->obj.fields);
            return;
        }
}

// Takes out what an earlier install put in: the hook, and the two rules that came before there was one.
static void take_out(Json *settings) {
    Json *permissions = member(settings, "permissions"), *ask = member(permissions, "ask");
    for (size_t i = json_is(ask, J_ARR) ? ask->arr.len : 0; i-- > 0;) {
        Str rule = json_str(&ask->arr.items[i]);
        if (str_eq(rule, S("mcp__physical__start_print")) || str_eq(rule, S("mcp__physical__cancel_print")))
            list_remove(&ask->arr, i);
    }
    if (json_is(ask, J_ARR) && !ask->arr.len) drop(permissions, "ask");
    if (json_is(permissions, J_OBJ) && !permissions->obj.len) drop(settings, "permissions");

    Json *hooks = member(settings, "hooks"), *before = member(hooks, "PreToolUse");
    for (size_t i = json_is(before, J_ARR) ? before->arr.len : 0; i-- > 0;) {
        Json *group = member(&before->arr.items[i], "hooks");
        bool had = false;
        for (size_t k = json_is(group, J_ARR) ? group->arr.len : 0; k-- > 0;)
            if (is_ours(&group->arr.items[k])) {
                list_remove(&group->arr, k);
                had = true;
            }
        if (had && !group->arr.len) list_remove(&before->arr, i);
    }
    if (json_is(before, J_ARR) && !before->arr.len) drop(hooks, "PreToolUse");
    if (json_is(hooks, J_OBJ) && !hooks->obj.len) drop(settings, "hooks");
}

static bool put_in(Arena *a, Json *settings, Str server) {
    if (!json_get(settings, "hooks")) json_set(a, settings, "hooks", json_obj());
    Json *hooks = member(settings, "hooks");
    if (!json_is(hooks, J_OBJ)) return false;
    if (!json_get(hooks, "PreToolUse")) json_set(a, hooks, "PreToolUse", json_arr());
    Json *before = member(hooks, "PreToolUse");
    if (!json_is(before, J_ARR)) return false;
    json_push(a, before, our_hook(a, server));
    return true;
}

static bool read_settings(const Setup *s, Str *path, bool *exists, Json *out, Err *err) {
    Str real = path_real(s->a, s->settings); // it may be a link into a folder of dotfiles, and stays one
    *path = str_is_some(real) ? real : s->settings;
    *exists = file_exists(*path);
    *out = json_obj();
    if (!*exists) return true;
    Str text;
    Err why = {};
    if (!file_read(s->a, *path, 16 << 20, &text, err)) return false;
    if (!str_trim(text).len) return true;
    if (!json_parse(s->a, text, out, &why) || out->type != J_OBJ)
        return fail(s->a, err, 0, "%.*s is not valid JSON; fix it by hand. It was not changed", STR_ARG(*path));
    return true;
}

static bool write_settings(const Setup *s, Str path, bool exists, const Json *settings, Err *err) {
    Arena *a = s->a;
    mode_t mode = 0644;
    if (exists) {
        Str today = time_local(a, now_ms(), "%Y-%m-%d"), old;
        Str backup = str_fmt(a, "%.*s.bak-%.*s", STR_ARG(path), STR_ARG(today));
        struct stat st;
        if (stat(str_c(a, path), &st) == 0) mode = st.st_mode & 0777U;
        if (file_exists(backup)) {
            setup_say("backup %.*s exists: keeping it", STR_ARG(backup));
        } else {
            if (!file_read(a, path, 16 << 20, &old, err) || !file_write(a, backup, old, mode, err)) return false;
            setup_say("backed up to %.*s", STR_ARG(backup));
        }
    }
    Str text = json_text_pretty(a, settings);
    if (!write_new(a, path, str_fmt(a, "%.*s\n", STR_ARG(text)), mode, err)) return false;
    setup_say("updated %.*s", STR_ARG(path));
    return true;
}

bool setup_ask_hook(const Setup *s, Err *err) {
    Str path;
    bool exists;
    Json settings;
    setup_say("%.*s", STR_ARG(s->settings));
    if (!read_settings(s, &path, &exists, &settings, err)) return false;
    take_out(&settings);
    if (!put_in(s->a, &settings, s->server))
        return fail(s->a, err, 0, "the `hooks` in %.*s are not as Claude Code writes them; fix them by hand",
                    STR_ARG(path));
    setup_say("a hook asks you before %s", MATCHER);
    setup_say("Claude Code has to be version 2.1.295 or newer");
    if (!s->dry) return write_settings(s, path, exists, &settings, err);
    setup_say("[dry-run] its hooks.PreToolUse would be:");
    Str text = json_text(s->a, json_path(&settings, "hooks.PreToolUse"));
    printf("        %.*s\n", STR_ARG(text));
    return true;
}

bool setup_remove_hook(const Setup *s, Err *err) {
    Str path;
    bool exists;
    Json settings;
    if (!read_settings(s, &path, &exists, &settings, err)) return false;
    Json before = json_copy(s->a, &settings);
    take_out(&settings);
    return !exists || json_eq(&before, &settings) || write_settings(s, path, exists, &settings, err);
}

// Claude Code gives the call on stdin and reads the answer. The hook is only set on the tools below, so whatever else
// arrives here is one of them in a form this does not know: that asks too.
int command_ask_hook(void) {
    Arena *a = arena_new();
    Buf in = {};
    char chunk[4096];
    for (size_t n; in.len < 64 << 20 && (n = fread(chunk, 1, sizeof chunk, stdin)) > 0;) buf_add(&in, chunk, n);
    Json call = json_null();
    Err err = {};
    if (!json_parse(a, buf_view(&in), &call, &err)) call = json_null();
    Str tool = json_str(json_get(&call, "tool_name")), later = json_str(json_path(&call, "tool_input.not_before"));
    Str reason = S("Allow this on the printer?");
    if (str_ends(tool, S("start_print")))
        reason = later.len
                     ? str_fmt(a,
                               "Schedule an automatic start for %.*s? Approve only if the correct filament is loaded "
                               "and the bed is clear and will stay clear until then.",
                               STR_ARG(later))
                     : S("Print now? Approve only if the bed is clear and the correct filament is loaded.");
    else if (str_ends(tool, S("cancel_print")))
        reason = S("Cancel this job? This stops a running print or removes a waiting job from the queue.");
    else if (str_ends(tool, S("printer_snapshot")))
        reason = S("Take a photo inside the printer? The camera image will be shared in this chat.");
    else if (str_ends(tool, S("export_time_lapse")))
        reason = S("Save this print's time-lapse video into the project? It shows the inside of the printer.");
    Json answer = json_obj(), out = json_obj();
    json_set(a, &answer, "hookEventName", json_lit("PreToolUse"));
    json_set(a, &answer, "permissionDecision", json_lit("ask"));
    json_set(a, &answer, "permissionDecisionReason", json_from_str(reason));
    json_set(a, &out, "hookSpecificOutput", answer);
    Str text = json_text(a, &out);
    printf("%.*s\n", STR_ARG(text));
    buf_free(&in);
    arena_free(a);
    // Exit code 2 tells Claude Code to refuse: an answer that did not get out must not count as a yes.
    return fflush(stdout) == 0 ? 0 : 2;
}
