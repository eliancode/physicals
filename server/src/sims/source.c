// Source builds, for engines on neither conda-forge nor PyPI (Elmer). The archive is downloaded into the package
// cache, checked against the catalog's SHA-256, unpacked into a build folder of the store and built with the
// catalog's commands in the activated environment, whose packages supply the compilers. The commands run directly,
// without a shell. The build folder goes when the build ends; its log stays beside the install record.
#include "codec/codec.h"
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define STEP_TIMEOUT_MS ((int64_t)3 * 60 * 60 * 1000)
#define TAIL_LINES 30
#define TAIL_BYTES (64 * 1024)
#define MAX_MEMBER_BYTES ((size_t)1 << 30)

static bool fetch_source(Arena *a, const SimStore *s, const SimSource *source, Cancel *cancel, Str *path, Err *err) {
    Str dir = path_join(a, sim_pkgs_dir(a, s), S("source"));
    Err why = {};
    if (!make_dirs(a, dir, 0777, &why)) return err_io_at(a, err, dir, why.kind);
    Str name = str_from_pos(source->url, (size_t)(str_rfind_char(source->url, '/') + 1));
    if (!rel_is_safe(name)) name = S("source");
    *path = path_join(a, dir, str_fmt(a, "%.*s-%.*s", STR_ARG(str_sub(source->sha256, 0, 12)), STR_ARG(name)));
    Download d = {.url = source->url, .sha256 = source->sha256, .dest = *path};
    HttpClient *client = http_client_new();
    Str got;
    bool ok = fetch_file(a, client, &d, (Meter){}, cancel, &got, &why);
    http_client_free(client);
    if (ok) return true;
    if (!str_is_some(got)) return err_download(a, err, why.msg);
    return err_download(a, err,
                        str_fmt(a, "%.*s has SHA-256 %.*s, but the catalog pins %.*s; nothing was built from it",
                                STR_ARG(source->url), STR_ARG(got), STR_ARG(source->sha256)));
}

// ---- unpacking ------------------------------------------------------------------------------------------------------

static bool bad_archive(Arena *a, Err *err, Str archive, Str why) {
    return err_download(a, err, str_fmt(a, "the archive %.*s %.*s", STR_ARG(archive), STR_ARG(why)));
}

static bool unzip_member(Arena *a, const Zip *zip, const ZipEntry *e, int root, Str archive, Err *err) {
    Str name = e->name;
    bool folder = str_ends(name, S("/"));
    while (str_ends(name, S("/"))) name = str_sub(name, 0, name.len - 1);
    while (str_starts(name, S("./"))) name = str_from_pos(name, 2);
    if (!rel_is_safe(name))
        return bad_archive(a, err, archive, str_fmt(a, "has an unsafe path `%.*s`", STR_ARG(e->name)));
    if (folder) return beneath_mkdir(a, root, name) || err_io_at(a, err, name, errno);
    Str data;
    Err why = {};
    if (!zip_read(a, zip, e, MAX_MEMBER_BYTES, &data, &why))
        return bad_archive(a, err, archive, str_fmt(a, "is damaged: %.*s", STR_ARG(why.msg)));
    int fd = beneath_create(a, root, name, e->mode ? e->mode & 0777 : 0644);
    bool ok = fd >= 0 && write_all(fd, data.ptr, data.len);
    ok = ok || err_io_at(a, err, name, errno);
    if (fd >= 0) close(fd);
    return ok;
}

static bool unzip(int file, Str archive, Str dest, Arena *a, Err *err) {
    Zip zip;
    Err why = {};
    if (!zip_open_fd(a, file, &zip, &why))
        return bad_archive(a, err, archive, str_fmt(a, "cannot be opened: %.*s", STR_ARG(why.msg)));
    int root = open(str_c(a, dest), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (root < 0) return err_io_at(a, err, dest, errno);
    bool ok = true;
    for (size_t i = 0; ok && i < zip.entries.len; i++) {
        Arena *scratch = arena_new();
        Err inner = {};
        ok = unzip_member(scratch, &zip, &zip.entries.items[i], root, archive, &inner);
        if (!ok) fail(a, err, inner.kind, "%.*s", STR_ARG(inner.msg));
        arena_free(scratch);
    }
    close(root);
    return ok;
}

// The source root is the one top-level folder when the archive has exactly one, else `dest`.
static bool unpack(Arena *a, Str archive, Str dest, Str *top, Err *err) {
    Err why = {};
    if (!make_dirs(a, dest, 0777, &why)) return err_io_at(a, err, dest, why.kind);
    Str lower = str_lower(a, archive);
    bool zip = str_ends(lower, S(".zip"));
    if (!zip && !str_ends(lower, S(".tar.gz")) && !str_ends(lower, S(".tgz")))
        return bad_archive(a, err, archive, S("is not a .tar.gz, .tgz or .zip"));
    int file = open(str_c(a, archive), O_RDONLY | O_CLOEXEC);
    if (file < 0) return err_io_at(a, err, archive, errno);
    bool ok;
    if (zip) {
        ok = unzip(file, archive, dest, a, err);
    } else {
        off_t size = lseek(file, 0, SEEK_END);
        ok = tar_extract(a, reader_gzip(a, reader_file(a, file, 0, size < 0 ? 0 : (uint64_t)size)), dest, &why) ||
             bad_archive(a, err, archive, str_fmt(a, "could not be unpacked: %.*s", STR_ARG(why.msg)));
    }
    close(file);
    if (!ok) return false;
    StrList names;
    if (!list_dir(a, dest, &names, &why)) return err_io_at(a, err, dest, why.kind);
    *top = dest;
    if (names.len == 1 && dir_exists(path_join(a, dest, names.items[0]))) *top = path_join(a, dest, names.items[0]);
    return true;
}

// ---- building -------------------------------------------------------------------------------------------------------

static Str log_tail(Arena *a, int log) {
    off_t size = lseek(log, 0, SEEK_END);
    if (size <= 0) return S("");
    off_t from = size > TAIL_BYTES ? size - TAIL_BYTES : 0;
    char *text = arena_alloc(a, (size_t)(size - from));
    ssize_t n = pread(log, text, (size_t)(size - from), from);
    if (n <= 0) return S("");
    return tail_lines(utf8_lossy(a, (Str){text, (size_t)n}), TAIL_LINES);
}

static int jobs_count(void) {
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) != 0) return 2;
    return CPU_COUNT(&set);
}

