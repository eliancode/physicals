// The short commands: `health`, `doctor`, `print-schema` and `print-log`. Each prints for a person.
#include "server/server.h"

#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#define DEFAULT_LISTEN "127.0.0.1:7878"
#define GIB (1024.0 * 1024.0 * 1024.0)

// Keep reports legible when redirected or read without colour.
static Str styled(Arena *a, const char *text, const char *style) {
    bool colour = isatty(STDOUT_FILENO) && !str_is_some(env_get("NO_COLOR")) && !str_eq(env_get("TERM"), S("dumb"));
    return colour ? str_fmt(a, "\x1b[%sm%s\x1b[0m", style, text) : str_from(text);
}

static void print_line(Arena *a, CheckLevel level, Str name, Str detail) {
    Str badge = level == CHECK_OK     ? styled(a, " OK ", "1;32")
                : level == CHECK_WARN ? styled(a, "WARN", "1;33")
                                      : styled(a, "FAIL", "1;31");
    int pad = name.len < 13 ? 13 - (int)name.len : 0; // every name is ASCII
    printf("  %.*s  %.*s%*s  ", STR_ARG(badge), STR_ARG(name), pad, "");
    fwrite(detail.ptr, 1, detail.len, stdout);
    putchar('\n');
}

static int failed(Arena *a, const Err *err) {
    fprintf(stderr, "physical-server: %.*s\n", STR_ARG(err->msg));
    arena_free(a);
    return 1;
}

// ---- health ---------------------------------------------------------------------------------------------------------

static const char *status_text(int status) {
    static const struct {
        int code;
        const char *text;
    } known[] = {
        {200, "200 OK"},
        {201, "201 Created"},
        {204, "204 No Content"},
        {301, "301 Moved Permanently"},
        {302, "302 Found"},
        {304, "304 Not Modified"},
        {400, "400 Bad Request"},
        {401, "401 Unauthorized"},
        {403, "403 Forbidden"},
        {404, "404 Not Found"},
        {405, "405 Method Not Allowed"},
        {426, "426 Upgrade Required"},
        {429, "429 Too Many Requests"},
        {500, "500 Internal Server Error"},
        {501, "501 Not Implemented"},
        {502, "502 Bad Gateway"},
        {503, "503 Service Unavailable"},
        {504, "504 Gateway Timeout"},
    };
    for (size_t i = 0; i < COUNT_OF(known); i++)
        if (known[i].code == status) return known[i].text;
    return nullptr;
}

static const char *short_reason(int kind) {
    switch ((NetErr)kind) {
    case NET_REFUSED:
    case NET_UNREACHABLE:
    case NET_NAME:
    case NET_TLS: return "Connection refused. Check: systemctl --user status physical-server";
    case NET_TIMEOUT: return "No response within 5 seconds.";
    default: return "Health request failed.";
    }
}

static Str uptime(Arena *a, uint64_t s) {
    unsigned long long d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60;
    if (d > 0) return str_fmt(a, "%llud %lluh", d, h);
    if (h > 0) return str_fmt(a, "%lluh %02llum", h, m);
    return str_fmt(a, "%llum %02llus", m, (unsigned long long)(s % 60));
}

static void print_health(Arena *a, bool ok, const Health *h) {
    Str up = uptime(a, h->uptime_s);
    print_line(a, ok ? CHECK_OK : CHECK_FAIL, S("Server"),
               str_fmt(a, "v%.*s  /  up %.*s", STR_ARG(h->server_version), STR_ARG(up)));
    printf("        Event log      sequence %lld\n", (long long)h->event_seq);
    if (h->disk_free_bytes.has)
        printf("        Disk free      %.1f GiB\n", (double)h->disk_free_bytes.v / GIB);
    else
        puts("        Disk free      unknown");
    printf("        Print queue    %u waiting\n", h->print_requests_waiting);
    if (h->devices.len == 0) puts("        Printers       None configured");
    list_for(DeviceHealth, d, &h->devices) {
        print_line(a, d->reachable ? CHECK_OK : CHECK_WARN, S("Printer"),
                   str_fmt(a, "%.*s  /  %s", STR_ARG(d->name), d->reachable ? "reachable" : "unreachable"));
    }
    list_for(Str, w, &h->warnings) print_line(a, CHECK_WARN, S("Setup"), *w);
}

