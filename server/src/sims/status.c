// The status of one simulator, derived from files and locks every time, so a crashed install cannot leave a stale
// "installed" behind.
#include "sims/internal.h"

#include <sys/stat.h>
#include <unistd.h>

static bool is_there(Arena *a, Str path) {
    struct stat st;
    return stat(str_c(a, path), &st) == 0;
}

static bool is_executable(Arena *a, Str path) {
    struct stat st;
    return stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111);
}

const char *sim_state_name(SimState s) {
    static const char *const names[] = {"not_installed", "installing", "installed", "outdated", "broken"};
    return (size_t)s < COUNT_OF(names) ? names[s] : "unknown";
}

static bool installing(Arena *a, const SimStore *s, Str id) {
    if (!is_there(a, sim_progress_path(a, s, id)) || !is_there(a, sim_lock_path(a, s, id))) return false;
    int fd;
    LockResult r = sim_lock(a, s, id, false, &fd, nullptr);
    if (r == LOCK_TAKEN) close(fd);
    return r == LOCK_BUSY;
}

static bool same_list(const StrList *x, const StrList *y) {
    if (x->len != y->len) return false;
    for (size_t i = 0; i < x->len; i++)
        if (!str_eq(x->items[i], y->items[i])) return false;
    return true;
}

static void broken(SimStatus *out, Str reason) {
    out->status = SIM_STATE_BROKEN;
    out->broken = (struct SimBroken){reason};
}

// The status from the files alone: environment, receipt and catalog version.
static void classify(Arena *a, const SimStore *s, const Simulator *e, SimStatus *out) {
    out->status = SIM_STATE_NOT_INSTALLED;
    if (!is_there(a, sim_env_dir(a, s, e->id))) return;
    SimReceipt r;
    bool found;
    Err err = {};
    if (!sim_receipt_read(a, sim_receipt_path(a, s, e->id), &found, &r, &err)) {
        broken(out, str_fmt(a, "the receipt cannot be read (%.*s)", STR_ARG(err.msg)));
    } else if (!found) {
        broken(out, S("the environment has no receipt, so its install was interrupted or failed"));
    } else if (!str_eq(r.id, e->id)) {
        broken(out, str_fmt(a, "the receipt belongs to `%.*s`", STR_ARG(r.id)));
    } else if (str_eq(r.catalog_version, e->version) && same_list(&r.specs, &e->specs)) {
        out->status = SIM_STATE_INSTALLED;
        out->installed = (struct SimInstalled){r.catalog_version, r.installed_at, r.size_bytes};
    } else {
        out->status = SIM_STATE_OUTDATED;
        out->outdated = (struct SimOutdated){r.catalog_version, e->version};
    }
}

static bool below_root(Str path, Str root) {
    while (root.len > 1 && root.ptr[root.len - 1] == '/') root.len--;
    return str_starts(path, root) && (path.len == root.len || path.ptr[root.len] == '/' || str_eq(root, S("/")));
}

// The first of the system programs found on PATH, outside the store. Reported only, never used.
static Str system_copy(Arena *a, const SimStore *s, const Simulator *e) {
    Str path = env_get("PATH");
    if (!str_is_some(path)) return STR_NONE;
    list_for(Str, program, &e->system_programs) {
        Str rest = path, dir;
        while (str_next_split(&rest, ':', &dir)) {
            Str candidate = path_join(a, dir, *program);
            if (!below_root(candidate, s->root) && is_executable(a, candidate)) return candidate;
        }
    }
    return STR_NONE;
}

void sim_status(Arena *a, const SimStore *s, const Simulator *e, SimStatus *out) {
    *out = (SimStatus){};
    if (installing(a, s, e->id)) {
        out->status = SIM_STATE_INSTALLING;
        out->installing.progress = nullptr;
        // A missing or half-written file is not worth an error.
        Str text;
        SimProgress *p = NEW(a, SimProgress);
        if (file_read(a, sim_progress_path(a, s, e->id), 1 << 20, &text, nullptr) && utf8_valid(text) &&
            type_parse(a, &T_SIM_PROGRESS, text, p, nullptr))
            out->installing.progress = p;
    } else {
        classify(a, s, e, out);
    }
    out->system_copy = system_copy(a, s, e);
}
