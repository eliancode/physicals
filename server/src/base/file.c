// Files and paths. Paths behave like Rust's std::path, so that what the Rust server stored still means the same.
#include "base/os.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

// ---- errors ---------------------------------------------------------------------------------------------------------

static bool fail_path(Arena *a, Err *err, int errnum, const char *what, Str path) {
    Str os = os_error(a, errnum);
    return fail(a, err, errnum, "cannot %s `%.*s`: %.*s", what, STR_ARG(path), STR_ARG(os));
}

// A path with a NUL byte would silently name another file once it is handed to the kernel.
static const char *c_path(Arena *a, Str path) {
    if (path.len && memchr(path.ptr, '\0', path.len)) {
        errno = EINVAL;
        return nullptr;
    }
    return str_c(a, path);
}

// ---- reading and writing --------------------------------------------------------------------------------------------

bool file_read(Arena *a, Str path, size_t max_bytes, Str *out, Err *err) {
    const char *p = c_path(a, path);
    int fd = p ? open(p, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return fail_path(a, err, errno, "read", path);
    struct stat st;
    size_t hint = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) hint = (size_t)st.st_size;
    if (hint > max_bytes) goto too_large;
    // Files in /proc report a size of 0, so the size is only a hint.
    size_t cap = hint ? hint + 1 : 4096, len = 0;
    char *data = xmalloc(cap);
    for (;;) {
        if (len == cap) {
            cap *= 2;
            data = xrealloc(data, cap);
        }
        ssize_t n = read(fd, data + len, cap - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            int e = errno;
            free(data);
            close(fd);
            return fail_path(a, err, e, "read", path);
        }
        if (n == 0) break;
        len += (size_t)n;
        if (len > max_bytes) {
            free(data);
            goto too_large;
        }
    }
    close(fd);
    char *copy = arena_alloc(a, len + 1);
    memcpy(copy, data, len);
    free(data);
    *out = (Str){copy, len};
    return true;
too_large:
    close(fd);
    return fail(a, err, EFBIG, "cannot read `%.*s`: it is larger than %zu bytes", STR_ARG(path), max_bytes);
}

static bool write_all(int fd, Str data) {
    size_t done = 0;
    while (done < data.len) {
        ssize_t n = write(fd, data.ptr + done, data.len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        done += (size_t)n;
    }
    return true;
}

bool file_write(Arena *a, Str path, Str data, mode_t mode, Err *err) {
    const char *p = c_path(a, path);
    int fd = p ? open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode) : -1;
    if (fd < 0) return fail_path(a, err, errno, "write", path);
    bool ok = write_all(fd, data);
    int e = errno;
    if (close(fd) != 0 && ok) {
        ok = false;
        e = errno;
    }
    return ok || fail_path(a, err, e, "write", path);
}

bool file_write_atomic(Arena *a, Str path, Str data, mode_t mode, Err *err) {
    const char *p = c_path(a, path);
    if (!p) return fail_path(a, err, errno, "write", path);
    Str name = path_name(path);
    if (!str_is_some(name)) return fail_path(a, err, EINVAL, "write", path);
    Str dir = path_dir(path);
    if (!str_is_some(dir) || dir.len == 0) dir = S(".");

    char *tmp = nullptr;
    int fd = -1;
    for (int attempt = 0; attempt < 16 && fd < 0; attempt++) {
        uint64_t r;
        random_bytes(&r, sizeof r);
        // The name is shortened so that the temporary file never exceeds the limit of 255 bytes.
        Str leaf = str_fmt(a, ".%.*s.%016llx.tmp", (int)MIN(name.len, 200), name.ptr, (unsigned long long)r);
        tmp = str_c(a, path_join(a, dir, leaf));
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) return fail_path(a, err, errno, "write", path);

    bool ok = write_all(fd, data) && fsync(fd) == 0;
    int e = errno;
    if (close(fd) != 0 && ok) {
        ok = false;
        e = errno;
    }
    if (ok && rename(tmp, p) != 0) {
        ok = false;
        e = errno;
    }
    if (!ok) {
        unlink(tmp);
        return fail_path(a, err, e, "write", path);
    }
    // Makes the rename durable. Best effort: not every filesystem allows syncing a folder.
    int dfd = open(str_c(a, dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);
        close(dfd);
    }
    return true;
}

bool file_append(Arena *a, Str path, Str data, Err *err) {
    const char *p = c_path(a, path);
    int fd = p ? open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666) : -1;
    if (fd < 0) return fail_path(a, err, errno, "append to", path);
    ssize_t n;
    do n = write(fd, data.ptr, data.len);
    while (n < 0 && errno == EINTR);
    int e = n < 0 ? errno : 0;
    // A short write to a regular file means there was no room for the rest.
    if (n >= 0 && (size_t)n != data.len) e = ENOSPC;
    if (close(fd) != 0 && !e) e = errno;
    return !e || fail_path(a, err, e, "append to", path);
}

// ---- what is there --------------------------------------------------------------------------------------------------

