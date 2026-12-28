// Environment checks shared by `physical-server doctor` and the warnings `GET /health` reports.
#include "server/server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#define GIB (1024.0 * 1024.0 * 1024.0)
enum { FIRST_PHOTO_GRACE_S = 120 }; // how long a print may go without its first photo before that counts as a failure

static void add(Arena *a, CheckList *out, CheckLevel level, const char *name, Str detail) {
    list_push(a, out, (Check){level, str_from(name), detail});
}

static bool is_executable(Arena *a, Str path) {
    struct stat st;
    return stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111U) != 0;
}

static Str find_on_path(Arena *a, const char *name) {
    Str path = env_get("PATH");
    return str_is_some(path) ? find_program(a, str_from(name), path) : STR_NONE;
}

bool data_dir_writable(Arena *a, Str dir, Str *problem) {
    Err err = {};
    if (!make_dirs(a, dir, 0777, &err)) {
        Str why = os_error(a, err.kind);
        *problem = str_fmt(a, "cannot create %.*s: %.*s", STR_ARG(dir), STR_ARG(why));
        return false;
    }
    Str probe = path_join(a, dir, str_fmt(a, ".physical-write-test-%ld", (long)getpid()));
    if (!file_write(a, probe, S("ok"), 0666, &err)) {
        Str why = os_error(a, err.kind);
        *problem = str_fmt(a, "cannot write in %.*s: %.*s", STR_ARG(dir), STR_ARG(why));
        return false;
    }
    unlink(str_c(a, probe));
    return true;
}

bool tailscale_ipv4(Arena *a, Str *ip, Str *problem) {
    ProcSpec spec = {.in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .die_with_parent = true};
    list_push(a, &spec.argv, S("tailscale"));
    list_push(a, &spec.argv, S("ip"));
    list_push(a, &spec.argv, S("-4"));
    ProcResult r;
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){}, &r, &err)) {
        Str why = os_error(a, err.kind);
        *problem = str_fmt(a, "cannot run `tailscale ip -4`: %.*s", STR_ARG(why));
        return false;
    }
    if (r.exit_code != 0) {
        Str why = str_trim(utf8_lossy(a, r.err));
        *problem = str_fmt(a, "`tailscale ip -4` failed: %.*s", STR_ARG(why));
        return false;
    }
    Str rest = utf8_lossy(a, r.out), first = S("");
    str_next_line(&rest, &first);
    first = str_trim(first);
    struct in_addr addr;
    if (str_find_char(first, '\0') >= 0 || inet_pton(AF_INET, str_c(a, first), &addr) != 1) {
        *problem = str_fmt(a, "`tailscale ip -4` printed \"%.*s\", not an IPv4 address", STR_ARG(first));
        return false;
    }
    if (addr.s_addr == 0) {
        *problem = S("`tailscale ip -4` printed 0.0.0.0; refusing to bind every interface");
        return false;
    }
    *ip = str_dup(a, first);
    return true;
}

// The same search as the slicer's own: `slicer.orca_path`, an AppImage in ~/Applications, then PATH.
static void orca(Arena *a, const Config *c, CheckList *out) {
    OrcaConfig cfg = {.binary = c->orca_path, .work_root = STR_NONE};
    Str binary;
    Err err = {};
    if (!orca_find(a, &cfg, &binary, &err))
        add(a, out, CHECK_WARN, "orca", str_fmt(a, "%.*s (slicing unavailable)", STR_ARG(err.msg)));
    else if (!is_executable(a, binary))
        add(a, out, CHECK_WARN, "orca", str_fmt(a, "%.*s is not executable (slicing unavailable)", STR_ARG(binary)));
    else
        add(a, out, CHECK_OK, "orca", binary);
}

// The project folders agents may use must exist, or no path they send can be used.
static void roots(Arena *a, const Config *c, CheckList *out) {
    StrList all = {}, closed = {}, missing = {};
    config_roots(a, c, &all);
    if (all.len == 0) {
        add(a, out, CHECK_WARN, "roots", S("no project folders configured; agents cannot use any file"));
        return;
    }
    closed_folders(a, &all, &closed);
    if (closed.len) {
        Str list = str_join(a, closed.items, closed.len, S(", "));
        add(a, out, CHECK_WARN, "roots",
            str_fmt(a,
                    "the service may not write in %.*s: run `physical-server allow-roots`, then `systemctl --user "
                    "restart physical-server`",
                    STR_ARG(list)));
        return;
    }
    list_for(Str, r, &all) {
        if (!dir_exists(*r)) list_push(a, &missing, *r);
    }
    if (missing.len) {
        Str list = str_join(a, missing.items, missing.len, S(", "));
        add(a, out, CHECK_WARN, "roots", str_fmt(a, "not found: %.*s", STR_ARG(list)));
    } else {
        add(a, out, CHECK_OK, "roots", str_join(a, all.items, all.len, S(", ")));
    }
}

