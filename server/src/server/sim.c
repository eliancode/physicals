// `physical-server sim`: the simulation manager from the command line. It calls the same functions as the MCP tools, so
// the CLI and the agents share one store. Errors print the manager's text, which says what to do next.
//
// Runs started here have no roots fence: the person runs the command, so the working folder is theirs to choose.
#include "server/args.h"
#include "server/server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#define MB (1024.0 * 1024.0)
#define GB (1024.0 * MB)
#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)

enum {
    FOLLOW_EVERY_MS = 200, // how often `sim run` looks at the run and copies new log lines to the terminal
    FILES_PRINTED = 20,
    STATUS_LINES = 10,
    RUNS_PRINTED = 20,
};

// ---- the command line -----------------------------------------------------------------------------------------------

#define CONFIG_OPTION                                                                                                  \
    {"config", "CONFIG", "Config file. Defaults to $PHYSICAL_CONFIG, then ~/.config/physical-tools/server.toml",       \
     ARG_PATH}

static const ArgSpec list_options[] = {
    CONFIG_OPTION,
    {"domain", "DOMAIN", "Only simulators whose domains include this one, for example `fea`"},
    {"installed", nullptr, "Only simulators with an environment on disk (installed, outdated or broken)"},
    {"json", nullptr, "Print JSON instead of the table"},
    {}};
static const ArgSpec info_options[] = {CONFIG_OPTION, {"json", nullptr, ""}, {}};
static const ArgSpec install_options[] = {{"force", nullptr, "Reinstall simulators that are already installed"},
                                          {"yes", nullptr, "Do not ask. Required when stdin is not a terminal"},
                                          CONFIG_OPTION,
                                          {}};
static const ArgSpec uninstall_options[] = {{"yes", nullptr, ""}, CONFIG_OPTION, {}};
static const ArgSpec config_options[] = {CONFIG_OPTION, {}};
static const ArgSpec run_options[] = {
    {"cwd", "CWD", "Working folder. Defaults to the current folder", ARG_PATH},
    {"timeout", "TIMEOUT", "Time limit in seconds (at most 86400). The run is stopped when it is reached", ARG_NUMBER,
     STRINGIFY(SIM_DEFAULT_TIMEOUT_S)},
    {"question", "QUESTION", "What the run should find out (at most 200 characters). Every run says why it exists",
     ARG_REQUIRED},
    {"decision", "DECISION", "What changes depending on the answer (at most 200 characters)", ARG_REQUIRED},
    {"assumptions", "ASSUMPTIONS", "Load, fixation and material values the model uses (at most 400 characters)",
     ARG_REQUIRED},
    {"detach", nullptr, "Start the run and return at once. `sim status <run_id>` shows its result later"},
    // Internal: the background process of a detached run. Not for people.
    {"supervise", nullptr, "", ARG_HIDDEN},
    CONFIG_OPTION,
    {}};
static const ArgSpec runs_options[] = {
    {"all", nullptr, "Every run, not just the most recent 20"}, {"json", nullptr, ""}, CONFIG_OPTION, {}};
static const ArgSpec status_options[] = {{"json", nullptr, ""}, CONFIG_OPTION, {}};
static const ArgSpec result_options[] = {
    {"field", "FIELD",
     "A field to read, as `array` or `array:component` (component: magnitude, von_mises, max_principal, min_principal "
     "or an index). Repeat for more. Omitted: chosen from the file",
     ARG_MANY},
    {"json", nullptr, ""},
    {}};

static const ArgSpec one_id[] = {{"ID", nullptr, "", ARG_REQUIRED}, {}};
static const ArgSpec many_ids[] = {{"IDS", nullptr, "", ARG_REQUIRED | ARG_MANY}, {}};
static const ArgSpec run_id[] = {{"RUN_ID", nullptr, "", ARG_REQUIRED}, {}};
static const ArgSpec path_argument[] = {{"PATH", nullptr, "", ARG_REQUIRED}, {}};
static const ArgSpec run_arguments[] = {
    {"ID", nullptr, "Simulator id, for example `calculix`", ARG_REQUIRED},
    {"PROGRAM", nullptr, "A program of the simulator, for example `ccx`", ARG_REQUIRED},
    {"ARGS", nullptr, "Arguments for the program", ARG_TRAILING},
    {}};

static const ArgCmd list_cmd = {"list", "List the simulators with their status. Installed ones show their size on disk",
                                list_options};
static const ArgCmd info_cmd = {"info",
                                "Show everything the catalog says about one simulator, with its status, receipt and "
                                "last install",
                                info_options, one_id};
static const ArgCmd install_cmd = {"install",
                                   "Install simulators from conda-forge. Asks before each one unless `--yes` is set",
                                   install_options, many_ids};
static const ArgCmd uninstall_cmd = {"uninstall", "Remove installed simulators. Asks unless `--yes` is set",
                                     uninstall_options, many_ids};
static const ArgCmd verify_cmd = {"verify", "Run the smoke check of an installed simulator again", config_options,
                                  one_id};
static const ArgCmd run_cmd = {"run",
                               "Run a program of an installed simulator in a folder and follow its output until it "
                               "ends. Ctrl-C cancels it. Options go before the program; everything after the program "
                               "is passed to it, so `-parallel` works",
                               run_options, run_arguments};
static const ArgCmd runs_cmd = {"runs", "List recent runs, newest first", runs_options};
static const ArgCmd status_cmd = {
    "status", "Show one run: its state, the files it changed, the last lines of its logs and where the logs are",
    status_options, run_id};
static const ArgCmd cancel_cmd = {"cancel", "Stop a running run. It gets SIGTERM, then SIGKILL after 10 s",
                                  config_options, run_id};
static const ArgCmd gc_cmd = {
    "gc", "Empty the package cache and the repodata cache. Installed simulators are not affected", config_options};
static const ArgCmd result_cmd = {
    "result",
    "Read a result file as the simulation card would and say what it holds: steps, fields with their ranges, the "
    "surfaces and lines, bodies, particles, plots. Reads .vtu .vtp .vtk .pvd .series .frd, the JSON result format and "
    ".csv",
    result_options, path_argument};

