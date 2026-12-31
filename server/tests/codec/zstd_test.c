// reader_zstd against committed vectors made with the zstd tool (1.6.0), against the installed tool on generated data,
// and against damaged input.
#include "base/hash.h"
#include "codec/codec.h"
#include "test.h"

#define DATA PHYSICAL_ROOT "/tests/codec/data/zstd/"

// What the originals of the vectors are.
typedef struct Original {
    size_t len;
    uint64_t hash;
} Original;
static const Original SAMPLE = {18000, 0x4dfeda9553ad4584ULL}, LARGE = {700000, 0xf05b4e1e718bbbb7ULL},
                      ZEROS = {1000000, 0x8a76d36d39caaeccULL}, RANDOM = {3000, 0x13244cf563b2f83dULL},
                      ONE = {1, 0x5c80c09683041123ULL}, EMPTY = {0, 0xef46db3751d8e999ULL};

typedef struct Vector {
    const char *file;
    const Original *original;
} Vector;
static const Vector VECTORS[] = {
    {"level-01", &SAMPLE}, {"level-02", &SAMPLE},  {"level-03", &SAMPLE},
    {"level-04", &SAMPLE}, {"level-05", &SAMPLE},  {"level-06", &SAMPLE},
    {"level-07", &SAMPLE}, {"level-08", &SAMPLE},  {"level-09", &SAMPLE},
    {"level-10", &SAMPLE}, {"level-11", &SAMPLE},  {"level-12", &SAMPLE},
    {"level-13", &SAMPLE}, {"level-14", &SAMPLE},  {"level-15", &SAMPLE},
    {"level-16", &SAMPLE}, {"level-17", &SAMPLE},  {"level-18", &SAMPLE},
    {"level-19", &SAMPLE}, {"level-20", &SAMPLE},  {"level-21", &SAMPLE},
    {"level-22", &SAMPLE}, {"large-1", &LARGE},    {"large-19", &LARGE},
    {"large-22", &LARGE},  {"large-long", &LARGE}, {"large-window-1k", &LARGE},
    {"zeros", &ZEROS},     {"random", &RANDOM},    {"empty", &EMPTY},
    {"one", &ONE},         {"no-check", &SAMPLE},  {"no-size", &SAMPLE},
    {"frames", &SAMPLE},
};

