// Conda packages: unpacking them into the shared cache (pkgs/) and reading what they list. An archive is hostile
// input, so everything it names is opened below the folder it belongs to: openat2 with RESOLVE_BENEATH makes the
// kernel refuse a path that leaves it, whether by "..", an absolute name or a symbolic link on the way.
#include "codec/codec.h"
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>

#define OLDEST_MTIME 315532800 // 1980, what zip can hold; older times in archives are raised to it
#define COPY (1 << 16)
#define MAX_INFO_BYTES ((size_t)64 * 1024 * 1024)
#define LEGACY_PLACEHOLDER "/opt/anaconda1anaconda2anaconda3"

// ---- paths below a folder -------------------------------------------------------------------------------------------

bool rel_is_safe(Str rel) {
    if (!rel.len || rel.ptr[0] == '/' || memchr(rel.ptr, 0, rel.len)) return false;
    Str rest = rel, part;
    while (str_next_split(&rest, '/', &part))
        if (!part.len || str_eq(part, S(".")) || str_eq(part, S(".."))) return false;
    return true;
}

int beneath_open(Arena *a, int root, Str rel, int flags) {
    struct open_how how = {.flags = (uint64_t)(flags | O_CLOEXEC), .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS};
    const char *path = rel.len ? str_c(a, rel) : ".";
    for (int attempt = 0;; attempt++) {
        long fd = syscall(SYS_openat2, root, path, &how, sizeof how);
        // EAGAIN: something was renamed while the kernel walked the path.
        if (fd >= 0 || (errno != EAGAIN && errno != EINTR) || attempt == 100) return (int)fd;
    }
}

int beneath_parent(Arena *a, int root, Str rel, Str *name) {
    ptrdiff_t slash = str_rfind_char(rel, '/');
    Str dir = slash < 0 ? STR_NONE : str_sub(rel, 0, (size_t)slash);
    *name = str_dup(a, str_from_pos(rel, (size_t)(slash + 1)));
    int fd = beneath_open(a, root, dir, O_PATH | O_DIRECTORY);
    if (fd >= 0 || errno != ENOENT) return fd;
    // Make what is missing, one level at a time, each below the one opened before.
    int parent = beneath_open(a, root, STR_NONE, O_PATH | O_DIRECTORY);
    for (size_t at = 0; parent >= 0 && at <= dir.len;) {
        size_t end = at;
        while (end < dir.len && dir.ptr[end] != '/') end++;
        Str prefix = str_sub(dir, 0, end);
        int next = beneath_open(a, root, prefix, O_PATH | O_DIRECTORY);
        if (next < 0 && errno == ENOENT) {
            if (mkdirat(parent, str_c(a, str_sub(dir, at, end)), 0777) == 0 || errno == EEXIST)
                next = beneath_open(a, root, prefix, O_PATH | O_DIRECTORY);
        }
        int failed = next < 0 ? errno : 0;
        close(parent);
        errno = failed;
        parent = next;
        at = end + 1;
    }
    return parent;
}

