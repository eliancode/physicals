// Blobs as files: <root>/<first 2 hex of the SHA-256>/<other 62>. A new one is written to a temporary file in
// <root>/.tmp, synced and renamed into place, so a reader never sees half a blob. Equal content is stored once. Name
// and media type are not kept here: whoever holds the BlobRef keeps them.
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/hash.h"
#include "store/store.h"

struct BlobStore {
    char *root;
};

static bool io_failed(Arena *a, Err *err, const char *what, Str path, int errnum) {
    Str why = os_error(a, errnum);
    return fail(a, err, STORE_OTHER, "storage error: %s %.*s: %.*s", what, STR_ARG(path), STR_ARG(why));
}

static Str root_of(const BlobStore *b) { return str_from(b->root); }

static bool make_dir(Arena *a, Str path, Err *err) {
    Err made = {};
    if (make_dirs(a, path, 0777, &made)) return true;
    return io_failed(a, err, "create", path, made.kind);
}

BlobStore *blobs_open(Arena *a, Str dir, Err *err) {
    if (!make_dir(a, path_join(a, dir, S(".tmp")), err)) return nullptr;
    BlobStore *b = xmalloc(sizeof(*b));
    b->root = xmalloc(dir.len + 1);
    memcpy(b->root, dir.ptr, dir.len);
    return b;
}

void blobs_close(BlobStore *b) {
    if (!b) return;
    free(b->root);
    free(b);
}

// False when `sha256` is not 64 lowercase hex digits, which also keeps path tricks out.
static bool path_for(Arena *a, const BlobStore *b, Str sha256, Str *path) {
    if (sha256.len != 64) return false;
    for (size_t i = 0; i < sha256.len; i++) {
        char c = sha256.ptr[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
    }
    Str shard = path_join(a, root_of(b), str_sub(sha256, 0, 2));
    *path = path_join(a, shard, str_from_pos(sha256, 2));
    return true;
}

static bool require_path(Arena *a, const BlobStore *b, Str sha256, Str *path, Err *err) {
    return path_for(a, b, sha256, path) ||
           fail(a, err, STORE_NOT_FOUND, "not found: blob %.*s (not a sha256 hex digest)", STR_ARG(sha256));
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

static bool write_atomic(Arena *a, const BlobStore *b, Str dest, Str data, Err *err) {
    // Made again on demand: someone may have cleaned the folder while the server ran.
    Str tmp_dir = path_join(a, root_of(b), S(".tmp"));
    Str shard = path_dir(dest);
    if (!make_dir(a, tmp_dir, err) || !make_dir(a, shard, err)) return false;
    char *tmp = str_c(a, path_join(a, tmp_dir, S(".tmpXXXXXX")));
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return io_failed(a, err, "create temp file in", tmp_dir, errno);
    bool ok = write_all(fd, data) && fsync(fd) == 0;
    if (!ok) io_failed(a, err, "write", str_from(tmp), errno);
    if (close(fd) != 0 && ok) ok = io_failed(a, err, "write", str_from(tmp), errno);
    if (ok && rename(tmp, str_c(a, dest)) != 0) ok = io_failed(a, err, "rename into", dest, errno);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    // Makes the rename durable. Best effort: not every filesystem allows syncing a folder.
    int dir = open(str_c(a, shard), O_RDONLY | O_CLOEXEC);
    if (dir >= 0) {
        fsync(dir);
        close(dir);
    }
    return true;
}

bool blob_put(Arena *a, BlobStore *b, Str data, Str name, Str media_type, BlobRef *out, Err *err) {
    Str sha256 = sha256_hex(a, data);
    Str path = STR_NONE;
    if (!require_path(a, b, sha256, &path, err)) return false;
    // Already stored intact: nothing to write. A file that differs from its content (damage) is written again.
    Arena *scratch = arena_new();
    Str existing;
    Err ignored = {};
    bool present = file_read(scratch, path, data.len, &existing, &ignored) && str_eq(existing, data);
    arena_free(scratch);
    if (!present && !write_atomic(a, b, path, data, err)) return false;
    *out = (BlobRef){sha256, data.len, str_dup(a, name), str_dup(a, media_type)};
    return true;
}

bool blob_get(Arena *a, BlobStore *b, Str sha256, Str *out, Err *err) {
    Str path = STR_NONE;
    if (!require_path(a, b, sha256, &path, err)) return false;
    Err read = {};
    if (!file_read(a, path, SIZE_MAX, out, &read)) {
        if (read.kind == ENOENT) return fail(a, err, STORE_NOT_FOUND, "not found: blob %.*s", STR_ARG(sha256));
        return io_failed(a, err, "read", path, read.kind);
    }
    Str got = sha256_hex(a, *out);
    if (!str_eq(got, sha256))
        return fail(a, err, STORE_OTHER, "storage error: blob %.*s is corrupted on disk (content hashes to %.*s)",
                    STR_ARG(sha256), STR_ARG(got));
    return true;
}

bool blob_exists(BlobStore *b, Str sha256) {
    Arena *a = arena_new();
    Str path = STR_NONE;
    struct stat st;
    bool found = path_for(a, b, sha256, &path) && stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode);
    arena_free(a);
    return found;
}

// The hash is not checked again here (blob_get does); only that there is a file.
bool blob_path(Arena *a, BlobStore *b, Str sha256, Str *out, Err *err) {
    Str path = STR_NONE;
    if (!require_path(a, b, sha256, &path, err)) return false;
    struct stat st;
    if (stat(str_c(a, path), &st) != 0) {
        if (errno == ENOENT) return fail(a, err, STORE_NOT_FOUND, "not found: blob %.*s", STR_ARG(sha256));
        return io_failed(a, err, "stat", path, errno);
    }
    if (!S_ISREG(st.st_mode))
        return fail(a, err, STORE_OTHER, "storage error: blob %.*s is not a file", STR_ARG(sha256));
    *out = path;
    return true;
}
