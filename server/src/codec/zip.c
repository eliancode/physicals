// Zip archives: the central directory (with Zip64), reading one entry, and writing small archives.
#include "base/hash.h"
#include "base/os.h"
#include "codec/codec.h"
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    LOCAL_SIG = 0x04034b50,
    CENTRAL_SIG = 0x02014b50,
    END_SIG = 0x06054b50,
    END64_SIG = 0x06064b50,
    LOCATOR_SIG = 0x07064b50,
    LOCAL_LEN = 30,
    CENTRAL_LEN = 46,
    END_LEN = 22,
    END64_LEN = 56,
    LOCATOR_LEN = 20,
    TAIL_LEN = END_LEN + 65535 + LOCATOR_LEN + END64_LEN,
    FLAG_ENCRYPTED = 1,
    FLAG_UTF8 = 0x800,
    METHOD_ENCRYPTED = 0xffff, // stands for "encrypted", which nothing here reads
};

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

// Bytes of the archive, from memory or from the file.
static bool fetch(const Zip *z, uint64_t offset, void *buf, size_t len) {
    if (z->fd < 0) {
        if (offset > z->data.len || len > z->data.len - offset) return false;
        if (len) memcpy(buf, z->data.ptr + offset, len);
        return true;
    }
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(z->fd, (char *)buf + got, len - got, (off_t)(offset + got));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static bool damaged(Arena *a, Err *err, const char *why) {
    return fail(a, err, CODEC_DAMAGED, "not a readable zip archive: %s", why);
}

// Zip64 sizes and offsets replace the 32-bit fields that are all ones, in this order.
static void zip64_extra(const uint8_t *extra, size_t len, uint64_t *values[3]) {
    while (len >= 4) {
        size_t id = le16(extra), size = le16(extra + 2);
        if (size > len - 4) return;
        if (id == 1) {
            const uint8_t *p = extra + 4;
            size_t left = size;
            for (int i = 0; i < 3; i++) {
                if (*values[i] != 0xffffffffU || left < 8) continue;
                *values[i] = le64(p);
                p += 8;
                left -= 8;
            }
            return;
        }
        extra += 4 + size;
        len -= 4 + size;
    }
}

static bool read_directory(Arena *a, Zip *z, const uint8_t *cd, uint64_t cd_size, uint64_t count, uint64_t base,
                           uint64_t total, Err *err) {
    uint64_t at = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (cd_size - at < CENTRAL_LEN || le32(cd + at) != CENTRAL_SIG) return damaged(a, err, "bad directory entry");
        const uint8_t *h = cd + at;
        size_t name_len = le16(h + 28), extra_len = le16(h + 30), comment_len = le16(h + 32);
        if (cd_size - at - CENTRAL_LEN < name_len + extra_len + comment_len)
            return damaged(a, err, "the directory ends too early");
        uint64_t packed = le32(h + 20), size = le32(h + 24), offset = le32(h + 42);
        uint64_t *values[3] = {&size, &packed, &offset};
        zip64_extra(h + CENTRAL_LEN + name_len, extra_len, values);
        if (offset > total - base || packed > total) return damaged(a, err, "an entry lies outside the archive");
        ZipEntry e = {
            .name = str_dup(a, (Str){(const char *)h + CENTRAL_LEN, name_len}),
            .size = size,
            .packed = packed,
            .header = base + offset,
            .crc = le32(h + 16),
            .method = le16(h + 8) & FLAG_ENCRYPTED ? METHOD_ENCRYPTED : (uint16_t)le16(h + 10),
            .mode = le16(h + 4) >> 8 == 3 ? le32(h + 38) >> 16 : 0, // made on Unix
        };
        list_push(a, &z->entries, e);
        at += CENTRAL_LEN + name_len + extra_len + comment_len;
    }
    return true;
}