static Str vector(Arena *a, const char *name) {
    Str out;
    Err err = {};
    if (!file_read(a, str_fmt(a, DATA "%s.zst", name), SIZE_MAX, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

static bool decode(Arena *a, Str in, Str *out, Err *err) {
    return reader_all(a, reader_zstd(a, reader_mem(a, in)), 64u << 20, out, err);
}

static bool matches(Str out, const Original *o) { return out.len == o->len && xxh64(out.ptr, out.len, 0) == o->hash; }

// Gives at most `step` bytes a time, and fails at `fail_at`.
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
    static const char *const names[] = {"level-19", "frames", "large-window-1k"};
    static const size_t in_steps[] = {1, 7, 4096}, out_steps[] = {1, 13, 100000};
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(names); i++)
        for (size_t j = 0; j < 3; j++) {
            test_context = names[i];
            arena_reset(a);
            Reader *z = reader_zstd(a, trickle(a, vector(a, names[i]), in_steps[j], SIZE_MAX));
            Buf out = {};
            static char chunk[100000];
            ptrdiff_t n;
            while ((n = z->read(z, chunk, out_steps[j])) > 0) buf_add(&out, chunk, (size_t)n);
            CHECK_INT(n, 0);
            CHECK_INT(z->read(z, chunk, 1), 0); // the end stays the end
            CHECK(matches(buf_view(&out), i == 2 ? &LARGE : &SAMPLE));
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
        CHECK(!reader_all(a, reader_zstd(a, trickle(a, in, 1000, at)), SIZE_MAX, &out, &err));
        CHECK_INT(err.kind, CODEC_IO);
        CHECK_STR(err.msg, S("the disk is on fire"));
    }
    arena_free(a);
}

static void refused(Arena *a, const char *what, Str in, int kind) {
    test_context = what;
    Reader *z = reader_zstd(a, reader_mem(a, in));
    char chunk[4096];
    ptrdiff_t n;
    while ((n = z->read(z, chunk, sizeof chunk)) > 0) {}
    CHECK_INT(n, -1);
    CHECK_INT(z->err.kind, kind);
    CHECK_INT(z->read(z, chunk, sizeof chunk), -1); // and stays failed
}
#define BYTES(literal) S(literal)

TEST(refusals) {
    Arena *a = arena_new();
    refused(a, "nothing", S(""), CODEC_DAMAGED);
    refused(a, "half a magic", BYTES("\x28\xb5"), CODEC_DAMAGED);
    refused(a, "not zstd", S("hello, world"), CODEC_DAMAGED);
    refused(a, "reserved bit", BYTES("\x28\xb5\x2f\xfd\x08\x50\x01\x00\x00"), CODEC_DAMAGED);
    refused(a, "dictionary", BYTES("\x28\xb5\x2f\xfd\x01\x50\x07\x01\x00\x00"), CODEC_UNSUPPORTED);
    refused(a, "window of 256 MiB", BYTES("\x28\xb5\x2f\xfd\x00\x90\x01\x00\x00"), CODEC_UNSUPPORTED);
    refused(a, "window of 2 TiB", BYTES("\x28\xb5\x2f\xfd\x00\xff\x01\x00\x00"), CODEC_UNSUPPORTED);
    refused(a, "size of 2^64-1", BYTES("\x28\xb5\x2f\xfd\xe0\xff\xff\xff\xff\xff\xff\xff\xff\x01\x00\x00"),
            CODEC_UNSUPPORTED);
    refused(a, "reserved block type", BYTES("\x28\xb5\x2f\xfd\x00\x50\x07\x00\x00"), CODEC_DAMAGED);
    refused(a, "block over the window", BYTES("\x28\xb5\x2f\xfd\x00\x00\xfb\xff\x0f\x41"), CODEC_DAMAGED);
    refused(a, "repeat without a table", BYTES("\x28\xb5\x2f\xfd\x00\x50\x2d\x00\x00\x00\x01\xfc\x01"), CODEC_DAMAGED);
    refused(a, "tree reused before any", BYTES("\x28\xb5\x2f\xfd\x00\x50\x2d\x00\x00\x43\x40\x00\x01\x00"),
            CODEC_DAMAGED);
    Str one = vector(a, "one");
    Buf trailing = {};
    buf_str(&trailing, one);
    buf_str(&trailing, S("x"));
    refused(a, "trailing garbage", buf_view(&trailing), CODEC_DAMAGED);
    buf_free(&trailing);

    Str out;
    Err err = {};
    CHECK(!reader_all(a, reader_zstd(a, reader_mem(a, vector(a, "zeros"))), 999999, &out, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    arena_free(a);
}

TEST(truncated) {
    static const char *const names[] = {"level-01", "level-19", "level-22", "frames", "random", "large-window-1k"};
    Arena *a = arena_new(), *b = arena_new();
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        test_context = names[i];
        Str in = vector(b, names[i]);
        size_t step = in.len > 20000 ? 977 : in.len > 2000 ? 37 : 1;
        for (size_t len = 0; len < in.len; len += len + step < in.len || len > in.len - 20 ? step : 1) {
            arena_reset(a);
            Str out;
            Err err = {};
            // Copied, so that reading past the end would be noticed.
            char *copy = xmalloc(len ? len : 1);
            memcpy(copy, in.ptr, len);
            bool ok = decode(a, (Str){copy, len}, &out, &err);
            // Only a cut between two frames can look complete.
            if (ok)
                CHECK(strcmp(names[i], "frames") == 0 && out.len <= SAMPLE.len);
            else
                CHECK_INT(err.kind, CODEC_DAMAGED);
            free(copy);
        }
    }
    arena_free(a);
    arena_free(b);
}

static uint64_t seed = 88172645463325252ULL;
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
        // Without a checksum, or between frames, damage can go unnoticed.
        bool checked = strcmp(VECTORS[i].file, "no-check") != 0 && strcmp(VECTORS[i].file, "frames") != 0;
        int rounds = in.len > 20000 ? 25 : 300;
        char *copy = xmalloc(in.len);
        for (int round = 0; round < rounds; round++) {
            arena_reset(a);
            memcpy(copy, in.ptr, in.len);
            // Half the rounds change one bit; the headers at the start get extra attention.
            int changes = round & 1 ? 1 + (int)(rnd() % 8) : 1;
            for (int k = 0; k < changes; k++) {
                size_t at = rnd() % (round % 3 == 0 ? MIN(in.len, 200) : in.len);
                copy[at] = (char)(changes == 1 ? (uint8_t)copy[at] ^ 1u << (rnd() % 8) : rnd());
            }
            Str out;
            Err err = {};
            if (decode(a, (Str){copy, in.len}, &out, &err) && checked) CHECK(matches(out, VECTORS[i].original));
        }
        free(copy);
    }
    arena_free(a);
    arena_free(b);
}

