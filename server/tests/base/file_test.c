#include "test.h"

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK_OK(call)                                                                                                 \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(call)) CHECK_FAILED("%s: %.*s", #call, STR_ARG(err.msg));                                                \
    } while (0)

TEST(paths_like_rust) {
    Arena *a = arena_new();
    static const struct {
        const char *path, *dir, *name, *stem, *ext;
    } cases[] = {
        {"/a/b.txt", "/a", "b.txt", "b", "txt"},
        {"a", "", "a", "a", nullptr},
        {"/", nullptr, nullptr, nullptr, nullptr},
        {"", nullptr, nullptr, nullptr, nullptr},
        {".", "", nullptr, nullptr, nullptr},
        {"..", "", nullptr, nullptr, nullptr},
        {"a/b/", "a", "b", "b", nullptr},
        {"a/b/.", "a", "b", "b", nullptr},
        {"a/..", "a", nullptr, nullptr, nullptr},
        {"./a", ".", "a", "a", nullptr},
        {"/a", "/", "a", "a", nullptr},
        {"//a", "/", "a", "a", nullptr},
        {"/.", nullptr, nullptr, nullptr, nullptr},
        {"a//b/./c", "a//b", "c", "c", nullptr},
        {"/./a", "/", "a", "a", nullptr},
        {"x/.bashrc", "x", ".bashrc", ".bashrc", nullptr},
        {"x.tar.gz", "", "x.tar.gz", "x.tar", "gz"},
        {"foo.", "", "foo.", "foo", ""},
        {"..foo", "", "..foo", ".", "foo"},
        {".a.b", "", ".a.b", ".a", "b"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].path;
        Str p = str_from(cases[i].path);
        CHECK_STR(path_dir(p), str_from(cases[i].dir));
        CHECK_STR(path_name(p), str_from(cases[i].name));
        CHECK_STR(path_stem(p), str_from(cases[i].stem));
        CHECK_STR(path_ext(p), str_from(cases[i].ext));
    }
    CHECK_STR(path_join(a, S("a"), S("b")), S("a/b"));
    CHECK_STR(path_join(a, S("a/"), S("b")), S("a/b"));
    CHECK_STR(path_join(a, S("a"), S("/b")), S("/b"));
    CHECK_STR(path_join(a, S(""), S("b")), S("b"));
    CHECK_STR(path_join(a, S("a"), S("")), S("a/"));
    arena_free(a);
}

TEST(home) {
    Arena *a = arena_new();
    char *old = str_c(a, home_dir(a));
    setenv(HOME_VAR, "/home/someone", 1);
    CHECK_STR(home_dir(a), S("/home/someone"));
    CHECK_STR(expand_home(a, S("~")), S("/home/someone"));
    CHECK_STR(expand_home(a, S("~/x/y")), S("/home/someone/x/y"));
    CHECK_STR(expand_home(a, S("~//etc")), S("/home/someone/etc"));
    CHECK_STR(expand_home(a, S("~other/x")), S("~other/x"));
    CHECK_STR(expand_home(a, S("/x/~")), S("/x/~"));
    setenv(HOME_VAR, old, 1);
    arena_free(a);
}

TEST(read_write_append) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-file-test-");
    Str f = path_join(a, dir, S("f"));
    Str text;
    CHECK(!file_exists(f));
    CHECK(!file_read(a, f, 100, &text, &err));
    CHECK_INT(err.kind, ENOENT);
    CHECK_STR(err.msg, str_fmt(a, "cannot read `%.*s`: No such file or directory (os error 2)", STR_ARG(f)));

    CHECK_OK(file_write(a, f, S("one\0two"), 0600, &err));
    CHECK_OK(file_read(a, f, 7, &text, &err));
    CHECK_STR(text, S("one\0two"));
    CHECK(text.ptr[text.len] == '\0');
    CHECK(!file_read(a, f, 6, &text, &err));
    CHECK_INT(err.kind, EFBIG);
    CHECK_OK(file_append(a, f, S("!"), &err));
    CHECK_OK(file_read(a, f, SIZE_MAX, &text, &err));
    CHECK_STR(text, S("one\0two!"));
    uint64_t size = 0;
    CHECK(file_size(f, &size));
    CHECK_INT(size, 8);
    CHECK(file_exists(f));
    CHECK(!dir_exists(f));
    CHECK(dir_exists(dir));
    CHECK(!file_exists(dir));

    CHECK_OK(file_write(a, f, S(""), 0600, &err));
    CHECK_OK(file_read(a, f, 0, &text, &err));
    CHECK_STR(text, S(""));
#ifdef __linux__
    // /proc reports a size of 0; the file is longer than the first guess of the reader as well.
    CHECK_OK(file_read(a, S("/proc/self/maps"), SIZE_MAX, &text, &err));
    CHECK(text.len > 0);