typedef struct Build {
    const Simulator *e;
    Str src, dir, prefix, log_path;
    const StrMap *env;
    int log;
    Cancel *cancel;
} Build;

static bool run_step(Arena *a, const Build *b, size_t step, const StrList *words, Err *err) {
    ProcSpec spec = {.cwd = b->dir,
                     .env = b->env,
                     .in = FD_NULL,
                     .out = b->log,
                     .err = b->log,
                     .own_group = true,
                     .die_with_parent = true};
    Str jobs = str_fmt(a, "%d", jobs_count());
    list_for(Str, word, words) {
        Str w = str_replace(a, *word, S("{src}"), b->src);
        w = str_replace(a, w, S("{build}"), b->dir);
        w = str_replace(a, w, S("{prefix}"), b->prefix);
        list_push(a, &spec.argv, str_replace(a, w, S("{jobs}"), jobs));
    }
    Str line = str_join(a, spec.argv.items, spec.argv.len, S(" "));
    Str header = str_fmt(a, "\n==> step %zu: %.*s\n", step, STR_ARG(line));
    if (!write_all(b->log, header.ptr, header.len)) return err_io_at(a, err, b->log_path, errno);
    if (!spec.argv.len) return err_build(a, err, b->e->id, step, line, S("the step is empty"), b->log_path);
    // The environment's own tools come first, so `cmake` is the one conda installed.
    Str in_env = path_join(a, path_join(a, b->prefix, S("bin")), spec.argv.items[0]);
    if (file_exists(in_env)) spec.argv.items[0] = in_env;
    Proc proc;
    Err why = {};
    if (!proc_start(a, &spec, &proc, &why)) {
        Str reason =
            str_fmt(a, "cannot start `%.*s`: %.*s", STR_ARG(spec.argv.items[0]), STR_ARG(os_error(a, why.kind)));
        return err_build(a, err, b->e->id, step, line, reason, b->log_path);
    }
    bool ended = proc_wait(&proc, STEP_TIMEOUT_MS, b->cancel);
    if (!ended) proc_signal(&proc, SIGKILL);
    proc_close(&proc);
    if (!ended) {
        Str reason = cancel_fired(b->cancel) ? S("the build was cancelled")
                                             : S("the step ran for more than 3 hours and was stopped");
        return err_build(a, err, b->e->id, step, line, reason, b->log_path);
    }
    if (WIFEXITED(proc.status) && WEXITSTATUS(proc.status) == 0) return true;
    return err_build(a, err, b->e->id, step, line, log_tail(a, b->log), b->log_path);
}

static bool run_steps(Arena *a, Build *b, const SimStore *s, Err *err) {
    b->log_path = sim_build_log_path(a, s, b->e->id);
    Err why = {};
    if (!make_dirs(a, path_dir(b->log_path), 0777, &why)) return err_io_at(a, err, b->log_path, why.kind);
    b->log = open(str_c(a, b->log_path), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (b->log < 0) return err_io_at(a, err, b->log_path, errno);
    bool ok = true;
    for (size_t i = 0; ok && i < b->e->source->build.len; i++)
        ok = run_step(a, b, i + 1, &b->e->source->build.items[i], err);
    close(b->log);
    return ok;
}

bool source_build(Arena *a, const SimStore *s, const Simulator *e, Str prefix, const StrMap *env, Cancel *cancel,
                  SimPackage *line, Err *err) {
    Str archive = STR_NONE;
    if (!fetch_source(a, s, e->source, cancel, &archive, err)) return false;
    Str work = path_join(a, path_join(a, s->root, S("build")), e->id);
    Err why = {};
    if (!remove_tree(a, work, &why)) return err_io_at(a, err, work, why.kind);
    Build b = {
        .e = e, .dir = path_join(a, work, S("build")), .prefix = prefix, .env = env, .log = -1, .cancel = cancel};
    bool ok = unpack(a, archive, path_join(a, work, S("src")), &b.src, err);
    if (ok && !make_dirs(a, b.dir, 0777, &why)) ok = err_io_at(a, err, b.dir, why.kind);
    ok = ok && run_steps(a, &b, s, err);
    remove_tree(a, work, nullptr);
    if (ok) *line = (SimPackage){e->id, e->version, S("source"), e->source->url, e->source->sha256};
    return ok;
}