// Frames made of noise reach the parts that a checksum would hide from mutation.
TEST(noise) {
    Arena *a = arena_new();
    for (int round = 0; round < 20000; round++) {
        arena_reset(a);
        uint8_t in[600] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0x50};
        size_t len = 9 + rnd() % (sizeof in - 9);
        for (size_t i = 9; i < len; i++) in[i] = (uint8_t)rnd();
        uint32_t block = (uint32_t)(len - 9) << 3 | 2 << 1 | 1; // one last compressed block
        in[6] = (uint8_t)block, in[7] = (uint8_t)(block >> 8), in[8] = (uint8_t)(block >> 16);
        if (round & 1 && len > 12) in[9] = 0x00, in[10] = 0x01, in[11] &= 0xfc; // no literals: straight to sequences
        Str out;
        Err err = {};
        if (!decode(a, (Str){(char *)in, len}, &out, &err)) CHECK_INT(err.kind, CODEC_DAMAGED);
    }
    arena_free(a);
}

// ---- against the installed tool -------------------------------------------------------------------------------------
typedef enum DataKind { RANDOM_BYTES, ZERO_BYTES, TEXT, SKEWED, FAR_REPEATS, DATA_KINDS } DataKind;

static void generate(Buf *b, DataKind kind, size_t len) {
    static const char *const words[] = {"layer", "nozzle", "bed", "the", "of", "0.2", "G1", "X", "E", "\n", " ", " "};
    b->len = 0;
    buf_reserve(b, len + 1);
    while (b->len < len) {
        switch (kind) {
        case RANDOM_BYTES: buf_char(b, (char)rnd()); break;
        case ZERO_BYTES: buf_char(b, 0); break;
        case TEXT:
            buf_str(b, str_from(words[rnd() % COUNT_OF(words)]));
            if (rnd() % 8 == 0) buf_fmt(b, "%u", rnd() % 100000);
            break;
        case SKEWED: buf_char(b, "aaaaaaaabbbbccd"[rnd() % 15]); break; // few symbols: a tree with direct weights
        default: // repeats of data from far back, with short breaks
            if (b->len < 70000 || rnd() % 4 == 0) {
                for (int i = 0; i < 100; i++) buf_char(b, (char)(rnd() % 200));
            } else {
                size_t from = rnd() % (b->len - 5000), n = 4 + rnd() % 4000;
                buf_reserve(b, n);
                buf_add(b, b->ptr + from, n);
            }
        }
    }
    b->len = len;
}

TEST(against_the_tool) {
    static const size_t sizes[] = {0, 1, 2, 7, 100, 1023, 1025, 65536, 131071, 131072, 131073, 300000, 3000000};
    static const char *const options[] = {
        "-1", "-3", "-6", "-12", "-19", "--fast=4", "--zstd=wlog=10 -5", "--long=27 -3", "--ultra -22"};
    Arena *paths = arena_new(), *a = arena_new();
    Str dir = temp_dir(paths, "zstd-test");
    Str plain = path_join(paths, dir, S("plain")), packed = path_join(paths, dir, S("packed"));
    Buf data = {};
    int turn = 0;
    for (size_t i = 0; i < COUNT_OF(sizes); i++)
        for (DataKind kind = 0; kind < DATA_KINDS; kind++) {
            arena_reset(a);
            generate(&data, kind, sizes[i]);
            Err err = {};
            REQUIRE(file_write(a, plain, buf_view(&data), 0600, &err));
            // One option each, going round, so that every option meets every kind of data.
            const char *option = options[turn++ % COUNT_OF(options)];
            test_context = str_c(a, str_fmt(a, "%zu bytes, kind %d, %s", sizes[i], (int)kind, option));
            // Every other time through a pipe, where the tool does not know the size.
            Str command = str_fmt(a, "zstd -q -f %s %s %.*s -o %.*s", option, turn & 1 ? "" : "<", STR_ARG(plain),
                                  STR_ARG(packed));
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
