// Attacks on the paths agents name: everything must resolve inside a root, also when the folder changes under our feet.
#include "test.h"
#include "tools/_core_kit.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECRET "the secret outside"

typedef struct Ws {
    Arena *a;
    Str dir, root, outside; // dir/ws is the root; dir/secret.stl and dir/out/ are outside
    StrList roots;
} Ws;

static Str at(Ws *w, const char *name) { return path_join(w->a, w->dir, str_from(name)); }

static void put(Ws *w, const char *name, const char *text) {
    Err err = {};
    if (!file_write(w->a, at(w, name), str_from(text), 0644, &err)) die("%.*s", STR_ARG(err.msg));
}

static void folder(Ws *w, const char *name) {
    Err err = {};
    if (!make_dirs(w->a, at(w, name), 0755, &err)) die("%.*s", STR_ARG(err.msg));
}

static void link_to(Ws *w, const char *target, const char *name) {
    if (symlink(str_c(w->a, at(w, target)), str_c(w->a, at(w, name))) != 0) die("symlink %s", name);
}

static Ws ws_new(void) {
    Ws w = {.a = arena_new()};
    w.dir = path_real(w.a, temp_dir(w.a, "tools-paths-"));
    w.root = at(&w, "ws");
    w.outside = at(&w, "out");
    folder(&w, "ws/sub");
    folder(&w, "ws-sibling");
    folder(&w, "out");
    put(&w, "secret.stl", SECRET);
    put(&w, "out/part.stl", SECRET);
    put(&w, "ws-sibling/part.stl", SECRET);
    put(&w, "ws/sub/part.stl", "solid");
    list_push(w.a, &w.roots, w.root);
    return w;
}

static void ws_free(Ws *w) {
    Err err = {};
    remove_tree(w->a, w->dir, &err);
    arena_free(w->a);
}

// The message of a refused path; "" when it was accepted.
static Str refusal(Ws *w, Str requested, int *kind) {
    Str path;
    Err err = {};
    if (resolve_existing(w->a, &w->roots, requested, &path, &err)) return S("");
    if (kind) *kind = err.kind;
    return err.msg;
}

TEST(inside_a_root_is_accepted_outside_is_not) {
    Ws w = ws_new();
    Str path;
    Err err = {};
    REQUIRE(resolve_existing(w.a, &w.roots, at(&w, "ws/sub/part.stl"), &path, &err));
    CHECK_STR(path, at(&w, "ws/sub/part.stl"));
    REQUIRE(resolve_existing(w.a, &w.roots, at(&w, "ws/sub/../sub/./part.stl"), &path, &err));
    CHECK_STR(path, at(&w, "ws/sub/part.stl"));
    const char *bad[] = {"ws/../secret.stl", "ws/sub/../../secret.stl", "secret.stl", "ws-sibling/part.stl",
                         "ws/../ws-sibling/part.stl"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        int kind = -1;
        Str why = refusal(&w, at(&w, bad[i]), &kind);
        CHECK(str_has(why, S("is outside the folders this server may use, which are ")));
        CHECK(str_has(why, str_fmt(w.a, "`%.*s`", STR_ARG(w.root))));
        CHECK_INT(kind, TOOL_INVALID);
    }
    CHECK(str_has(refusal(&w, S(OUTSIDE_FILE), nullptr), S("outside the folders")));
#ifdef _WIN32
    // Not even asked for: these names would go to another computer, with the person's login.
    static const char *const elsewhere[] = {"\\\\localhost\\c$\\Windows\\win.ini", "//localhost/c$/Windows/win.ini",
                                            "\\\\?\\C:\\Windows\\win.ini", "\\\\.\\C:\\Windows\\win.ini"};
    for (size_t i = 0; i < COUNT_OF(elsewhere); i++) {
        test_context = elsewhere[i];
        CHECK(str_has(refusal(&w, str_from(elsewhere[i]), nullptr), S("on another computer")));
    }
    // A root on one computer opens no other one.
    StrList roots = {};
    list_push(w.a, &roots, S("//nas.example/parts"));
    Str found;
    err = (Err){};
    CHECK(!resolve_existing(w.a, &roots, S("//localhost/c$/Windows/win.ini"), &found, &err));
    CHECK(str_has(err.msg, S("on another computer")));
#endif
    ws_free(&w);
}

