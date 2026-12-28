// Zip reading from memory and from a file, Zip64, hostile archives, and the writer checked by Python.
#include "codec/codec.h"
#include "test.h"
#include <fcntl.h>
#include <unistd.h>

static uint32_t rnd_state = 3;
static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

static Str load(Arena *a, const char *name) {
    Str out;
    Err err = {};
    if (!file_read(a, str_fmt(a, "tests/codec/data/core/%s", name), SIZE_MAX, &out, &err))
        die("%.*s", STR_ARG(err.msg));
    return out;
}

static void check_normal(Arena *a, const Zip *z) {
    Str out;
    Err err = {};
    CHECK_INT(z->entries.len, 6);
    const ZipEntry *e = zip_find(z, S("stored.txt"));
    REQUIRE(e != nullptr);
    CHECK_INT(e->method, 0);
    CHECK_INT(e->mode & 0777, 0644);
    CHECK(zip_read(a, z, e, 100, &out, &err));
    CHECK_STR(out, S("stored bytes"));
    e = zip_find(z, S("dir/text.txt"));
    REQUIRE(e != nullptr);
    CHECK_INT(e->method, 8);
    CHECK_INT(e->mode & 0777, 0755);
    CHECK_INT(e->size, 5000);
    CHECK(zip_read(a, z, e, 5000, &out, &err));
    CHECK_INT(out.len, 5000);
    Str streamed;
    Reader *r = zip_reader(a, z, e);
    REQUIRE(r != nullptr);
    CHECK(reader_all(a, r, 5000, &streamed, &err));
    CHECK_STR(streamed, out);
    CHECK(!zip_read(a, z, e, 4999, &out, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    e = zip_find(z, S("ü.txt"));
    REQUIRE(e != nullptr);
    CHECK(zip_read(a, z, e, 100, &out, &err));
    CHECK_STR(out, S("ü"));
    e = zip_find(z, S("empty"));
    REQUIRE(e != nullptr);
    CHECK(zip_read(a, z, e, 0, &out, &err));
    CHECK_INT(out.len, 0);
    CHECK(reader_all(a, zip_reader(a, z, e), 0, &out, &err));
    CHECK(zip_find(z, S("dir/")) != nullptr);
    CHECK(zip_find(z, S("nothing")) == nullptr);
    e = zip_find(z, S("bzip2"));
    REQUIRE(e != nullptr);
    CHECK(zip_reader(a, z, e) == nullptr);
    CHECK(!zip_read(a, z, e, 100000, &out, &err));
    CHECK_INT(err.kind, CODEC_UNSUPPORTED);
}

TEST(reading) {
    Arena *a = arena_new();
    static const char *const names[] = {"normal.zip", "prefixed.zip", "local64.zip"};
    for (int i = 0; i < 3; i++) {
        test_context = names[i];
        Str data = load(a, names[i]);
        Zip z;
        Err err = {};
        bool ok = zip_open(a, data, &z, &err);
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "  %.*s\n", STR_ARG(err.msg));
            continue;
        }
        check_normal(a, &z);
        int fd = open(str_c(a, str_fmt(a, "tests/codec/data/core/%s", names[i])), O_RDONLY);
        REQUIRE(fd >= 0);
        Zip f;
        CHECK(zip_open_fd(a, fd, &f, &err));
        check_normal(a, &f);
        close(fd);
    }
    Zip z;
    Str out;
    Err err = {};
    test_context = "zip64";
    REQUIRE(zip_open(a, load(a, "zip64.zip"), &z, &err));
    REQUIRE(z.entries.len == 1);
    CHECK_INT(z.entries.items[0].size, 600);
    CHECK_INT(z.entries.items[0].header, 0);
    CHECK(zip_read(a, &z, &z.entries.items[0], 600, &out, &err));
    CHECK(str_starts(out, S("zip64 zip64 ")));
    arena_free(a);
}

// The directory says 100 bytes; the data unpacks to a megabyte.
TEST(bomb) {
    Arena *a = arena_new();
    Zip z;
    Str out;
    Err err = {};
    REQUIRE(zip_open(a, load(a, "bomb.zip"), &z, &err));
    const ZipEntry *e = zip_find(&z, S("bomb"));
    REQUIRE(e != nullptr);
    CHECK(!zip_read(a, &z, e, 1000, &out, &err));
    Reader *r = zip_reader(a, &z, e);
    REQUIRE(r != nullptr);
    CHECK(!reader_all(a, r, SIZE_MAX, &out, &err));
    CHECK_INT(err.kind, CODEC_DAMAGED);
    // Read in pieces: no more than the declared size ever comes out.
    r = zip_reader(a, &z, e);
    char piece[64];
    size_t total = 0;
    ptrdiff_t n;
    while ((n = r->read(r, piece, sizeof piece)) > 0) total += (size_t)n;
    CHECK_INT(n, -1);
    CHECK(total <= 100);
    arena_free(a);
}

