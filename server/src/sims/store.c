// The store on disk: paths, flock locks, the small JSON files and the sizes of trees. The layout is in
// tests/golden/sims/README.md and is shared with the Rust server.
#include "sims/internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOCK_RETRY_MS 100
#define MAX_CHECK_OUTPUT_CHARS 2000
#define MAX_JSON_BYTES ((size_t)16 * 1024 * 1024)

// ---- paths ----------------------------------------------------------------------------------------------------------

static Str below(Arena *a, const SimStore *s, const char *dir) { return path_join(a, s->root, str_from(dir)); }

static Str named(Arena *a, const SimStore *s, const char *dir, Str id, const char *ext) {
    return path_join(a, below(a, s, dir), str_fmt(a, "%.*s%s", STR_ARG(id), ext));
}

Str sim_env_dir(Arena *a, const SimStore *s, Str id) { return path_join(a, below(a, s, "envs"), id); }

Str sim_receipt_path(Arena *a, const SimStore *s, Str id) {
    return path_join(a, sim_env_dir(a, s, id), S(".physical-sim.json"));
}

Str sim_runs_dir(Arena *a, const SimStore *s) { return below(a, s, "runs"); }
Str sim_build_log_path(Arena *a, const SimStore *s, Str id) { return named(a, s, "installs", id, ".build.log"); }
Str sim_lock_path(Arena *a, const SimStore *s, Str id) { return named(a, s, "locks", id, ".lock"); }
Str sim_progress_path(Arena *a, const SimStore *s, Str id) { return named(a, s, "progress", id, ".json"); }
Str sim_pkgs_dir(Arena *a, const SimStore *s) { return below(a, s, "pkgs"); }
Str sim_repodata_dir(Arena *a, const SimStore *s) { return below(a, s, "repodata"); }
Str sim_install_record_path(Arena *a, const SimStore *s, Str id) { return named(a, s, "installs", id, ".json"); }

static bool make_dir(Arena *a, Str dir, Err *err) {
    Err why = {};
    return make_dirs(a, dir, 0777, &why) || err_io_at(a, err, dir, why.kind);
}

bool sim_store_prepare(Arena *a, const SimStore *s, Err *err) {
    static const char *const dirs[] = {"envs", "pkgs", "repodata", "locks", "progress", "installs", "runs"};
    for (size_t i = 0; i < COUNT_OF(dirs); i++)
        if (!make_dir(a, below(a, s, dirs[i]), err)) return false;
    return true;
}

// ---- locks ----------------------------------------------------------------------------------------------------------

static int open_lock(Arena *a, Str path, Err *err) {
    int fd = open(str_c(a, path), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) err_io_at(a, err, path, errno);
    return fd;
}

