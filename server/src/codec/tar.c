// Tar archives: reading them, and unpacking one below a folder it cannot get out of.
#include "base/os.h"
#include "codec/codec.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { BLOCK = 512, MAX_EXTENSION = 1 << 20, COPY = 1 << 17 };

typedef struct Fields { // what GNU and pax extensions say instead of the header
    Str path, link;
    bool has_size, has_mtime;
    uint64_t size;
    int64_t mtime;
} Fields;

struct Tar {
    Arena *a;
    Reader *in;
    uint64_t left; // data of the current entry not yet read
    unsigned pad;
    bool ended;
    Fields global;
};

Tar *tar_open(Arena *a, Reader *in) {
    Tar *t = NEW(a, Tar);
    t->a = a;
    t->in = in;
    return t;
}

// Fills buf unless the input ends first. Returns the count, or -1 when the reader failed.
static ptrdiff_t read_full(Reader *in, void *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ptrdiff_t n = in->read(in, (char *)buf + got, len - got);
        if (n < 0) return -1;
        if (n == 0) break;
        got += (size_t)n;
    }
    return (ptrdiff_t)got;
}

static int tar_fail(Tar *t, Err *err, int kind, const char *why) {
    if (t->in->err.kind || t->in->err.msg.len)
        fail(t->a, err, t->in->err.kind, "%.*s", STR_ARG(t->in->err.msg));
    else
        fail(t->a, err, kind, "%s", why);
    return -1;
}

static bool skip(Tar *t, uint64_t n) {
    char scratch[16384];
    while (n) {
        size_t want = MIN(n, sizeof scratch);
        if (read_full(t->in, scratch, want) != (ptrdiff_t)want) return false;
        n -= want;
    }
    return true;
}