// `cad_build` needs the CAD program. Without it only that tool is missing.
static void cad(Arena *a, const Config *c, CheckList *out) {
    Str program = config_cad_program(a, c);
    if (is_executable(a, program)) {
        add(a, out, CHECK_OK, "cad", program);
        return;
    }
    add(a, out, CHECK_WARN, "cad",
        str_fmt(a, "cad_build unavailable: %.*s %s (build it with `make`, or set [cad] program in the config)",
                STR_ARG(program), file_exists(program) ? "is not executable" : "is missing"));
}

static Str print_log_summary(Arena *a, const Config *c) {
    const PrintLogConfig *log = &c->print_log;
    Str photos = !log->photos              ? S("no photos")
                 : log->photo_every_s == 0 ? S("a photo after each print")
                                           : str_fmt(a, "a photo every %u s and after each print", log->photo_every_s);
    const char *agents = !log->photos                ? ""
                         : log->show_photos_to_agent ? ", agents may look at them (they go to the AI provider)"
                                                     : ", agents are not told about them";
    Str model = config_summary_model(c);
    Str summaries = S("");
    if (str_is_some(model))
        summaries = str_fmt(a,
                            "; the agent's `%.*s` writes a summary of each print (what it reads goes to the AI "
                            "provider) and the agent may ask you to measure",
                            STR_ARG(model));
    Str folder = config_print_log_folder(a, c);
    return str_fmt(a, "on, kept on this computer in %.*s; %.*s%s%.*s", STR_ARG(folder), STR_ARG(photos), agents,
                   STR_ARG(summaries));
}

// The folder of the latest photographed print, if not one photo of it arrived. The server makes the `photos` folder
// when a print starts, so an empty one means the camera gave nothing. A print that still runs counts only when it is
// photographed `while_printing`.
static Str print_without_photos(Arena *a, Str folder, bool while_printing) {
    StrList names = {};
    if (!list_dir(a, folder, &names, nullptr)) return STR_NONE;
    Str latest = STR_NONE;
    struct timespec changed = {};
    list_for(Str, name, &names) {
        Str print = path_join(a, folder, *name);
        struct stat st;
        if (stat(str_c(a, path_join(a, print, S("photos"))), &st) != 0) continue;
        struct timespec t = st.st_mtim;
        bool later = !str_is_some(latest) || t.tv_sec > changed.tv_sec ||
                     (t.tv_sec == changed.tv_sec && t.tv_nsec >= changed.tv_nsec); // names come sorted
        if (later) latest = print, changed = t;
    }
    if (!str_is_some(latest)) return STR_NONE;
    StrList files = {};
    if (!list_dir(a, path_join(a, latest, S("photos")), &files, nullptr)) return STR_NONE;
    list_for(Str, f, &files) {
        if (str_eq(path_ext(*f), S("jpg"))) return STR_NONE;
    }
    int64_t waited_ms = now_ms() - ((int64_t)changed.tv_sec * 1000 + changed.tv_nsec / 1000000);
    bool ended = file_exists(path_join(a, latest, S("print.md")));
    return waited_ms >= (int64_t)FIRST_PHOTO_GRACE_S * 1000 && (ended || while_printing) ? latest : STR_NONE;
}

// What the server records about prints, so the person can see at a glance what is kept and who sees it.
static void print_log(Arena *a, const Config *c, CheckList *out) {
    const PrintLogConfig *log = &c->print_log;
    if (!log->enabled) {
        add(a, out, CHECK_OK, "print log", S("off: nothing is recorded"));
        return;
    }
    Str summary = print_log_summary(a, c);
    Str folder = config_print_log_folder(a, c);
    StrList folders = {}, closed = {};
    list_push(a, &folders, folder);
    closed_folders(a, &folders, &closed);
    if (closed.len) {
        add(a, out, CHECK_WARN, "print log",
            str_fmt(a,
                    "%.*s. But the service may not write there: run `physical-server allow-roots`, then `systemctl "
                    "--user restart physical-server`",
                    STR_ARG(summary)));
        return;
    }
    Str print = log->photos ? print_without_photos(a, folder, log->photo_every_s > 0) : STR_NONE;
    if (!str_is_some(print)) {
        add(a, out, CHECK_OK, "print log", summary);
        return;
    }
    add(a, out, CHECK_FAIL, "print log",
        str_fmt(a,
                "%.*s. But the last print has no photos (%.*s): check that the printer's camera works; `journalctl "
                "--user -u physical-server | grep photo` says why. This clears once a print gets a photo",
                STR_ARG(summary), STR_ARG(print)));
}

