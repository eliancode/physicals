// Safe access to files on this machine. Agents name files by absolute path; this is where "inside one of the allowed
// folders" is decided: the path is resolved first (`..` and symlinks) and then compared. Because the folder can change
// between that decision and the use, everything is opened without following a link at the end and then compared with
// where the kernel says it is.
#include "tools/internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define EXAMPLE "`/home/me/Repos/bracket/part.stl`"

// Path::starts_with: whole components only.
static bool inside(Str path, Str root) {
    if (!str_starts(path, root)) return false;
    // A root such as "/" or "C:/" ends with the slash itself.
    return path.len == root.len || root.ptr[root.len - 1] == '/' || path.ptr[root.len] == '/';
}

// Windows opens "//computer/share/file" by asking that computer, which gets the person's login name and a proof of the
// password. A path alone must not cause that, unless the person has a root on that computer.
static bool asks_another_computer(Arena *a, const StrList *roots, Str path) {
#ifdef _WIN32
    Str computer, rest, there;
    if (!str_starts(path, S("//"))) return false;
    // "//?/" and "//./" are other ways to write any path at all.
    if (!str_cut(str_from_pos(path, 2), S("/"), &computer, &rest) || str_eq(computer, S("?")) ||
        str_eq(computer, S(".")))
        return true;
    list_for(const Str, root, roots) {
        Str at = path_from_outside(a, *root);
        if (str_starts(at, S("//")) && str_cut(str_from_pos(at, 2), S("/"), &there, &rest) &&
            str_eq_nocase(there, computer))
            return false;
    }
    return true;
#else
    (void)a, (void)roots, (void)path;
    return false;
#endif
}

static bool resolve_inside(Arena *a, const StrList *roots, Str requested, const char *kind, Str *path, Err *err) {
    if (str_trim(requested).len == 0 || str_find_char(requested, '\0') >= 0)
        return fail(a, err, TOOL_INVALID,
                    "The path is empty or contains invalid characters. Give the absolute path of a file in your "
                    "project, such as " EXAMPLE ".");
    requested = path_from_outside(a, requested);
    if (!path_is_absolute(requested))
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is a relative path. Pass an ABSOLUTE path to a file in your project, such as " EXAMPLE
                    ". Relative paths are not resolved.",
                    STR_ARG(requested));
    if (asks_another_computer(a, roots, requested))
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` names a file on another computer, as a path with two slashes in front does, and no folder "
                    "this server may use is there. Copy the file into your project and pass its path there.",
                    STR_ARG(requested));
    char *resolved = realpath(str_c(a, requested), nullptr);
    if (!resolved) {
        int error = errno;
        if (error == ENOENT)
            return fail(
                a, err, TOOL_INVALID,
                "There is no %s at `%.*s`. Check the spelling; the path must be an absolute path to an existing "
                "%s.",
                kind, STR_ARG(requested), kind);
        Str why = os_error(a, error);
        return fail(a, err, TOOL_FAILED, "Cannot open `%.*s`: %.*s", STR_ARG(requested), STR_ARG(why));
    }
    *path = str_dup(a, str_from(resolved));
    free(resolved);

    Buf allowed = {};
    list_for(const Str, root, roots) {
        Str real = path_real(a, *root);
        if (!str_is_some(real)) continue;
        if (inside(*path, real)) {
            buf_free(&allowed);
            return true;
        }
        if (allowed.len) buf_str(&allowed, S(", "));
        buf_fmt(&allowed, "`%.*s`", STR_ARG(real));
    }
    if (!allowed.len)
        return fail(a, err, TOOL_INVALID,
                    "This server has no project folder it can use (`roots` in the server config is empty or missing). "
                    "Tell the person; no file can be used until it is set.");
    Str list = buf_take(&allowed, a);
    return fail(a, err, TOOL_INVALID,
                "`%.*s` is outside the folders this server may use, which are %.*s. Put the file in your project "
                "inside one of them. If your project is somewhere else, the person can add its folder to `roots` in "
                "`server.toml`; do not change that yourself.",
                STR_ARG(requested), STR_ARG(list));
}

bool resolve_existing(Arena *a, const StrList *roots, Str requested, Str *path, Err *err) {
    return resolve_inside(a, roots, requested, "file", path, err);
}

bool resolve_folder(Arena *a, const StrList *roots, Str requested, Str *path, Err *err) {
    if (!resolve_inside(a, roots, requested, "folder", path, err)) return false;
    if (dir_exists(*path)) return true;
    return fail(
        a, err, TOOL_INVALID,
        "`%.*s` is not a folder. Pass the absolute path of the folder in your project that the simulation works "
        "in (its input files live there), not a file inside it.",
        STR_ARG(requested));
}

// Opens a resolved path. `path` was free of symlinks when it was resolved; if a folder on the way has been swapped for
// one since, what was opened is somewhere else, and it is refused. Returns -1 with errno set (ELOOP for a swap).
static int open_resolved(Str path, int flags) {
    char buf[4096];
    if (path.len >= sizeof buf || str_find_char(path, '\0') >= 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(buf, path.ptr, path.len);
    buf[path.len] = '\0';
    int fd = open(buf, flags | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    Arena *a = arena_new();
    bool same = str_eq(fd_path(a, fd), path);
    arena_free(a);
    if (!same) {
        close(fd);
        errno = ELOOP;
        return -1;
    }
    return fd;
}

static bool cannot_read(Arena *a, Str path, int error, Err *err) {
    Str why = os_error(a, error);
    return fail(a, err, TOOL_FAILED, "Cannot read `%.*s`: %.*s", STR_ARG(path), STR_ARG(why));
}

bool read_workspace_file(Arena *a, Str path, Str *data, Err *err) {
    // Without O_NONBLOCK, opening a pipe would wait for a writer.
    int fd = open_resolved(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return cannot_read(a, path, errno, err);
    struct stat st;
    bool ok = true;
    if (fstat(fd, &st) != 0) {
        ok = cannot_read(a, path, errno, err);
    } else if (!S_ISREG(st.st_mode)) {
        ok = fail(a, err, TOOL_INVALID, "`%.*s` is not a file.", STR_ARG(path));
    } else if (st.st_size > MAX_FILE_BYTES) {
        ok = fail(a, err, TOOL_INVALID, "`%.*s` is too large (%lld bytes; the limit is %d).", STR_ARG(path),
                  (long long)st.st_size, MAX_FILE_BYTES);
    }
    if (ok) {
        size_t size = (size_t)st.st_size, got = 0;
        char *bytes = arena_alloc(a, size + 1);
        while (ok && got < size) {
            ssize_t n = read(fd, bytes + got, size - got);
            if (n > 0)
                got += (size_t)n;
            else if (n == 0)
                break; // it shrank meanwhile
            else if (errno != EINTR)
                ok = cannot_read(a, path, errno, err);
        }
        bytes[got] = '\0';
        *data = (Str){bytes, got};
    }
    close(fd);
    return ok;
}

// Creates a new file in the open folder; -1 with errno set. O_EXCL does not follow links.
static int create_in(int dir, const char *name) {
    return openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
}

bool ensure_writable(Arena *a, Str dir, Err *err) {
    int error = 0;
    int folder = open_resolved(dir, O_RDONLY | O_DIRECTORY);
    if (folder < 0) {
        error = errno;
    } else {
        const char *probe = str_c(a, id_new(a, ".physical-"));
        const char *name = str_c(a, str_fmt(a, "%s.tmp", probe));
        int fd = create_in(folder, name);
        if (fd < 0) {
            error = errno;
        } else {
            close(fd);
            unlinkat(folder, name, 0);
        }
        close(folder);
    }
    if (!error) return true;
#ifdef __linux__ // where systemd shows the server a read-only file system outside its folders
    if (error == EROFS)
        return fail(a, err, TOOL_FAILED,
                    "The server may read `%.*s` but not write there, because its system service is not allowed to. "
                    "Your file is fine. Ask the person to run `physical-server allow-roots` and then `systemctl --user "
                    "restart physical-server`, once.",
                    STR_ARG(dir));