LockResult sim_lock(Arena *a, const SimStore *s, Str id, bool exclusive, int *fd, Err *err) {
    *fd = -1;
    Str path = sim_lock_path(a, s, id);
    if (!make_dir(a, path_dir(path), err)) return LOCK_FAILED;
    int file = open_lock(a, path, err);
    if (file < 0) return LOCK_FAILED;
    // A child forked while this descriptor is open holds a copy of it until it execs, and the lock is held through
    // that copy. A lock released a moment ago can look busy for a few milliseconds, so a refusal is retried.
    int64_t deadline = mono_ms() + LOCK_RETRY_MS;
    for (;;) {
        if (flock(file, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
            *fd = file;
            return LOCK_TAKEN;
        }
        int e = errno;
        if (e != EWOULDBLOCK && e != EINTR) {
            close(file);
            err_io_at(a, err, path, e);
            return LOCK_FAILED;
        }
        if (mono_ms() >= deadline) break;
        sleep_ms(5);
    }
    close(file);
    err_busy(a, err, id,
             S("being installed or used by a run; wait for it, or cancel the run with `cancel_simulation`"));
    return LOCK_BUSY;
}

bool runs_gate(Arena *a, const SimStore *s, int *fd, Err *err) {
    *fd = -1;
    Str path = path_join(a, below(a, s, "locks"), S("runs.gate"));
    int file = open_lock(a, path, err);
    if (file < 0) return false;
    while (flock(file, LOCK_EX) != 0) {
        int e = errno;
        if (e == EINTR) continue;
        close(file);
        return err_io_at(a, err, path, e);
    }
    *fd = file;
    return true;
}

// ---- small files ----------------------------------------------------------------------------------------------------

bool sim_write_atomic(Arena *a, Str path, Str data, Err *err) {
    Err why = {};
    return file_write_atomic(a, path, data, 0666, &why) || err_io_at(a, err, path, why.kind);
}

// Pretty JSON without a final newline, as serde_json::to_vec_pretty.
static bool write_json(Arena *a, Str path, const Type *t, const void *value, Err *err) {
    Json v = type_to_json(a, t, value);
    return sim_write_atomic(a, path, json_text_pretty(a, &v), err);
}

bool sim_receipt_write(Arena *a, Str path, const SimReceipt *r, Err *err) {
    return write_json(a, path, &T_SIM_RECEIPT, r, err);
}

bool sim_last_install_write(Arena *a, const SimStore *s, Str id, const LastInstall *r, Err *err) {
    return write_json(a, sim_install_record_path(a, s, id), &T_LAST_INSTALL, r, err);
}

bool sim_receipt_read(Arena *a, Str path, bool *found, SimReceipt *out, Err *err) {
    *found = false;
    *out = (SimReceipt){};
    Str text;
    Err why = {};
    if (!file_read(a, path, MAX_JSON_BYTES, &text, &why))
        return why.kind == ENOENT || err_io_at(a, err, path, why.kind);
    Str what = str_fmt(a, "the receipt `%.*s`", STR_ARG(path));
    if (!utf8_valid(text)) return err_data(a, err, what, S("stream did not contain valid UTF-8"));
    if (!type_parse(a, &T_SIM_RECEIPT, text, out, &why)) return err_data(a, err, what, why.msg);
    *found = true;
    return true;
}

bool sim_last_install(Arena *a, const SimStore *s, Str id, LastInstall *out) {
    *out = (LastInstall){};
    Str text;
    return file_read(a, sim_install_record_path(a, s, id), MAX_JSON_BYTES, &text, nullptr) && utf8_valid(text) &&
           type_parse(a, &T_LAST_INSTALL, text, out, nullptr);
}

Str truncate_output(Str text) { return str_chars(text, 0, MAX_CHECK_OUTPUT_CHARS); }

// ---- sizes ----------------------------------------------------------------------------------------------------------

// One name of a file. Hard links share (dev, ino), and each file's bytes count once.
typedef struct Name {
    uint64_t dev, ino, size, links;
} Name;
typedef LIST(Name) Names;

// Adds every file below the open folder `fd`, which this closes. Symbolic links count as themselves.
static void add_open(Arena *a, int fd, Names *out) {
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return;
    }
    for (struct dirent *e = readdir(dir); e; e = readdir(dir)) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        struct stat st;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(fd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) add_open(a, sub, out);
        } else {
            list_push(a, out, (Name){st.st_dev, st.st_ino, (uint64_t)st.st_size, st.st_nlink});
        }
    }
    closedir(dir);
}

static void add_tree(Arena *a, Str path, Names *out) {
    int fd = open(str_c(a, path), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) add_open(a, fd, out);
}

static int by_file(const void *x, const void *y) {
    const Name *a = x, *b = y;
    if (a->dev != b->dev) return a->dev < b->dev ? -1 : 1;
    return a->ino < b->ino ? -1 : a->ino > b->ino;
}

static void sort_names(Names *n) {
    if (n->len) qsort(n->items, n->len, sizeof *n->items, by_file);
}

// Unique and exclusive bytes of sorted names: a file is exclusive when all its links were found.
static void count(const Names *n, uint64_t *bytes, uint64_t *exclusive) {
    *bytes = *exclusive = 0;
    for (size_t i = 0, next; i < n->len; i = next) {
        for (next = i + 1; next < n->len && by_file(&n->items[i], &n->items[next]) == 0;) next++;
        *bytes += n->items[i].size;
        if (next - i >= n->items[i].links) *exclusive += n->items[i].size;
    }
}

void tree_sizes(Arena *a, Str dir, uint64_t *bytes, uint64_t *exclusive) {
    Names names = {};
    add_tree(a, dir, &names);
    sort_names(&names);
    count(&names, bytes, exclusive);
}

void sim_disk_usage(Arena *a, const SimStore *s, SimDiskUsage *out) {
    Names envs = {}, cache = {};
    add_tree(a, below(a, s, "envs"), &envs);
    add_tree(a, sim_pkgs_dir(a, s), &cache);
    add_tree(a, sim_repodata_dir(a, s), &cache);
    sort_names(&envs);
    sort_names(&cache);
    uint64_t exclusive;
    count(&envs, &out->envs_bytes, &exclusive);
    out->cache_bytes = 0;
    for (size_t i = 0, next; i < cache.len; i = next) {
        for (next = i + 1; next < cache.len && by_file(&cache.items[i], &cache.items[next]) == 0;) next++;
        if (!envs.len || !bsearch(&cache.items[i], envs.items, envs.len, sizeof *envs.items, by_file))
            out->cache_bytes += cache.items[i].size;
    }
    out->total_unique_bytes = out->envs_bytes + out->cache_bytes;
}