// Octal text, or (GNU) a base-256 number marked by the top bit.
static bool number(const uint8_t *p, size_t len, uint64_t *out) {
    uint64_t v = 0;
    if (p[0] & 0x80) {
        if (p[0] & 0x40) return false; // negative
        v = p[0] & 0x3f;
        for (size_t i = 1; i < len; i++) {
            if (v >> 55) return false;
            v = (v << 8) | p[i];
        }
    } else {
        size_t i = 0;
        while (i < len && p[i] == ' ') i++;
        for (; i < len && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (uint64_t)(p[i] - '0');
        if (i < len && p[i] != ' ' && p[i] != 0) return false;
    }
    *out = v;
    return true;
}

static bool checksum_matches(const uint8_t *h) {
    uint64_t want;
    if (!number(h + 148, 8, &want)) return false;
    uint64_t plain = 0;
    int64_t with_sign = 0; // some old tars summed signed bytes
    for (size_t i = 0; i < BLOCK; i++) {
        uint8_t byte = i >= 148 && i < 156 ? ' ' : h[i];
        plain += byte;
        with_sign += (signed char)byte;
    }
    return want == plain || (int64_t)want == with_sign;
}

static Str field(const uint8_t *p, size_t max) { return (Str){(const char *)p, strnlen((const char *)p, max)}; }

// Records of "length key=value\n".
static bool pax_records(Str data, Fields *f) {
    while (data.len && data.ptr[0]) {
        size_t n = 0, i = 0;
        for (; i < data.len && data.ptr[i] >= '0' && data.ptr[i] <= '9'; i++) {
            n = n * 10 + (size_t)(data.ptr[i] - '0');
            if (n > data.len) return false;
        }
        if (i == 0 || i >= data.len || data.ptr[i] != ' ' || n <= i + 1 || data.ptr[n - 1] != '\n') return false;
        Str key, value, record = {data.ptr + i + 1, n - i - 2};
        if (!str_cut(record, S("="), &key, &value)) return false;
        if (str_eq(key, S("path"))) {
            f->path = value;
        } else if (str_eq(key, S("linkpath"))) {
            f->link = value;
        } else if (str_eq(key, S("size"))) {
            if (!str_to_u64(value, &f->size)) return false;
            f->has_size = true;
        } else if (str_eq(key, S("mtime"))) {
            Str whole, fraction;
            str_cut(value, S("."), &whole, &fraction);
            if (!str_to_i64(whole, &f->mtime)) return false;
            f->has_mtime = true;
        } else if (str_starts(key, S("GNU.sparse."))) {
            return false;
        }
        data = (Str){data.ptr + n, data.len - n};
    }
    return true;
}

int tar_next(Tar *t, TarEntry *out, Err *err) {
    if (t->ended) return 0;
    Fields own = {};
    for (;;) {
        if (!skip(t, t->left) || !skip(t, t->pad))
            return tar_fail(t, err, CODEC_DAMAGED, "the tar archive ends too early");
        t->left = 0;
        t->pad = 0;
        uint8_t h[BLOCK];
        ptrdiff_t got = read_full(t->in, h, BLOCK);
        if (got < 0 || (got > 0 && got < BLOCK))
            return tar_fail(t, err, CODEC_DAMAGED, "the tar archive ends too early");
        size_t used = 0;
        while (got && used < BLOCK && !h[used]) used++;
        if (got == 0 || used == BLOCK) {
            t->ended = true;
            return 0;
        }
        uint64_t size, mode, mtime;
        if (!checksum_matches(h) || !number(h + 124, 12, &size) || !number(h + 100, 8, &mode))
            return tar_fail(t, err, CODEC_DAMAGED, "the tar archive has a damaged header");
        if (!number(h + 136, 12, &mtime)) mtime = 0;
        char type = (char)h[156];

        if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
            if (size > MAX_EXTENSION) return tar_fail(t, err, CODEC_TOO_BIG, "the tar archive has an oversized header");
            char *data = arena_alloc(t->a, size + 1);
            if (read_full(t->in, data, size) != (ptrdiff_t)size || !skip(t, -size % BLOCK))
                return tar_fail(t, err, CODEC_DAMAGED, "the tar archive ends too early");
            Str text = {data, size};
            if (type == 'L') {
                own.path = str_from(data);
            } else if (type == 'K') {
                own.link = str_from(data);
            } else if (!pax_records(text, type == 'x' ? &own : &t->global)) {
                return tar_fail(t, err, CODEC_UNSUPPORTED, "the tar archive has a damaged or sparse pax header");
            }
            continue;
        }
        if (type == 'S') return tar_fail(t, err, CODEC_UNSUPPORTED, "sparse files in tar archives are not supported");

        const Fields *g = &t->global;
        Str path = str_is_some(own.path) ? own.path : g->path;
        Str link = str_is_some(own.link) ? own.link : g->link;
        if (!str_is_some(path)) {
            Str name = field(h, 100);
            Str prefix = memcmp(h + 257, "ustar\0", 6) == 0 ? field(h + 345, 155) : (Str){"", 0};
            path = prefix.len ? str_fmt(t->a, "%.*s/%.*s", STR_ARG(prefix), STR_ARG(name)) : str_dup(t->a, name);
        }
        if (!str_is_some(link)) link = str_dup(t->a, field(h + 157, 100));
        if (own.has_size || g->has_size) size = own.has_size ? own.size : g->size;
        if (size > (uint64_t)INT64_MAX) return tar_fail(t, err, CODEC_DAMAGED, "the tar archive has a damaged header");

        TarKind kind = TAR_OTHER;
        if (type == '0' || type == 0 || type == '7') kind = TAR_FILE;
        if (type == '1') kind = TAR_HARDLINK;
        if (type == '2') kind = TAR_SYMLINK;
        if (type == '5' || (type == 0 && str_ends(path, S("/")))) kind = TAR_DIR;
        *out = (TarEntry){.kind = kind,
                          .path = path,
                          .link = link,
                          .size = size,
                          .mode = (uint32_t)(mode & 07777),
                          .mtime = own.has_mtime  ? own.mtime
                                   : g->has_mtime ? g->mtime
                                                  : (int64_t)mtime};
        t->left = size;
        t->pad = (unsigned)(-size % BLOCK);
        return 1;
    }
}

ptrdiff_t tar_read(Tar *t, void *buf, size_t len) {
    size_t want = MIN((uint64_t)len, t->left);
    if (want == 0) return 0;
    ptrdiff_t n = t->in->read(t->in, buf, want);
    if (n == 0) {
        fail(t->a, &t->in->err, CODEC_DAMAGED, "the tar archive ends too early");
        return -1;
    }
    if (n > 0) t->left -= (uint64_t)n;
    return n;
}