#endif
    Str why = os_error(a, error);
    return fail(a, err, TOOL_FAILED, "The server cannot write in `%.*s`: %.*s. Nothing was made.", STR_ARG(dir),
                STR_ARG(why));
}

static bool write_all(int fd, Str data) {
    for (size_t sent = 0; sent < data.len;) {
        ssize_t n = write(fd, data.ptr + sent, data.len - sent);
        if (n >= 0)
            sent += (size_t)n;
        else if (errno != EINTR)
            return false;
    }
    return true;
}

bool write_file_no_follow(Arena *a, Str target, Str data, Err *err) {
    Str parent = path_dir(target), name = path_name(target);
    if (!str_is_some(parent) || !parent.len) return fail(a, err, TOOL_FAILED, "the output path has no folder");
    if (!str_is_some(name) || !name.len) return fail(a, err, TOOL_FAILED, "the output path has no file name");
    const char *final = str_c(a, name);
    const char *tmp = str_c(a, str_fmt(a, ".%s.%.*s.tmp", final, STR_ARG(id_new(a, ""))));

    // A new file beside the target, then a rename over it: a link at the target is replaced, never written through.
    int error = 0;
    int folder = open_resolved(parent, O_RDONLY | O_DIRECTORY);
    if (folder < 0) {
        error = errno;
    } else {
        int fd = create_in(folder, tmp);
        if (fd < 0) {
            error = errno;
        } else {
            if (!write_all(fd, data)) error = errno;
            if (close(fd) != 0 && !error) error = errno;
            if (!error && renameat(folder, tmp, folder, final) != 0) error = errno;
            if (error) unlinkat(folder, tmp, 0);
        }
        close(folder);
    }
    if (!error) return true;
    Str why = os_error(a, error);
    return fail(a, err, TOOL_FAILED, "Cannot write `%s`: %.*s", final, STR_ARG(why));
}
