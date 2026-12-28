// Inflate (whole and streaming, raw, zlib and gzip), the basic readers, and deflate.
#include "base/hash.h"
#include "codec/codec.h"
#include "test.h"
#include <fcntl.h>
#include <unistd.h>

static const char *const DATA = "tests/codec/data/core";

static uint32_t rnd_state = 1;
static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

static Str data_file(Arena *a, Str name) {
    Str out;
    Err err = {};
    if (!file_read(a, path_join(a, str_from(DATA), name), SIZE_MAX, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

static StrList data_names(Arena *a) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, str_from(DATA), &names, &err)) die("%.*s", STR_ARG(err.msg));
    return names;
}

// Whether `got` is the plain text named by the first part of a vector's file name.
static bool is_plain(Arena *a, Str vector, Str got) {
    Str name, rest, line, sums = data_file(a, S("sums"));
    str_cut(vector, S("."), &name, &rest);
    while (str_next_line(&sums, &line)) {
        Str key, len, crc;
        str_next_word(&line, &key);
        str_next_word(&line, &len);
        str_next_word(&line, &crc);
        uint64_t n = 0, c = 0;
        str_to_u64(len, &n);
        str_to_u64(crc, &c);
        if (str_eq(key, name)) return got.len == n && crc32(0, got.ptr, got.len) == c;
    }
    return false;
}

// A source that gives a few bytes at a time, as a pipe might.
typedef struct Trickle {
    Reader r;
    Str rest;
    size_t most;
} Trickle;

static ptrdiff_t trickle_read(Reader *r, void *buf, size_t len) {
    Trickle *t = (Trickle *)r;
    size_t some = 1 + rnd() % t->most; // MIN evaluates its arguments twice
    size_t n = MIN(MIN(len, t->rest.len), some);
    if (n) memcpy(buf, t->rest.ptr, n);
    t->rest = str_from_pos(t->rest, n);
    return (ptrdiff_t)n;
}

static Reader *trickle(Arena *a, Str data, size_t most) {
    Trickle *t = NEW(a, Trickle);
    *t = (Trickle){.r = {.read = trickle_read}, .rest = data, .most = most};
    return &t->r;
}

// Reads a stream in uneven pieces.
static bool drain(Arena *a, Reader *r, size_t most, size_t limit, Str *out) {
    Buf b = {};
    bool ok = false;
    for (;;) {
        char piece[8192];
        size_t ask = 1 + rnd() % MIN(most, sizeof piece);
        ptrdiff_t n = r->read(r, piece, ask);
        if (n <= 0 || b.len > limit) {
            ok = n == 0;
            break;
        }
        buf_add(&b, piece, (size_t)n);
    }
    *out = buf_take(&b, a);
    return ok;
}

static bool decode(Arena *a, Str name, Str in, size_t max, Str *out, Err *err) {
    if (str_ends(name, S(".raw"))) return inflate_raw(a, in, max, out, err);
    if (str_ends(name, S(".zlib"))) return inflate_zlib(a, in, max, out, err);
    Reader *r = reader_gzip(a, reader_mem(a, in));
    return reader_all(a, r, max, out, err);
}

static bool is_vector(Str name) {
    return str_ends(name, S(".raw")) || str_ends(name, S(".zlib")) || str_ends(name, S(".gz"));
}