static const ArgCmd *const sim_commands[] = {&list_cmd,   &info_cmd, &install_cmd, &uninstall_cmd,
                                             &verify_cmd, &run_cmd,  &runs_cmd,    &status_cmd,
                                             &cancel_cmd, &gc_cmd,   &result_cmd,  nullptr};
const ArgCmd SIM_COMMAND = {"sim", "Simulation engines: list, install, uninstall, verify and clean the store", nullptr,
                            nullptr, sim_commands};

// ---- formats --------------------------------------------------------------------------------------------------------

static Str format_mb(Arena *a, uint64_t bytes) {
    double mb = (double)bytes / MB;
    return str_fmt(a, mb < 10.0 ? "%.1f MB" : "%.0f MB", mb);
}

// GB from one gigabyte up, else MB: the store footer and `gc`.
static Str format_size(Arena *a, uint64_t bytes) {
    double gb = (double)bytes / GB;
    return gb >= 1.0 ? str_fmt(a, "%.1f GB", gb) : format_mb(a, bytes);
}

// A file size: bytes, KB or MB.
static Str format_bytes(Arena *a, uint64_t bytes) {
    if (bytes < 1024) return str_fmt(a, "%llu B", (unsigned long long)bytes);
    if ((double)bytes < MB) return str_fmt(a, "%.1f KB", (double)bytes / 1024.0);
    return format_mb(a, bytes);
}

static Str format_duration(Arena *a, uint64_t secs) {
    if (secs >= 60)
        return str_fmt(a, "%llum %02llus", (unsigned long long)(secs / 60), (unsigned long long)(secs % 60));
    return str_fmt(a, "%llus", (unsigned long long)secs);
}

static Str format_secs(Arena *a, OptF64 secs) {
    if (!secs.has) return S("-");
    if (secs.v < 60.0) return str_fmt(a, "%.1f s", secs.v);
    return format_duration(a, secs.v < 1e18 ? (uint64_t)secs.v : 0);
}

// `text`, padded to `width` characters.
static void pad(Str text, size_t width) {
    fwrite(text.ptr, 1, text.len, stdout);
    for (size_t n = utf8_count(text); n < width; n++) putchar(' ');
}

// Rows under headers, each column as wide as its widest cell. `cells` holds the header row and then the others.
static void print_table(Arena *a, const StrList *cells, size_t columns) {
    size_t *widths = NEW_N(a, size_t, columns);
    for (size_t i = 0; i < cells->len; i++) widths[i % columns] = MAX(widths[i % columns], utf8_count(cells->items[i]));
    for (size_t row = 0; row < cells->len / columns; row++) {
        Buf b = {};
        for (size_t i = 0; i < columns; i++) {
            Str cell = cells->items[row * columns + i];
            if (i) buf_str(&b, S("  "));
            buf_str(&b, cell);
            for (size_t n = utf8_count(cell); i + 1 < columns && n < widths[i]; n++) buf_char(&b, ' ');
        }
        while (b.len && isspace((unsigned char)b.ptr[b.len - 1])) b.len--;
        fwrite(b.ptr, 1, b.len, stdout);
        putchar('\n');
        buf_free(&b);
    }
}

static void print_json(Arena *a, const Json *v) {
    Str text = json_text_pretty(a, v);
    fwrite(text.ptr, 1, text.len, stdout);
    putchar('\n');
}

static bool complain(const Err *err) {
    fflush(stdout);
    fwrite(err->msg.ptr, 1, err->msg.len, stderr);
    fputc('\n', stderr);
    return false;
}

// ---- the store ------------------------------------------------------------------------------------------------------

typedef struct Sims {
    Arena *a;
    Catalog catalog;
    SimStore store;
    size_t max_parallel;
    Str config_path; // passed on to a detached run's background process
} Sims;

// The catalog and the store of the config. The store's folder is not made here.
static bool open_sims(Sims *s, Str config_path, Err *err) {
    LoadedConfig loaded;
    if (!config_load(s->a, config_path, &loaded, err)) return false;
    if (!catalog_builtin(s->a, &s->catalog, err)) return false;
    s->store = (SimStore){config_sims_dir(s->a, &loaded.config)};
    s->max_parallel = loaded.config.max_parallel_runs;
    s->config_path = loaded.path;
    return true;
}

static Str status_cell(Arena *a, const SimStatus *s) {
    const char *label = sim_state_name(s->status);
    if (!str_is_some(s->system_copy)) return str_from(label);
    return str_fmt(a, "%s (system copy: %.*s)", label, STR_ARG(s->system_copy));
}

static const char *gpu_name(Gpu gpu) {
    return gpu == GPU_NONE ? "none" : gpu == GPU_OPTIONAL ? "optional" : "required";
}

// What the receipt of an installed simulator says it takes. False without a receipt.
static bool installed_size(Sims *s, Str id, uint64_t *bytes) {
    SimReceipt r;
    bool found = false;
    Err ignored = {};
    if (!sim_receipt_read(s->a, sim_receipt_path(s->a, &s->store, id), &found, &r, &ignored) || !found) return false;
    *bytes = r.size_bytes;
    return true;
}

static Str join(Arena *a, const StrList *l) { return str_join(a, l->items, l->len, S(", ")); }

// ---- list and info --------------------------------------------------------------------------------------------------