static void tailscale(Arena *a, const Config *c, CheckList *out) {
    Str found = find_on_path(a, "tailscale");
    if (c->tailscale && !str_is_some(found)) {
        add(a, out, CHECK_FAIL, "tailscale", S("tailscale = true but the tailscale CLI is not on PATH"));
    } else if (c->tailscale) {
        Str ip, problem;
        if (tailscale_ipv4(a, &ip, &problem))
            add(a, out, CHECK_OK, "tailscale", str_fmt(a, "will also bind %.*s", STR_ARG(ip)));
        else
            add(a, out, CHECK_FAIL, "tailscale", problem);
    } else if (str_is_some(found)) {
        add(a, out, CHECK_OK, "tailscale", str_fmt(a, "%.*s (not used: tailscale = false)", STR_ARG(found)));
    } else {
        add(a, out, CHECK_OK, "tailscale", S("not installed (not needed: tailscale = false)"));
    }
}

void check_tools(Arena *a, const Config *c, CheckList *out) {
    orca(a, c, out);
    Str python = find_on_path(a, "python3");
    if (str_is_some(python))
        add(a, out, CHECK_OK, "python3", python);
    else
        add(a, out, CHECK_WARN, "python3", S("python3 not found on PATH (physical-update needs it)"));
    roots(a, c, out);
    cad(a, c, out);
    print_log(a, c, out);
    tailscale(a, c, out);
}

// The simulation store: its folder and free disk, then one line per installed simulator. Outdated and broken ones are
// warnings: runs of an outdated one still work, a broken one must be reinstalled.
void check_sims(Arena *a, const Config *c, CheckList *out) {
    Str dir = config_sims_dir(a, c);
    Str problem;
    if (!data_dir_writable(a, dir, &problem)) {
        add(a, out, CHECK_FAIL, "sims", str_fmt(a, "store: %.*s", STR_ARG(problem)));
        return;
    }
    uint64_t bytes;
    Str free_text = disk_free(dir, &bytes) ? str_fmt(a, ", %.1f GiB free", (double)bytes / GIB) : S("");
    SimStore store = {dir};
    SimDiskUsage usage = {};
    sim_disk_usage(a, &store, &usage);
    add(a, out, CHECK_OK, "sims",
        str_fmt(a, "store %.*s: %.1f GB on disk (envs + cache, shared files counted once)%.*s", STR_ARG(dir),
                (double)usage.total_unique_bytes / GIB, STR_ARG(free_text)));
    Catalog catalog = {};
    Err err = {};
    if (!catalog_builtin(a, &catalog, &err)) {
        add(a, out, CHECK_FAIL, "sim", err.msg);
        return;
    }
    size_t installed = 0;
    list_for(Simulator, e, &catalog.entries) {
        SimStatus s = {};
        sim_status(a, &store, e, &s);
        switch (s.status) {
        case SIM_STATE_NOT_INSTALLED: break;
        case SIM_STATE_INSTALLING:
            add(a, out, CHECK_OK, "sim", str_fmt(a, "%.*s: being installed", STR_ARG(e->id)));
            break;
        case SIM_STATE_INSTALLED:
            installed++;
            add(a, out, CHECK_OK, "sim",
                str_fmt(a, "%.*s %.*s: installed", STR_ARG(e->id), STR_ARG(s.installed.version)));
            break;
        case SIM_STATE_OUTDATED:
            installed++;
            add(a, out, CHECK_WARN, "sim",
                str_fmt(a,
                        "%.*s: outdated (installed %.*s, catalog pins %.*s); runs still work. Reinstall: "
                        "physical-server sim install %.*s --force",
                        STR_ARG(e->id), STR_ARG(s.outdated.installed_version), STR_ARG(s.outdated.catalog_version),
                        STR_ARG(e->id)));
            break;
        case SIM_STATE_BROKEN:
            installed++;
            add(a, out, CHECK_WARN, "sim",
                str_fmt(a, "%.*s: broken (%.*s). Reinstall: physical-server sim install %.*s --force", STR_ARG(e->id),
                        STR_ARG(s.broken.reason), STR_ARG(e->id)));
            break;
        }
    }
    if (installed == 0) add(a, out, CHECK_OK, "sim", S("no simulator installed (physical-server sim list)"));
}

void health_warnings(Arena *a, const Config *c, StrList *out) {
    CheckList checks = {};
    check_tools(a, c, &checks);
    list_for(Check, k, &checks) {
        if (k->level == CHECK_WARN) list_push(a, out, str_fmt(a, "%.*s: %.*s", STR_ARG(k->name), STR_ARG(k->detail)));
    }
}