static bool stat_str(Str path, struct stat *st) {
    Arena *a = arena_new();
    const char *p = c_path(a, path);
    bool ok = p && stat(p, st) == 0;
    arena_free(a);
    return ok;
}

bool file_exists(Str path) {
    struct stat st;
    return stat_str(path, &st) && !S_ISDIR(st.st_mode);
}

bool dir_exists(Str path) {
    struct stat st;
    return stat_str(path, &st) && S_ISDIR(st.st_mode);
}

bool file_size(Str path, uint64_t *out) {
    struct stat st;
    if (!stat_str(path, &st) || S_ISDIR(st.st_mode)) return false;
    *out = (uint64_t)st.st_size;
    return true;
}

// ---- folders --------------------------------------------------------------------------------------------------------

bool make_dirs(Arena *a, Str path, mode_t mode, Err *err) {
    const char *p = c_path(a, path);
    if (!p) return fail_path(a, err, errno, "create the folder", path);
    char *work = str_c(a, path);
    for (size_t i = 1; i <= path.len; i++) {
        if (i < path.len && work[i] != '/') continue;
        if (work[i - 1] == '/') continue;
        char saved = work[i];
        work[i] = '\0';
        if (mkdir(work, mode) != 0) {
            int e = errno;
            struct stat st;
            // Also when it failed for another reason than EEXIST (a read-only filesystem, say) but is there.
            if (stat(work, &st) != 0 || !S_ISDIR(st.st_mode)) {
                // A file in the middle of the path is "not a directory", as Rust reports it.
                size_t next = i;
                while (next < path.len && path.ptr[next] == '/') next++;
                if (e == EEXIST && next < path.len) e = ENOTDIR;
                return fail_path(a, err, e, "create the folder", path);
            }
        }
        work[i] = saved;
    }
    return true;
}

// Removes what is inside the folder `fd` and closes it. Returns 0 or an errno. Everything is named relative to an open
// folder and no link is followed, so renaming or linking things meanwhile cannot lead outside.
static int empty_dir(int fd) {
    DIR *d = fdopendir(fd);
    if (!d) {
        int e = errno;
        close(fd);
        return e;
    }
    int result = 0;
    // Removing entries may make readdir skip others, so go over the folder again until nothing was removed.
    bool removed = true;
    while (removed && !result) {
        removed = false;
        rewinddir(d);
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(d);
            if (!entry) {
                result = errno;
                break;
            }
            const char *name = entry->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
            if (unlinkat(fd, name, 0) == 0) {
                removed = true;
                continue;
            }
            if (errno == ENOENT) continue;
            int e = errno;
            // Linux answers EISDIR for a folder, macOS EPERM, which a file may give as well.
            struct stat st;
            if (e == EPERM && fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode)) e = EISDIR;
            if (e != EISDIR) {
                result = e;
                break;
            }
            int child = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0) {
                // It was swapped for a link or a file since: the next round unlinks that.
                if (errno == ENOENT) continue;
                if (errno == ELOOP || errno == ENOTDIR) {
                    removed = true;
                    continue;
                }
                result = errno;
                break;
            }
            result = empty_dir(child);
            if (result) break;
            if (unlinkat(fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
                result = errno;
                break;
            }
            removed = true;
        }
    }
    closedir(d);
    return result;
}

bool remove_tree(Arena *a, Str path, Err *err) {
    if (!c_path(a, path)) return fail_path(a, err, errno, "remove", path);
    // A trailing slash would make the kernel follow a link.
    Str cut = path;
    while (cut.len > 1 && cut.ptr[cut.len - 1] == '/') cut.len--;
    const char *p = str_c(a, cut);
    struct stat st;
    if (lstat(p, &st) != 0) return errno == ENOENT || fail_path(a, err, errno, "remove", path);
    if (!S_ISDIR(st.st_mode)) return unlink(p) == 0 || errno == ENOENT || fail_path(a, err, errno, "remove", path);
    int fd = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || fail_path(a, err, errno, "remove", path);
    int e = empty_dir(fd);
    if (!e && rmdir(p) != 0 && errno != ENOENT) e = errno;
    return !e || fail_path(a, err, e, "remove", path);
}

static int compare_str(const void *x, const void *y) { return str_cmp(*(const Str *)x, *(const Str *)y); }

bool list_dir(Arena *a, Str path, StrList *names, Err *err) {
    const char *p = c_path(a, path);
    DIR *d = p ? opendir(p) : nullptr; // glibc opens it close-on-exec
    if (!d) return fail_path(a, err, errno, "list", path);
    *names = (StrList){};
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) break;
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        list_push(a, names, str_dup(a, str_from(entry->d_name)));
    }
    int e = errno;
    closedir(d);
    if (e) return fail_path(a, err, e, "list", path);
    if (names->len) qsort(names->items, names->len, sizeof(Str), compare_str);
    return true;
}

// ---- paths ----------------------------------------------------------------------------------------------------------