static bool list(Sims *s, const Args *args) {
    Arena *a = s->a;
    Str domain = args_option(args, "domain");
    bool installed_only = args_flag(args, "installed"), json = args_flag(args, "json");
    Json rows = json_arr();
    StrList cells = {};
    static const char *const headers[] = {"ID", "NAME", "VERSION", "DOMAINS", "STATUS", "SIZE", "GPU"};
    for (size_t i = 0; i < COUNT_OF(headers); i++) list_push(a, &cells, str_from(headers[i]));
    size_t shown = 0;
    list_for(Simulator, e, &s->catalog.entries) {
        if (!sim_available(e) || (str_is_some(domain) && !strlist_has(&e->domains, domain))) continue;
        SimStatus state = {};
        sim_status(a, &s->store, e, &state);
        if (installed_only && state.status == SIM_STATE_NOT_INSTALLED) continue;
        uint64_t size = 0;
        bool sized = installed_size(s, e->id, &size);
        shown++;
        if (json) {
            Json row = type_to_json(a, &T_SIMULATOR, e);
            json_set(a, &row, "size_bytes", sized ? json_from_u64(size) : json_null());
            json_set(a, &row, "state", type_to_json(a, &T_SIM_STATUS, &state));
            json_push(a, &rows, row);
            continue;
        }
        list_push(a, &cells, e->id);
        list_push(a, &cells, e->name);
        list_push(a, &cells, e->version);
        list_push(a, &cells, str_join(a, e->domains.items, e->domains.len, S(",")));
        list_push(a, &cells, status_cell(a, &state));
        list_push(a, &cells,
                  sized ? format_mb(a, size) : str_fmt(a, "~%llu MB", (unsigned long long)e->approx_size_mb));
        list_push(a, &cells, str_from(gpu_name(e->gpu)));
    }
    if (json) {
        print_json(a, &rows);
        return true;
    }
    if (shown)
        print_table(a, &cells, COUNT_OF(headers));
    else
        puts("No simulator matches. `physical-server sim list` shows all of them.");
    Str elsewhere = sims_elsewhere(a, &s->catalog);
    if (elsewhere.len) printf("%.*s\n", STR_ARG(elsewhere));
    SimDiskUsage usage = {};
    sim_disk_usage(a, &s->store, &usage);
    // What the whole store takes on disk, with shared files counted once.
    Str total = format_size(a, usage.total_unique_bytes);
    printf("store: %.*s on disk (envs + cache, shared files counted once)\n", STR_ARG(total));
    return true;
}

static void field(const char *key, size_t width, Str value) {
    printf("%-*s", (int)width, key);
    fwrite(value.ptr, 1, value.len, stdout);
    putchar('\n');
}

static void info_field(const char *key, Str value) { field(key, 13, value); }

// `failed 2026-12-08 10:02: <error>`, or `installed 2026-12-08 10:02`.
static Str last_install_line(Arena *a, const LastInstall *last) {
    Str when = last->ended_at;
    if (when.len >= 16 && utf8_floor(when, 16) == 16) when = str_sub(when, 0, 16);
    when = str_replace(a, when, S("T"), S(" "));
    if (last->outcome == INSTALL_INSTALLED) return str_fmt(a, "installed %.*s", STR_ARG(when));
    if (str_is_some(last->error)) return str_fmt(a, "failed %.*s: %.*s", STR_ARG(when), STR_ARG(last->error));
    return str_fmt(a, "failed %.*s", STR_ARG(when));
}

static void info_json(Sims *s, const Simulator *e, const SimStatus *state, const SimReceipt *r, const LastInstall *last,
                      Str env) {
    Arena *a = s->a;
    Json out = type_to_json(a, &T_SIMULATOR, e);
    json_set(a, &out, "state", type_to_json(a, &T_SIM_STATUS, state));
    Json receipt = json_null();
    if (r) {
        receipt = json_obj();
        json_set(a, &receipt, "installed_at", json_from_str(r->installed_at));
        json_set(a, &receipt, "size_bytes", json_from_u64(r->size_bytes));
        json_set(a, &receipt, "exclusive_bytes", json_from_u64(r->exclusive_bytes));
        json_set(a, &receipt, "packages", json_from_u64(r->packages.len));
        json_set(a, &receipt, "catalog_version", json_from_str(r->catalog_version));
    }
    json_set(a, &out, "receipt", receipt);
    json_set(a, &out, "last_install", last ? type_to_json(a, &T_LAST_INSTALL, last) : json_null());
    json_set(a, &out, "env_path", json_from_str(env));
    print_json(a, &out);
}

static bool info(Sims *s, const Args *args, Err *err) {
    Arena *a = s->a;
    Str id = args_argument(args, "ID");
    const Simulator *e = catalog_require(a, &s->catalog, id, err);
    if (!e) return complain(err);
    SimStatus state = {};
    sim_status(a, &s->store, e, &state);
    SimReceipt receipt;
    bool found = false;
    if (!sim_receipt_read(a, sim_receipt_path(a, &s->store, id), &found, &receipt, err)) return complain(err);
    LastInstall last;
    bool installed_before = sim_last_install(a, &s->store, id, &last);
    Str env = sim_env_dir(a, &s->store, id);
    if (args_flag(args, "json")) {
        info_json(s, e, &state, found ? &receipt : nullptr, installed_before ? &last : nullptr, env);
        return true;
    }
    info_field("id", e->id);
    info_field("name", e->name);
    info_field("version", e->version);
    info_field("summary", e->summary);
    info_field("domains", join(a, &e->domains));
    info_field("homepage", e->homepage);
    info_field("license", e->license);
    info_field("gpu", str_from(gpu_name(e->gpu)));
    info_field("approx size", str_fmt(a, "~%llu MB before install (download and new files, worst case)",
                                      (unsigned long long)e->approx_size_mb));
    info_field("platforms", join(a, &e->platforms));
    info_field("channels", join(a, &e->channels));
    info_field("specs", join(a, &e->specs));
    info_field("programs", join(a, &e->programs));
    info_field("system copy", str_is_some(state.system_copy) ? state.system_copy : S("none on PATH"));
    info_field("status", status_cell(a, &state));
    if (found) {
        info_field("installed", receipt.installed_at);
        // Measured now: the receipt's figure is from the install, and a `gc` since then changes it.
        Str size = format_bytes(a, receipt.size_bytes);
        Str own = format_bytes(a, sim_uninstall_frees(a, &s->store, id));
        info_field("size",
                   str_fmt(a, "%.*s on disk, of which %.*s is only in this simulator", STR_ARG(size), STR_ARG(own)));
        info_field("packages", str_fmt(a, "%zu", receipt.packages.len));
    } else {
        info_field("receipt", S("none"));
    }
    info_field("last install", installed_before ? last_install_line(a, &last) : S("none recorded"));
    info_field("env", env);
    Str check = str_join(a, e->check.args.items, e->check.args.len, S(" "));
    info_field("check", str_fmt(a, "%.*s %.*s (must print \"%.*s\")", STR_ARG(e->check.program), STR_ARG(check),
                                STR_ARG(e->check.expect)));
    puts("usage");
    Str rest = str_trim(e->usage.notes), line;
    while (str_next_line(&rest, &line)) printf("  %.*s\n", STR_ARG(line));
    return true;
}

