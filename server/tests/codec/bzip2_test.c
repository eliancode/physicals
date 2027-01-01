// reader_bzip2 against committed vectors made with the bzip2 tool (1.0.8), against the installed tool on generated
// data, and against damaged input.
#include "base/hash.h"
#include "codec/codec.h"
#include "test.h"

#define DATA PHYSICAL_ROOT "/tests/codec/data/bzip2/"

typedef struct Original {
    size_t len;
    uint64_t hash;
} Original;
static const Original SAMPLE = {18000, 0x4dfeda9553ad4584ULL}, LARGE = {700000, 0xf05b4e1e718bbbb7ULL},
                      ZEROS = {1000000, 0x8a76d36d39caaeccULL}, RANDOM = {3000, 0x41949b39edde108fULL},
                      ONE = {1, 0x5c80c09683041123ULL}, EMPTY = {0, 0xef46db3751d8e999ULL},
                      RUNS = {2071, 0xe4fd77f8403e34e1ULL};

typedef struct Vector {
    const char *file;
    const Original *original;
} Vector;
static const Vector VECTORS[] = {
    {"sample-1", &SAMPLE}, {"sample-9", &SAMPLE}, {"large-1", &LARGE}, {"large-9", &LARGE}, {"zeros", &ZEROS},
    {"random", &RANDOM},   {"empty", &EMPTY},     {"one", &ONE},       {"runs", &RUNS},     {"streams", &SAMPLE},
};

