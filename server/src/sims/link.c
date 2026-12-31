// Linking unpacked packages into an environment as rattler does it: hard links to the cache, new files where the
// prefix is replaced, noarch python packages moved to the interpreter's folders, clobbered paths set aside, and a
// conda-meta record per package.
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#define MAX_FILE_BYTES ((size_t)1 << 30) // of a file whose placeholder is replaced
#define MAX_SHEBANG_PATH 125

// ---- order ----------------------------------------------------------------------------------------------------------

typedef struct Edge {
    size_t from, to;
} Edge;
typedef struct Graph {
    const Package **of; // by name
    size_t n;
    LIST(size_t) * deps; // of each package, the packages it needs, in the order of its `depends`
    LIST(Edge) broken;
    bool *visited;
    LIST(size_t) path;
} Graph;

static int by_name(const void *x, const void *y) {
    return str_cmp((*(const Package *const *)x)->name, (*(const Package *const *)y)->name);
}

static int by_index(const void *x, const void *y) {
    size_t a = *(const size_t *)x, b = *(const size_t *)y;
    return a < b ? -1 : a > b;
}

static bool is_broken(const Graph *g, size_t from, size_t to) {
    list_for(Edge, e, &g->broken) if (e->from == from && e->to == to) return true;
    return false;
}

// Cuts one edge of a cycle: the one leaving a noarch package when there is such, else the last.
static void break_cycle(Arena *a, Graph *g, const size_t *cycle, size_t n) {
    for (size_t i = 0; i < n; i++) {
        size_t p = cycle[i], q = cycle[(i + 1) % n];
        bool p_plain = !str_is_some(g->of[p]->noarch), q_plain = !str_is_some(g->of[q]->noarch);
        if (p_plain && !q_plain) {
            list_push(a, &g->broken, (Edge){p, q});
            return;
        }
        if ((!p_plain && q_plain) || i == n - 1) {
            list_push(a, &g->broken, (Edge){q, p});
            return;
        }
    }
}

static void find_cycles(Arena *a, Graph *g, size_t node) {
    for (size_t i = 0; i < g->path.len; i++)
        if (g->path.items[i] == node) {
            break_cycle(a, g, g->path.items + i, g->path.len - i);
            return;
        }
    if (g->visited[node]) return;
    g->visited[node] = true;
    list_push(a, &g->path, node);
    list_for(size_t, dep, &g->deps[node]) find_cycles(a, g, *dep);
    g->path.len--;
}

typedef struct Action {
    size_t node;
    bool link;
} Action;
typedef LIST(Action) Actions;

static void visit(Arena *a, Graph *g, Actions *stack, PackageRefs *out) {
    while (stack->len) {
        Action next = stack->items[--stack->len];
        if (next.link) {
            list_push(a, out, g->of[next.node]);
            continue;
        }
        if (g->visited[next.node]) continue;
        g->visited[next.node] = true;
        list_push(a, stack, (Action){next.node, true});
        LIST(size_t) deps = {};
        list_for(size_t, dep, &g->deps[next.node]) if (!is_broken(g, next.node, *dep)) list_push(a, &deps, *dep);
        if (deps.len) qsort(deps.items, deps.len, sizeof *deps.items, by_index);
        list_for(size_t, dep, &deps) list_push(a, stack, (Action){*dep, false});
    }
}

void packages_sort(Arena *a, const PackageList *packages, PackageRefs *out) {
    *out = (PackageRefs){};
    Graph g = {.n = packages->len};
    g.of = NEW_N(a, const Package *, g.n);
    for (size_t i = 0; i < g.n; i++) g.of[i] = &packages->items[i];
    if (g.n) qsort(g.of, g.n, sizeof *g.of, by_name); // from here on an index order is a name order
    Index *names = index_new(a, g.n);
    for (size_t i = 0; i < g.n; i++) index_put(names, g.of[i]->name, i);
    g.deps = arena_array(a, g.n, sizeof *g.deps);
    g.visited = NEW_N(a, bool, g.n);
    for (size_t i = 0; i < g.n; i++) list_for(Str, spec, &g.of[i]->depends) {
            size_t end = 0, to;
            while (end < spec->len && !strchr(" \t=<>!~[(", spec->ptr[end])) end++;
            if (index_get(names, str_lower(a, str_sub(*spec, 0, end)), &to)) list_push(a, &g.deps[i], to);
        }
    for (size_t i = 0; i < g.n; i++)
        if (!g.visited[i]) find_cycles(a, &g, i);
    // Start at the packages nothing needs, then take what is left (a cycle without a way in).
    bool *needed = NEW_N(a, bool, g.n);
    for (size_t i = 0; i < g.n; i++) list_for(size_t, dep, &g.deps[i]) if (!is_broken(&g, i, *dep)) needed[*dep] = true;
    memset(g.visited, 0, g.n * sizeof *g.visited);
    Actions stack = {};
    for (size_t i = 0; i < g.n; i++)
        if (!needed[i]) list_push(a, &stack, (Action){i, false});
    while (out->len < g.n) {
        visit(a, &g, &stack, out);
        for (size_t i = 0; i < g.n; i++)
            if (!g.visited[i]) list_push(a, &stack, (Action){i, false});
        if (!stack.len) break;
    }
}