// ---- install, uninstall, verify, gc ---------------------------------------------------------------------------------

// A non-interactive run must say so: asking would block or read nothing, so it refuses up front.
static bool require_terminal_or_yes(bool yes) {
    if (yes || isatty(STDIN_FILENO)) return true;
    fputs("stdin is not a terminal, so the question cannot be asked. Pass --yes to go ahead without asking.\n", stderr);
    return false;
}

// `question [y/N]` on stdin. Only `y` or `yes` confirm.
static bool confirm(Arena *a, Str question, bool yes) {
    if (yes) return true;
    printf("%.*s [y/N] ", STR_ARG(question));
    fflush(stdout);
    Buf b = {};
    for (int c; (c = getchar()) != EOF && c != '\n';) buf_char(&b, (char)c);
    Str answer = str_lower(a, str_trim(buf_view(&b)));
    bool ok = str_eq(answer, S("y")) || str_eq(answer, S("yes"));
    buf_free(&b);
    return ok;
}

static const char *phase_name(SimPhase phase) {
    static const char *const names[] = {
        "resolving", "downloading", "linking", "installing PyPI packages", "building from source", "checking"};
    return (size_t)phase < COUNT_OF(names) ? names[phase] : "?";
}

// One updating line: the phase, packages done of total, and megabytes done of total.
static void print_progress(void *ctx, const SimProgress *p) {
    Arena *a = arena_new();
    Str line = str_fmt(a, "  %-11s %llu/%llu packages  %.1f/%.1f MB", phase_name(p->phase),
                       (unsigned long long)p->packages_done, (unsigned long long)p->packages_total,
                       (double)p->bytes_done / MB, (double)p->bytes_total / MB);
    putchar('\r');
    pad(line, 79);
    fflush(stdout);
    arena_free(a);
}

// Free bytes where `path` is, or where its nearest existing parent is (the store may not exist yet).
static Str free_space(Arena *a, Str path) {
    while (str_is_some(path) && path.len && !file_exists(path) && !dir_exists(path)) path = path_dir(path);
    uint64_t bytes;
    if (!disk_free(str_is_some(path) && path.len ? path : S("/"), &bytes)) return S("unknown");
    return format_mb(a, bytes);
}

static bool install_one(Sims *s, Str id, bool force, bool yes) {
    Arena *a = s->a;
    Err err = {};
    const Simulator *e = catalog_require(a, &s->catalog, id, &err);
    if (!e) return complain(&err);
    SimStatus state = {};
    sim_status(a, &s->store, e, &state);
    if (state.status == SIM_STATE_INSTALLED && !force) {
        fflush(stdout);
        fprintf(stderr,
                "`%.*s` is already installed. Run it with `run_simulation`, or reinstall with `install_simulator` and "
                "`force` set to true.\n",
                STR_ARG(id));
        return false;
    }
    printf("%.*s %.*s (%.*s): about %llu MB to install\n", STR_ARG(e->name), STR_ARG(e->version), STR_ARG(e->id),
           (unsigned long long)e->approx_size_mb);
    Str room = free_space(a, s->store.root);
    printf("free disk space: %.*s on %.*s\n", STR_ARG(room), STR_ARG(s->store.root));
    if (!confirm(a, S("Install?"), yes)) {
        printf("skipped %.*s\n", STR_ARG(id));
        return true;
    }
    int64_t started = mono_ms();
    SimReceipt receipt;
    bool ok = sim_install(a, &s->store, e, force, print_progress, nullptr, nullptr, &receipt, &err);
    putchar('\n');
    fflush(stdout);
    if (!ok) {
        fprintf(stderr, "%.*s\nThe outcome is kept: `physical-server sim info %.*s` shows the last install.\n",
                STR_ARG(err.msg), STR_ARG(id));
        return false;
    }
    Str took = format_duration(a, (uint64_t)(mono_ms() - started) / 1000);
    Str size = format_mb(a, receipt.size_bytes);
    printf("installed %.*s %.*s in %.*s: %.*s on disk, %zu packages\n", STR_ARG(id), STR_ARG(e->version), STR_ARG(took),
           STR_ARG(size), receipt.packages.len);
    return true;
}

static bool install(Sims *s, const Args *args) {
    bool yes = args_flag(args, "yes"), force = args_flag(args, "force");
    if (!require_terminal_or_yes(yes)) return false;
    bool all_ok = true;
    list_for(Str, id, args_arguments(args, "IDS")) all_ok = install_one(s, *id, force, yes) && all_ok;
    return all_ok;
}

static bool uninstall_one(Sims *s, Str id, bool yes) {
    Arena *a = s->a;
    Err err = {};
    const Simulator *e = catalog_require(a, &s->catalog, id, &err);
    if (!e) return complain(&err);
    Str would = format_bytes(a, sim_uninstall_frees(a, &s->store, id));
    Str question = str_fmt(a,
                           "Uninstall %.*s %.*s? It frees %.*s. Files it shares with the package cache stay until "
                           "`sim gc`.",
                           STR_ARG(e->name), STR_ARG(e->version), STR_ARG(would));
    if (!confirm(a, question, yes)) {
        printf("skipped %.*s\n", STR_ARG(id));
        return true;
    }
    uint64_t freed = 0;
    if (!sim_uninstall(a, &s->store, e, &freed, &err)) return complain(&err);
    Str size = format_bytes(a, freed);
    printf("uninstalled %.*s, freed %.*s\n", STR_ARG(id), STR_ARG(size));
    return true;
}

static bool uninstall(Sims *s, const Args *args) {
    bool yes = args_flag(args, "yes");
    if (!require_terminal_or_yes(yes)) return false;
    bool all_ok = true;
    list_for(Str, id, args_arguments(args, "IDS")) all_ok = uninstall_one(s, *id, yes) && all_ok;
    return all_ok;
}