static bool open_directory(Arena *a, Zip *z, uint64_t total, Err *err) {
    size_t tail_len = MIN(total, (uint64_t)TAIL_LEN);
    if (tail_len < END_LEN) return damaged(a, err, "it is too short");
    uint64_t tail_at = total - tail_len;
    uint8_t *tail = xmalloc(tail_len);
    bool ok = fetch(z, tail_at, tail, tail_len);
    size_t end = tail_len - END_LEN + 1;
    if (ok) {
        while (end > 0 &&
               !(le32(tail + end - 1) == END_SIG && le16(tail + end - 1 + 20) <= tail_len - (end - 1) - END_LEN))
            end--;
        ok = end > 0;
    }
    if (!ok) {
        free(tail);
        return damaged(a, err, "there is no end of directory");
    }
    end--;
    uint64_t count = le16(tail + end + 10), cd_size = le32(tail + end + 12), cd_offset = le32(tail + end + 16);
    uint64_t cd_end = tail_at + end; // where the directory really ends
    if (end >= LOCATOR_LEN && le32(tail + end - LOCATOR_LEN) == LOCATOR_SIG) {
        // The Zip64 record normally sits right before its locator; data in front of the archive shifts both.
        size_t locator = end - LOCATOR_LEN;
        if (locator >= END64_LEN && le32(tail + locator - END64_LEN) == END64_SIG) {
            const uint8_t *r = tail + locator - END64_LEN;
            count = le64(r + 32);
            cd_size = le64(r + 40);
            cd_offset = le64(r + 48);
            cd_end = tail_at + locator - END64_LEN;
        } else {
            free(tail);
            return damaged(a, err, "the Zip64 directory is not where it should be");
        }
    }
    free(tail);
    if (cd_size > cd_end || cd_offset > cd_end - cd_size || count > cd_size / CENTRAL_LEN)
        return damaged(a, err, "the directory sizes do not fit");
    if (cd_size > (1U << 30)) return fail(a, err, CODEC_TOO_BIG, "the zip directory is larger than 1 GiB");
    uint64_t base = cd_end - cd_size - cd_offset; // bytes in front of the archive
    uint8_t *cd = xmalloc(cd_size + 1);
    ok = fetch(z, cd_end - cd_size, cd, cd_size) ? read_directory(a, z, cd, cd_size, count, base, total, err)
                                                 : damaged(a, err, "the directory cannot be read");
    free(cd);
    return ok;
}

bool zip_open(Arena *a, Str data, Zip *out, Err *err) {
    *out = (Zip){.fd = -1, .data = data};
    return open_directory(a, out, data.len, err);
}

bool zip_open_fd(Arena *a, int fd, Zip *out, Err *err) {
    *out = (Zip){.fd = fd};
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        Str why = os_error(a, errno);
        return fail(a, err, CODEC_IO, "cannot read the zip archive: %.*s", STR_ARG(why));
    }
    return open_directory(a, out, (uint64_t)st.st_size, err);
}

const ZipEntry *zip_find(const Zip *z, Str name) {
    for (size_t i = z->entries.len; i-- > 0;) // the last of equal names wins
        if (str_eq(z->entries.items[i].name, name)) return &z->entries.items[i];
    return nullptr;
}

// Where the entry's packed bytes start.
static bool data_offset(const Zip *z, const ZipEntry *e, uint64_t *out) {
    uint8_t h[LOCAL_LEN];
    if (!fetch(z, e->header, h, LOCAL_LEN) || le32(h) != LOCAL_SIG) return false;
    *out = e->header + LOCAL_LEN + le16(h + 26) + le16(h + 28);
    return true;
}

static bool readable(const ZipEntry *e) { return e->method == 8 || (e->method == 0 && e->packed == e->size); }

// Checks that what comes out is exactly as long as the directory says and has its CRC.
typedef struct Checked {
    Reader r;
    Arena *a;
    Reader *in;
    uint64_t size, seen;
    uint32_t crc, want;
    bool verified, failed;
} Checked;