// ---- what goes where ------------------------------------------------------------------------------------------------

typedef struct Python {
    bool present;
    Str version; // "3.12"
    Str site_packages;
} Python;

// One line of conda-meta's paths_data.
typedef struct Linked {
    Str path, original, sha256, sha256_in_prefix, file_mode, placeholder;
    const char *type;
    bool no_link;
    OptU64 size;
} Linked;
typedef LIST(Linked) LinkedList;

typedef struct Unpacked {
    const Package *package;
    Str dir;
    PathList paths;
    Str *targets; // of each path, where it goes before clobbering
} Unpacked;

typedef struct Link {
    Arena *a;
    Str prefix;
    int root; // of the environment
    Python python;
    Index *owners; // path -> the last package that has it
    Cancel *cancel;
} Link;

static bool link_error(Link *l, Err *err, const Package *p, Str path, Str why) {
    return fail(l->a, err, SIM_DOWNLOAD, "failed to link %.*s: failed to link '%.*s': %.*s", STR_ARG(p->fn),
                STR_ARG(path), STR_ARG(why));
}

static bool link_errno(Link *l, Err *err, const Package *p, Str path) {
    return link_error(l, err, p, path, os_error(l->a, errno));
}

static bool find_python(Arena *a, const PackageList *packages, Python *out, Err *err) {
    *out = (Python){};
    list_for(Package, p, packages) {
        if (!str_eq(p->name, S("python"))) continue;
        Str major, rest, minor;
        str_cut(p->version, S("."), &major, &rest);
        str_cut(rest, S("."), &minor, &rest);
        if (!minor.len) return fail(a, err, SIM_DOWNLOAD, "the python package has no major and minor version");
        out->present = true;
        out->version = str_fmt(a, "%.*s.%.*s", STR_ARG(major), STR_ARG(minor));
        out->site_packages = str_is_some(p->site_packages) ? p->site_packages
#ifdef _WIN32
                                                           : S(SITE_PACKAGES);
#else
                                                           : str_fmt(a, "lib/python%.*s/site-packages",
                                                                     STR_ARG(out->version));
#endif
        if (!rel_is_safe(out->site_packages))
            return fail(a, err, SIM_DOWNLOAD, "the python package puts site-packages outside the environment");
    }
    return true;
}

static Str target_of(Link *l, const Package *p, Str path) {
    if (!str_eq(p->noarch, S("python"))) return path;
    if (str_starts(path, S("site-packages/"))) return path_join(l->a, l->python.site_packages, str_from_pos(path, 14));
    if (str_starts(path, S("python-scripts/")))
        return str_fmt(l->a, ENV_SCRIPTS "%.*s", STR_ARG(str_from_pos(path, 15)));
    return path;
}

// ---- one file -------------------------------------------------------------------------------------------------------