static Str vector(Arena *a, const char *name) {
    Str out;
    Err err = {};
    if (!file_read(a, str_fmt(a, DATA "%s.bz2", name), SIZE_MAX, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

static bool decode(Arena *a, Str in, Str *out, Err *err) {
    return reader_all(a, reader_bzip2(a, reader_mem(a, in)), 64u << 20, out, err);
}

static bool matches(Str out, const Original *o) { return out.len == o->len && xxh64(out.ptr, out.len, 0) == o->hash; }

typedef struct Trickle {
    Reader r;
    Arena *a;
    Str data;
    size_t at, step, fail_at;
} Trickle;
static ptrdiff_t trickle_read(Reader *r, void *buf, size_t len) {
    Trickle *t = (Trickle *)r;
    if (t->at >= t->fail_at) {
        fail(t->a, &r->err, CODEC_IO, "the disk is on fire");
        return -1;
    }
    size_t n = MIN(MIN(len, t->step), MIN(t->data.len - t->at, t->fail_at - t->at));
    memcpy(buf, t->data.ptr + t->at, n);
    t->at += n;
    return (ptrdiff_t)n;
}
static Reader *trickle(Arena *a, Str data, size_t step, size_t fail_at) {
    Trickle *t = NEW(a, Trickle);
    *t = (Trickle){.r = {.read = trickle_read}, .a = a, .data = data, .step = step, .fail_at = fail_at};
    return &t->r;
}

TEST(vectors) {
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(VECTORS); i++) {
        test_context = VECTORS[i].file;
        arena_reset(a);
        Str out = {};
        Err err = {};
        bool ok = decode(a, vector(a, VECTORS[i].file), &out, &err);
        CHECK(ok);
        if (!ok)
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
        else
            CHECK(matches(out, VECTORS[i].original));
    }
    arena_free(a);
}

TEST(small_reads) {
    static const size_t in_steps[] = {1, 7, 4096}, out_steps[] = {1, 13, 100000};
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(VECTORS); i++)
        for (size_t j = 0; j < 3; j++) {
            test_context = VECTORS[i].file;
            arena_reset(a);
            Reader *z = reader_bzip2(a, trickle(a, vector(a, VECTORS[i].file), in_steps[j], SIZE_MAX));
            Buf out = {};
            static char chunk[100000];
            ptrdiff_t n;
            while ((n = z->read(z, chunk, out_steps[j])) > 0) buf_add(&out, chunk, (size_t)n);
            CHECK_INT(n, 0);
            CHECK_INT(z->read(z, chunk, 1), 0);
            CHECK(matches(buf_view(&out), VECTORS[i].original));
            buf_free(&out);
        }
    arena_free(a);
}

TEST(input_errors_pass_through) {
    Arena *a = arena_new();
    Str in = vector(a, "large-1");
    for (size_t at = 0; at < in.len; at += in.len / 7) {
        Str out;
        Err err = {};
        CHECK(!reader_all(a, reader_bzip2(a, trickle(a, in, 1000, at)), SIZE_MAX, &out, &err));
        CHECK_INT(err.kind, CODEC_IO);
        CHECK_STR(err.msg, S("the disk is on fire"));
    }
    arena_free(a);
}

static void refused(Arena *a, const char *what, Str in, int kind) {
    test_context = what;
    Reader *z = reader_bzip2(a, reader_mem(a, in));
    char chunk[4096];
    ptrdiff_t n;
    while ((n = z->read(z, chunk, sizeof chunk)) > 0) {}
    CHECK_INT(n, -1);
    CHECK_INT(z->err.kind, kind);
    CHECK_INT(z->read(z, chunk, sizeof chunk), -1);
}

TEST(refusals) {
    Arena *a = arena_new();
    refused(a, "nothing", S(""), CODEC_DAMAGED);
    refused(a, "not bzip2", S("hello, world"), CODEC_DAMAGED);
    refused(a, "block size 0", S("BZh0"), CODEC_DAMAGED);
    Str one = vector(a, "one");
    Buf b = {};
    buf_str(&b, one);
    buf_str(&b, S("x"));
    refused(a, "trailing garbage", buf_view(&b), CODEC_DAMAGED);
    b.len = one.len;
    b.ptr[14] |= (char)0x80; // the bit after the block's CRC
    refused(a, "randomised block", buf_view(&b), CODEC_UNSUPPORTED);
    b.ptr[14] &= 0x7f;
    b.ptr[10] ^= 1; // the block's CRC
    refused(a, "block CRC", buf_view(&b), CODEC_DAMAGED);
    b.ptr[10] ^= 1;
    b.ptr[one.len - 2] ^= 0x10; // the stream's CRC
    refused(a, "stream CRC", buf_view(&b), CODEC_DAMAGED);
    buf_free(&b);

    Str out;
    Err err = {};
    CHECK(!reader_all(a, reader_bzip2(a, reader_mem(a, vector(a, "zeros"))), 999999, &out, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    arena_free(a);
}

TEST(truncated) {
    static const char *const names[] = {"sample-9", "random", "one", "runs", "streams"};
    Arena *a = arena_new(), *b = arena_new();
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        test_context = names[i];
        Str in = vector(b, names[i]);
        size_t step = in.len > 2000 ? 41 : 1;
        for (size_t len = 0; len < in.len; len += len + 20 < in.len ? step : 1) {
            arena_reset(a);
            Str out;
            Err err = {};
            char *copy = xmalloc(len ? len : 1);
            memcpy(copy, in.ptr, len);
            bool ok = decode(a, (Str){copy, len}, &out, &err);
            if (ok)
                CHECK(strcmp(names[i], "streams") == 0 && out.len == 5000); // cut between the two streams
            else
                CHECK_INT(err.kind, CODEC_DAMAGED);
            free(copy);
        }
    }
    arena_free(a);
    arena_free(b);
}

static uint64_t seed = 2463534242ULL;
static uint32_t rnd(void) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return (uint32_t)seed;
}

TEST(mutated) {
    Arena *a = arena_new(), *b = arena_new();
    for (size_t i = 0; i < COUNT_OF(VECTORS); i++) {
        test_context = VECTORS[i].file;
        arena_reset(b);
        Str in = vector(b, VECTORS[i].file);
        int rounds = VECTORS[i].original->len > 100000 ? 30 : 400;
        char *copy = xmalloc(in.len);
        for (int round = 0; round < rounds; round++) {
            arena_reset(a);
            memcpy(copy, in.ptr, in.len);
            int changes = round & 1 ? 1 + (int)(rnd() % 8) : 1;
            for (int k = 0; k < changes; k++) {
                size_t at = rnd() % (round % 3 == 0 ? MIN(in.len, 60) : in.len);
                copy[at] = (char)(changes == 1 ? (uint8_t)copy[at] ^ 1u << (rnd() % 8) : rnd());
            }
            Str out;
            Err err = {};
            // A damaged second stream header cannot pass as the end; everything else is under a CRC.
            if (decode(a, (Str){copy, in.len}, &out, &err)) CHECK(matches(out, VECTORS[i].original));
        }
        free(copy);
    }
    arena_free(a);
    arena_free(b);
}

typedef enum DataKind { RANDOM_BYTES, ZERO_BYTES, TEXT, RUN_BYTES, DATA_KINDS } DataKind;

static void generate(Buf *b, DataKind kind, size_t len) {
    static const char *const words[] = {"layer", "nozzle", "bed", "the", "of", "0.2", "G1", "X", "E", "\n", " ", " "};
    b->len = 0;
    buf_reserve(b, len + 1);
    while (b->len < len) {
        switch (kind) {
        case RANDOM_BYTES: buf_char(b, (char)rnd()); break;
        case ZERO_BYTES: buf_char(b, 0); break;
        case TEXT: buf_str(b, str_from(words[rnd() % COUNT_OF(words)])); break;
        default: { // runs of every length around the steps of the run-length code
            char c = (char)(rnd() % 3);
            for (uint32_t n = rnd() % 8 ? rnd() % 7 : rnd() % 600; n; n--) buf_char(b, c);
        }
        }
    }
    b->len = len;
}

TEST(against_the_tool) {
    static const size_t sizes[] = {0, 1, 4, 5, 100, 99999, 100000, 100001, 250000, 2000000};
    Arena *paths = arena_new(), *a = arena_new();
    Str dir = temp_dir(paths, "bzip2-test");
    Str plain = path_join(paths, dir, S("plain")), packed = path_join(paths, dir, S("packed"));
    Buf data = {};
    int turn = 0;
    for (size_t i = 0; i < COUNT_OF(sizes); i++)
        for (DataKind kind = 0; kind < DATA_KINDS; kind++) {
            arena_reset(a);
            generate(&data, kind, sizes[i]);
            Err err = {};
            REQUIRE(file_write(a, plain, buf_view(&data), 0600, &err));
            int level = 1 + turn++ % 9;
            test_context = str_c(a, str_fmt(a, "%zu bytes, kind %d, -%d", sizes[i], (int)kind, level));
            Str command = str_fmt(a, "bzip2 -%d -c %.*s > %.*s", level, STR_ARG(plain), STR_ARG(packed));
            REQUIRE(system(str_c(a, command)) == 0); // NOLINT(bugprone-command-processor): the reference tool
            Str in, out = {};
            REQUIRE(file_read(a, packed, SIZE_MAX, &in, &err));
            bool ok = decode(a, in, &out, &err);
            CHECK(ok);
            if (ok)
                CHECK(str_eq(out, buf_view(&data)));
            else
                CHECK_FAILED("%.*s", STR_ARG(err.msg));
        }
    buf_free(&data);
    Err err = {};
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
    arena_free(paths);
}

TEST_MAIN