TEST(what_is_no_path_is_refused_with_advice) {
    Ws w = ws_new();
    CHECK(str_has(refusal(&w, S(""), nullptr), S("The path is empty")));
    CHECK(str_has(refusal(&w, S("  \n "), nullptr), S("The path is empty")));
    Str nul = str_fmt(w.a, "%.*s%c../secret.stl", STR_ARG(at(&w, "ws/sub/part.stl")), 0);
    CHECK(str_has(refusal(&w, nul, nullptr), S("invalid characters")));
    Str why = refusal(&w, S("sub/part.stl"), nullptr);
    CHECK(str_has(why, S("`sub/part.stl` is a relative path")) && str_has(why, S("ABSOLUTE")));
    CHECK(str_has(refusal(&w, S("~/part.stl"), nullptr), S("relative path")));
    why = refusal(&w, at(&w, "ws/missing.stl"), nullptr);
    CHECK(str_starts(why, S("There is no file at `")) && str_has(why, S("to an existing file.")));
    int kind = 0;
    why = refusal(&w, at(&w, "ws/sub/part.stl/x"), &kind);
#ifdef _WIN32 // which says only that there is nothing
    CHECK(str_starts(why, S("There is no file at `")));
#else
    CHECK(str_starts(why, S("Cannot open `")) && str_has(why, S("Not a directory")));
    CHECK_INT(kind, TOOL_FAILED);
#endif
    why = refusal(&w, str_fmt(w.a, "%.*s/%05000d", STR_ARG(w.root), 0), nullptr);
    CHECK(str_starts(why, S("Cannot open `")) || str_starts(why, S("There is no file at `")));
    ws_free(&w);
}

TEST(symlinks_are_followed_before_the_check) {
    Ws w = ws_new();
    link_to(&w, "secret.stl", "ws/link.stl");
    link_to(&w, "out", "ws/dirlink");
    link_to(&w, "ws/sub/part.stl", "ws/inner.stl");
    link_to(&w, "ws", "alias");
    CHECK(str_has(refusal(&w, at(&w, "ws/link.stl"), nullptr), S("outside")));
    CHECK(str_has(refusal(&w, at(&w, "ws/dirlink/part.stl"), nullptr), S("outside")));
#ifdef _WIN32 // `..` goes back to ws there, wherever the link leads
    CHECK(str_has(refusal(&w, at(&w, "ws/dirlink/../secret.stl"), nullptr), S("There is no file at")));
    CHECK(str_has(refusal(&w, at(&w, "ws/dirlink/../../secret.stl"), nullptr), S("outside")));
#else
    CHECK(str_has(refusal(&w, at(&w, "ws/dirlink/../secret.stl"), nullptr), S("outside")));
#endif
    Str path;
    Err err = {};
    REQUIRE(resolve_existing(w.a, &w.roots, at(&w, "ws/inner.stl"), &path, &err));
    CHECK_STR(path, at(&w, "ws/sub/part.stl"));
    // A path through a link into a root, and a root that is itself a link.
    CHECK_STR(refusal(&w, at(&w, "alias/sub/part.stl"), nullptr), S(""));
    w.roots.items[0] = at(&w, "alias");
    CHECK_STR(refusal(&w, at(&w, "ws/sub/part.stl"), nullptr), S(""));
    ws_free(&w);
}

TEST(several_roots_each_count_and_missing_ones_do_not) {
    Ws w = ws_new();
    list_push(w.a, &w.roots, at(&w, "nowhere"));
    list_push(w.a, &w.roots, w.outside);
    CHECK_STR(refusal(&w, at(&w, "out/part.stl"), nullptr), S(""));
    Str why = refusal(&w, at(&w, "secret.stl"), nullptr);
    CHECK(str_has(why, str_fmt(w.a, "`%.*s`, `%.*s`. Put", STR_ARG(w.root), STR_ARG(w.outside))));
    CHECK(!str_has(why, S("nowhere")));
    w.roots.len = 0;
    CHECK(str_has(refusal(&w, at(&w, "ws/sub/part.stl"), nullptr), S("This server has no project folder")));
    ws_free(&w);
}