static Str hash_of(Arena *a, int fd) {
    Sha256 s;
    sha256_init(&s);
    char chunk[1 << 15];
    ssize_t n;
    off_t at = 0;
    while ((n = pread(fd, chunk, sizeof chunk, at)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) sha256_add(&s, chunk, (size_t)n), at += n;
    if (n < 0) return STR_NONE;
    uint8_t digest[32];
    sha256_end(&s, digest);
    return hex_encode(a, digest, sizeof digest);
}

// Reads a whole file of the package. The caller frees the buffer.
static bool read_source(int fd, Buf *out) {
    for (;;) {
        buf_reserve(out, 1 << 16);
        ssize_t n = read(fd, out->ptr + out->len, out->cap - out->len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (!n) return true;
        out->len += (size_t)n;
        if (out->len > MAX_FILE_BYTES) {
            errno = EFBIG;
            return false;
        }
    }
}

// A copy with the source's mode and time.
static bool copy_file(Link *l, int from, const struct stat *st, Str target) {
    int to = beneath_create(l->a, l->root, target, st->st_mode & 0777);
    if (to < 0) return false;
    char chunk[1 << 15];
    ssize_t n;
    bool ok = true;
    while (ok && ((n = read(from, chunk, sizeof chunk)) > 0 || (n < 0 && errno == EINTR)))
        if (n > 0) ok = write_all(to, chunk, (size_t)n);
    ok = ok && n == 0;
    struct timespec times[2] = {st->st_mtim, st->st_mtim};
    ok = ok && futimens(to, times) == 0;
    int failed = errno;
    close(to);
    errno = failed;
    return ok;
}

#if defined(__APPLE__) && defined(__aarch64__)
#define NEEDS_SIGNATURE
#define SIGN_TIMEOUT_MS (60 * 1000)

// A program or library, for one processor or for several. A Java class starts like the latter, with a larger number
// after it.
static bool is_mach_o(Str data) {
    return data.len > 8 && (memcmp(data.ptr, "\xcf\xfa\xed\xfe", 4) == 0 ||
                            (memcmp(data.ptr, "\xca\xfe\xba\xbe\0\0\0", 7) == 0 && data.ptr[7] < 32));
}

// An Apple processor runs nothing whose signature does not fit its bytes. What was changed is signed again as rattler
// does it: without an identity, on this computer only. The signature is part of the file, so its hash and size change.
static bool sign_again(Link *l, const Unpacked *u, const PathEntry *e, Str target, Str *digest, uint64_t *size,
                       Err *err) {
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true};
    static const char *const words[] = {"/usr/bin/codesign", "--sign", "-", "--force",
                                        "--preserve-metadata=entitlements"};
    for (size_t i = 0; i < COUNT_OF(words); i++) list_push(l->a, &spec.argv, str_from(words[i]));
    list_push(l->a, &spec.argv, path_join(l->a, l->prefix, target));
    int before = beneath_open(l->a, l->root, target, O_RDONLY);
    struct stat st;
    bool ok = before >= 0 && fstat(before, &st) == 0;
    if (before >= 0) close(before);
    if (!ok) return link_errno(l, err, u->package, e->path);
    ProcResult r = {};
    Err why = {};
    if (!proc_run(l->a, spec, (ProcLimits){.timeout_ms = SIGN_TIMEOUT_MS, .cancel = l->cancel}, &r, &why))
        return link_error(l, err, u->package, e->path, why.msg);
    if (r.exit_code != 0)
        return link_error(l, err, u->package, e->path,
                          str_fmt(l->a, "codesign failed: %.*s", STR_ARG(str_trim(utf8_lossy(l->a, r.err)))));
    int fd = beneath_open(l->a, l->root, target, O_RDONLY);
    struct timespec times[2] = {st.st_mtim, st.st_mtim};
    ok = fd >= 0 && fstat(fd, &st) == 0 && futimens(fd, times) == 0;
    if (ok) *digest = hash_of(l->a, fd);
    ok = ok && str_is_some(*digest);
    *size = ok ? (uint64_t)st.st_size : 0;
    ok = ok || link_errno(l, err, u->package, e->path);
    if (fd >= 0) close(fd);
    return ok;
}
#endif

// A new file with the placeholder replaced by the environment's folder.
static bool write_patched(Link *l, const Unpacked *u, int from, const struct stat *st, const PathEntry *e, Str target,
                          OptI64 build_time, Linked *out, Err *err) {
    Buf source = {}, patched = {};
    bool ok = read_source(from, &source) || link_errno(l, err, u->package, e->path);
    Err why = {};
    if (ok && !prefix_replace(l->a, buf_view(&source), e->binary, e->placeholder, l->prefix, &patched, &why))
        ok = link_error(l, err, u->package, e->path, why.msg);
    if (ok) {
        int to = beneath_create(l->a, l->root, target, st->st_mode & 0777);
        ok = to >= 0 && write_all(to, patched.ptr, patched.len);
        if (ok) {
            struct timespec time = {.tv_sec = build_time.v};
            if (!build_time.has) clock_gettime(CLOCK_REALTIME, &time);
            struct timespec times[2] = {time, time};
            ok = futimens(to, times) == 0;
        }
        ok = ok || link_errno(l, err, u->package, e->path);
        if (to >= 0) close(to);
    }
    Str digest = STR_NONE;
    uint64_t size = patched.len;
#ifdef NEEDS_SIGNATURE
    if (ok && e->binary && is_mach_o(buf_view(&patched))) ok = sign_again(l, u, e, target, &digest, &size, err);
#endif
    if (ok) {
        if (!str_is_some(digest)) digest = sha256_hex(l->a, buf_view(&patched));
        if (!str_eq(digest, e->sha256)) out->sha256_in_prefix = digest;
        out->size = SOME(OptU64, size);
        out->file_mode = e->binary ? S("binary") : S("text");
        out->placeholder = e->placeholder;
    }
    buf_free(&source);
    buf_free(&patched);
    return ok;
}

// A symbolic link with the same target, even one that points outside; nothing is ever written through it.
static bool make_symlink(Link *l, Str target, const char *points_to, const struct stat *st) {
    Str name;
    int parent = beneath_parent(l->a, l->root, target, &name);
    if (parent < 0) return false;
    struct timespec times[2] = {st->st_mtim, st->st_mtim};
    bool ok = (unlinkat(parent, name.ptr, 0) == 0 || errno == ENOENT) && symlinkat(points_to, parent, name.ptr) == 0 &&
              utimensat(parent, name.ptr, times, AT_SYMLINK_NOFOLLOW) == 0;
    int failed = errno;
    close(parent);
    errno = failed;
    return ok;
}

static bool make_hardlink(Link *l, int from_dir, const char *from_name, Str target) {
    Str name;
    int parent = beneath_parent(l->a, l->root, target, &name);
    if (parent < 0) return false;
    bool ok = (unlinkat(parent, name.ptr, 0) == 0 || errno == ENOENT) &&
              linkat(from_dir, from_name, parent, name.ptr, 0) == 0;
    int failed = errno;
    close(parent);
    errno = failed;
    return ok;
}

// Links one listed path. `skipped`: the package lists a symbolic link it does not have.
static bool link_path(Link *l, const Unpacked *u, int source_root, const PathEntry *e, Str target, OptI64 build_time,
                      Linked *out, bool *skipped, Err *err) {
    *skipped = false;
    out->no_link = e->no_link;
    out->sha256 = e->sha256;
    out->size = e->size;
    if (e->type == PATH_DIRECTORY) {
        out->type = "directory";
        out->sha256 = STR_NONE;
        out->size = (OptU64){};
        return beneath_mkdir(l->a, l->root, target) || link_errno(l, err, u->package, e->path);
    }
    out->type = e->type == PATH_SOFTLINK ? "softlink" : "hardlink";
    Str name;
    ptrdiff_t slash = str_rfind_char(e->path, '/');
    Str dir = slash < 0 ? STR_NONE : str_sub(e->path, 0, (size_t)slash);
    name = str_dup(l->a, str_from_pos(e->path, (size_t)(slash + 1)));
    int from_dir = beneath_open(l->a, source_root, dir, O_PATH | O_DIRECTORY);
    struct stat st;
    if (from_dir < 0 || fstatat(from_dir, name.ptr, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        bool missing = errno == ENOENT;
        int failed = errno;
        if (from_dir >= 0) close(from_dir);
        errno = failed;
        if (missing && e->type == PATH_SOFTLINK) return *skipped = true;
        return link_errno(l, err, u->package, e->path);
    }
    bool ok = true;
    char points_to[4096];
    if (e->type == PATH_SOFTLINK && !str_is_some(e->placeholder)) {
        ssize_t n = readlinkat(from_dir, name.ptr, points_to, sizeof points_to - 1);
        if (n < 0) {
            ok = link_errno(l, err, u->package, e->path);
        } else if (!e->no_link) {
            points_to[n] = 0;
            ok = make_symlink(l, target, points_to, &st) || link_errno(l, err, u->package, e->path);
            if (!out->size.has) out->size = SOME(OptU64, (uint64_t)n);
        } else {
            // Copied: what it points to, when that is inside the package, else the link itself.
            int from = beneath_open(l->a, source_root, e->path, O_RDONLY);
            struct stat behind;
            if (from >= 0 && fstat(from, &behind) == 0 && S_ISREG(behind.st_mode)) {
                ok = copy_file(l, from, &behind, target) || link_errno(l, err, u->package, e->path);
                if (!out->size.has) out->size = SOME(OptU64, (uint64_t)behind.st_size);
            } else {
                points_to[n] = 0;
                ok = make_symlink(l, target, points_to, &st) || link_errno(l, err, u->package, e->path);
                if (!out->size.has) out->size = SOME(OptU64, (uint64_t)n);
            }
            if (from >= 0) close(from);
        }
        close(from_dir);
        return ok;
    }
    bool patch = str_is_some(e->placeholder);
#ifdef _WIN32
    // As conda: libraries are found by PATH there, never by a path inside a binary.
    patch = patch && !e->binary;
#endif
    bool linked = !patch && !e->no_link && make_hardlink(l, from_dir, name.ptr, target);
    close(from_dir);
    int from = -1;
    if (!linked || !str_is_some(e->sha256) || !out->size.has) {
        from = beneath_open(l->a, source_root, e->path, O_RDONLY);
        if (from < 0 || fstat(from, &st) != 0 || !S_ISREG(st.st_mode)) {
            if (from >= 0) close(from);
            return link_error(l, err, u->package, e->path, S("the source is not a file of the package"));
        }
    }
    if (patch) {
        out->size = (OptU64){};
        ok = write_patched(l, u, from, &st, e, target, build_time, out, err);
    } else {
        if (!linked) ok = copy_file(l, from, &st, target) || link_errno(l, err, u->package, e->path);
        if (ok && !str_is_some(e->sha256)) {
            out->sha256_in_prefix = hash_of(l->a, from);
            ok = str_is_some(out->sha256_in_prefix) || link_errno(l, err, u->package, e->path);
        }
        if (ok && !out->size.has) out->size = SOME(OptU64, (uint64_t)st.st_size);
    }
    if (from >= 0) close(from);
    return ok;
}

// ---- noarch python entry points -------------------------------------------------------------------------------------

static bool write_entry_point(Link *l, const Package *p, Str spec, LinkedList *out, Err *err) {
    Str command, target, module, function;
    if (!str_cut(spec, S("="), &command, &target) || !str_cut(target, S(":"), &module, &function))
        return link_error(l, err, p, spec, S("it is not an entry point"));
    command = str_trim(command);
    module = str_trim(module);
    function = str_trim(function);
    if (!rel_is_safe(command) || str_find_char(command, '/') >= 0)
        return link_error(l, err, p, spec, S("the command of the entry point is not a file name"));
#ifdef _WIN32
    Str python = env_python(l->a, l->prefix);
#else
    Str python = str_fmt(l->a, "%.*s/bin/python%.*s", STR_ARG(l->prefix), STR_ARG(l->python.version));
#endif
    Str shebang = python.len > MAX_SHEBANG_PATH || str_find_char(python, ' ') >= 0
                      ? str_fmt(l->a, "#!/bin/sh\n'''exec' \"%.*s\" \"$0\" \"$@\" #'''", STR_ARG(python))
                      : str_fmt(l->a, "#!%.*s", STR_ARG(python));
    Str import_name, rest;
    str_cut(function, S("."), &import_name, &rest);
    Str script = str_fmt(l->a,
                         "%.*s\n"
                         "# -*- coding: utf-8 -*-\n"
                         "import re\n"
                         "import sys\n\n"
                         "from %.*s import %.*s\n\n"
                         "if __name__ == '__main__':\n"
                         "\tsys.argv[0] = re.sub(r'(-script\\.pyw?|\\.exe)?$', '', sys.argv[0])\n"
                         "\tsys.exit(%.*s())\n",
                         STR_ARG(shebang), STR_ARG(module), STR_ARG(import_name), STR_ARG(function));
    Str path = str_fmt(l->a, ENV_SCRIPTS "%.*s" SCRIPT_END, STR_ARG(command));
    int fd = beneath_create(l->a, l->root, path, 0775);
    bool ok = fd >= 0 && write_all(fd, script.ptr, script.len);
    ok = ok || link_errno(l, err, p, path);
    if (fd >= 0) close(fd);
    if (ok)
        list_push(l->a, out,
                  (Linked){.path = path,
                           .type = *SCRIPT_END ? "windows_python_entry_point_script" : "unix_python_entry_point",
                           .sha256 = sha256_hex(l->a, script),
                           .size = SOME(OptU64, script.len)});
    return ok;
}

static bool entry_points(Link *l, const Unpacked *u, LinkedList *out, Err *err) {
    Str path = path_join(l->a, u->dir, S("info/link.json")), text;
    Err why = {};
    if (!file_read(l->a, path, 1 << 20, &text, &why)) return why.kind == ENOENT || err_io_at(l->a, err, path, why.kind);
    Json root;
    if (!json_parse(l->a, text, &root, &why)) return link_error(l, err, u->package, S("info/link.json"), why.msg);
    const Json *list = json_get(json_get(&root, "noarch"), "entry_points");
    for (size_t i = 0; i < json_len(list); i++)
        if (!write_entry_point(l, u->package, json_str(json_at(list, i)), out, err)) return false;
    return true;
}

// ---- one package ----------------------------------------------------------------------------------------------------

// Paths compare one component at a time, so "a/b" comes before "a-c".
static int path_compare(Str x, Str y) {
    size_t n = MIN(x.len, y.len);
    for (size_t i = 0; i < n; i++) {
        int a = x.ptr[i] == '/' ? 0 : (unsigned char)x.ptr[i];
        int b = y.ptr[i] == '/' ? 0 : (unsigned char)y.ptr[i];
        if (a != b) return a < b ? -1 : 1;
    }
    return x.len < y.len ? -1 : x.len > y.len;
}

static int by_path(const void *x, const void *y) {
    return path_compare(((const Linked *)x)->path, ((const Linked *)y)->path);
}

static bool write_record(Link *l, const Unpacked *u, LinkedList *linked, Err *err) {
    Arena *a = l->a;
    if (linked->len) qsort(linked->items, linked->len, sizeof *linked->items, by_path);
    Json files = json_arr(), paths = json_arr();
    list_for(Linked, p, linked) {
        json_push(a, &files, json_from_str(p->path));
        Json one = json_obj();
        json_set(a, &one, "_path", json_from_str(p->path));
        if (str_is_some(p->original)) json_set(a, &one, "original_path", json_from_str(p->original));
        json_set(a, &one, "path_type", json_lit(p->type));
        if (p->no_link) json_set(a, &one, "no_link", json_from_bool(true));
        if (str_is_some(p->sha256)) json_set(a, &one, "sha256", json_from_str(p->sha256));
        if (str_is_some(p->sha256_in_prefix)) json_set(a, &one, "sha256_in_prefix", json_from_str(p->sha256_in_prefix));
        if (p->size.has) json_set(a, &one, "size_in_bytes", json_from_u64(p->size.v));
        if (str_is_some(p->file_mode)) json_set(a, &one, "file_mode", json_from_str(p->file_mode));
        if (str_is_some(p->placeholder)) json_set(a, &one, "prefix_placeholder", json_from_str(p->placeholder));
        json_push(a, &paths, one);
    }
    Json record = json_copy(a, u->package->record);
    json_set(a, &record, "extracted_package_dir", json_from_str(u->dir));
    json_set(a, &record, "requested_specs", json_arr());
    json_set(a, &record, "files", files);
    Json data = json_obj();
    json_set(a, &data, "paths_version", json_from_u64(1));
    json_set(a, &data, "paths", paths);
    json_set(a, &record, "paths_data", data);
    Json link = json_obj();
    json_set(a, &link, "source", json_from_str(u->dir));
    json_set(a, &link, "type", json_from_u64(1));
    json_set(a, &record, "link", link);
    Str text = json_text_pretty(a, &record);
    Str path = str_fmt(a, "conda-meta/%.*s.json", STR_ARG(package_dir_name(a, u->package)));
    int fd = beneath_create(a, l->root, path, 0600);
    bool ok = fd >= 0 && write_all(fd, text.ptr, text.len);
    ok = ok || link_errno(l, err, u->package, path);
    if (fd >= 0) close(fd);
    return ok;
}

// The time of files with a replaced prefix: a second after the package was built, so it is the same on every install.
static OptI64 build_time(Arena *a, const Unpacked *u) {
    struct stat st;
    if (stat(str_c(a, path_join(a, u->dir, S("info/about.json"))), &st) != 0) return (OptI64){};
    return SOME(OptI64, st.st_mtim.tv_sec + 1);
}

static bool link_package(Link *l, const Unpacked *u, size_t index, Err *err) {
    int source = open(str_c(l->a, u->dir), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (source < 0) return err_io_at(l->a, err, u->dir, errno);
    OptI64 time = build_time(l->a, u);
    LinkedList linked = {};
    bool ok = true;
    for (size_t i = 0; ok && i < u->paths.len; i++) {
        const PathEntry *e = &u->paths.items[i];
        if (cancel_fired(l->cancel)) {
            ok = fail(l->a, err, SIM_DOWNLOAD, "linking was cancelled");
            break;
        }
        Linked one = {};
        Str target = u->targets[i];
        size_t owner;
        if (e->type != PATH_DIRECTORY && index_get(l->owners, target, &owner) && owner != index) {
            one.original = target;
            target = str_fmt(l->a, "__clobbers__/%.*s/%.*s", STR_ARG(u->package->name), STR_ARG(target));
        }
        one.path = target;
        bool skipped;
        ok = link_path(l, u, source, e, target, time, &one, &skipped, err);
        if (ok && !skipped) list_push(l->a, &linked, one);
    }
    close(source);
    if (ok && str_eq(u->package->noarch, S("python"))) ok = entry_points(l, u, &linked, err);
    return ok && write_record(l, u, &linked, err);
}

// ---- the environment ------------------------------------------------------------------------------------------------

static bool prepare(Link *l, Err *err) {
    static const char tag[] = "Signature: 8a477f597d28d172789f06886806bc55\n"
                              "# This file is a cache directory tag created by rattler.\n"
                              "# For information about cache directory tags, see:\n"
                              "#\thttps://bford.info/cachedir/\n";
    Err why = {};
    if (!make_dirs(l->a, l->prefix, 0777, &why)) return err_io_at(l->a, err, l->prefix, why.kind);
    l->root = open(str_c(l->a, l->prefix), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (l->root < 0) return err_io_at(l->a, err, l->prefix, errno);
    const struct {
        Str path, text;
    } files[] = {{S("CACHEDIR.TAG"), {tag, sizeof tag - 1}}, {S("conda-meta/history"), S("")}};
    for (size_t i = 0; i < COUNT_OF(files); i++) {
        int fd = beneath_create(l->a, l->root, files[i].path, 0644);
        bool ok = fd >= 0 && write_all(fd, files[i].text.ptr, files[i].text.len);
        int failed = errno;
        if (fd >= 0) close(fd);
        if (!ok) return err_io_at(l->a, err, path_join(l->a, l->prefix, files[i].path), failed);
    }
    return true;
}

bool link_environment(Arena *a, Str pkgs, const PackageList *packages, Str prefix, LinkedFn linked, void *ctx,
                      Cancel *cancel, Err *err) {
    Link l = {.a = a, .prefix = prefix, .root = -1, .cancel = cancel};
    if (!find_python(a, packages, &l.python, err)) return false;
    PackageRefs order;
    packages_sort(a, packages, &order);
    Unpacked *unpacked = NEW_N(a, Unpacked, order.len);
    size_t total = 0;
    for (size_t i = 0; i < order.len; i++) {
        Unpacked *u = &unpacked[i];
        u->package = order.items[i];
        u->dir = path_join(a, pkgs, package_dir_name(a, u->package));
        if (str_eq(u->package->noarch, S("python")) && !l.python.present)
            return fail(a, err, SIM_DOWNLOAD, "failed to link %.*s: a noarch python package needs python",
                        STR_ARG(u->package->fn));
        if (!package_paths(a, u->dir, &u->paths, err)) return false;
        u->targets = NEW_N(a, Str, u->paths.len);
        for (size_t k = 0; k < u->paths.len; k++) u->targets[k] = target_of(&l, u->package, u->paths.items[k].path);
        total += u->paths.len;
    }
    // Of two packages with one path the later one gets it; put in that one first.
    l.owners = index_new(a, total);
    for (size_t i = order.len; i-- > 0;)
        for (size_t k = 0; k < unpacked[i].paths.len; k++)
            if (unpacked[i].paths.items[k].type != PATH_DIRECTORY) index_put(l.owners, unpacked[i].targets[k], i);
    bool ok = prepare(&l, err);
    for (size_t i = 0; ok && i < order.len; i++) {
        ok = link_package(&l, &unpacked[i], i, err);
        if (ok && linked) linked(ctx);
    }
    if (l.root >= 0) close(l.root);
    return ok;
}