static bool verify(Sims *s, const Args *args, Err *err) {
    Str id = args_argument(args, "ID");
    const Simulator *e = catalog_require(s->a, &s->catalog, id, err);
    Str output;
    if (!e || !sim_verify(s->a, &s->store, e, &output, err)) return complain(err);
    printf("%.*s: smoke check passed\n", STR_ARG(id));
    Str rest = str_trim(output), line;
    while (str_next_line(&rest, &line)) printf("  %.*s\n", STR_ARG(line));
    return true;
}

// Only what no installed simulator still uses counts as freed.
static bool gc(Sims *s, Err *err) {
    uint64_t freed = 0;
    if (!sim_gc(s->a, &s->store, &freed, err)) return complain(err);
    Str size = format_size(s->a, freed);
    printf("freed %.*s from the package cache (cache files an installed simulator still uses stay until it is "
           "uninstalled)\n",
           STR_ARG(size));
    return true;
}

// ---- runs -----------------------------------------------------------------------------------------------------------

// A run's state with what ended it: `succeeded (exit code 0)`, `failed (signal 9)`, `running`.
static Str state_text(Arena *a, const RunRecord *r) {
    const char *name = enum_name(&T_RUN_STATE, (int)r->state);
    if (r->state == RUN_SUCCEEDED || r->state == RUN_FAILED) {
        if (r->exit_code.has) return str_fmt(a, "%s (exit code %d)", name, r->exit_code.v);
        if (r->signal.has) return str_fmt(a, "%s (signal %d)", name, r->signal.v);
    }
    return str_from(name);
}

static void print_files(Arena *a, const FileChangeList *files, bool truncated) {
    if (!files->len) {
        puts("files changed  none");
        return;
    }
    printf("files changed  %zu%s\n", files->len, truncated ? " (the record keeps the first 200)" : "");
    for (size_t i = 0; i < files->len && i < FILES_PRINTED; i++) {
        const FileChange *f = &files->items[i];
        Str size = format_bytes(a, f->size_bytes);
        printf("  %-9s %.*s  (%.*s)\n", f->kind == FILE_CREATED ? "created" : "modified", STR_ARG(f->path),
               STR_ARG(size));
    }
    if (files->len > FILES_PRINTED) printf("  … and %zu more\n", files->len - FILES_PRINTED);
}

static bool runs(Sims *s, SimRuns *manager, const Args *args, Err *err) {
    Arena *a = s->a;
    RunRecordList records = {};
    if (!sim_run_list(manager, a, args_flag(args, "all") ? SIZE_MAX : RUNS_PRINTED, &records, err))
        return complain(err);
    if (args_flag(args, "json")) {
        Json out = json_arr();
        list_for(RunRecord, r, &records) json_push(a, &out, type_to_json(a, &T_RUN_RECORD, r));
        print_json(a, &out);
        return true;
    }
    if (!records.len) {
        puts("No run yet. Start one with `physical-server sim run <id> <program>`.");
        return true;
    }
    static const char *const headers[] = {"ID", "SIMULATOR", "PROGRAM", "STATE", "STARTED", "DURATION", "CWD"};
    StrList cells = {};
    for (size_t i = 0; i < COUNT_OF(headers); i++) list_push(a, &cells, str_from(headers[i]));
    list_for(RunRecord, r, &records) {
        Str started = r->started_at;
        if (started.len >= 19 && utf8_floor(started, 19) == 19) started = str_sub(started, 0, 19);
        list_push(a, &cells, r->id);
        list_push(a, &cells, r->simulator);
        list_push(a, &cells, r->program);
        list_push(a, &cells, str_from(enum_name(&T_RUN_STATE, (int)r->state)));
        list_push(a, &cells, str_replace(a, started, S("T"), S(" ")));
        list_push(a, &cells, r->duration_s.has ? format_secs(a, r->duration_s) : S("running"));
        list_push(a, &cells, r->cwd);
    }
    print_table(a, &cells, COUNT_OF(headers));
    return true;
}

static void print_tail(const char *title, const StrList *lines) {
    if (!lines->len) {
        printf("%s: nothing\n", title);
        return;
    }
    size_t shown = MIN(lines->len, (size_t)STATUS_LINES);
    printf("%s (%zu lines):\n", title, shown);
    for (size_t i = lines->len - shown; i < lines->len; i++) {
        fputs("  ", stdout);
        fwrite(lines->items[i].ptr, 1, lines->items[i].len, stdout);
        putchar('\n');
    }
}

static void run_field(const char *key, Str value) { field(key, 11, value); }

static bool run_status(Sims *s, SimRuns *manager, const Args *args, Err *err) {
    Arena *a = s->a;
    RunView view;
    if (!sim_run_get(manager, a, args_argument(args, "RUN_ID"), &view, err)) return complain(err);
    if (args_flag(args, "json")) {
        Json out = type_to_json(a, &T_RUN_VIEW, &view);
        print_json(a, &out);
        return true;
    }
    const RunRecord *r = &view.record;
    run_field("run", r->id);
    Str joined = str_join(a, r->args.items, r->args.len, S(" "));
    run_field("simulator", str_fmt(a, "%.*s %.*s %.*s%s%.*s", STR_ARG(r->simulator), STR_ARG(r->simulator_version),
                                   STR_ARG(r->program), r->args.len ? " " : "", STR_ARG(joined)));
    run_field("state", state_text(a, r));
    run_field("started", r->started_at);
    run_field("ended", str_is_some(r->ended_at) ? r->ended_at : S("still running"));
    run_field("duration", format_secs(a, r->duration_s));
    run_field("cwd", r->cwd);
    if (r->purpose) {
        run_field("question", r->purpose->question);
        run_field("decision", r->purpose->decision);
        run_field("assumes", r->purpose->assumptions);
    }
    if (str_is_some(r->warning)) run_field("warning", r->warning);
    run_field("stdout log", view.log_paths.stdout_path);
    run_field("stderr log", view.log_paths.stderr_path);
    print_files(a, &r->files_changed, r->files_changed_truncated);
    print_tail("last stdout", &view.stdout_tail);
    print_tail("last stderr", &view.stderr_tail);
    return true;
}