int command_health(Str url, Str config_path) {
    Arena *a = arena_new();
    if (!str_is_some(url)) {
        // The listen address of the configured server, so `physical-server health` needs no arguments.
        LoadedConfig loaded;
        Err ignored = {};
        Str listen = config_load(a, config_path, &loaded, &ignored) ? loaded.config.listen : S(DEFAULT_LISTEN);
        url = str_fmt(a, "http://%.*s/health", STR_ARG(listen));
    }
    Str title = styled(a, "Physical tools / Health", "1");
    printf("%.*s  %.*s\n", STR_ARG(title), STR_ARG(url));
    HttpClient *client = http_client_new();
    HttpCall call = {.url = url, .timeout_ms = 5000, .max_redirects = 10};
    HttpReply reply = {};
    Err err = {};
    bool ok = false;
    if (!http_call(a, client, &call, &reply, &err)) {
        print_line(a, CHECK_FAIL, S("Server"), str_from(short_reason(err.kind)));
    } else {
        Health h = {};
        if (!type_parse(a, &T_HEALTH, reply.body, &h, &err)) {
            const char *known = status_text(reply.status);
            Str status = known ? str_from(known) : str_fmt(a, "%d <unknown status code>", reply.status);
            print_line(a, CHECK_FAIL, S("Server"),
                       str_fmt(a, "%.*s is not a health report. Check the endpoint.", STR_ARG(status)));
        } else {
            ok = h.ok && reply.status >= 200 && reply.status < 300;
            print_health(a, ok, &h);
        }
    }
    http_client_free(client);
    arena_free(a);
    return ok ? 0 : 1;
}

// ---- doctor ---------------------------------------------------------------------------------------------------------

static Str permission_text(Arena *a, Permissions p) {
    StrList extra = {};
    for (int c = 0; c < CAP_COUNT; c++)
        if (p.extra & (1U << c)) list_push(a, &extra, str_from(capability_name((Capability)c)));
    if (!extra.len) return str_fmt(a, "mode = %s", mode_name(p.mode));
    Str list = str_join(a, extra.items, extra.len, S(", "));
    return str_fmt(a, "mode = %s, extra = %.*s", mode_name(p.mode), STR_ARG(list));
}

static void print_checks(Arena *a, const CheckList *checks, size_t *failures, size_t *warnings) {
    list_for(Check, c, checks) {
        *failures += c->level == CHECK_FAIL;
        *warnings += c->level == CHECK_WARN;
        print_line(a, c->level, c->name, c->detail);
    }
}

static void heading(Arena *a, const char *text) {
    Str s = styled(a, text, "1");
    printf("\n%.*s\n", STR_ARG(s));
}

int command_doctor(Str config_path) {
    Arena *a = arena_new();
    Str title = styled(a, "Physical tools / Setup", "1");
    printf("%.*s\n", STR_ARG(title));
    LoadedConfig loaded;
    Err err = {};
    if (!config_load(a, config_path, &loaded, &err)) {
        print_line(a, CHECK_FAIL, S("Config"), err.msg);
        arena_free(a);
        return 1;
    }
    const Config *cfg = &loaded.config;
    size_t failures = 0, warnings = 0;
    print_line(a, CHECK_OK, S("Config"),
               loaded.from_file ? loaded.path : str_fmt(a, "Using defaults (no file at %.*s)", STR_ARG(loaded.path)));
    print_line(a, CHECK_OK, S("Listen"), str_fmt(a, "%.*s (loopback)", STR_ARG(cfg->listen)));
    Str problem;
    if (data_dir_writable(a, cfg->data_dir, &problem)) {
        print_line(a, CHECK_OK, S("Data"), str_fmt(a, "%.*s is writable", STR_ARG(cfg->data_dir)));
    } else {
        failures++;
        print_line(a, CHECK_FAIL, S("Data"), problem);
    }
    print_line(a, CHECK_OK, S("Devices"),
               str_fmt(a, "%zu configured, %zu plugin drivers", cfg->devices.len, cfg->plugins.len));
    print_line(a, CHECK_OK, S("Permissions"), permission_text(a, cfg->permissions));

    heading(a, "Tools and paths");
    CheckList tools = {}, sims = {};
    check_tools(a, cfg, &tools);
    print_checks(a, &tools, &failures, &warnings);
    heading(a, "Simulation");
    fflush(stdout); // the store can be large, and counting it takes a moment
    check_sims(a, cfg, &sims);
    print_checks(a, &sims, &failures, &warnings);

    Str summary = failures   ? styled(a, "Setup needs attention", "1;31")
                  : warnings ? styled(a, "Ready with warnings", "1;33")
                             : styled(a, "All checks passed", "1;32");
    printf("\n%.*s  /  %zu failed, %zu %s\n", STR_ARG(summary), failures, warnings,
           warnings == 1 ? "warning" : "warnings");
    arena_free(a);
    return failures ? 1 : 0;
}

// ---- print-schema ---------------------------------------------------------------------------------------------------

int command_print_schema(void) {
    Str text = print_schema();
    fwrite(text.ptr, 1, text.len, stdout);
    if (!str_ends(text, S("\n"))) putchar('\n');
    return fflush(stdout) == 0 ? 0 : 1;
}

// ---- print-log ------------------------------------------------------------------------------------------------------

// `text` in a column `width` characters wide: cut with an ellipsis, or padded.
static void column(Arena *a, Str text, size_t width, bool right, bool cut) {
    if (cut && utf8_count(text) > width) text = str_fmt(a, "%.*s…", STR_ARG(str_chars(text, 0, width - 1)));
    size_t used = utf8_count(text);
    int pad = used < width ? (int)(width - used) : 0;
    if (right) printf("%*s", pad, "");
    fwrite(text.ptr, 1, text.len, stdout);
    if (!right) printf("%*s", pad, "");
}