Str path_join(Arena *a, Str dir, Str name) {
    if (path_is_absolute(name)) return str_dup(a, name);
    bool slash = dir.len && dir.ptr[dir.len - 1] != '/';
    size_t len = dir.len + (slash ? 1 : 0) + name.len;
    char *p = arena_alloc(a, len + 1);
    if (dir.len) memcpy(p, dir.ptr, dir.len);
    if (slash) p[dir.len] = '/';
    if (name.len) memcpy(p + len - name.len, name.ptr, name.len);
    return (Str){p, len};
}

// How much of a path is its root: "/", or "C:/" on Windows. 1 for a relative one, of which one byte always stays.
static size_t root_len(Str p) { return path_is_absolute(p) && p.ptr[0] != '/' ? 3 : 1; }

// Drops trailing slashes and "." components, which std::path does not count. The root and a leading "." stay.
static Str trim_path(Str p) {
    while (p.len > root_len(p)) {
        if (p.ptr[p.len - 1] == '/' || (p.ptr[p.len - 1] == '.' && p.ptr[p.len - 2] == '/'))
            p.len--;
        else
            break;
    }
    return p;
}

static bool is_root(Str p) { return p.len == root_len(p) && path_is_absolute(p); }

Str path_dir(Str path) {
    Str t = trim_path(path);
    if (t.len == 0 || is_root(t)) return STR_NONE;
    ptrdiff_t slash = str_rfind_char(t, '/');
    if (slash < 0) return (Str){t.ptr, 0};
    return trim_path((Str){t.ptr, (size_t)slash + 1});
}

Str path_name(Str path) {
    Str t = trim_path(path);
    if (t.len == 0 || is_root(t)) return STR_NONE;
    ptrdiff_t slash = str_rfind_char(t, '/');
    Str name = slash < 0 ? t : (Str){t.ptr + slash + 1, t.len - (size_t)slash - 1};
    if (str_eq(name, S(".")) || str_eq(name, S(".."))) return STR_NONE;
    return name;
}

Str path_stem(Str path) {
    Str name = path_name(path);
    if (!str_is_some(name)) return name;
    ptrdiff_t dot = str_rfind_char(name, '.');
    if (dot > 0) name.len = (size_t)dot;
    return name;
}

Str path_ext(Str path) {
    Str name = path_name(path);
    if (!str_is_some(name)) return name;
    ptrdiff_t dot = str_rfind_char(name, '.');
    if (dot <= 0) return STR_NONE;
    return (Str){name.ptr + dot + 1, name.len - (size_t)dot - 1};
}

Str path_real(Arena *a, Str path) {
    const char *p = c_path(a, path);
    char *real = p ? realpath(p, nullptr) : nullptr;
    if (!real) return STR_NONE;
    Str out = str_dup(a, str_from(real));
    free(real);
    return out;
}

// ---- places ---------------------------------------------------------------------------------------------------------

Str temp_dir(Arena *a, const char *prefix) {
    char *path = str_c(a, path_join(a, temp_root(a), str_fmt(a, "%sXXXXXX", prefix)));
    if (!mkdtemp(path)) die("cannot create a temporary folder `%s`: %s", path, strerror(errno));
    return str_from(path);
}

Str expand_home(Arena *a, Str path) {
    if (str_eq(path, S("~"))) return home_dir(a);
    if (!str_starts(path, S("~/"))) return str_dup(a, path);
    // Not path_join of the rest: "~//etc" must stay inside the home folder.
    Str rest = str_from_pos(path, 2);
    while (rest.len && rest.ptr[0] == '/') rest = str_from_pos(rest, 1);
    return path_join(a, home_dir(a), rest);
}

static bool is_program(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

// Whether `path` is a program. On Windows its name may leave out the ".exe", which is then added.
static bool program_at(Arena *a, Str *path) {
    const char *p = c_path(a, *path);
    if (p && is_program(p)) return true;
#ifdef _WIN32
    Str full = str_fmt(a, "%.*s.exe", STR_ARG(*path));
    if (p && is_program(str_c(a, full))) {
        *path = full;
        return true;
    }
#endif
    return false;
}

Str find_program(Arena *a, Str name, Str path_var) {
    if (name.len == 0 || !c_path(a, name)) return STR_NONE;
    if (str_find_char(name, '/') >= 0) {
        Str full = str_dup(a, name);
        return program_at(a, &full) ? full : STR_NONE;
    }
    Str rest = path_var, dir;
    while (str_next_split(&rest, PATH_SEP[0], &dir)) {
        if (dir.len == 0) continue; // an empty entry means the current folder, which is never wanted here
        Str full = path_join(a, path_from_outside(a, dir), name);
        if (program_at(a, &full)) return full;
    }
    return STR_NONE;
}

bool disk_free(Str path, uint64_t *bytes) {
    Arena *a = arena_new();
    const char *p = c_path(a, path);
    struct statvfs st;
    bool ok = p && statvfs(p, &st) == 0;
    if (ok) *bytes = (uint64_t)st.f_bavail * st.f_frsize;
    arena_free(a);
    return ok;
}