static bool cancel_run(Sims *s, SimRuns *manager, const Args *args, Err *err) {
    RunView view;
    if (!sim_run_cancel(manager, s->a, args_argument(args, "RUN_ID"), &view, err)) return complain(err);
    Str state = state_text(s->a, &view.record);
    printf("run %.*s %.*s\n", STR_ARG(view.record.id), STR_ARG(state));
    return view.record.state == RUN_CANCELLED;
}

// ---- run ------------------------------------------------------------------------------------------------------------

// `dir` as an absolute path without `.` components, as Rust's std::path::absolute gives it.
static bool absolute(Arena *a, Str dir, Str *out) {
    char here[4096];
    if (!getcwd(here, sizeof here)) {
        Str why = os_error(a, errno);
        fwrite(why.ptr, 1, why.len, stderr);
        fputc('\n', stderr);
        return false;
    }
    if (!str_is_some(dir)) {
        *out = str_dup(a, str_from(here));
        return true;
    }
    Str full = path_join(a, str_from(here), path_from_outside(a, dir)), part;
    Buf b = {};
    Str rest = full;
#ifdef _WIN32
    if (str_starts(full, S("//"))) buf_char(&b, '/'); // \\server\share
#endif
    while (str_next_split(&rest, '/', &part)) {
        if (!part.len || str_eq(part, S("."))) continue;
        if (b.len || str_starts(full, S("/"))) buf_char(&b, '/'); // Windows: C:/x
        buf_str(&b, part);
    }
    if (!b.len || str_ends(full, S("/"))) buf_char(&b, '/');
    *out = buf_take(&b, a);
    return true;
}

// Starts the run in a background process of its own, which supervises it until it ends and writes its result. This
// process returns once the background one has started the run and printed its id.
static bool detach(Sims *s, const Args *args, Str cwd) {
    Arena *a = s->a;
    Str timeout = args_option(args, "timeout");
    ProcSpec spec = {.in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     // Its own process group: a Ctrl-C in this terminal does not reach the run.
                     .own_group = true,
                     .outlives = true};
    // Values may start with a hyphen, so options are passed as `--x=v` and the rest comes after `--`.
    const Str start[] = {self_exe(a), S("sim"), S("run"), S("--supervise")};
    for (size_t i = 0; i < COUNT_OF(start); i++) list_push(a, &spec.argv, start[i]);
    const StrPair options[] = {{S("cwd"), cwd},
                               {S("timeout"), str_is_some(timeout) ? timeout : S(STRINGIFY(SIM_DEFAULT_TIMEOUT_S))},
                               {S("question"), args_option(args, "question")},
                               {S("decision"), args_option(args, "decision")},
                               {S("assumptions"), args_option(args, "assumptions")},
                               {S("config"), s->config_path}};
    for (size_t i = 0; i < COUNT_OF(options); i++)
        list_push(a, &spec.argv, str_fmt(a, "--%.*s=%.*s", STR_ARG(options[i].key), STR_ARG(options[i].value)));
    list_push(a, &spec.argv, S("--"));
    list_push(a, &spec.argv, args_argument(args, "ID"));
    list_push(a, &spec.argv, args_argument(args, "PROGRAM"));
    list_for(Str, arg, args_arguments(args, "ARGS")) list_push(a, &spec.argv, *arg);
    Proc p;
    Err err = {};
    if (!proc_start(a, &spec, &p, &err)) return complain(&err);
    Buf line = {};
    char c;
    ssize_t n;
    while ((n = read(p.out, &c, 1)) == 1 || (n < 0 && errno == EINTR)) {
        if (n < 0) continue;
        buf_char(&line, c);
        if (c == '\n') break;
    }
    if (str_starts(buf_view(&line), S("run "))) {
        fwrite(line.ptr, 1, line.len, stdout);
        fflush(stdout);
        buf_free(&line);
        close(p.out); // not proc_close: the run goes on
        close(p.err);
        return true;
    }
    buf_free(&line);
    Buf error = {};
    char chunk[4096];
    while ((n = read(p.err, chunk, sizeof chunk)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0 && error.len < (1U << 20)) buf_add(&error, chunk, (size_t)n);
    proc_wait(&p, -1, nullptr);
    proc_close(&p);
    if (error.len)
        fwrite(error.ptr, 1, error.len, stderr);
    else
        fputs("the run did not start", stderr);
    buf_free(&error);
    return false;
}

// Points stdout and stderr at /dev/null, so a detached run keeps no pipe to the command that started it.
static void silence_stdio(void) {
    int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null < 0) return;
    dup2(null, STDOUT_FILENO);
    dup2(null, STDERR_FILENO);
    close(null);
}

// What was written to a log since the last look goes to `out`.
static void copy_new(Str path, off_t *offset, int out) {
    Arena *a = arena_new();
    int fd = open(str_c(a, path), O_RDONLY | O_CLOEXEC);
    arena_free(a);
    if (fd < 0) return;
    char chunk[16384];
    ssize_t n;
    while ((n = pread(fd, chunk, sizeof chunk, *offset)) > 0) {
        *offset += n;
        for (ssize_t done = 0, w; done < n; done += w) {
            w = write(out, chunk + done, (size_t)(n - done));
            if (w < 0 && errno == EINTR) w = 0;
            if (w < 0) break;
        }
    }
    close(fd);
}

static volatile sig_atomic_t interrupted;
static void on_interrupt(int sig) { interrupted = 1; }

// Copies new log lines to the terminal until the run ends. Ctrl-C cancels the run instead, and the result is the
// cancelled run.
static bool follow(Arena *a, SimRuns *manager, Str id, Str dir, RunView *view, Err *err) {
    Str out_path = path_join(a, dir, S("stdout.log")), err_path = path_join(a, dir, S("stderr.log"));
    off_t out_at = 0, err_at = 0;
    Arena *each = arena_new(); // one view per look, so a long run does not grow
    bool ok = true;
    for (;;) {
        arena_reset(each);
        RunView now;
        if (interrupted) {
            fprintf(stderr, "Ctrl-C: cancelling run %.*s\n", STR_ARG(id));
            ok = sim_run_cancel(manager, a, id, view, err);
            break;
        }
        ok = sim_run_wait(manager, each, id, FOLLOW_EVERY_MS, nullptr, &now, err);
        if (!ok) break;
        copy_new(out_path, &out_at, STDOUT_FILENO);
        copy_new(err_path, &err_at, STDERR_FILENO);
        if (now.record.state != RUN_RUNNING) {
            ok = sim_run_get(manager, a, id, view, err);
            break;
        }
    }
    arena_free(each);
    if (!ok) return false;
    copy_new(out_path, &out_at, STDOUT_FILENO);
    copy_new(err_path, &err_at, STDERR_FILENO);
    return true;
}