// ---- unpacking ------------------------------------------------------------------------------------------------------
typedef struct Parts {
    char **items;
    size_t len;
} Parts;

// The names along a path below the destination. False for an absolute path, "..", or a NUL byte.
static bool split_path(Arena *a, Str path, Parts *out) {
    if ((path.len && path.ptr[0] == '/') || str_find_char(path, 0) >= 0) return false;
    size_t slashes = 0;
    for (size_t i = 0; i < path.len; i++) slashes += path.ptr[i] == '/';
    *out = (Parts){NEW_N(a, char *, slashes + 1), 0};
    Str rest = path, part;
    while (str_next_split(&rest, '/', &part)) {
        if (part.len == 0 || str_eq(part, S("."))) continue;
        if (str_eq(part, S(".."))) return false;
        out->items[out->len++] = str_c(a, part);
    }
    return true;
}

// Whether a symlink in a folder `depth` levels down stays inside: it may go up first and then only down. Going up after
// going down could leave through another link, so it is refused.
static bool link_stays_inside(Str target, size_t depth) {
    if (target.len == 0 || target.ptr[0] == '/' || str_find_char(target, 0) >= 0) return false;
    Str rest = target, part;
    bool down = false;
    while (str_next_split(&rest, '/', &part)) {
        if (part.len == 0 || str_eq(part, S("."))) continue;
        if (!str_eq(part, S(".."))) {
            down = true;
        } else if (down || depth == 0) {
            return false;
        } else {
            depth--;
        }
    }
    return true;
}

// Opens the folder holding the last of `parts`, following no symlink. Returns -1 with errno set.
static int open_parent(int root, const Parts *parts, bool create) {
    int fd = fcntl(root, F_DUPFD_CLOEXEC, 0);
    for (size_t i = 0; fd >= 0 && i + 1 < parts->len; i++) {
        const char *name = parts->items[i];
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int next = openat(fd, name, flags);
        if (next < 0 && errno == ENOENT && create && (mkdirat(fd, name, 0755) == 0 || errno == EEXIST))
            next = openat(fd, name, flags);
        int saved = errno;
        close(fd);
        errno = saved;
        fd = next;
    }
    return fd;
}

typedef struct Extract {
    Arena *a; // reset after every entry
    Tar *tar;
    int root;
    char *buf;
    const TarEntry *entry;
    Err *err;
    Arena *keep; // for the error message
} Extract;

static bool refuse(Extract *x, int kind, const char *what, int errnum) {
    Str why = errnum ? os_error(x->a, errnum) : S("");
    return fail(x->keep, x->err, kind, "cannot unpack `%.*s`: %s%s%.*s", STR_ARG(x->entry->path), what,
                errnum ? ": " : "", STR_ARG(why));
}

static bool write_all(int fd, const char *data, size_t len) {
    while (len) {
        ssize_t n = write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
    }
    return true;
}

static bool extract_file(Extract *x, int dir, const char *name) {
    if (unlinkat(dir, name, 0) != 0 && errno != ENOENT) return refuse(x, CODEC_IO, "cannot replace it", errno);
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return refuse(x, CODEC_IO, "cannot create it", errno);
    bool ok = true;
    ptrdiff_t n;
    while (ok && (n = tar_read(x->tar, x->buf, COPY)) != 0) {
        if (n < 0)
            ok = fail(x->keep, x->err, x->tar->in->err.kind, "%.*s", STR_ARG(x->tar->in->err.msg));
        else if (!write_all(fd, x->buf, (size_t)n))
            ok = refuse(x, CODEC_IO, "cannot write it", errno);
    }
    // Never set-user-id, set-group-id or sticky.
    if (ok && fchmod(fd, x->entry->mode & 0777) != 0) ok = refuse(x, CODEC_IO, "cannot set its mode", errno);
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = (time_t)x->entry->mtime}};
    if (ok) (void)futimens(fd, times);
    if (close(fd) != 0 && ok) ok = refuse(x, CODEC_IO, "cannot write it", errno);
    return ok;
}

