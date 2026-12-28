// Runs: starting a program from a simulator's environment, watching it, and keeping its record. Each run is a folder
// runs/<id>/ with run.json (rewritten atomically as the state changes), stdout.log and stderr.log. A thread watches
// each run this process started. A process is identified by its pid and start time, so a reused pid is never taken for
// a run.
//
// Who may write a record. It is written once as `running` and once more with how it ended. Every change from `running`
// is made while holding the runs gate and after reading the file again. The watching thread also holds a flock on the
// run's folder until the final record is on disk: while it does, nobody else calls the run `lost`. A cancel from
// another process leaves a file `cancel` in the folder, so that the watcher, which knows the exit code and the changed
// files, writes `cancelled` itself.
#include "sims/internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define COMPONENT "sims"

#define KILL_GRACE_MS 10000  // between SIGTERM and SIGKILL
#define CANCEL_WAIT_MS 15000 // for the watcher of a cancelled run to report its end
#define POLL_MS 500          // how often `wait` re-reads a run that another process watches
#define TAIL_LINES 40
#define TAIL_LINE_CHARS 400
#define TAIL_BYTES ((off_t)256 * 1024)
#define MAX_FILES_CHANGED 200
#define SCAN_MAX_DEPTH 6
#define SCAN_MAX_ENTRIES 20000
#define PROGRAMS_LISTED 30
#define MAX_RECORD_BYTES ((size_t)16 * 1024 * 1024)

// A run that this manager watches. Guarded by the manager's mutex, except `wake`, which is thread-safe.
typedef struct Live {
    struct Live *next;
    char id[20];
    Cancel *wake; // fired after `cancelled` or `abandoned` is set
    bool cancelled, abandoned, finished;
    int refs; // the watcher and every waiter
} Live;

typedef struct Activated { // the environment of one install, activated once
    struct Activated *next;
    Arena *arena;
    Str id, installed_at;
    StrMap env;
} Activated;

struct SimRuns {
    Arena *arena;
    SimStore store;
    const Catalog *catalog;
    size_t max_parallel;
    Mutex mutex; // guards what follows
    Cond changed;
    Live *live;
    Activated *envs;
    size_t watchers;
};

SimRuns *sim_runs_new(const SimStore *s, const Catalog *c, size_t max_parallel) {
    SimRuns *r = xmalloc(sizeof *r);
    r->arena = arena_new();
    r->store.root = str_dup(r->arena, s->root);
    r->catalog = c;
    r->max_parallel = max_parallel;
    mutex_init(&r->mutex);
    cond_init(&r->changed);
    return r;
}

void sim_runs_free(SimRuns *r) {
    if (!r) return;
    lock(&r->mutex);
    for (Live *l = r->live; l; l = l->next) {
        l->abandoned = true;
        cancel_fire(l->wake);
    }
    while (r->watchers) cond_wait_ms(&r->changed, &r->mutex, -1);
    unlock(&r->mutex);
    while (r->envs) {
        Activated *next = r->envs->next;
        arena_free(r->envs->arena);
        free(r->envs);
        r->envs = next;
    }
    pthread_mutex_destroy(&r->mutex);
    pthread_cond_destroy(&r->changed);
    arena_free(r->arena);
    free(r);
}

// ---- processes ------------------------------------------------------------------------------------------------------

// The state letter and start time (field 22) of /proc/<pid>/stat.
static bool proc_stat(uint32_t pid, char *state, uint64_t *start) {
    char path[32], text[1024];
    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0) return false;
    text[n] = '\0';
    // The command name is in parentheses and may hold anything.
    char *after = strrchr(text, ')');
    if (!after) return false;
    Str rest = str_from(after + 1), word = {};
    for (int field = 3; field <= 22; field++) {
        if (!str_next_word(&rest, &word)) return false;
        if (field == 3) *state = word.ptr[0];
    }
    return str_to_u64(word, start);
}

// Whether the process a record names is still the same process and has not ended.
static bool owner_alive(const RunRecord *r) {
    char state;
    uint64_t start;
    return r->pid.has && r->pid_start_time.has && proc_stat(r->pid.v, &state, &start) && start == r->pid_start_time.v &&
           state != 'Z' && state != 'X';
}

static void signal_group(uint32_t pid, int sig) {
    if (pid > 1 && pid <= INT32_MAX) kill(-(pid_t)pid, sig);
}

static bool wait_gone(const RunRecord *r, int64_t ms) {
    int64_t deadline = mono_ms() + ms;
    while (owner_alive(r)) {
        if (mono_ms() >= deadline) return false;
        sleep_ms(100);
    }
    return true;
}