static bool run_program(Sims *s, SimRuns *manager, const Args *args, Err *err) {
    Arena *a = s->a;
    Str cwd;
    if (!absolute(a, args_option(args, "cwd"), &cwd)) return false;
    bool supervise = args_flag(args, "supervise");
    if (args_flag(args, "detach") && !supervise) return detach(s, args, cwd);
    uint64_t timeout = SIM_DEFAULT_TIMEOUT_S;
    Str given = args_option(args, "timeout");
    if (str_is_some(given)) str_to_u64(given, &timeout); // checked while parsing
    SimRunRequest request = {
        .simulator = args_argument(args, "ID"),
        .program = args_argument(args, "PROGRAM"),
        .args = *args_arguments(args, "ARGS"),
        .cwd = cwd,
        .timeout = (double)timeout,
        .purpose = {args_option(args, "question"), args_option(args, "decision"), args_option(args, "assumptions")},
    };
    RunRecord record;
    if (!supervise) catch_signal(SIGINT, on_interrupt); // before the run exists, or Ctrl-C could leave it behind
    if (!sim_run_start(manager, a, &request, &record, err)) return complain(err);
    Str dir = path_join(a, sim_runs_dir(a, &s->store), record.id);
    printf("run %.*s started (logs: %.*s)\n", STR_ARG(record.id), STR_ARG(dir));
    fflush(stdout);

    RunView view;
    if (supervise) {
        // The detached run's supervisor: no output goes to the person any more, the record is the result.
        silence_stdio();
        do {
            if (!sim_run_wait(manager, a, record.id, 3600 * 1000, nullptr, &view, err)) return false;
        } while (view.record.state == RUN_RUNNING);
        return view.record.state == RUN_SUCCEEDED;
    }
    if (!follow(a, manager, record.id, dir, &view, err)) return complain(err);
    Str state = state_text(a, &view.record);
    Str took = format_secs(a, view.record.duration_s);
    printf("\nrun %.*s %.*s\nduration  %.*s\n", STR_ARG(view.record.id), STR_ARG(state), STR_ARG(took));
    print_files(a, &view.record.files_changed, view.record.files_changed_truncated);
    return view.record.state == RUN_SUCCEEDED;
}

// ---- result ---------------------------------------------------------------------------------------------------------

// Four significant digits, in scientific notation when very small or large.
static Str significant(Arena *a, double x) {
    if (x == 0.0 || !isfinite(x)) {
        Buf b = {};
        buf_f64(&b, x);
        return buf_take(&b, a);
    }
    int decimals = 3 - (int)floor(log10(fabs(x)));
    if (decimals >= 0 && decimals <= 8) return str_fmt(a, "%.*f", decimals, x);
    if (decimals < 0 && decimals > -6) return str_fmt(a, "%.0f", x);
    Str text = str_fmt(a, "%.3e", x), digits, power;
    str_cut(text, S("e"), &digits, &power);
    bool negative = power.len && power.ptr[0] == '-';
    power = str_from_pos(power, 1);
    while (power.len > 1 && power.ptr[0] == '0') power = str_from_pos(power, 1);
    return str_fmt(a, "%.*se%s%.*s", STR_ARG(digits), negative ? "-" : "", STR_ARG(power));
}

static bool field_request(Arena *a, Str text, FieldRequest *out, Err *err) {
    Str name, comp;
    if (!str_cut(text, S(":"), &name, &comp)) comp = S("auto");
    *out = (FieldRequest){.array = name, .label = STR_NONE, .unit = STR_NONE, .factor = 1.0};
    static const struct {
        const char *name;
        ComponentKind kind;
    } kinds[] = {{"auto", COMP_AUTO},
                 {"magnitude", COMP_MAGNITUDE},
                 {"von_mises", COMP_VON_MISES},
                 {"max_principal", COMP_MAX_PRINCIPAL},
                 {"min_principal", COMP_MIN_PRINCIPAL}};
    for (size_t i = 0; i < COUNT_OF(kinds); i++) {
        if (!str_eq(comp, str_from(kinds[i].name))) continue;
        out->component = (Component){.kind = kinds[i].kind};
        return true;
    }
    uint64_t index;
    if (!str_to_u64(comp, &index))
        return fail(a, err, 0,
                    "`%.*s` is not a component: use magnitude, von_mises, max_principal, min_principal or an index",
                    STR_ARG(comp));
    out->component = (Component){COMP_INDEX, (size_t)index};
    return true;
}

static Json names_of(Arena *a, const Str *names, size_t count) {
    Json out = json_arr();
    for (size_t i = 0; i < count; i++) json_push(a, &out, json_from_str(names[i]));
    return out;
}

static size_t strip_lines(const Object *o) { return o->strips.len ? o->strips.len - 1 : 0; }