TEST(a_folder_must_be_a_folder) {
    Ws w = ws_new();
    Str path;
    Err err = {};
    REQUIRE(resolve_folder(w.a, &w.roots, at(&w, "ws/sub"), &path, &err));
    CHECK_STR(path, at(&w, "ws/sub"));
    CHECK(!resolve_folder(w.a, &w.roots, at(&w, "ws/sub/part.stl"), &path, &err));
    CHECK(str_has(err.msg, S("is not a folder. Pass the absolute path of the folder")));
    CHECK(!resolve_folder(w.a, &w.roots, at(&w, "ws/gone"), &path, &err));
    CHECK(str_starts(err.msg, S("There is no folder at `")));
    CHECK(!resolve_folder(w.a, &w.roots, w.outside, &path, &err));
    CHECK(str_has(err.msg, S("outside")));
    ws_free(&w);
}

TEST(reading_checks_what_was_opened) {
    Ws w = ws_new();
    Str data;
    Err err = {};
    Str file = at(&w, "ws/sub/part.stl");
    REQUIRE(read_workspace_file(w.a, file, &data, &err));
    CHECK_STR(data, S("solid"));
    // The file becomes a link after it was resolved.
    unlink(str_c(w.a, file));
    link_to(&w, "secret.stl", "ws/sub/part.stl");
    CHECK(!read_workspace_file(w.a, file, &data, &err));
    CHECK(str_starts(err.msg, S("Cannot read `")));
    // A folder on the way becomes a link.
    folder(&w, "ws/moved");
    put(&w, "ws/moved/part.stl", "solid");
    file = at(&w, "ws/moved/part.stl");
    REQUIRE(rename(str_c(w.a, at(&w, "ws/moved")), str_c(w.a, at(&w, "ws/kept"))) == 0);
    link_to(&w, "out", "ws/moved");
    CHECK(!read_workspace_file(w.a, file, &data, &err));
    CHECK(str_starts(err.msg, S("Cannot read `")));

    CHECK(!read_workspace_file(w.a, at(&w, "ws/sub"), &data, &err));
    CHECK(str_has(err.msg, S("is not a file.")) && err.kind == TOOL_INVALID);
#ifndef _WIN32
    REQUIRE(mkfifo(str_c(w.a, at(&w, "ws/pipe")), 0600) == 0);
    CHECK(!read_workspace_file(w.a, at(&w, "ws/pipe"), &data, &err)); // and it does not wait for a writer
    CHECK(str_has(err.msg, S("is not a file.")));
#endif
    CHECK(!read_workspace_file(w.a, at(&w, "ws/gone"), &data, &err));
    CHECK(str_has(err.msg, S("(os error 2)")));
    put(&w, "ws/big.stl", "");
    int big = open(str_c(w.a, at(&w, "ws/big.stl")), O_WRONLY | O_CLOEXEC);
    REQUIRE(big >= 0 && ftruncate(big, (off_t)MAX_FILE_BYTES + 1) == 0 && close(big) == 0);
    CHECK(!read_workspace_file(w.a, at(&w, "ws/big.stl"), &data, &err));
    CHECK(str_has(err.msg, S("is too large (268435457 bytes; the limit is 268435456).")));
    put(&w, "ws/empty.stl", "");
    CHECK(read_workspace_file(w.a, at(&w, "ws/empty.stl"), &data, &err) && data.len == 0 && data.ptr[0] == '\0');
    ws_free(&w);
}

typedef struct Swapper {
    const char *folder, *kept, *outside;
    _Atomic bool stop;
} Swapper;

// Keeps turning a folder into a link to the outside and back.
static void swap_folder(void *arg) {
    Swapper *s = arg;
    while (!atomic_load(&s->stop)) {
        if (rename(s->folder, s->kept) != 0) continue;
        if (symlink(s->outside, s->folder) == 0) unlink(s->folder);
        if (rename(s->kept, s->folder) != 0) die("swap");
    }
}