#endif
    CHECK(!file_read(a, S("/dev/zero"), 100000, &text, &err));
    CHECK(!file_read(a, dir, SIZE_MAX, &text, &err));
    CHECK_INT(err.kind, EISDIR);

    // A NUL byte in a name must not cut it short.
    Str cut = str_fmt(a, "%.*s%cevil", STR_ARG(f), 0);
    CHECK(!file_write(a, cut, S("x"), 0600, &err));
    CHECK_INT(err.kind, EINVAL);
    CHECK(!file_exists(cut));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(atomic_write) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-file-test-");
    Str f = path_join(a, dir, S("f.json"));
    CHECK_OK(file_write_atomic(a, f, S("first"), 0600, &err));
    CHECK_OK(file_write_atomic(a, f, S("second"), 0600, &err));
    Str text;
    CHECK_OK(file_read(a, f, SIZE_MAX, &text, &err));
    CHECK_STR(text, S("second"));
    struct stat st;
    CHECK(stat(str_c(a, f), &st) == 0 && (st.st_mode & 0777U) == 0600U);

    // A failure leaves no temporary file: the target is a folder, so the rename fails.
    Str sub = path_join(a, dir, S("sub"));
    CHECK_OK(make_dirs(a, sub, 0700, &err));
    CHECK(!file_write_atomic(a, sub, S("x"), 0600, &err));
    CHECK(str_starts(err.msg, S("cannot write `")));
    StrList names;
    CHECK_OK(list_dir(a, dir, &names, &err));
    CHECK_INT(names.len, 2);

    char long_name[256];
    memset(long_name, 'n', 255);
    long_name[255] = '\0';
    CHECK_OK(file_write_atomic(a, path_join(a, dir, str_from(long_name)), S("x"), 0600, &err));
    CHECK(!file_write_atomic(a, path_join(a, dir, S("absent/f")), S("x"), 0600, &err));
    CHECK_INT(err.kind, ENOENT);
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(folders) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-file-test-");
    Str deep = path_join(a, dir, S("a//b/./c/"));
    CHECK_OK(make_dirs(a, deep, 0700, &err));
    CHECK_OK(make_dirs(a, deep, 0700, &err));
    CHECK(dir_exists(path_join(a, dir, S("a/b/c"))));
    Str f = path_join(a, dir, S("a/f"));
    CHECK_OK(file_write(a, f, S(""), 0600, &err));
    CHECK(!make_dirs(a, path_join(a, f, S("x")), 0700, &err));
    CHECK_INT(err.kind, ENOTDIR);
    CHECK(!make_dirs(a, f, 0700, &err));

    bool cases = !file_exists(path_join(a, dir, S("A/F"))); // whether "f" and "F" are two files here
    CHECK_OK(file_write(a, path_join(a, dir, cases ? S("a/B") : S("a/Z")), S(""), 0600, &err));
    CHECK_OK(file_write(a, path_join(a, dir, S("a/.hidden")), S(""), 0600, &err));
    StrList names;
    CHECK_OK(list_dir(a, path_join(a, dir, S("a")), &names, &err));
    REQUIRE(names.len == 4);
    CHECK_STR(names.items[0], S(".hidden"));
    CHECK_STR(names.items[1], cases ? S("B") : S("Z"));
    CHECK_STR(names.items[2], S("b"));
    CHECK_STR(names.items[3], S("f"));
    CHECK(!list_dir(a, f, &names, &err));

    Str real = path_real(a, path_join(a, dir, S("a/b/../f")));
    CHECK(str_is_some(real) && str_ends(real, S("/a/f")));
    CHECK(!str_is_some(path_real(a, path_join(a, dir, S("nothing")))));
    uint64_t free_bytes = 0;
    CHECK(disk_free(dir, &free_bytes) && free_bytes > 0);
    CHECK(remove_tree(a, dir, &err));
    CHECK(!dir_exists(dir));
    arena_free(a);
}

TEST(remove_tree_never_follows_links) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-file-test-");
    Str outside = path_join(a, dir, S("outside"));
    Str tree = path_join(a, dir, S("tree"));
    CHECK_OK(make_dirs(a, outside, 0700, &err));
    CHECK_OK(make_dirs(a, path_join(a, tree, S("sub/subsub")), 0700, &err));
    Str keep = path_join(a, outside, S("keep"));
    CHECK_OK(file_write(a, keep, S("x"), 0600, &err));
    CHECK(symlink(str_c(a, outside), str_c(a, path_join(a, tree, S("sub/to-dir")))) == 0);
    CHECK(symlink(str_c(a, keep), str_c(a, path_join(a, tree, S("sub/to-file")))) == 0);
    for (int i = 0; i < 500; i++)
        CHECK_OK(file_write(a, path_join(a, tree, str_fmt(a, "sub/subsub/%d", i)), S(""), 0600, &err));
    Str link = path_join(a, dir, S("link"));
    CHECK(symlink(str_c(a, outside), str_c(a, link)) == 0);

    CHECK_OK(remove_tree(a, path_join(a, dir, S("link/")), &err)); // the link itself, also with a slash
    CHECK(file_exists(keep));
    CHECK_OK(remove_tree(a, tree, &err));
    CHECK(!dir_exists(tree));
    CHECK(file_exists(keep));
    CHECK_OK(remove_tree(a, tree, &err)); // absent
    CHECK_OK(remove_tree(a, keep, &err)); // a plain file
    CHECK(!file_exists(keep));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(programs) {
    Arena *a = arena_new();
    Err err = {};
    Str dir = temp_dir(a, "physical-file-test-");
    Str tool = path_join(a, dir, S("tool" EXE));
    CHECK_OK(file_write(a, tool, S("#!/bin/sh\n"), 0700, &err));
    CHECK_OK(file_write(a, path_join(a, dir, S("data")), S(""), 0600, &err));
    Str path = str_fmt(a, "/nowhere" PATH_SEP PATH_SEP "%.*s", STR_ARG(dir));
    CHECK_STR(find_program(a, S("tool"), path), tool);
    CHECK_STR(find_program(a, tool, STR_NONE), tool);
    CHECK(!str_is_some(find_program(a, S("data"), path)));
    CHECK(!str_is_some(find_program(a, S("absent"), path)));
    CHECK(!str_is_some(find_program(a, S("tool"), STR_NONE)));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST_MAIN