static bool extract_hardlink(Extract *x, int dir, const char *name) {
    Parts from;
    if (!split_path(x->a, x->entry->link, &from) || from.len == 0)
        return refuse(x, CODEC_DAMAGED, "its link points outside the folder", 0);
    int source = open_parent(x->root, &from, false);
    if (source < 0) return refuse(x, CODEC_DAMAGED, "its link target is not there", errno);
    const char *target = from.items[from.len - 1];
    struct stat st, old;
    bool ok = true;
    // A link to a symlink would move that symlink to another depth, where it may point outside.
    if (fstatat(source, target, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        ok = refuse(x, CODEC_DAMAGED, "its link target is not a file that is already there", 0);
    else if (fstatat(dir, name, &old, AT_SYMLINK_NOFOLLOW) == 0 && old.st_dev == st.st_dev && old.st_ino == st.st_ino)
        ok = true; // already the same file
    else if (unlinkat(dir, name, 0) != 0 && errno != ENOENT)
        ok = refuse(x, CODEC_IO, "cannot replace it", errno);
    else if (linkat(source, target, dir, name, 0) != 0)
        ok = refuse(x, CODEC_IO, "cannot link it", errno);
    close(source);
    return ok;
}

static bool extract_dir(Extract *x, int dir, const char *name) {
    if (mkdirat(dir, name, 0755) != 0 && errno != EEXIST) return refuse(x, CODEC_IO, "cannot create the folder", errno);
    int fd = openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return refuse(x, CODEC_DAMAGED, "something that is not a folder is in the way", errno);
    // The owner keeps every right, so that later entries can be written into it.
    bool ok = fchmod(fd, (x->entry->mode & 0777) | 0700) == 0 || refuse(x, CODEC_IO, "cannot set its mode", errno);
    close(fd);
    return ok;
}

static bool extract_entry(Extract *x) {
    const TarEntry *e = x->entry;
    if (e->kind == TAR_OTHER) return true; // devices and pipes are left out
    Parts parts;
    if (!split_path(x->a, e->path, &parts)) return refuse(x, CODEC_DAMAGED, "the path leaves the folder", 0);
    if (parts.len == 0) return e->kind == TAR_DIR || refuse(x, CODEC_DAMAGED, "the path is empty", 0);
    int dir = open_parent(x->root, &parts, true);
    if (dir < 0) return refuse(x, CODEC_DAMAGED, "its path goes through something that is not a folder", errno);
    const char *name = parts.items[parts.len - 1];
    bool ok = true;
    if (e->kind == TAR_FILE) {
        ok = extract_file(x, dir, name);
    } else if (e->kind == TAR_DIR) {
        ok = extract_dir(x, dir, name);
    } else if (e->kind == TAR_HARDLINK) {
        ok = extract_hardlink(x, dir, name);
    } else if (!link_stays_inside(e->link, parts.len - 1)) {
        ok = refuse(x, CODEC_DAMAGED, "its link points outside the folder", 0);
    } else if (unlinkat(dir, name, 0) != 0 && errno != ENOENT) {
        ok = refuse(x, CODEC_IO, "cannot replace it", errno);
    } else if (symlinkat(str_c(x->a, e->link), dir, name) != 0) {
        ok = refuse(x, CODEC_IO, "cannot create the link", errno);
    } else {
        struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_sec = (time_t)e->mtime}};
        (void)utimensat(dir, name, times, AT_SYMLINK_NOFOLLOW);
    }
    close(dir);
    return ok;
}

bool tar_extract(Arena *a, Reader *in, Str dest, Err *err) {
    Err why = {};
    if (!make_dirs(a, dest, 0755, &why)) return fail(a, err, CODEC_IO, "%.*s", STR_ARG(why.msg));
    int root = open(str_c(a, dest), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0) {
        Str os = os_error(a, errno);
        return fail(a, err, CODEC_IO, "cannot open `%.*s`: %.*s", STR_ARG(dest), STR_ARG(os));
    }
    Arena *scratch = arena_new();
    Tar *tar = tar_open(a, in);
    Extract x = {.a = scratch, .tar = tar, .root = root, .buf = xmalloc(COPY), .err = err, .keep = a};
    bool ok = true;
    for (;;) {
        TarEntry entry;
        int got = tar_next(tar, &entry, err);
        if (got <= 0) {
            ok = got == 0;
            break;
        }
        x.entry = &entry;
        ok = extract_entry(&x);
        arena_reset(scratch);
        if (!ok) break;
    }
    free(x.buf);
    arena_free(scratch);
    close(root);
    return ok;
}
