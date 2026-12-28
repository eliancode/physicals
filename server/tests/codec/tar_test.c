// Reading tar archives and unpacking them, also hostile ones.
#include "codec/codec.h"
#include "test.h"
#include <sys/stat.h>
#include <unistd.h>

static uint32_t rnd_state = 7;
static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

// An archive of the test data, unpacked from its gzip wrapper.
static Str archive(Arena *a, const char *name) {
    Str packed, out;
    Err err = {};
    if (!file_read(a, str_fmt(a, "tests/codec/data/core/%s.tar.gz", name), SIZE_MAX, &packed, &err) ||
        !reader_all(a, reader_gzip(a, reader_mem(a, packed)), SIZE_MAX, &out, &err))
        die("%.*s", STR_ARG(err.msg));
    return out;
}

static struct stat stat_of(Arena *a, Str dir, const char *name) {
    struct stat st = {};
    if (lstat(str_c(a, path_join(a, dir, str_from(name))), &st) != 0) st.st_mode = 0;
    return st;
}

static Str content(Arena *a, Str dir, const char *name) {
    Str out = STR_NONE;
    Err err = {};
    if (!file_read(a, path_join(a, dir, str_from(name)), SIZE_MAX, &out, &err)) return STR_NONE;
    return out;
}

static void check_unpacked(Arena *a, Str dest, bool long_names) {
    CHECK_STR(content(a, dest, "bin/tool"), S("#!/bin/sh\n"));
    CHECK_INT(stat_of(a, dest, "bin/tool").st_mode & 07777, 0755); // set-user-id is gone
    CHECK_INT(stat_of(a, dest, "bin/tool").st_mtime, 1700000000);
    CHECK_INT(stat_of(a, dest, "bin").st_mode & 07777, 0755); // the owner keeps write
    CHECK_INT(content(a, dest, "lib/libx.so").len, 1500);
    CHECK(S_ISLNK(stat_of(a, dest, "lib/libx.so").st_mode));
    CHECK_STR(content(a, dest, "lib/up"), S("#!/bin/sh\n"));
    CHECK_INT(stat_of(a, dest, "lib/again").st_ino, stat_of(a, dest, "lib/libx.so.1").st_ino);
    CHECK_INT(stat_of(a, dest, "lib/fifo").st_mode, 0); // left out
    CHECK_INT(content(a, dest, "empty").len, 0);
    CHECK_INT(content(a, dest, "block").len, 500);
    CHECK_INT(stat_of(a, dest, "block").st_mode & 07777, 0600);
    if (long_names) {
        Str deep = S("longlink");
        CHECK_STR(content(a, dest, str_c(a, deep)), S("long"));
        CHECK_STR(content(a, dest, "unicode/ü-ß.txt"), S("u"));
    }
}

TEST(unpack) {
    Arena *a = arena_new();
    static const char *const names[] = {"pax", "gnu", "ustar"};
    for (int i = 0; i < 3; i++) {
        test_context = names[i];
        Str dir = temp_dir(a, "tar"), dest = path_join(a, dir, S("new/dest"));
        Err err = {};
        bool ok = tar_extract(a, reader_mem(a, archive(a, names[i])), dest, &err);
        CHECK(ok);
        if (!ok) fprintf(stderr, "  %.*s\n", STR_ARG(err.msg));
        check_unpacked(a, dest, i < 2);
        if (i == 2) {
            Str name = str_fmt(a, "%0100d/%060d", 0, 0);
            for (size_t k = 0; k < name.len; k++)
                if (name.ptr[k] == '0') ((char *)name.ptr)[k] = k < 100 ? 'p' : 'q';
            CHECK_STR(content(a, dest, str_c(a, name)), S("prefix"));
        }
        // Again on top of itself, and through the gzip stream.
        Str packed;
        REQUIRE(file_read(a, str_fmt(a, "tests/codec/data/core/%s.tar.gz", names[i]), SIZE_MAX, &packed, &err));
        CHECK(tar_extract(a, reader_gzip(a, reader_mem(a, packed)), dest, &err));
        check_unpacked(a, dest, i < 2);
        CHECK(remove_tree(a, dir, &err));
    }
    arena_free(a);
}

TEST(entries) {
    Arena *a = arena_new();
    Tar *t = tar_open(a, reader_mem(a, archive(a, "pax")));
    TarEntry e;
    Err err = {};
    int count = 0;
    while (tar_next(t, &e, &err) == 1) {
        if (str_eq(e.path, S("bin/tool"))) {
            CHECK_INT(e.kind, TAR_FILE);
            CHECK_INT(e.size, 10);
            CHECK_INT(e.mode, 04755);
            CHECK_INT(e.mtime, 1700000000);
            char buf[64];
            CHECK_INT(tar_read(t, buf, 3), 3);
            CHECK_INT(tar_read(t, buf, sizeof buf), 7); // the rest; what is not read is skipped
            CHECK_INT(tar_read(t, buf, sizeof buf), 0);
        }
        if (str_eq(e.path, S("lib/libx.so"))) {
            CHECK_INT(e.kind, TAR_SYMLINK);
            CHECK_STR(e.link, S("libx.so.1"));
        }
        if (str_eq(e.path, S("lib/again"))) CHECK_INT(e.kind, TAR_HARDLINK);
        if (str_eq(e.path, S("lib/fifo"))) CHECK_INT(e.kind, TAR_OTHER);
        count++;
    }
    CHECK_INT(count, 15);
    CHECK_INT(tar_next(t, &e, &err), 0);
    arena_free(a);
}