int beneath_create(Arena *a, int root, Str rel, mode_t mode) {
    Str name;
    int parent = beneath_parent(a, root, rel, &name);
    if (parent < 0) return -1;
    int fd = -1;
    // What is there is removed, not written through: it may be a link into the cache or out of the folder.
    if (unlinkat(parent, name.ptr, 0) == 0 || errno == ENOENT)
        fd = openat(parent, name.ptr, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    int failed = errno;
    close(parent);
    if (fd >= 0 && fchmod(fd, mode) != 0) {
        failed = errno;
        close(fd);
        fd = -1;
    }
    errno = failed;
    return fd;
}

bool beneath_mkdir(Arena *a, int root, Str rel) {
    Str name;
    int parent = beneath_parent(a, root, rel, &name);
    if (parent < 0) return false;
    bool ok = mkdirat(parent, name.ptr, 0777) == 0 || errno == EEXIST;
    int failed = errno;
    close(parent);
    if (!ok) {
        errno = failed;
        return false;
    }
    int fd = beneath_open(a, root, rel, O_PATH | O_DIRECTORY);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

bool write_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

// ---- unpacking ------------------------------------------------------------------------------------------------------

static bool entry_error(Arena *a, Err *err, Str path, const char *why) {
    return fail(a, err, SIM_DOWNLOAD, "cannot unpack `%.*s`: %s", STR_ARG(path), why);
}

static bool errno_error(Arena *a, Err *err, Str path) {
    return entry_error(a, err, path, str_c(a, os_error(a, errno)));
}

static Str plain_name(Str path) {
    while (str_starts(path, S("./"))) path = str_from_pos(path, 2);
    while (str_ends(path, S("/"))) path = str_sub(path, 0, path.len - 1);
    return path;
}

static bool climbs(Str path) {
    Str rest = path, part;
    while (str_next_split(&rest, '/', &part))
        if (str_eq(part, S(".."))) return true;
    return false;
}

static bool unpack_file(Arena *a, Tar *tar, Reader *in, int root, Str path, const TarEntry *e, char *buf, Err *err) {
    int fd = beneath_create(a, root, path, e->mode & 0777);
    if (fd < 0) return errno_error(a, err, path);
    bool ok = true;
    ptrdiff_t n;
    while (ok && (n = tar_read(tar, buf, COPY)) != 0) {
        if (n < 0)
            ok = entry_error(a, err, path, in->err.msg.len ? str_c(a, in->err.msg) : "the archive is damaged");
        else if (!write_all(fd, buf, (size_t)n))
            ok = errno_error(a, err, path);
    }
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = MAX(e->mtime, (int64_t)OLDEST_MTIME)}};
    if (ok && futimens(fd, times) != 0) ok = errno_error(a, err, path);
    close(fd);
    return ok;
}

static bool unpack_link(Arena *a, int root, Str path, const TarEntry *e, Err *err) {
    Str name;
    int parent = beneath_parent(a, root, path, &name);
    if (parent < 0) return errno_error(a, err, path);
    bool ok = unlinkat(parent, name.ptr, 0) == 0 || errno == ENOENT;
    if (ok && e->kind == TAR_SYMLINK) {
        struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = MAX(e->mtime, (int64_t)OLDEST_MTIME)}};
        ok = symlinkat(str_c(a, e->link), parent, name.ptr) == 0 &&
             utimensat(parent, name.ptr, times, AT_SYMLINK_NOFOLLOW) == 0;
    } else if (ok) {
        Str target = plain_name(e->link), target_name;
        if (!rel_is_safe(target)) {
            close(parent);
            return entry_error(a, err, path, "it is a hard link to a file outside the package");
        }
        int from = beneath_parent(a, root, target, &target_name);
        ok = from >= 0 && linkat(from, target_name.ptr, parent, name.ptr, 0) == 0;
        int failed = errno;
        if (from >= 0) close(from);
        errno = failed;
    }
    ok = ok || errno_error(a, err, path);
    close(parent);
    return ok;
}

static bool unpack_tar(Arena *a, Reader *in, int root, Cancel *cancel, Err *err) {
    Tar *tar = tar_open(a, in);
    char *buf = arena_alloc(a, COPY);
    TarEntry e;
    int more;
    while ((more = tar_next(tar, &e, err)) == 1) {
        if (cancel_fired(cancel)) return fail(a, err, SIM_DOWNLOAD, "unpacking was cancelled");
        Str path = plain_name(e.path);
        if (!path.len || str_eq(path, S(".")) || climbs(path)) continue; // as rattler does with ".."
        if (!rel_is_safe(path)) return entry_error(a, err, path, "it has an unsafe path");
        switch (e.kind) {
        case TAR_DIR:
            if (!beneath_mkdir(a, root, path)) return errno_error(a, err, path);
            break;
        case TAR_FILE:
            if (!unpack_file(a, tar, in, root, path, &e, buf, err)) return false;
            break;
        case TAR_SYMLINK:
        case TAR_HARDLINK:
            if (!unpack_link(a, root, path, &e, err)) return false;
            break;
        default: break;
        }
    }
    return more == 0;
}

