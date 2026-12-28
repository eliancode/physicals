// The two sources a chain of readers starts from, and collecting a chain into one buffer.
#include "codec/codec.h"
#include <errno.h>
#include <unistd.h>

typedef struct FileReader {
    Reader r;
    Arena *a;
    int fd;
    uint64_t offset, left;
} FileReader;

static ptrdiff_t file_read_some(Reader *r, void *buf, size_t len) {
    FileReader *f = (FileReader *)r;
    size_t want = MIN((uint64_t)len, f->left);
    if (want == 0) return 0;
    ssize_t n;
    do n = pread(f->fd, buf, want, (off_t)f->offset);
    while (n < 0 && errno == EINTR);
    if (n < 0) {
        Str why = os_error(f->a, errno);
        fail(f->a, &r->err, CODEC_IO, "cannot read the file: %.*s", STR_ARG(why));
        return -1;
    }
    f->offset += (uint64_t)n;
    f->left -= (uint64_t)n;
    return n;
}

Reader *reader_file(Arena *a, int fd, uint64_t offset, uint64_t len) {
    FileReader *f = NEW(a, FileReader);
    *f = (FileReader){.r = {.read = file_read_some}, .a = a, .fd = fd, .offset = offset, .left = len};
    return &f->r;
}

typedef struct MemReader {
    Reader r;
    Str rest;
} MemReader;

static ptrdiff_t mem_read_some(Reader *r, void *buf, size_t len) {
    MemReader *m = (MemReader *)r;
    size_t n = MIN(len, m->rest.len);
    if (n) {
        memcpy(buf, m->rest.ptr, n);
        m->rest = (Str){m->rest.ptr + n, m->rest.len - n};
    }
    return (ptrdiff_t)n;
}

Reader *reader_mem(Arena *a, Str data) {
    MemReader *m = NEW(a, MemReader);
    *m = (MemReader){.r = {.read = mem_read_some}, .rest = data};
    return &m->r;
}

bool reader_all(Arena *a, Reader *r, size_t max_out, Str *out, Err *err) {
    // One byte more than allowed is asked for, to tell "exactly the limit" from "too big".
    size_t limit = max_out < SIZE_MAX - 1 ? max_out + 1 : max_out;
    size_t cap = MIN((size_t)65536, limit), len = 0;
    char *data = xmalloc(cap + 1);
    for (;;) {
        if (len == cap) {
            if (len >= limit) break;
            cap = cap > limit / 2 ? limit : cap * 2;
            data = xrealloc(data, cap + 1);
        }
        ptrdiff_t n = r->read(r, data + len, cap - len);
        if (n < 0) {
            free(data);
            return fail(a, err, r->err.kind, "%.*s", STR_ARG(r->err.msg));
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    if (len > max_out) {
        free(data);
        return fail(a, err, CODEC_TOO_BIG, "the data is larger than the limit of %zu bytes", max_out);
    }
    data[len] = 0;
    arena_defer(a, free, data);
    *out = (Str){data, len};
    return true;
}