// Nothing but `dest` may appear in the folders above it.
static void check_contained(Arena *a, Str top) {
    StrList names = {};
    Err err = {};
    CHECK(list_dir(a, top, &names, &err));
    CHECK_INT(names.len, 1);
    names = (StrList){};
    CHECK(list_dir(a, path_join(a, top, S("mid")), &names, &err));
    CHECK_INT(names.len, 1);
}

TEST(hostile) {
    Arena *a = arena_new();
    static const char *const names[] = {
        "absolute",     "dotdot",        "dotdot-inside", "link-absolute",     "link-up",
        "link-up-deep", "link-down-up",  "through-link",  "through-self",      "dir-on-link",
        "hard-out",     "hard-absolute", "hard-to-link",  "hard-through-link", "hard-missing",
        "file-on-dir",  "empty-name"};
    unlink("/tmp/physical-codec-escape");
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        test_context = names[i];
        Str top = temp_dir(a, "tar"), dest = path_join(a, top, S("mid/dest"));
        Err err = {};
        CHECK(!tar_extract(a, reader_mem(a, archive(a, str_c(a, str_fmt(a, "hostile-%s", names[i])))), dest, &err));
        CHECK(err.msg.len > 0);
        check_contained(a, top);
        CHECK(!file_exists(S("/tmp/physical-codec-escape")));
        CHECK(remove_tree(a, top, &err));
    }
    arena_free(a);
}

// A symlink that is already in the folder is not followed either.
TEST(existing_link) {
    Arena *a = arena_new();
    Str top = temp_dir(a, "tar"), dest = path_join(a, top, S("dest")), outside = path_join(a, top, S("outside"));
    Err err = {};
    REQUIRE(make_dirs(a, dest, 0755, &err));
    REQUIRE(make_dirs(a, outside, 0755, &err));
    REQUIRE(symlink(str_c(a, outside), str_c(a, path_join(a, dest, S("lib")))) == 0);
    CHECK(!tar_extract(a, reader_mem(a, archive(a, "pax")), dest, &err));
    StrList names = {};
    CHECK(list_dir(a, outside, &names, &err));
    CHECK_INT(names.len, 0);
    // A symlink where a file goes is replaced, not written through.
    REQUIRE(file_write(a, path_join(a, outside, S("kept")), S("kept"), 0600, &err));
    REQUIRE(unlink(str_c(a, path_join(a, dest, S("lib")))) == 0);
    REQUIRE(symlink("../outside/kept", str_c(a, path_join(a, dest, S("empty")))) == 0);
    CHECK(tar_extract(a, reader_mem(a, archive(a, "pax")), dest, &err));
    CHECK_STR(content(a, outside, "kept"), S("kept"));
    CHECK(S_ISREG(stat_of(a, dest, "empty").st_mode));
    CHECK(remove_tree(a, top, &err));
    arena_free(a);
}

// So that a change reaches the parser and is not stopped by the checksum.
static void fix_checksum(char *header) {
    memset(header + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++) sum += (unsigned char)header[i];
    snprintf(header + 148, 8, "%06o", sum);
}

TEST(damaged) {
    Arena *a = arena_new(), *s = arena_new();
    static const char *const names[] = {"pax", "gnu", "ustar"};
    Str top = temp_dir(a, "tar"), dest = path_join(a, top, S("mid/dest"));
    Err err = {};
    for (int n = 0; n < 3; n++) {
        test_context = names[n];
        Str full = archive(a, names[n]);
        for (size_t cut = 0; cut < full.len; cut += 97) {
            Str part = {arena_copy(s, full.ptr, cut), cut};
            Tar *t = tar_open(s, reader_mem(s, part));
            TarEntry e;
            char buf[700];
            int got;
            while ((got = tar_next(t, &e, &err)) == 1)
                while (tar_read(t, buf, sizeof buf) > 0) {}
            arena_reset(s);
        }
        for (int i = 0; i < 600; i++) {
            char *copy = arena_copy(s, full.ptr, full.len);
            for (int k = 0; k < 1 + i % 5; k++) {
                // Aim at the fields of a header, or at what a pax record says.
                size_t block = rnd() % (full.len / 512) * 512;
                size_t at = block + rnd() % (i % 2 ? 512 : 160);
                static const char odd[] = {'/', '.', 0, 'x', 'L', 'K', '2', '1', '5', '7', '9', (char)0x80, ' '};
                copy[at] = i % 3 ? odd[rnd() % sizeof odd] : (char)rnd();
                if (copy[block + 257] == 'u') fix_checksum(copy + block);
            }
            Str bad = {copy, full.len};
            (void)tar_extract(s, reader_mem(s, bad), dest, &err);
            check_contained(s, top);
            CHECK(remove_tree(s, dest, &err));
            arena_reset(s);
        }
    }
    CHECK(remove_tree(a, top, &err));
    arena_free(s);
    arena_free(a);
}

// A cut archive is an error, not a shorter one.
TEST(truncated) {
    Arena *a = arena_new();
    Str full = archive(a, "pax");
    Str top = temp_dir(a, "tar");
    Err err = {};
    Str tool = str_sub(full, 0, (size_t)str_find(full, S("#!/bin/sh")) + 4);
    CHECK(!tar_extract(a, reader_mem(a, tool), path_join(a, top, S("a")), &err));
    CHECK_INT(err.kind, CODEC_DAMAGED);
    CHECK(!tar_extract(a, reader_mem(a, str_sub(full, 0, 100)), path_join(a, top, S("b")), &err));
    CHECK(tar_extract(a, reader_mem(a, S("")), path_join(a, top, S("c")), &err));
    CHECK(remove_tree(a, top, &err));
    arena_free(a);
}

TEST_MAIN