static ptrdiff_t checked_fail(Checked *c, int kind, const char *why) {
    c->failed = true;
    fail(c->a, &c->r.err, kind, "%s", why);
    return -1;
}

static ptrdiff_t checked_read(Reader *r, void *buf, size_t len) {
    Checked *c = (Checked *)r;
    if (c->failed) return -1;
    if (len == 0 || c->verified) return 0;
    ptrdiff_t n = c->in->read(c->in, buf, len);
    if (n < 0) return checked_fail(c, c->in->err.kind, str_c(c->a, c->in->err.msg));
    c->seen += (uint64_t)n;
    if (c->seen > c->size) return checked_fail(c, CODEC_DAMAGED, "a zip entry is larger than it says");
    c->crc = crc32(c->crc, buf, (size_t)n);
    if (n == 0 && c->seen < c->size) return checked_fail(c, CODEC_DAMAGED, "a zip entry is shorter than it says");
    if (c->seen == c->size) { // verify before the last bytes are handed out
        char extra;
        ptrdiff_t more = c->in->read(c->in, &extra, 1);
        if (more < 0) return checked_fail(c, c->in->err.kind, str_c(c->a, c->in->err.msg));
        if (more > 0) return checked_fail(c, CODEC_DAMAGED, "a zip entry is larger than it says");
        if (c->crc != c->want) return checked_fail(c, CODEC_DAMAGED, "the CRC of a zip entry does not match");
        c->verified = true;
    }
    return n;
}

Reader *zip_reader(Arena *a, const Zip *z, const ZipEntry *e) {
    uint64_t at;
    if (!readable(e) || !data_offset(z, e, &at)) return nullptr;
    Reader *in;
    if (z->fd >= 0)
        in = reader_file(a, z->fd, at, e->packed);
    else if (at <= z->data.len && e->packed <= z->data.len - at)
        in = reader_mem(a, (Str){z->data.ptr + at, e->packed});
    else
        return nullptr;
    Checked *c = NEW(a, Checked);
    c->r.read = checked_read;
    c->a = a;
    c->in = e->method == 8 ? reader_inflate(a, in) : in;
    c->size = e->size;
    c->want = e->crc;
    return &c->r;
}

bool zip_read(Arena *a, const Zip *z, const ZipEntry *e, size_t max_out, Str *out, Err *err) {
    if (e->size > max_out)
        return fail(a, err, CODEC_TOO_BIG, "`%.*s` in the zip archive is larger than the limit of %zu bytes",
                    STR_ARG(e->name), max_out);
    if (!readable(e))
        return fail(a, err, CODEC_UNSUPPORTED, "`%.*s` in the zip archive is encrypted or packed in an unsupported way",
                    STR_ARG(e->name));
    uint64_t at, total = z->data.len;
    struct stat st;
    if (z->fd >= 0) total = fstat(z->fd, &st) == 0 ? (uint64_t)st.st_size : 0;
    if (!data_offset(z, e, &at) || at > total || e->packed > total - at) return damaged(a, err, "an entry is cut off");

    Str packed = {}, data;
    char *temp = nullptr;
    if (z->fd < 0) {
        packed = (Str){z->data.ptr + at, e->packed};
    } else {
        temp = xmalloc(e->packed + 1);
        if (!fetch(z, at, temp, e->packed)) {
            free(temp);
            return damaged(a, err, "an entry cannot be read");
        }
        packed = (Str){temp, e->packed};
    }
    bool ok = true;
    if (e->method == 8) {
        Err why = {};
        if (!inflate_raw(a, packed, e->size, &data, &why))
            ok = fail(a, err, CODEC_DAMAGED, "`%.*s` in the zip archive: %.*s", STR_ARG(e->name), STR_ARG(why.msg));
    } else {
        data = str_dup(a, packed);
    }
    free(temp);
    if (ok && (data.len != e->size || crc32(0, data.ptr, data.len) != e->crc))
        ok = fail(a, err, CODEC_DAMAGED, "`%.*s` in the zip archive does not match its size or CRC", STR_ARG(e->name));
    if (ok) *out = data;
    return ok;
}