TEST(vectors) {
    Arena *a = arena_new();
    StrList names = data_names(a);
    int seen = 0;
    list_for(Str, name, &names) {
        if (!is_vector(*name) || str_has(*name, S(".tar."))) continue;
        test_context = str_c(a, *name);
        seen++;
        Str in = data_file(a, *name), out = {};
        Err err = {};
        bool ok = decode(a, *name, in, SIZE_MAX, &out, &err);
        CHECK(ok);
        if (!ok) fprintf(stderr, "  %.*s\n", STR_ARG(err.msg));
        CHECK(is_plain(a, *name, out));
        // The limit is exact: the whole size passes, one byte less does not.
        Str again;
        CHECK(decode(a, *name, in, out.len, &again, &err));
        if (out.len) {
            CHECK(!decode(a, *name, in, out.len - 1, &again, &err));
            CHECK_INT(err.kind, CODEC_TOO_BIG);
        }
        if (str_ends(*name, S(".zlib"))) continue;
        bool gz = str_ends(*name, S(".gz"));
        for (int round = 0; round < 3; round++) {
            size_t most = round == 0 ? 1 : round == 1 ? 40 : 100000;
            Reader *source = trickle(a, in, most);
            Reader *r = gz ? reader_gzip(a, source) : reader_inflate(a, source);
            Str streamed;
            CHECK(drain(a, r, round == 0 ? 100 : 8192, SIZE_MAX, &streamed));
            CHECK(is_plain(a, *name, streamed));
            char one;
            CHECK_INT(r->read(r, &one, 1), 0);
        }
    }
    CHECK(seen > 0);
    arena_free(a);
}

TEST(damaged) {
    Arena *a = arena_new();
    StrList names = data_names(a);
    Arena *s = arena_new();
    list_for(Str, name, &names) {
        if (!is_vector(*name) || str_has(*name, S(".tar."))) continue;
        test_context = str_c(a, *name);
        Str full = data_file(a, *name), out;
        bool gz = str_ends(*name, S(".gz"));
        bool one_member = !str_has(*name, S("members")) && !str_has(*name, S("padded"));
        size_t step = full.len < 600 ? 1 : full.len / 150;
        for (size_t cut = 0; cut < full.len; cut += cut + 16 >= full.len ? 1 : step) {
            Err err = {};
            // A copy of exactly that size, so that reading past it is seen by the sanitizer.
            Str part = {arena_copy(s, full.ptr, cut), cut};
            bool ok = decode(s, *name, part, 1 << 20, &out, &err);
            if (one_member) CHECK(!ok);
            Reader *r = gz ? reader_gzip(s, trickle(s, part, 9)) : reader_inflate(s, trickle(s, part, 9));
            bool streamed = drain(s, r, 8192, 1 << 20, &out);
            if (one_member && str_ends(*name, S(".raw"))) CHECK(!streamed);
            arena_reset(s);
        }
        for (int i = 0; i < 300; i++) {
            char *copy = arena_copy(s, full.ptr, full.len);
            for (int k = 0; k < 1 + i % 4; k++) {
                // Half of the changes are in the first bytes, where headers and code lengths are.
                size_t at = rnd() % (i % 2 ? full.len : MIN(full.len, 80));
                copy[at] = (char)(copy[at] ^ (1 << (rnd() % 8)));
            }
            Str bad = {copy, full.len};
            Err err = {};
            (void)decode(s, *name, bad, 1 << 20, &out, &err);
            Reader *r = gz ? reader_gzip(s, trickle(s, bad, 5000)) : reader_inflate(s, trickle(s, bad, 5000));
            (void)drain(s, r, 8192, 1 << 20, &out);
            arena_reset(s);
        }
    }
    for (int i = 0; i < 20000; i++) { // noise
        size_t n = rnd() % 200;
        char *noise = arena_alloc(s, n);
        for (size_t k = 0; k < n; k++) noise[k] = (char)rnd();
        Str out;
        Err err = {};
        (void)inflate_raw(s, (Str){noise, n}, 100000, &out, &err);
        arena_reset(s);
    }
    arena_free(s);
    arena_free(a);
}