static void poke(Arena *s, Str data) {
    Zip z;
    Err err = {};
    if (!zip_open(s, data, &z, &err)) return;
    for (size_t i = 0; i < z.entries.len && i < 20; i++) {
        const ZipEntry *e = &z.entries.items[i];
        Str out;
        (void)zip_read(s, &z, e, 1 << 20, &out, &err);
        Reader *r = zip_reader(s, &z, e);
        if (r) (void)reader_all(s, r, 1 << 20, &out, &err);
    }
}

TEST(damaged) {
    Arena *a = arena_new(), *s = arena_new();
    static const char *const names[] = {"normal.zip", "prefixed.zip", "local64.zip", "zip64.zip"};
    for (int n = 0; n < 4; n++) {
        test_context = names[n];
        Str full = load(a, names[n]);
        Zip z;
        Err err = {};
        size_t step = full.len < 700 ? 1 : full.len / 300;
        for (size_t cut = 0; cut < full.len; cut += cut + 100 >= full.len ? 1 : step) {
            Str part = {arena_copy(s, full.ptr, cut), cut};
            CHECK(!zip_open(s, part, &z, &err) || n == 1); // the prefix script alone holds no archive
            arena_reset(s);
        }
        for (int i = 0; i < 4000; i++) {
            char *copy = arena_copy(s, full.ptr, full.len);
            for (int k = 0; k < 1 + i % 4; k++) {
                // Mostly the directory at the end, and fields set to their extremes.
                size_t at = rnd() % (i % 2 ? full.len : MIN(full.len, 420));
                if (!(i % 2)) at = full.len - 1 - at;
                copy[at] = i % 3 == 0 ? (char)0xff : i % 3 == 1 ? 0 : (char)rnd();
            }
            poke(s, (Str){copy, full.len});
            arena_reset(s);
        }
    }
    arena_free(s);
    arena_free(a);
}

TEST(writing) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "zip");
    Buf text = {};
    for (int i = 0; i < 3000; i++) buf_fmt(&text, "line %d of the text\n", i);
    Str entries[][2] = {{S("a.txt"), S("short")},
                        {S("family/text.json"), buf_view(&text)},
                        {S("empty"), S("")},
                        {S("ü/name"), S("unicode")},
                        {S("nul"), S("a\0b")}};
    Buf out = {}, list = {};
    ZipWriter *w = zip_writer(a, &out);
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(entries); i++) {
        zip_add(w, entries[i][0], entries[i][1], i % 2 == 0 || i == 1);
        buf_str(&list, entries[i][0]);
        buf_char(&list, '\n');
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "ours.zip.%zu", i)), entries[i][1], 0600, &err));
    }
    zip_finish(w);
    CHECK(file_write(a, path_join(a, dir, S("ours.zip")), buf_view(&out), 0600, &err));
    CHECK(file_write(a, path_join(a, dir, S("ours.zip.list")), buf_view(&list), 0600, &err));

    Zip z;
    CHECK(zip_open(a, buf_view(&out), &z, &err));
    CHECK_INT(z.entries.len, COUNT_OF(entries));
    for (size_t i = 0; i < z.entries.len; i++) {
        Str got;
        CHECK_STR(z.entries.items[i].name, entries[i][0]);
        CHECK(zip_read(a, &z, &z.entries.items[i], SIZE_MAX, &got, &err));
        CHECK_STR(got, entries[i][1]);
    }
    CHECK(z.entries.items[1].packed < z.entries.items[1].size / 2);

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
    buf_free(&out);
    buf_free(&list);
    buf_free(&text);
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

// Real files of the server: the 3MF projects among the goldens, written by Python and by OrcaSlicer.
TEST(goldens) {
    Arena *a = arena_new();
    static const char *const folders[] = {"tests/golden/workers/orca", "tests/golden/workers/thumbnail/projects"};
    int read = 0;
    for (int f = 0; f < 2; f++) {
        StrList names = {};
        Err err = {};
        REQUIRE(list_dir(a, str_from(folders[f]), &names, &err));
        list_for(Str, name, &names) {
            if (!str_ends(*name, S(".3mf"))) continue;
            test_context = str_c(a, *name);
            Str data;
            Zip z;
            REQUIRE(file_read(a, path_join(a, str_from(folders[f]), *name), SIZE_MAX, &data, &err));
            if (!zip_open(a, data, &z, &err)) continue; // one golden is meant to be unreadable
            list_for(ZipEntry, e, &z.entries) {
                Str out;
                CHECK(zip_read(a, &z, e, 1 << 26, &out, &err));
                read++;
            }
        }
    }
    CHECK(read > 10);
    arena_free(a);
}

TEST_MAIN