// ---- writing --------------------------------------------------------------------------------------------------------
typedef struct Written {
    Str name;
    uint32_t crc, packed, size, offset;
    uint16_t method, flags;
} Written;

struct ZipWriter {
    Arena *a;
    Buf *out;
    size_t start; // the archive may follow other bytes in the buffer
    LIST(Written) entries;
};

ZipWriter *zip_writer(Arena *a, Buf *out) {
    ZipWriter *w = NEW(a, ZipWriter);
    w->a = a;
    w->out = out;
    w->start = out->len;
    return w;
}

static void add16(Buf *b, uint32_t v) {
    char p[2] = {(char)v, (char)(v >> 8)};
    buf_add(b, p, 2);
}

static void add32(Buf *b, uint32_t v) {
    add16(b, v & 0xffff);
    add16(b, v >> 16);
}

// The fields the local header and the directory share: version needed up to the name length.
static void add_common(Buf *b, const Written *e) {
    add16(b, 20);
    add16(b, e->flags);
    add16(b, e->method);
    add16(b, 0);    // time 00:00
    add16(b, 0x21); // date 1980-01-01, so equal input gives equal archives
    add32(b, e->crc);
    add32(b, e->packed);
    add32(b, e->size);
    add16(b, (uint32_t)e->name.len);
}

void zip_add(ZipWriter *w, Str name, Str data, bool compress) {
    size_t offset = w->out->len - w->start;
    // These archives are our own and small; Zip64 is only read.
    if (name.len > 0xffff || data.len >= 0xffffffffU || offset >= 0xffffffffU || w->entries.len >= 0xfffe)
        die("zip: the archive is too large to write without Zip64");
    Arena *scratch = arena_new();
    Str packed = compress ? deflate_raw(scratch, data) : data;
    if (packed.len >= 0xffffffffU) die("zip: the archive is too large to write without Zip64");
    Written e = {.name = str_dup(w->a, name),
                 .crc = crc32(0, data.ptr, data.len),
                 .packed = (uint32_t)packed.len,
                 .size = (uint32_t)data.len,
                 .offset = (uint32_t)offset,
                 .method = compress ? 8 : 0};
    for (size_t i = 0; i < name.len; i++)
        if ((unsigned char)name.ptr[i] >= 0x80) e.flags = FLAG_UTF8;
    add32(w->out, LOCAL_SIG);
    add_common(w->out, &e);
    add16(w->out, 0);
    buf_str(w->out, name);
    if (packed.len) buf_str(w->out, packed);
    list_push(w->a, &w->entries, e);
    arena_free(scratch);
}

void zip_finish(ZipWriter *w) {
    size_t cd_at = w->out->len - w->start;
    list_for(Written, e, &w->entries) {
        add32(w->out, CENTRAL_SIG);
        add16(w->out, 3 << 8 | 30); // made on Unix
        add_common(w->out, e);
        add16(w->out, 0); // extra
        add16(w->out, 0); // comment
        add16(w->out, 0); // disk
        add16(w->out, 0); // internal attributes
        add32(w->out, (uint32_t)(S_IFREG | 0644) << 16);
        add32(w->out, e->offset);
        buf_str(w->out, e->name);
    }
    size_t cd_size = w->out->len - w->start - cd_at;
    if (cd_at >= 0xffffffffU || cd_size >= 0xffffffffU) die("zip: the archive is too large to write without Zip64");
    add32(w->out, END_SIG);
    add32(w->out, 0);
    add16(w->out, (uint32_t)w->entries.len);
    add16(w->out, (uint32_t)w->entries.len);
    add32(w->out, (uint32_t)cd_size);
    add32(w->out, (uint32_t)cd_at);
    add16(w->out, 0);
}