// SIGTERM to the group, then SIGKILL after the grace time while the program or anything in its group still lives.
static void stop_group(Proc *p) {
    proc_signal(p, SIGTERM);
    int64_t deadline = mono_ms() + KILL_GRACE_MS;
    for (;;) {
        if (proc_wait(p, 0, nullptr) && kill(-p->pid, 0) != 0) return;
        if (mono_ms() >= deadline) break;
        sleep_ms(100);
    }
    proc_signal(p, SIGKILL);
    proc_wait(p, -1, nullptr);
}

// ---- records --------------------------------------------------------------------------------------------------------

// Run ids are `run_` and lowercase letters or digits, so an id cannot leave the runs folder.
static bool valid_run_id(Str id) {
    if (!str_starts(id, S("run_")) || id.len == 4 || id.len > 4 + 64) return false;
    for (size_t i = 4; i < id.len; i++) {
        char c = id.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
    }
    return true;
}

static bool check_run_id(Arena *a, Str id, Err *err) {
    if (valid_run_id(id)) return true;
    Str parts[] = {S("`"), id,
                   S("` is not a run id. Run ids look like `run_3k9x2b7qz1ac`; list them with `simulation_status`.")};
    return err_invalid_request(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
}

static Str run_dir(Arena *a, const SimStore *s, Str id) { return path_join(a, sim_runs_dir(a, s), id); }

static Str run_file(Arena *a, const SimStore *s, Str id, const char *name) {
    return path_join(a, run_dir(a, s, id), str_from(name));
}

static bool write_record(Arena *a, const SimStore *s, const RunRecord *r, Err *err) {
    Json v = type_to_json(a, &T_RUN_RECORD, r);
    return sim_write_atomic(a, run_file(a, s, r->id, "run.json"), json_text_pretty(a, &v), err);
}

static bool read_record(Arena *a, const SimStore *s, Str id, RunRecord *out, Err *err) {
    Str path = run_file(a, s, id, "run.json"), text;
    *out = (RunRecord){};
    Err why = {};
    if (!file_read(a, path, MAX_RECORD_BYTES, &text, &why)) {
        if (why.kind == ENOENT) return err_run_not_found(a, err, id);
        return err_io_at(a, err, path, why.kind);
    }
    Str what = str_fmt(a, "the run record `%.*s`", STR_ARG(path));
    if (!utf8_valid(text)) return err_data(a, err, what, S("stream did not contain valid UTF-8"));
    if (!type_parse(a, &T_RUN_RECORD, text, out, &why)) return err_data(a, err, what, why.msg);
    // Writing uses the id as a path, so it is the folder's name and not what the file says.
    out->id = str_dup(a, id);
    return true;
}

// Holds the folder's lock for as long as the descriptor is open. -1 when it cannot.
static int supervise_lock(Arena *a, const SimStore *s, Str id) {
    int fd = open(str_c(a, run_dir(a, s, id)), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Whether a process is watching this run and will write how it ended.
static bool supervised(Arena *a, const SimStore *s, Str id) {
    int fd = open(str_c(a, run_dir(a, s, id)), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool held = flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(fd);
    return held;
}

static bool cancel_asked(Arena *a, const SimStore *s, Str id) { return file_exists(run_file(a, s, id, "cancel")); }

static bool orphaned(Arena *a, const SimStore *s, const RunRecord *r) {
    return r->state == RUN_RUNNING && !owner_alive(r) && !supervised(a, s, r->id);
}

// Marks a `running` record `lost` when its process is gone and nobody watches it. `gated`: the caller holds the gate.
static void settle(Arena *a, const SimStore *s, RunRecord *r, bool gated) {
    if (!orphaned(a, s, r)) return;
    int gate = -1;
    Err err = {};
    if (!gated && !runs_gate(a, s, &gate, &err)) {
        log_warn("cannot mark run %.*s lost: %.*s", STR_ARG(r->id), STR_ARG(err.msg));
        return;
    }
    // Read again: the run may have just written its final record.
    RunRecord current;
    if (read_record(a, s, r->id, &current, &err)) {
        if (orphaned(a, s, &current)) {
            current.state = cancel_asked(a, s, current.id) ? RUN_CANCELLED : RUN_LOST;
            current.ended_at = time_rfc3339_z(a, now_ms(), true);
            if (!write_record(a, s, &current, &err))
                log_warn("cannot mark run %.*s lost: %.*s", STR_ARG(r->id), STR_ARG(err.msg));
        }
        *r = current;
    }
    if (gate >= 0) close(gate);
}

// Every record that can be read, after settling, in the order of the ids.
static bool read_all(Arena *a, const SimStore *s, bool gated, RunRecordList *out, Err *err) {
    *out = (RunRecordList){};
    Str dir = sim_runs_dir(a, s);
    StrList names = {};
    Err why = {};
    if (!list_dir(a, dir, &names, &why)) return why.kind == ENOENT || err_io_at(a, err, dir, why.kind);
    list_for(Str, name, &names) {
        if (!valid_run_id(*name)) continue;
        RunRecord r;
        if (!read_record(a, s, *name, &r, &why)) {
            log_warn("cannot read run %.*s: %.*s", STR_ARG(*name), STR_ARG(why.msg));
            continue;
        }
        settle(a, s, &r, gated);
        list_push(a, out, r);
    }
    return true;
}

static bool running(Arena *a, const SimStore *s, bool gated, RunRecordList *out, Err *err) {
    RunRecordList all;
    if (!read_all(a, s, gated, &all, err)) return false;
    *out = (RunRecordList){};
    list_for(RunRecord, r, &all) if (r->state == RUN_RUNNING) list_push(a, out, *r);
    return true;
}

bool sim_running(Arena *a, const SimStore *s, RunRecordList *out, Err *err) { return running(a, s, false, out, err); }

// ---- views ----------------------------------------------------------------------------------------------------------

// The last lines of a log. Reads only the end of the file, so a large log costs little.
static void tail(Arena *a, Str path, StrList *out) {
    *out = (StrList){};
    int fd = open(str_c(a, path), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return;
    }
    off_t start = st.st_size > TAIL_BYTES ? st.st_size - TAIL_BYTES : 0;
    size_t want = (size_t)(st.st_size - start), len = 0;
    char *bytes = arena_alloc(a, want + 1);
    while (len < want) {
        ssize_t n = pread(fd, bytes + len, want - len, start + (off_t)len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(fd);
    Str rest = utf8_lossy(a, (Str){bytes, len}), line;
    StrList lines = {};
    while (str_next_line(&rest, &line)) list_push(a, &lines, line);
    // The first line may begin before the bytes read.
    size_t first = start > 0 && lines.len ? 1 : 0;
    if (lines.len - first > TAIL_LINES) first = lines.len - TAIL_LINES;
    for (size_t i = first; i < lines.len; i++) list_push(a, out, str_chars(lines.items[i], 0, TAIL_LINE_CHARS));
}

static void view(Arena *a, const SimStore *s, const RunRecord *r, RunView *out) {
    out->record = *r;
    out->log_paths.stdout_path = run_file(a, s, r->id, "stdout.log");
    out->log_paths.stderr_path = run_file(a, s, r->id, "stderr.log");
    tail(a, out->log_paths.stdout_path, &out->stdout_tail);
    tail(a, out->log_paths.stderr_path, &out->stderr_tail);
}

bool sim_run_get(SimRuns *r, Arena *a, Str id, RunView *out, Err *err) {
    RunRecord record;
    if (!check_run_id(a, id, err) || !read_record(a, &r->store, id, &record, err)) return false;
    settle(a, &r->store, &record, false);
    view(a, &r->store, &record, out);
    return true;
}

typedef struct Ranked {
    RunRecord record;
    size_t at;
} Ranked;

static int newest_first(const void *x, const void *y) {
    const Ranked *a = x, *b = y;
    int by_time = str_cmp(b->record.started_at, a->record.started_at);
    return by_time ? by_time : a->at < b->at ? -1 : 1;
}

bool sim_run_list(SimRuns *r, Arena *a, size_t limit, RunRecordList *out, Err *err) {
    RunRecordList all;
    if (!read_all(a, &r->store, false, &all, err)) return false;
    *out = (RunRecordList){};
    Ranked *ranked = NEW_N(a, Ranked, all.len);
    for (size_t i = 0; i < all.len; i++) ranked[i] = (Ranked){all.items[i], i};
    if (all.len) qsort(ranked, all.len, sizeof *ranked, newest_first);
    for (size_t i = 0; i < all.len && i < limit; i++) list_push(a, out, ranked[i].record);
    return true;
}

// ---- changed files --------------------------------------------------------------------------------------------------

typedef struct Seen {
    Str path; // relative to the working folder
    struct timespec modified;
    uint64_t size;
} Seen;
typedef struct Snapshot {
    LIST(Seen) files;
    size_t visited;
} Snapshot;

// Walks the open folder, which this closes. False once the entry limit is reached.
static bool scan_open(Arena *a, int fd, Str prefix, int depth, Snapshot *out) {
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return true;
    }
    bool more = true;
    for (struct dirent *e = readdir(dir); more && e; e = readdir(dir)) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (++out->visited > SCAN_MAX_ENTRIES) {
            more = false;
            break;
        }
        struct stat st;
        if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        Str name = str_from(e->d_name);
        Str path = prefix.len ? str_fmt(a, "%.*s/%s", STR_ARG(prefix), e->d_name) : str_dup(a, name);
        if (S_ISDIR(st.st_mode)) {
            if (str_eq(name, S(".git")) || depth >= SCAN_MAX_DEPTH) continue;
            int sub = openat(fd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) more = scan_open(a, sub, path, depth + 1, out);
        } else if (S_ISREG(st.st_mode)) {
            list_push(a, &out->files, (Seen){path, st.st_mtim, (uint64_t)st.st_size});
        }
    }
    closedir(dir);
    return more;
}

// By path component, as Rust orders paths: a separator sorts before every byte of a name.
static int by_path(const void *x, const void *y) {
    Str a = ((const Seen *)x)->path, b = ((const Seen *)y)->path;
    for (size_t i = 0; i < a.len && i < b.len; i++) {
        int p = a.ptr[i] == '/' ? 0 : (unsigned char)a.ptr[i];
        int q = b.ptr[i] == '/' ? 0 : (unsigned char)b.ptr[i];
        if (p != q) return p - q;
    }
    return a.len < b.len ? -1 : a.len > b.len;
}

static void scan(Arena *a, Str root, Snapshot *out) {
    *out = (Snapshot){};
    int fd = open(str_c(a, root), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) scan_open(a, fd, S(""), 0, out);
    if (out->files.len) qsort(out->files.items, out->files.len, sizeof(Seen), by_path);
}

static void changes(Arena *a, const Snapshot *before, const Snapshot *after, RunRecord *out) {
    out->files_changed = (FileChangeList){};
    out->files_changed_truncated = false;
    size_t old = 0;
    list_for(Seen, f, &after->files) {
        while (old < before->files.len && by_path(&before->files.items[old], f) < 0) old++;
        const Seen *was =
            old < before->files.len && by_path(&before->files.items[old], f) == 0 ? &before->files.items[old] : nullptr;
        if (was && was->size == f->size && was->modified.tv_sec == f->modified.tv_sec &&
            was->modified.tv_nsec == f->modified.tv_nsec)
            continue;
        if (out->files_changed.len == MAX_FILES_CHANGED) {
            out->files_changed_truncated = true;
            return;
        }
        // A name that is not UTF-8 would make the record unreadable.
        list_push(a, &out->files_changed,
                  (FileChange){utf8_lossy(a, f->path), was ? FILE_MODIFIED : FILE_CREATED, f->size});
    }
}

// ---- watching -------------------------------------------------------------------------------------------------------

typedef struct Watch {
    SimRuns *runs;
    Arena *arena; // the watcher's own
    Live *live;
    Proc proc;
    RunRecord record;
    Snapshot before;
    int sim_fd, folder_fd;
    int64_t started, timeout_ms;
} Watch;

// Under the manager's mutex.
static void release(Live *l) {
    if (--l->refs) return;
    cancel_unref(l->wake);
    free(l);
}

// Writes how the run ended. `stopped` is RUN_TIMED_OUT, RUN_CANCELLED or RUN_RUNNING for a program that ended itself.
static void finish(Watch *w, RunState stopped) {
    Arena *a = w->arena;
    const SimStore *s = &w->runs->store;
    RunRecord *r = &w->record;
    int status = w->proc.status;
    r->exit_code = WIFEXITED(status) ? SOME(OptI32, WEXITSTATUS(status)) : (OptI32){};
    r->signal = WIFSIGNALED(status) ? SOME(OptI32, WTERMSIG(status)) : (OptI32){};
    r->ended_at = time_rfc3339_z(a, now_ms(), true);
    r->duration_s = SOME(OptF64, (double)(mono_ms() - w->started) / 1000.0);
    Snapshot after;
    scan(a, r->cwd, &after);
    changes(a, &w->before, &after, r);

    Err err = {};
    int gate = -1;
    if (!runs_gate(a, s, &gate, &err)) log_error("run %.*s: %.*s", STR_ARG(r->id), STR_ARG(err.msg));
    // A cancel from another process leaves its mark; an older server writes `cancelled` itself. The time limit wins.
    RunRecord disk;
    bool cancelled = stopped == RUN_CANCELLED || cancel_asked(a, s, r->id) ||
                     (read_record(a, s, r->id, &disk, nullptr) && disk.state == RUN_CANCELLED);
    if (stopped == RUN_TIMED_OUT)
        r->state = RUN_TIMED_OUT;
    else if (cancelled)
        r->state = RUN_CANCELLED;
    else
        r->state = r->exit_code.has && r->exit_code.v == 0 ? RUN_SUCCEEDED : RUN_FAILED;
    if (!write_record(a, s, r, &err))
        log_error("cannot write the final record of run %.*s: %.*s", STR_ARG(r->id), STR_ARG(err.msg));
    if (gate >= 0) close(gate);
}

static void watch(void *arg) {
    Watch *w = arg;
    SimRuns *r = w->runs;
    Live *live = w->live;
    int64_t left = w->started + w->timeout_ms - mono_ms();
    bool ended = proc_wait(&w->proc, MAX(left, 0), live->wake);
    lock(&r->mutex);
    bool cancelled = live->cancelled, abandoned = live->abandoned;
    unlock(&r->mutex);
    // The manager is going away: the program is left to run, and its record to whoever reads it next.
    if (!ended && !abandoned) {
        stop_group(&w->proc);
        finish(w, cancelled ? RUN_CANCELLED : RUN_TIMED_OUT);
    } else if (ended) {
        finish(w, RUN_RUNNING);
    }
    // Both locks are let go before the run is reported as finished, so an uninstall that follows `wait` succeeds.
    close(w->folder_fd);
    close(w->sim_fd);
    arena_free(w->arena);
    free(w);
    lock(&r->mutex);
    for (Live **at = &r->live; *at; at = &(*at)->next) {
        if (*at == live) {
            *at = live->next;
            break;
        }
    }
    live->finished = true;
    release(live);
    r->watchers--;
    cond_wake(&r->changed);
    unlock(&r->mutex);
}

// ---- starting -------------------------------------------------------------------------------------------------------

static bool check_purpose(Arena *a, const SimPurpose *p, SimPurpose *out, Err *err) {
    *out = (SimPurpose){str_dup(a, str_trim(p->question)), str_dup(a, str_trim(p->decision)),
                        str_dup(a, str_trim(p->assumptions))};
    const struct {
        const char *name;
        Str text;
        size_t max;
    } parts[] = {{"question", out->question, SIM_MAX_PURPOSE_CHARS},
                 {"decision", out->decision, SIM_MAX_PURPOSE_CHARS},
                 {"assumptions", out->assumptions, SIM_MAX_ASSUMPTIONS_CHARS}};
    StrList problems = {};
    for (size_t i = 0; i < COUNT_OF(parts); i++) {
        size_t n = utf8_count(parts[i].text);
        if (n == 0)
            list_push(a, &problems, str_fmt(a, "`%s` is empty", parts[i].name));
        else if (n > parts[i].max)
            list_push(a, &problems,
                      str_fmt(a, "`%s` has %zu characters, at most %zu are allowed", parts[i].name, n, parts[i].max));
    }
    if (!problems.len) return true;
    Str all = str_join(a, problems.items, problems.len, S("; "));
    return err_invalid_request(
        a, err,
        str_fmt(a,
                "every run says why it exists: %.*s. Give the `question` the run answers, the `decision` that depends "
                "on the answer, and the `assumptions` (load, fixation, material values, safety factor), each short. "
                "If no answer would change the design, the material or the print orientation, do not run it.",
                STR_ARG(all)));
}

static bool is_executable(Arena *a, Str path) {
    struct stat st;
    return !memchr(path.ptr, '\0', path.len) && stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode) &&
           (st.st_mode & 0111);
}

static bool check_program(Arena *a, const Simulator *e, Str bin, Str program, Err *err) {
    bool bare = program.len && !str_eq(program, S(".")) && !str_eq(program, S("..")) &&
                str_find_char(program, '/') < 0 && str_find_char(program, '\0') < 0;
    if (!bare) {
        Str example = e->programs.len ? e->programs.items[0] : S("ccx");
        Str parts[] = {S("`program` must be the bare name of a program, such as `"), example,
                       S("`, not a path. Call `simulator_info` to see the programs of `"), e->id, S("`.")};
        return err_invalid_request(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
    }
    if (!simulator_allows(e, program)) return err_program_not_allowed(a, err, e->id, program, &e->programs);
    if (is_executable(a, path_join(a, bin, program))) return true;
    StrList names = {}, in_bin = {};
    if (list_dir(a, bin, &names, nullptr)) {
        list_for(Str, name, &names) if (in_bin.len < PROGRAMS_LISTED && is_executable(a, path_join(a, bin, *name)))
            list_push(a, &in_bin, utf8_lossy(a, *name));
    }
    return err_program_not_found(a, err, e->id, program, &in_bin);
}

static bool check_cwd(Arena *a, Str cwd, Err *err) {
    if (!cwd.len || cwd.ptr[0] != '/') {
        Str parts[] = {S("`cwd` must be an absolute path, got `"), cwd, S("`.")};
        return err_invalid_request(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
    }
    if (str_find_char(cwd, '\0') >= 0 || !dir_exists(cwd)) {
        Str parts[] = {S("`cwd` `"), cwd,
                       S("` is not an existing folder. Create it first, or pass a folder that exists.")};
        return err_invalid_request(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
    }
    return true;
}

static bool check_timeout(Arena *a, double seconds, Err *err) {
    // Also refuses NaN, and what rounds to no time at all.
    if (seconds >= 5e-10 && seconds <= SIM_MAX_TIMEOUT_S) return true;
    Buf b = {};
    buf_fmt(&b, "`timeout` must be more than 0 s and at most %d s (24 h), got ", SIM_MAX_TIMEOUT_S);
    buf_f64(&b, seconds);
    buf_str(&b, S(" s."));
    return err_invalid_request(a, err, buf_take(&b, a));
}

// The warning a run of this simulator carries, or why it cannot run.
static bool check_status(Arena *a, const SimStore *s, const Simulator *e, Str *warning, Err *err) {
    SimStatus status;
    sim_status(a, s, e, &status);
    *warning = STR_NONE;
    switch (status.status) {
    case SIM_STATE_INSTALLED: return true;
    case SIM_STATE_NOT_INSTALLED: return err_not_installed(a, err, e->id, e->approx_size_mb);
    case SIM_STATE_BROKEN: return err_broken(a, err, e->id, status.broken.reason);
    case SIM_STATE_INSTALLING:
        return err_busy(a, err, e->id,
                        S("being installed, so a run cannot start yet; wait for the install to finish (the install "
                          "reports its progress)"));
    case SIM_STATE_OUTDATED:
        *warning = str_fmt(a,
                           "installed %.*s, catalog pins %.*s; reinstall with `install_simulator` and force=true to "
                           "use the pinned version",
                           STR_ARG(status.outdated.installed_version), STR_ARG(status.outdated.catalog_version));
        return true;
    }
    return true;
}

static void copy_map(Arena *a, const StrMap *from, StrMap *to) {
    *to = (StrMap){};
    list_for(StrPair, p, from) list_push(a, to, (StrPair){str_dup(a, p->key), str_dup(a, p->value)});
}

// The environment of an install, activated once. Activation runs the environment's scripts, outside the mutex.
static bool environment(SimRuns *r, Arena *a, Str id, Str installed_at, StrMap *out, Err *err) {
    lock(&r->mutex);
    for (Activated *e = r->envs; e; e = e->next) {
        if (str_eq(e->id, id) && str_eq(e->installed_at, installed_at)) {
            copy_map(a, &e->env, out);
            unlock(&r->mutex);
            return true;
        }
    }
    unlock(&r->mutex);
    if (!sim_activated_env(a, sim_env_dir(a, &r->store, id), out, err)) return false;
    Activated *made = xmalloc(sizeof *made);
    made->arena = arena_new();
    made->id = str_dup(made->arena, id);
    made->installed_at = str_dup(made->arena, installed_at);
    copy_map(made->arena, out, &made->env);
    lock(&r->mutex);
    for (Activated **at = &r->envs; *at;) {
        Activated *old = *at;
        if (str_eq(old->id, id)) {
            *at = old->next;
            arena_free(old->arena);
            free(old);
        } else {
            at = &old->next;
        }
    }
    made->next = r->envs;
    r->envs = made;
    unlock(&r->mutex);
    return true;
}

// A new run folder, so two runs can never share an id.
static bool create_run_dir(Arena *a, const SimStore *s, Str *id, Err *err) {
    for (int attempt = 0; attempt < 8; attempt++) {
        unsigned char x[6];
        random_bytes(x, sizeof x);
        *id = str_fmt(a, "run_%02x%02x%02x%02x%02x%02x", x[0], x[1], x[2], x[3], x[4], x[5]);
        Str dir = run_dir(a, s, *id);
        if (mkdir(str_c(a, dir), 0777) == 0) return true;
        if (errno != EEXIST) return err_io_at(a, err, dir, errno);
    }
    return fail(a, err, SIM_IO,
                "Cannot create a folder for a new run: no free run id after 8 tries. Check that the store directory "
                "is writable by this user.");
}

// The part of a start that is done while holding the gate: the parallel limit is counted across processes, and the
// count, the spawn and the first record are one step. On success `w` owns the process and the folder's lock.
static bool start_gated(SimRuns *r, Arena *a, const Simulator *e, const SimRunRequest *q, const StrMap *env,
                        RunRecord *record, Watch *w, Err *err) {
    const SimStore *s = &r->store;
    RunRecordList active;
    if (!running(a, s, true, &active, err)) return false;
    if (active.len >= r->max_parallel) {
        StrList ids = {};
        list_for(RunRecord, x, &active) list_push(a, &ids, x->id);
        return err_too_many_runs(a, err, r->max_parallel, &ids);
    }
    if (!create_run_dir(a, s, &record->id, err)) return false;
    Str dir = run_dir(a, s, record->id);
    int fds[2] = {-1, -1};
    static const char *const logs[] = {"stdout.log", "stderr.log"};
    bool ok = true;
    for (int i = 0; i < 2 && ok; i++) {
        Str path = run_file(a, s, record->id, logs[i]);
        fds[i] = open(str_c(a, path), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        ok = fds[i] >= 0 || err_io_at(a, err, dir, errno);
    }
    if (ok) {
        w->folder_fd = supervise_lock(a, s, record->id);
        ok = w->folder_fd >= 0 || err_io_at(a, err, dir, errno);
    }
    if (ok) {
        Str program = path_join(a, path_join(a, sim_env_dir(a, s, e->id), S("bin")), q->program);
        ProcSpec spec = {.cwd = q->cwd, .env = env, .in = FD_NULL, .out = fds[0], .err = fds[1], .own_group = true};
        list_push(a, &spec.argv, program);
        list_for(Str, arg, &q->args) list_push(a, &spec.argv, *arg);
        Err why = {};
        ok = proc_start(a, &spec, &w->proc, &why);
        if (!ok) err_io(a, err, str_fmt(a, "Cannot start `%.*s`", STR_ARG(program)), why.kind);
    }
    for (int i = 0; i < 2; i++)
        if (fds[i] >= 0) close(fds[i]);
    if (!ok) {
        remove_tree(a, dir, nullptr);
        return false;
    }
    w->started = mono_ms();
    record->pid = SOME(OptU32, (uint32_t)w->proc.pid);
    char state;
    uint64_t start;
    if (proc_stat(record->pid.v, &state, &start)) record->pid_start_time = SOME(OptU64, start);
    record->started_at = time_rfc3339_z(a, now_ms(), true);
    // Without a record the run cannot be found again, so it must not keep running.
    if (write_record(a, s, record, err)) return true;
    proc_close(&w->proc);
    return false;
}

bool sim_run_start(SimRuns *r, Arena *a, const SimRunRequest *q, RunRecord *out, Err *err) {
    const SimStore *s = &r->store;
    const Simulator *e = catalog_require(a, r->catalog, q->simulator, err);
    if (!e) return false;
    SimPurpose *purpose = NEW(a, SimPurpose);
    Str warning;
    if (!check_purpose(a, &q->purpose, purpose, err) || !check_status(a, s, e, &warning, err)) return false;
    Str bin = path_join(a, sim_env_dir(a, s, e->id), S("bin"));
    if (!check_program(a, e, bin, q->program, err) || !check_cwd(a, q->cwd, err) || !check_timeout(a, q->timeout, err))
        return false;

    int sim_fd = -1, gate = -1;
    Err why = {};
    LockResult locked = sim_lock(a, s, e->id, false, &sim_fd, &why);
    if (locked == LOCK_BUSY)
        return err_busy(a, err, e->id,
                        S("being installed or uninstalled, so a run cannot start now; wait for that to finish"));
    if (locked == LOCK_FAILED) {
        if (err) *err = why;
        return false;
    }
    Watch *w = xmalloc(sizeof *w);
    w->runs = r;
    w->arena = arena_new();
    w->sim_fd = sim_fd;
    w->folder_fd = -1;
    w->timeout_ms = (int64_t)ceil(q->timeout * 1000);

    SimReceipt receipt;
    bool found;
    StrMap env;
    bool ok = sim_receipt_read(a, sim_receipt_path(a, s, e->id), &found, &receipt, err) &&
              (found || err_not_installed(a, err, e->id, e->approx_size_mb)) &&
              environment(r, a, e->id, receipt.installed_at, &env, err) && sim_store_prepare(a, s, err);

    RunRecord record = {.simulator = str_dup(a, e->id),
                        .state = RUN_RUNNING,
                        .timeout_s = q->timeout,
                        .warning = warning,
                        .purpose = purpose};
    if (ok) {
        record.simulator_version = receipt.catalog_version;
        record.program = str_dup(a, q->program);
        list_for(Str, arg, &q->args) list_push(a, &record.args, str_dup(a, *arg));
        record.cwd = str_dup(a, q->cwd);
        scan(w->arena, record.cwd, &w->before);
        ok = runs_gate(a, s, &gate, err) && start_gated(r, a, e, q, &env, &record, w, err);
    }
    if (!ok) {
        if (gate >= 0) close(gate);
        if (w->folder_fd >= 0) close(w->folder_fd);
        close(sim_fd);
        arena_free(w->arena);
        free(w);
        return false;
    }
    type_copy(w->arena, &T_RUN_RECORD, &w->record, &record);

    Live *live = xmalloc(sizeof *live);
    memcpy(live->id, record.id.ptr, MIN(record.id.len, sizeof live->id - 1));
    live->wake = cancel_new();
    live->refs = 1;
    w->live = live;
    // Listed before the gate opens, so nobody sees the record of a run that is not listed yet.
    lock(&r->mutex);
    live->next = r->live;
    r->live = live;
    r->watchers++;
    unlock(&r->mutex);
    close(gate);
    thread_detach(thread_start("sim-run", watch, w));
    *out = record;
    return true;
}

// ---- waiting and cancelling -----------------------------------------------------------------------------------------

// The watched run with this id, with a reference for the caller. Under the mutex.
static Live *find_live(SimRuns *r, Str id) {
    for (Live *l = r->live; l; l = l->next) {
        if (str_eq(str_from(l->id), id)) {
            l->refs++;
            return l;
        }
    }
    return nullptr;
}

// Waits for the watcher to finish, at most until `ms` have passed or `cancel` fires. Under the mutex.
static void await(SimRuns *r, const Live *l, int64_t ms, Cancel *cancel) {
    int64_t deadline = mono_ms() + MAX(0, MIN(ms, INT64_MAX / 4));
    while (!l->finished && !cancel_fired(cancel)) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        cond_wait_ms(&r->changed, &r->mutex, cancel ? MIN(left, 50) : left);
    }
}

bool sim_run_wait(SimRuns *r, Arena *a, Str id, int64_t max_wait_ms, Cancel *cancel, RunView *out, Err *err) {
    if (!check_run_id(a, id, err)) return false;
    lock(&r->mutex);
    Live *l = find_live(r, id);
    if (l) {
        await(r, l, max_wait_ms, cancel);
        release(l);
    }
    unlock(&r->mutex);
    if (l) return sim_run_get(r, a, id, out, err);
    int64_t deadline = mono_ms() + MAX(0, MIN(max_wait_ms, INT64_MAX / 4));
    for (;;) {
        // Looked at in an arena of its own, so that a long wait does not pile up in the caller's.
        Arena *look = arena_new();
        RunRecord record;
        bool going = read_record(look, &r->store, id, &record, nullptr);
        if (going) {
            settle(look, &r->store, &record, false);
            going = record.state == RUN_RUNNING;
        }
        arena_free(look);
        int64_t left = deadline - mono_ms();
        if (!going || left <= 0) break;
        if (!cancel)
            sleep_ms(MIN(left, POLL_MS));
        else if (cancel_wait(cancel, MIN(left, POLL_MS)))
            break;
    }
    return sim_run_get(r, a, id, out, err);
}

// A run that this manager does not watch: another process's, or one left from before a restart.
static bool cancel_other(SimRuns *r, Arena *a, Str id, Err *err) {
    const SimStore *s = &r->store;
    RunRecord record;
    int gate = -1;
    if (!read_record(a, s, id, &record, err) || !runs_gate(a, s, &gate, err)) return false;
    bool ok = read_record(a, s, id, &record, err);
    if (ok) {
        settle(a, s, &record, true);
        if (record.state != RUN_RUNNING)
            ok = err_run_not_running(a, err, id, str_from(enum_name(&T_RUN_STATE, record.state)));
        else
            ok = sim_write_atomic(a, run_file(a, s, id, "cancel"), S(""), err);
    }
    close(gate);
    if (!ok) return false;

    if (owner_alive(&record)) {
        signal_group(record.pid.v, SIGTERM);
        if (!wait_gone(&record, KILL_GRACE_MS)) {
            signal_group(record.pid.v, SIGKILL);
            wait_gone(&record, 2000);
        }
    }
    // The watcher, if there is one, writes how it ended.
    for (int64_t deadline = mono_ms() + CANCEL_WAIT_MS; supervised(a, s, id) && mono_ms() < deadline;) sleep_ms(50);

    if (!runs_gate(a, s, &gate, err)) return false;
    ok = read_record(a, s, id, &record, err);
    // A final record is never overwritten.
    if (ok && record.state == RUN_RUNNING) {
        record.state = RUN_CANCELLED;
        record.ended_at = time_rfc3339_z(a, now_ms(), true);
        ok = write_record(a, s, &record, err);
    }
    close(gate);
    return ok;
}

bool sim_run_cancel(SimRuns *r, Arena *a, Str id, RunView *out, Err *err) {
    if (!check_run_id(a, id, err)) return false;
    lock(&r->mutex);
    Live *l = find_live(r, id);
    if (l) {
        if (!l->cancelled) {
            l->cancelled = true;
            cancel_fire(l->wake);
        }
        await(r, l, CANCEL_WAIT_MS, nullptr);
        release(l);
    }
    unlock(&r->mutex);
    if (!l && !cancel_other(r, a, id, err)) return false;
    return sim_run_get(r, a, id, out, err);
}