TEST(a_folder_swapped_while_it_is_used_never_leads_outside) {
    Ws w = ws_new();
    folder(&w, "ws/swap");
    put(&w, "ws/swap/part.stl", "solid");
    Swapper s = {.folder = str_c(w.a, at(&w, "ws/swap")),
                 .kept = str_c(w.a, at(&w, "ws/kept")),
                 .outside = str_c(w.a, w.outside)};
    Thread *thread = thread_start("swap", swap_folder, &s);
    Str file = at(&w, "ws/swap/part.stl"), target = at(&w, "ws/swap/written.txt");
    int read = 0;
    for (int i = 0; i < 4000; i++) {
        Arena *a = arena_new();
        Str path, data;
        Err err = {};
        if (resolve_existing(a, &w.roots, file, &path, &err) && read_workspace_file(a, path, &data, &err)) {
            read++;
            CHECK_STR(data, S("solid"));
        }
        if (read_workspace_file(a, file, &data, &err)) CHECK_STR(data, S("solid"));
        (void)!write_file_no_follow(a, target, S("new"), &err);
        arena_free(a);
    }
    atomic_store(&s.stop, true);
    thread_join(thread);
    CHECK(read > 0);
    StrList left = {};
    Err err = {};
    REQUIRE(list_dir(w.a, w.outside, &left, &err));
    CHECK_INT(left.len, 1); // only the part that was there before: nothing was written outside
    ws_free(&w);
}

TEST(writing_never_goes_through_a_link) {
    Ws w = ws_new();
    Err err = {};
    Str data;
    link_to(&w, "secret.stl", "ws/part.gcode");
    REQUIRE(write_file_no_follow(w.a, at(&w, "ws/part.gcode"), S("G28"), &err));
    REQUIRE(file_read(w.a, at(&w, "secret.stl"), 100, &data, &err));
    CHECK_STR(data, S(SECRET));
    REQUIRE(read_workspace_file(w.a, at(&w, "ws/part.gcode"), &data, &err));
    CHECK_STR(data, S("G28"));
    struct stat st;
    CHECK(lstat(str_c(w.a, at(&w, "ws/part.gcode")), &st) == 0 && S_ISREG(st.st_mode));

    link_to(&w, "out", "ws/dirlink");
    CHECK(!write_file_no_follow(w.a, at(&w, "ws/dirlink/new.gcode"), S("G28"), &err));
    CHECK(str_starts(err.msg, S("Cannot write `new.gcode`: ")));
    CHECK(!file_exists(at(&w, "out/new.gcode")));
    // A folder at the target: the rename fails and the temporary file is gone.
    CHECK(!write_file_no_follow(w.a, at(&w, "ws/sub"), S("G28"), &err));
    StrList names = {};
    REQUIRE(list_dir(w.a, w.root, &names, &err));
    CHECK_STR(str_join(w.a, names.items, names.len, S(" ")), S("dirlink part.gcode sub"));
    CHECK(!write_file_no_follow(w.a, S("/"), S("x"), &err));
    CHECK_STR(err.msg, S("the output path has no folder"));
    CHECK(!write_file_no_follow(w.a, at(&w, "ws/sub/.."), S("x"), &err));
    CHECK_STR(err.msg, S("the output path has no file name"));
    ws_free(&w);
}

TEST(a_folder_that_cannot_be_written_is_named) {
    Ws w = ws_new();
    Err err = {};
    REQUIRE(ensure_writable(w.a, at(&w, "ws/sub"), &err));
    StrList names = {};
    REQUIRE(list_dir(w.a, at(&w, "ws/sub"), &names, &err));
    CHECK_INT(names.len, 1); // the probe is gone
    CHECK(!ensure_writable(w.a, at(&w, "ws/gone"), &err));
    CHECK(str_starts(err.msg, S("The server cannot write in `")) && str_has(err.msg, S("gone")) &&
          str_has(err.msg, S("Nothing was made.")));
    CHECK_INT(err.kind, TOOL_FAILED);
    link_to(&w, "out", "ws/dirlink");
    CHECK(!ensure_writable(w.a, at(&w, "ws/dirlink"), &err));
#ifndef _WIN32 // whose folders have no mode
    if (geteuid() != 0) {
        REQUIRE(chmod(str_c(w.a, at(&w, "ws/sub")), 0500) == 0);
        CHECK(!ensure_writable(w.a, at(&w, "ws/sub"), &err));
        CHECK(str_has(err.msg, S("(os error 13)")));
        chmod(str_c(w.a, at(&w, "ws/sub")), 0700);
    }
#endif
    ws_free(&w);
}

TEST_MAIN