// A .conda is a zip of zstd tar files; the older form is one bzip2 tar.
static bool unpack_archive(Arena *a, int fd, Str name, int root, Cancel *cancel, Err *err) {
    if (str_ends(name, S(".tar.bz2"))) {
        off_t size = lseek(fd, 0, SEEK_END);
        if (size < 0) return errno_error(a, err, name);
        return unpack_tar(a, reader_bzip2(a, reader_file(a, fd, 0, (uint64_t)size)), root, cancel, err);
    }
    if (!str_ends(name, S(".conda"))) return entry_error(a, err, name, "it is neither .conda nor .tar.bz2");
    Zip zip;
    if (!zip_open_fd(a, fd, &zip, err)) return false;
    size_t members = 0;
    list_for(ZipEntry, e, &zip.entries) {
        if (!str_ends(e->name, S(".tar.zst"))) continue;
        Reader *member = zip_reader(a, &zip, e);
        if (!member) return entry_error(a, err, name, "a member is damaged or compressed in an unknown way");
        if (!unpack_tar(a, reader_zstd(a, member), root, cancel, err)) return false;
        members++;
    }
    return members > 0 || entry_error(a, err, name, "it holds no .tar.zst member");
}

// ---- the cache ------------------------------------------------------------------------------------------------------

// The lock file of a cached folder: a revision (8 bytes, big-endian) and the sha256 of the archive it came from.
static bool write_revision(Arena *a, int fd, Str path, uint64_t revision, const uint8_t *hash, Err *err) {
    uint8_t content[40];
    for (int i = 0; i < 8; i++) content[i] = (uint8_t)(revision >> (56 - 8 * i));
    size_t len = 8;
    if (hash) memcpy(content + 8, hash, 32), len = 40;
    if (ftruncate(fd, 0) != 0 || pwrite(fd, content, len, 0) != (ssize_t)len) return err_io_at(a, err, path, errno);
    return true;
}

static bool cached(Arena *a, Str dir, const uint8_t *found, size_t len, const uint8_t wanted[32]) {
    if (len < 40 || memcmp(found + 8, wanted, 32) != 0) return false;
    return file_exists(path_join(a, dir, S("info/index.json"))) &&
           (file_exists(path_join(a, dir, S("info/paths.json"))) || file_exists(path_join(a, dir, S("info/files"))));
}

static bool fill(Arena *a, HttpClient *client, Str pkgs, const Package *p, Str folder, Meter meter, Cancel *cancel,
                 Err *err) {
    Str dir = path_join(a, pkgs, folder);
    Download d = {.url = p->url,
                  .sha256 = p->sha256,
                  .size = p->size,
                  .dest = path_join(a, pkgs, str_fmt(a, ".%.*s", STR_ARG(p->fn)))};
    if (!fetch_file(a, client, &d, meter, cancel, nullptr, err)) return false;
    uint8_t random[6];
    random_bytes(random, sizeof random);
    Str temp = path_join(a, pkgs, str_fmt(a, ".%.*s%.*s", STR_ARG(folder), STR_ARG(hex_encode(a, random, 6))));
    Err why = {};
    bool ok = make_dirs(a, temp, 0777, &why) || err_io_at(a, err, temp, why.kind);
    int root = -1, archive = -1;
    if (ok) {
        root = open(str_c(a, temp), O_PATH | O_DIRECTORY | O_CLOEXEC);
        archive = open(str_c(a, d.dest), O_RDONLY | O_CLOEXEC);
        if (root < 0 || archive < 0) {
            err_io_at(a, err, root < 0 ? temp : d.dest, errno);
            ok = false;
        }
    }
    if (ok) {
        Arena *scratch = arena_new(); // decoder windows are large; give them back after each package
        Err unpack = {};
        ok = unpack_archive(scratch, archive, p->fn, root, cancel, &unpack);
        if (!ok) fail(a, err, SIM_DOWNLOAD, "failed to extract %.*s: %.*s", STR_ARG(p->fn), STR_ARG(unpack.msg));
        arena_free(scratch);
    }
    if (root >= 0) close(root);
    if (archive >= 0) close(archive);
    if (ok && !remove_tree(a, dir, &why)) ok = err_io_at(a, err, dir, why.kind);
    if (ok && rename(str_c(a, temp), str_c(a, dir)) != 0) ok = err_io_at(a, err, dir, errno);
    if (!ok) remove_tree(a, temp, nullptr);
    unlink(str_c(a, d.dest));
    return ok;
}