TEST(refused) {
    Arena *a = arena_new();
    Str out;
    Err err = {};
    // A distance before the start: fixed block, length 3, distance 1, with nothing written yet.
    CHECK(!inflate_raw(a, S("\x03\x02\x00"), 100, &out, &err));
    CHECK_INT(err.kind, CODEC_DAMAGED);
    CHECK(!inflate_raw(a, S("\x07"), 100, &out, &err));                              // block type 3
    CHECK(!inflate_raw(a, S("\x01\x01\x00\x00\x00"), 100, &out, &err));              // stored with a wrong complement
    CHECK(!inflate_zlib(a, S("\x78\x9d\x03\x00\x00\x00\x00\x01"), 100, &out, &err)); // header check
    CHECK(!inflate_zlib(a, S("\x78\x9c\x03\x00\x00\x00\x00\x02"), 100, &out, &err)); // Adler-32
    CHECK(inflate_zlib(a, S("\x78\x9c\x03\x00\x00\x00\x00\x01"), 0, &out, &err));
    CHECK_INT(out.len, 0);
    Str zeros = data_file(a, S("zeros.l9.gz"));
    CHECK(!reader_all(a, reader_gzip(a, reader_mem(a, zeros)), 1000, &out, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    Buf padded = {};
    buf_str(&padded, data_file(a, S("text.padded.gz")));
    buf_str(&padded, S("junk"));
    Str trailing = buf_take(&padded, a);
    CHECK(!reader_all(a, reader_gzip(a, reader_mem(a, trailing)), SIZE_MAX, &out, &err));
    CHECK(!reader_all(a, reader_gzip(a, reader_mem(a, S(""))), SIZE_MAX, &out, &err));
    arena_free(a);
}

TEST(file_reader) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "codec"), path = path_join(a, dir, S("f"));
    Str gz = data_file(a, S("text.members.gz"));
    Err err = {};
    Buf framed = {}; // not str_fmt: its %.*s stops at a zero byte
    buf_str(&framed, S("xx"));
    buf_str(&framed, gz);
    buf_str(&framed, S("yy"));
    REQUIRE(file_write(a, path, buf_take(&framed, a), 0600, &err));
    int fd = open(str_c(a, path), O_RDONLY);
    REQUIRE(fd >= 0);
    Str out;
    CHECK(reader_all(a, reader_gzip(a, reader_file(a, fd, 2, gz.len)), SIZE_MAX, &out, &err));
    CHECK(is_plain(a, S("text.members.gz"), out));
    CHECK(reader_all(a, reader_file(a, fd, 0, 2), 2, &out, &err));
    CHECK_STR(out, S("xx"));
    close(fd);
    CHECK(!reader_all(a, reader_gzip(a, reader_file(a, -1, 0, 100)), SIZE_MAX, &out, &err));
    CHECK_INT(err.kind, CODEC_IO); // the source's error comes through
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

// Inputs of every character for the compressor.
static Str sample(Arena *a, int kind) {
    static const size_t sizes[] = {0, 1, 2, 3, 4, 5, 70000, 400000};
    Buf b = {};
    if (kind < 6) {
        for (size_t i = 0; i < sizes[kind]; i++) buf_char(&b, 'a');
    } else if (kind == 6) { // noise: stored blocks
        for (int i = 0; i < 150000; i++) buf_char(&b, (char)rnd());
    } else if (kind == 7) { // one byte: the longest matches, distance one
        for (int i = 0; i < 300000; i++) buf_char(&b, 0);
    } else if (kind == 8) { // text like G-code
        for (int i = 0; i < 12000; i++)
            buf_fmt(&b, "G1 X%u.%03u Y%u.%03u E0.%04u\n", rnd() % 256, rnd() % 1000, rnd() % 256, rnd() % 1000,
                    rnd() % 500);
    } else if (kind == 9) { // very uneven frequencies, which need the length limit
        uint32_t f1 = 1, f2 = 1;
        for (int s = 0; s < 24 && b.len < 200000; s++) {
            for (uint32_t i = 0; i < f1; i++) buf_char(&b, (char)('A' + s));
            uint32_t next = f1 + f2;
            f1 = f2;
            f2 = next;
        }
        for (size_t i = b.len; i > 1; i--) {
            size_t j = rnd() % i;
            char t = b.ptr[i - 1];
            b.ptr[i - 1] = b.ptr[j];
            b.ptr[j] = t;
        }
    } else if (kind == 10) { // repeats at the edge of the window
        for (int i = 0; i < 40000; i++) buf_char(&b, (char)(rnd() % 251));
        for (int i = 0; i < 200000; i++) buf_char(&b, b.ptr[b.len - (i / 50000 % 2 ? 32768 : 32767)]);
    } else { // few symbols, short matches
        for (int i = 0; i < 100000; i++) buf_char(&b, (char)('a' + rnd() % 3));
    }
    return buf_take(&b, a);
}
enum { SAMPLES = 12 };

TEST(deflate) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "codec");
    Err err = {};
    size_t ours[SAMPLES];
    for (int i = 0; i < SAMPLES; i++) {
        test_context = str_c(a, str_fmt(a, "sample %d", i));
        Str plain = sample(a, i), raw = deflate_raw(a, plain), zlib = deflate_zlib(a, plain), back;
        ours[i] = zlib.len;
        CHECK(inflate_raw(a, raw, plain.len, &back, &err));
        CHECK_STR(back, plain);
        CHECK(inflate_zlib(a, zlib, plain.len, &back, &err));
        CHECK_STR(back, plain);
        CHECK(drain(a, reader_inflate(a, trickle(a, raw, 100000)), 8192, SIZE_MAX, &back));
        CHECK(str_eq(back, plain));
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%d.plain", i)), plain, 0600, &err));
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%d.raw", i)), raw, 0600, &err));
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%d.zlib", i)), zlib, 0600, &err));
    }
    // zlib reads ours, and we read zlib's.
    ProcSpec spec = {.in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE};
    list_push(a, &spec.argv, S("python3"));
    list_push(a, &spec.argv, S("-I"));
    list_push(a, &spec.argv, S("tests/codec/make_vectors.py"));
    list_push(a, &spec.argv, S("check"));
    list_push(a, &spec.argv, dir);
    ProcResult result;
    REQUIRE(proc_run(a, spec, (ProcLimits){.timeout_ms = 60000}, &result, &err));
    CHECK_INT(result.exit_code, 0);
    if (result.exit_code != 0) fprintf(stderr, "%.*s\n", STR_ARG(result.err));
    Str line;
    int sizes = 0;
    while (str_next_line(&result.out, &line)) {
        Str word, name, size;
        str_next_word(&line, &word);
        str_next_word(&line, &name);
        str_next_word(&line, &size);
        uint64_t i = 0, theirs = 0;
        REQUIRE(str_to_u64(name, &i) && str_to_u64(size, &theirs) && i < SAMPLES);
        test_context =
            str_c(a, str_fmt(a, "sample %d: %zu bytes, zlib %llu", (int)i, ours[i], (unsigned long long)theirs));
        CHECK(ours[i] <= theirs + theirs / 10 + 16); // about as good as level 6
        sizes++;
    }
    CHECK_INT(sizes, SAMPLES);
    static const char *const made[] = {"py1", "py9", "pygz"};
    for (int i = 0; i < SAMPLES; i++) {
        Str plain, packed, back;
        REQUIRE(file_read(a, path_join(a, dir, str_fmt(a, "%d.plain", i)), SIZE_MAX, &plain, &err));
        for (int k = 0; k < 3; k++) {
            test_context = str_c(a, str_fmt(a, "%d.%s", i, made[k]));
            REQUIRE(file_read(a, path_join(a, dir, str_fmt(a, "%d.%s", i, made[k])), SIZE_MAX, &packed, &err));
            if (k < 2)
                CHECK(inflate_zlib(a, packed, plain.len, &back, &err));
            else
                CHECK(reader_all(a, reader_gzip(a, reader_mem(a, packed)), plain.len, &back, &err));
            CHECK(str_eq(back, plain));
        }
    }
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST_MAIN