static void result_json(Arena *a, const SimResult *r, const Json *written) {
    static const char *const kept[] = {"times", "time_unit", "bbox", "fields"};
    Json out = json_obj();
    for (size_t i = 0; i < COUNT_OF(kept); i++) {
        const Json *v = json_get(written, kept[i]);
        json_set(a, &out, kept[i], v ? *v : json_arr());
    }
    Json objects = json_arr();
    for (size_t i = 0; i < r->objects.len; i++) {
        const Object *o = &r->objects.items[i];
        Json item = json_obj();
        json_set(a, &item, "name", json_from_str(o->name));
        json_set(a, &item, "role", json_from_str(json_str(json_get(json_at(json_get(written, "objects"), i), "role"))));
        json_set(a, &item, "vertices", json_from_u64(o->positions.len / 3));
        json_set(a, &item, "triangles", json_from_u64(o->triangles.len / 3));
        json_set(a, &item, "lines", json_from_u64(strip_lines(o)));
        json_push(a, &objects, item);
    }
    json_set(a, &out, "objects", objects);
    StrList bodies = {}, particles = {}, series = {};
    list_for(Body, b, &r->bodies) list_push(a, &bodies, b->name);
    list_for(ParticleSet, p, &r->particles) list_push(a, &particles, p->name);
    list_for(Plot, p, &r->series) list_push(a, &series, p->name);
    json_set(a, &out, "bodies", names_of(a, bodies.items, bodies.len));
    json_set(a, &out, "particles", names_of(a, particles.items, particles.len));
    json_set(a, &out, "series", names_of(a, series.items, series.len));
    json_set(a, &out, "numbers", json_from_u64(simres_numbers(r)));
    json_set(a, &out, "notes", names_of(a, r->notes.items, r->notes.len));
    print_json(a, &out);
}

// Converts the file like `show_simulation` and prints a summary of what the card would draw.
static bool show_result(Arena *a, const Args *args, Err *err) {
    ConvertRequest req = convert_request(args_argument(args, "PATH"));
    list_for(Str, f, args_values(args, "field")) {
        FieldRequest request;
        if (!field_request(a, *f, &request, err)) return complain(err);
        list_push(a, &req.fields, request);
    }
    SimResult r;
    if (!simres_convert(a, &req, &r, err)) {
        // The Rust command printed the cause of an unreadable file a second time, as the error's source.
        ptrdiff_t cause = str_find(err->msg, S("`: "));
        if (err->kind == SIMRES_IO && str_starts(err->msg, S("cannot read `")) && cause >= 0)
            err->msg = str_fmt(a, "%.*s: %.*s", STR_ARG(err->msg), STR_ARG(str_from_pos(err->msg, (size_t)cause + 3)));
        return complain(err);
    }
    JsonWriter w = jw_tree(a);
    simres_write(&w, &r);
    if (args_flag(args, "json")) {
        result_json(a, &r, &w.root);
        return true;
    }
    Buf times = {};
    if (r.times.len) {
        buf_f64(&times, r.times.items[0]);
        buf_str(&times, S(" to "));
        buf_f64(&times, r.times.items[r.times.len - 1]);
    }
    Str range = buf_take(&times, a);
    printf("%zu step(s), t = %.*s %.*s\n", r.times.len, STR_ARG(range), STR_ARG(r.time_unit));
    const Box3 *box = &r.bbox;
    if (box->min.v[0] <= box->max.v[0] && box->min.v[1] <= box->max.v[1] && box->min.v[2] <= box->max.v[2]) {
        Str x = significant(a, box->max.v[0] - box->min.v[0]), y = significant(a, box->max.v[1] - box->min.v[1]),
            z = significant(a, box->max.v[2] - box->min.v[2]);
        printf("size %.*s x %.*s x %.*s\n", STR_ARG(x), STR_ARG(y), STR_ARG(z));
    }
    for (size_t i = 0; i < r.objects.len; i++) {
        const Object *o = &r.objects.items[i];
        pad(o->name, 12);
        putchar(' ');
        pad(json_str(json_get(json_at(json_get(&w.root, "objects"), i), "role")), 12);
        printf(" %zu vertices, %zu triangles, %zu lines\n", o->positions.len / 3, o->triangles.len / 3, strip_lines(o));
    }
    list_for(FieldInfo, f, &r.fields) {
        fputs("field  ", stdout);
        pad(f->label, 28);
        Str low = significant(a, f->range.v[0]), high = significant(a, f->range.v[1]);
        printf(" %.*s to %.*s %.*s\n", STR_ARG(low), STR_ARG(high), STR_ARG(f->unit));
    }
    list_for(Body, b, &r.bodies) printf("body   %.*s\n", STR_ARG(b->name));
    list_for(ParticleSet, p, &r.particles) {
        size_t n = p->positions.len ? p->positions.items[0].len / 3 : 0;
        printf("particles %.*s (%zu)\n", STR_ARG(p->name), n);
    }
    list_for(Plot, p, &r.series) printf("plot   %.*s (%zu points)\n", STR_ARG(p->name), p->x.len);
    list_for(Str, n, &r.notes) printf("note   %.*s\n", STR_ARG(*n));
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------

static bool dispatch(Arena *a, const Args *args) {
    Err err = {};
    if (args->cmd == &result_cmd) return show_result(a, args, &err);
    Sims s = {.a = a};
    if (!open_sims(&s, args_option(args, "config"), &err)) return complain(&err);
    if (args->cmd == &list_cmd) return list(&s, args);
    if (args->cmd == &info_cmd) return info(&s, args, &err);
    if (args->cmd == &install_cmd) return install(&s, args);
    if (args->cmd == &uninstall_cmd) return uninstall(&s, args);
    if (args->cmd == &verify_cmd) return verify(&s, args, &err);
    if (args->cmd == &gc_cmd) return gc(&s, &err);
    SimRuns *manager = sim_runs_new(&s.store, &s.catalog, s.max_parallel);
    bool ok;
    if (args->cmd == &run_cmd)
        ok = run_program(&s, manager, args, &err);
    else if (args->cmd == &runs_cmd)
        ok = runs(&s, manager, args, &err);
    else if (args->cmd == &status_cmd)
        ok = run_status(&s, manager, args, &err);
    else
        ok = cancel_run(&s, manager, args, &err);
    sim_runs_free(manager);
    return ok;
}

int command_sim(int argc, char **argv) {
    static const ArgCmd *const only[] = {&SIM_COMMAND, nullptr};
    static const ArgCmd root = {"physical-server", "The physical-tools server", nullptr, nullptr, only};
    Arena *a = arena_new();
    Args args;
    int code = args_parse(a, &root, argc, argv, &args);
    if (code < 0) {
        // A person who pipes into `head` closes the pipe early. That is a normal end: the process ends quietly.
        signal(SIGPIPE, SIG_DFL);
        code = dispatch(a, &args) ? 0 : 1;
    }
    arena_free(a);
    return code;
}