// Waits for another process (or thread) that is writing the same folder.
static bool lock_folder(Arena *a, int fd, Str path, Cancel *cancel, Err *err) {
    while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK && errno != EINTR) return err_io_at(a, err, path, errno);
        if (cancel_wait(cancel, 50)) return fail(a, err, SIM_DOWNLOAD, "waiting for the package cache was cancelled");
        if (!cancel) sleep_ms(50);
    }
    return true;
}

bool cache_fetch(Arena *a, HttpClient *client, Str pkgs, const Package *p, Meter meter, Cancel *cancel, Err *err) {
    Str folder = package_dir_name(a, p);
    Str dir = path_join(a, pkgs, folder);
    Str lock_path = str_fmt(a, "%.*s.lock", STR_ARG(dir));
    Err why = {};
    if (!make_dirs(a, pkgs, 0777, &why)) return err_io_at(a, err, pkgs, why.kind);
    int global = open(str_c(a, path_join(a, pkgs, S(".cache.lock"))), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (global >= 0) close(global);
    int fd = open(str_c(a, lock_path), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return err_io_at(a, err, lock_path, errno);
    bool ok = lock_folder(a, fd, lock_path, cancel, err);
    uint8_t found[40] = {}, wanted[32];
    Str digest;
    if (ok && (!hex_decode(a, p->sha256, &digest) || digest.len != 32)) ok = fail(a, err, SIM_DOWNLOAD, "a bad sha256");
    if (ok) {
        memcpy(wanted, digest.ptr, 32);
        ssize_t n = pread(fd, found, sizeof found, 0);
        size_t len = n > 0 ? (size_t)n : 0;
        uint64_t revision = 0;
        for (size_t i = 0; len >= 8 && i < 8; i++) revision = revision << 8 | found[i];
        if (cached(a, dir, found, len, wanted)) {
            if (meter.add) meter.add(meter.ctx, (int64_t)p->size);
        } else {
            ok = write_revision(a, fd, lock_path, revision + 1, nullptr, err) &&
                 fill(a, client, pkgs, p, folder, meter, cancel, err) &&
                 write_revision(a, fd, lock_path, revision + 2, wanted, err);
        }
    }
    close(fd);
    return ok;
}

// ---- info/ ----------------------------------------------------------------------------------------------------------

static bool bad_info(Arena *a, Err *err, Str dir, const char *why) {
    return fail(a, err, SIM_DOWNLOAD, "the package in %.*s %s", STR_ARG(dir), why);
}

// The text of info/<name>. `found` is false when there is no such file.
static bool info_text(Arena *a, Str dir, const char *name, bool *found, Str *text, Err *err) {
    Str path = path_join(a, dir, str_from(name));
    Err why = {};
    *found = file_read(a, path, MAX_INFO_BYTES, text, &why);
    if (*found) return true;
    *text = S("");
    return why.kind == ENOENT || err_io_at(a, err, path, why.kind);
}

static bool from_paths_json(Arena *a, Str dir, Str text, PathList *out, Err *err) {
    Json root;
    Err why = {};
    if (!json_parse(a, text, &root, &why)) return bad_info(a, err, dir, "has a damaged info/paths.json");
    const Json *paths = json_get(&root, "paths");
    if (!json_is(paths, J_ARR)) return bad_info(a, err, dir, "has an info/paths.json without paths");
    for (size_t i = 0; i < paths->arr.len; i++) {
        const Json *v = &paths->arr.items[i];
        PathEntry e = {.path = json_str(json_get(v, "_path")),
                       .sha256 = json_str(json_get(v, "sha256")),
                       .placeholder = json_str(json_get(v, "prefix_placeholder")),
                       .binary = str_eq(json_str(json_get(v, "file_mode")), S("binary")),
                       .no_link = json_bool(json_get(v, "no_link"), false)};
        e.size.has = json_u64(json_get(v, "size_in_bytes"), &e.size.v);
        Str type = json_str(json_get(v, "path_type"));
        if (str_eq(type, S("softlink")))
            e.type = PATH_SOFTLINK;
        else if (str_eq(type, S("directory")))
            e.type = PATH_DIRECTORY;
        else if (!str_eq(type, S("hardlink")))
            return bad_info(a, err, dir, "lists a path of an unknown type");
        if (!rel_is_safe(e.path)) return bad_info(a, err, dir, "lists an unsafe path");
        list_push(a, out, e);
    }
    return true;
}

// One field of an info/has_prefix line; a quoted one may hold spaces.
static bool next_field(Str *rest, Str *field) {
    Str s = str_trim_ascii(*rest);
    if (!s.len) return false;
    size_t end = 0;
    if (s.ptr[0] == '"' || s.ptr[0] == '\'') {
        for (end = 1; end < s.len && s.ptr[end] != s.ptr[0];) end++;
        *field = str_sub(s, 1, end);
        end++;
    } else {
        while (end < s.len && s.ptr[end] != ' ' && s.ptr[end] != '\t') end++;
        *field = str_sub(s, 0, end);
    }
    *rest = str_from_pos(s, end);
    return true;
}

// The old form: info/files lists the paths, info/has_prefix those with a placeholder, info/no_link those to copy.
static bool from_old_info(Arena *a, Str dir, PathList *out, Err *err) {
    bool found;
    Str files, prefixes, no_link, no_softlink;
    if (!info_text(a, dir, "info/files", &found, &files, err)) return false;
    if (!found) return bad_info(a, err, dir, "has neither info/paths.json nor info/files");
    if (!info_text(a, dir, "info/has_prefix", &found, &prefixes, err) ||
        !info_text(a, dir, "info/no_link", &found, &no_link, err) ||
        !info_text(a, dir, "info/no_softlink", &found, &no_softlink, err))
        return false;
    Str line;
    while (str_next_line(&files, &line)) {
        line = str_trim_ascii(line);
        if (!line.len) continue;
        if (!rel_is_safe(line)) return bad_info(a, err, dir, "lists an unsafe path");
        struct stat st;
        PathEntry e = {.path = line};
        if (lstat(str_c(a, path_join(a, dir, line)), &st) == 0 && S_ISLNK(st.st_mode)) e.type = PATH_SOFTLINK;
        list_push(a, out, e);
    }
    Index *at = index_new(a, out->len);
    for (size_t i = 0; i < out->len; i++) index_put(at, out->items[i].path, i);
    size_t i;
    while (str_next_line(&prefixes, &line)) {
        Str fields[3], field;
        size_t n = 0;
        while (n < 3 && next_field(&line, &field)) fields[n++] = field;
        if (n != 1 && n != 3) continue;
        if (!index_get(at, fields[n - 1], &i) || i >= out->len) continue;
        out->items[i].placeholder = n == 3 ? fields[0] : S(LEGACY_PLACEHOLDER);
        out->items[i].binary = n == 3 && str_eq(fields[1], S("binary"));
    }
    Str *const lists[] = {&no_link, &no_softlink};
    for (size_t k = 0; k < COUNT_OF(lists); k++)
        while (str_next_line(lists[k], &line))
            if (index_get(at, str_trim_ascii(line), &i) && i < out->len) out->items[i].no_link = true;
    return true;
}

bool package_paths(Arena *a, Str dir, PathList *out, Err *err) {
    *out = (PathList){};
    bool found;
    Str text;
    if (!info_text(a, dir, "info/paths.json", &found, &text, err)) return false;
    return found ? from_paths_json(a, dir, text, out, err) : from_old_info(a, dir, out, err);
}