// `2026-12-15 10:04`, from an RFC 3339 time (the text as it is when it is none).
static Str short_time(Arena *a, Str at) {
    int64_t ms;
    if (!time_parse_rfc3339(at, &ms) || at.len < 16) return at;
    return str_fmt(a, "%.10s %.5s", at.ptr, at.ptr + 11);
}

static const char *outcome_label(PrintOutcome o) {
    return o == OUTCOME_DONE ? "done" : o == OUTCOME_FAILED ? "failed" : "cancelled";
}

static void print_row(Arena *a, const Str cells[7]) {
    static const size_t widths[7] = {16, 9, 28, 24, 8, 8, 8};
    for (size_t i = 0; i < 7; i++) {
        if (i) fputs("  ", stdout);
        column(a, cells[i], widths[i], i >= 5, i >= 2 && i <= 4); // only the title, printer and material are cut
    }
    putchar('\n');
}

static void print_table(Arena *a, const JoinedPrintList *prints) {
    print_row(a, (const Str[7]){S("When"), S("Outcome"), S("Title"), S("Printer"), S("Material"), S("Weight"),
                                S("Est. time")});
    list_for(JoinedPrint, j, prints) {
        const PrintRecord *p = j->print;
        if (p) {
            Str printer = str_is_some(p->printer.name) ? p->printer.name : p->printer.device_id;
            uint32_t minutes = p->print_time_s.estimated / 60 + (p->print_time_s.estimated % 60 != 0);
            print_row(a, (const Str[7]){short_time(a, p->at), str_from(outcome_label(p->outcome)), p->title, printer,
                                        p->filament.material, str_fmt(a, "%.1f g", (double)p->weight_g),
                                        str_fmt(a, "%u min", minutes)});
            if (str_is_some(p->reason)) printf("    why: %.*s\n", STR_ARG(p->reason));
        } else {
            printf("%-16s  %-9s  %.*s (the print ended before the log was on)\n", "-", "unknown",
                   STR_ARG(j->request_id));
        }
        list_for(OutcomeRecord, o, &j->outcomes) {
            Str at = short_time(a, o->at);
            printf("    outcome  %.*s  %.*s\n", STR_ARG(at), STR_ARG(o->text));
        }
        list_for(SummaryRecord, m, &j->summaries) {
            Str at = short_time(a, m->at);
            printf("    summary  %.*s  %s: %.*s\n", STR_ARG(at), came_out_label(m->came_out), STR_ARG(m->text));
            list_for(Measurement, x, &m->measurements) {
                if (x->designed_mm.has && x->difference_mm.has)
                    printf("             %.*s: designed %.2f mm, measured %.2f mm (%+.2f mm)\n", STR_ARG(x->what),
                           x->designed_mm.v, x->measured_mm, x->difference_mm.v);
                else
                    printf("             %.*s: measured %.2f mm\n", STR_ARG(x->what), x->measured_mm);
            }
        }
    }
}

static void print_json(const JoinedPrintList *prints) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    w.pretty = true;
    jw_arr(&w);
    list_for(JoinedPrint, j, prints) type_write(&w, &T_JOINED_PRINT, j);
    jw_arr_end(&w);
    fwrite(b.ptr, 1, b.len, stdout);
    putchar('\n');
    buf_free(&b);
}

int command_print_log(bool json, Str config_path) {
    Arena *a = arena_new();
    LoadedConfig loaded;
    Err err = {};
    if (!config_load(a, config_path, &loaded, &err)) return failed(a, &err);
    const Config *cfg = &loaded.config;
    Str file = config_print_log_file(a, cfg);
    PrintLog *log = print_log_new(file, STR_NONE);
    JoinedPrintList prints = {};
    bool read = print_log_joined(log, a, &prints, &err);
    print_log_free(log);
    if (!read) {
        Str why = err.kind > 0 ? os_error(a, err.kind) : err.msg;
        fail(a, &err, 0, "cannot read the print log %.*s: %.*s", STR_ARG(file), STR_ARG(why));
        return failed(a, &err);
    }
    if (json) {
        print_json(&prints);
    } else if (!prints.len) {
        if (cfg->print_log.enabled)
            puts("The print log is on, and no print has been recorded yet.");
        else
            printf("The print log is off, so prints are not recorded. To keep a record on this computer, and nowhere "
                   "else, add this to %.*s and restart the server:\n\n[print_log]\nenabled = true\n",
                   STR_ARG(loaded.path));
    } else {
        if (!cfg->print_log.enabled) puts("The print log is off: new prints are not recorded. What it kept earlier:\n");
        print_table(a, &prints);
        Str folder = config_print_log_folder(a, cfg);
        if (dir_exists(folder)) printf("\nA folder for each print: %.*s\n", STR_ARG(folder));
    }
    arena_free(a);
    return 0;
}
