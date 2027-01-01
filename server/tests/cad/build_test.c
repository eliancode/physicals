// physical-cad as a whole: a part in C is compiled, run and answered for, whatever the part does. Each build is the
// real command line in a process of its own: this program, told by its environment to be physical-cad.
#include "base/base.h"
#include "base/json.h"
#include "base/os.h"
#include "cad/run.h"
#include "test.h"
#include <math.h>
#include <stdlib.h>

#define HEAD "#include \"cad.h\"\n\n" // a part's own first line is line 3
#define AS_PROGRAM "CAD_TEST_AS_PROGRAM"
#define BLOCK HEAD "Shape part(void) { return box(10, 10, 10); }\n"

typedef struct Built {
    int code;
    Str raw, error, tail, output;
    Json answer;
    int64_t ms;
} Built;

typedef struct Folder {
    Arena *a;
    Str root, source, out;
} Folder;

static Folder folder(Arena *a) {
    Str root = path_real(a, temp_dir(a, "cad-build-test-"));
    return (Folder){a, root, path_join(a, root, S("part.c")), path_join(a, root, S("out"))};
}

static void write_file(Folder *f, const char *name, const char *text) {
    Err err = {};
    CHECK(file_write(f->a, path_join(f->a, f->root, str_from(name)), str_from(text), 0600, &err));
}

static void remove_folder(Folder *f) {
    Err err = {};
    CHECK(remove_tree(f->a, f->root, &err));
}

// Runs physical-cad with these arguments, as the server does, and reads its one line.
static Built run(Arena *a, const char *const *args, const char *memory_mb) {
    ProcSpec spec = {.in = FD_NULL, .out = FD_PIPE, .err = FD_NULL};
    list_push(a, &spec.argv, self_exe(a));
    for (; *args; args++) list_push(a, &spec.argv, str_from(*args));
    StrMap *env = env_all(a);
    strmap_set(a, env, S(AS_PROGRAM), S("1"));
    if (memory_mb) strmap_set(a, env, S("PHYSICAL_CAD_MEMORY_MB"), str_from(memory_mb));
    spec.env = env;
    int64_t start = mono_ms();
    ProcResult result = {};
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = 120000}, &result, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
    Built built = {
        .code = result.signal ? -result.signal : result.exit_code, .raw = result.out, .ms = mono_ms() - start};
    bool parsed = json_parse(a, str_trim(built.raw), &built.answer, &err);
    if (!parsed) CHECK_FAILED("no answer, exit %d: %.*s", built.code, STR_ARG(built.raw));
    built.error = json_str(json_get(&built.answer, "error"));
    built.tail = json_str(json_get(&built.answer, "traceback_tail"));
    built.output = json_str(json_get(&built.answer, "output"));
    return built;
}

static Built build_with(Folder *f, const char *source, const char *timeout, const char *memory_mb) {
    write_file(f, "part.c", source);
    const char *args[] = {"build", "--source", str_c(f->a, f->source), "--out-dir", str_c(f->a, f->out), "--timeout-s",
                          timeout, nullptr};
    return run(f->a, args, memory_mb);
}

static Built build(Folder *f, const char *source) { return build_with(f, source, "60", nullptr); }

// The build fails, the answer says `error` and the exit code is 1.
static void fails(const Built *built, const char *error) {
    CHECK_INT(built->code, 1);
    CHECK(!json_bool(json_get(&built->answer, "ok"), true));
    CHECK_STR(built->error, str_from(error));
}

static bool nothing_left_over(Folder *f) {
    StrList names = {};
    Err err = {};
    if (!list_dir(f->a, f->out, &names, &err)) return true;
    for (size_t i = 0; i < names.len; i++)
        if (str_starts(names.items[i], S(".cad-build-"))) return false;
    return true;
}

TEST(a_part_is_built) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build(&f, BLOCK);
    CHECK_INT(built.code, 0);
    CHECK(json_bool(json_get(&built.answer, "ok"), false));
    double volume = 0;
    CHECK(json_f64(json_get(&built.answer, "volume_mm3"), &volume) && fabs(volume - 1000) < 0.001);
    CHECK(file_exists(path_join(a, f.out, S("part.step"))));
    CHECK(file_exists(path_join(a, f.out, S("part.stl"))));
    CHECK(nothing_left_over(&f));
    // Without the command word it builds too, and another name names the files.
    const char *args[] = {"--source", str_c(a, f.source), "--out-dir", str_c(a, f.out), "--name=cube", nullptr};
    CHECK_INT(run(a, args, nullptr).code, 0);
    CHECK(file_exists(path_join(a, f.out, S("cube.step"))));
    remove_folder(&f);
    arena_free(a);
}

TEST(a_wrong_command_line_is_told) {
    Arena *a = arena_new();
    Folder f = folder(a);
    write_file(&f, "part.c", BLOCK);
    write_file(&f, "part.txt", BLOCK);
    const char *source = str_c(a, f.source), *out = str_c(a, f.out);
    const char *usage =
        "usage: physical-cad build --source /abs/part.c --out-dir /abs/dir, or inspect, look or compare";
    const char *none[] = {"build", nullptr};
    Built built = run(a, none, nullptr);
    fails(&built, usage);
    const char *unknown[] = {"print", nullptr};
    built = run(a, unknown, nullptr);
    fails(&built, usage);
    const char *name[] = {"build", "--source", source, "--out-dir", out, "--name", "../x", nullptr};
    built = run(a, name, nullptr);
    fails(&built, "invalid --name '../x': use letters, digits, '_', '-', '.'");
    const char *time[] = {"build", "--source", source, "--out-dir", out, "--timeout-s", "0", nullptr};
    built = run(a, time, nullptr);
    fails(&built, "--timeout-s must be positive");
    const char *text = str_c(a, path_join(a, f.root, S("part.txt")));
    const char *kind[] = {"build", "--source", text, "--out-dir", out, nullptr};
    built = run(a, kind, nullptr);
    fails(&built, str_c(a, str_fmt(a, "source must be a .c file: %s", text)));
    CHECK(!dir_exists(f.out));
    remove_folder(&f);
    arena_free(a);
}

TEST(what_the_compiler_refuses_is_said_in_one_line) {
    static const struct {
        const char *source, *error;
    } cases[] = {
        {HEAD "Shape part(void) {\n    return box(10, 10);\n}\n", "part.c:4: too few arguments: box(x, y, z)"},
        {HEAD "Shape part(void) {\n    return box(10, 10;\n}\n",
         "part.c:4: the `(` of box( is never closed: a `)` is missing"},
        {HEAD "Shape part(void) {\n    return cube(10);\n}\n",
         "part.c:4: there is no function cube(): see the list in cad.h"},
        {HEAD "Shape part(void) {\n    Shape a = box(1, 1, 1);\n    move(a, 1, 0, 0);\n    return a;\n}\n",
         "part.c:5: the result of move() is dropped: every function returns a new shape, so keep it"},
        {HEAD "static Shape body(void) { return box(1, 1, 1); }\nShape part(void) { return body(); }\n",
         "part.c:3: cad.h has a `body()` of its own: give yours another name"},
        {HEAD "int part(void) { return 42; }\n",
         "part.c:3: `part` must be `Shape part(void)`: it takes nothing and returns the finished shape"},
    };
    Arena *a = arena_new();
    Folder f = folder(a);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        test_context = cases[i].error;
        Built built = build(&f, cases[i].source);
        fails(&built, cases[i].error);
        CHECK(str_ends(built.tail, str_from(cases[i].error)));
    }
    Built built = build(&f, HEAD "Shape base(void) { return box(1, 1, 1); }\n");
    fails(&built, "no `part` function in part.c: write `Shape part(void)` that returns the finished shape");
    CHECK(!dir_exists(f.out));
    remove_folder(&f);
    arena_free(a);
}

TEST(a_crash_names_the_last_call) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build(&f, HEAD "Shape part(void) {\n"
                                 "    Shape a = box(1, 1, 1);\n"
                                 "    printf(\"before\\n\");\n"
                                 "    fflush(stdout);\n"
                                 "    int *volatile nothing = nullptr;\n"
                                 "    *nothing = 1;\n"
                                 "    return a;\n"
                                 "}\n");
    fails(&built, "the part crashed (segmentation fault) after part.c:4");
    CHECK_STR(built.output, S("before"));
    built = build(&f, HEAD "static int down(volatile int n) {\n"
                           "    volatile char room[1024];\n"
                           "    room[n % 1024] = 1;\n"
                           "    return down(n + 1) + room[0];\n"
                           "}\n"
                           "Shape part(void) { return box(1 + down(0), 1, 1); }\n");
    CHECK_INT(built.code, 1);
    CHECK(str_starts(built.error, S("the part crashed (the stack overflowed: a recursion that does not end?)")));
    remove_folder(&f);
    arena_free(a);
}

TEST(a_hang_is_stopped) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build_with(&f,
                             HEAD "Shape part(void) {\n"
                                  "    Shape a = box(1, 1, 1);\n"
                                  "    for (volatile int i = 0; i < 1; i = 0) {}\n"
                                  "    return a;\n"
                                  "}\n",
                             "2", nullptr);
    fails(&built, "it took over 2 s; the last call was box() at part.c:4");
    CHECK(built.ms >= 1500 && built.ms < 15000);
    CHECK(nothing_left_over(&f));
    remove_folder(&f);
    arena_free(a);
}

TEST(memory_that_runs_away_is_stopped) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build_with(&f,
                             HEAD "#include <stdlib.h>\n"
                                  "#include <string.h>\n"
                                  "static char *volatile kept;\n"
                                  "Shape part(void) {\n"
                                  "    Shape a = box(1, 1, 1);\n"
                                  "    for (;;) {\n"
                                  "        kept = malloc(16 << 20);\n"
                                  "        if (kept) memset(kept, 1, 16 << 20);\n"
                                  "    }\n"
                                  "    return a;\n"
                                  "}\n",
                             "60", "1200");
    fails(&built, "it used over 1200 MB of memory and was stopped; the last call was box() at part.c:7");
    remove_folder(&f);
    arena_free(a);
}

#ifdef _WIN32
TEST(memory_past_the_limit_is_not_given) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build_with(&f,
                             HEAD "#include <stdlib.h>\n"
                                  "Shape part(void) {\n"
                                  "    char *volatile much = malloc((size_t)1700 << 20);\n"
                                  "    return much ? box(1, 1, 1) : box(2, 2, 2);\n"
                                  "}\n",
                             "60", "1200");
    double volume = 0;
    CHECK_INT(built.code, 0);
    CHECK(json_f64(json_get(&built.answer, "volume_mm3"), &volume) && fabs(volume - 8) < 0.001);
    remove_folder(&f);
    arena_free(a);
}
#endif

TEST(exit_and_failed_checks_are_reported) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build(&f, HEAD "#include <stdlib.h>\n"
                                 "Shape part(void) {\n"
                                 "    puts(\"leaving\");\n"
                                 "    exit(3);\n"
                                 "}\n");
    fails(&built, "the part called exit(3)");
    CHECK_STR(built.output, S("leaving"));
    built = build(&f, HEAD "#include <stdlib.h>\n"
                           "Shape part(void) { _Exit(4); }\n");
    fails(&built, "the part ended the process with status 4");
    built = build(&f, HEAD "Shape part(void) {\n"
                           "    check(1 + 1 == 3, \"the wall is %d mm\", 2);\n"
                           "    return box(1, 1, 1);\n"
                           "}\n");
    fails(&built, "part.c:4: the wall is 2 mm");
    CHECK(str_has(built.tail, S("check(1 + 1 == 3")));
    CHECK(str_ends(built.tail, S("part.c:4: the wall is 2 mm")));
    remove_folder(&f);
    arena_free(a);
}

TEST(what_the_part_prints_comes_back) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build(&f, HEAD "Shape part(void) {\n"
                                 "    printf(\"\\x1b[31mred\\x1b[0m gr\\u00f6\\u00df \\U0001F529\\n\");\n"
                                 "    fprintf(stderr, \"and this is not for the answer\\n\");\n"
                                 "    return box(1, 1, 1);\n"
                                 "}\n");
    CHECK_INT(built.code, 0);
    CHECK_STR(built.output, S("red gr\xc3\xb6\xc3\x9f \xf0\x9f\x94\xa9"));
    CHECK(str_has(built.raw, S("red gr\\u00f6\\u00df \\ud83d\\udd29")));
    for (size_t i = 0; i < built.raw.len; i++)
        if ((unsigned char)built.raw.ptr[i] >= 0x80) {
            CHECK_FAILED("the answer is not plain ASCII at byte %zu", i);
            break;
        }
    built = build(&f, HEAD "Shape part(void) {\n"
                           "    for (int i = 0; i < 5000; i++) putchar('a');\n"
                           "    puts(\"end\");\n"
                           "    return box(1, 1, 1);\n"
                           "}\n");
    CHECK_INT(built.output.len, 4003);
    CHECK(str_starts(built.output, S("...aaa")));
    CHECK(str_ends(built.output, S("aend")));
    remove_folder(&f);
    arena_free(a);
}

TEST(files_beside_the_part_are_included) {
    Arena *a = arena_new();
    Folder f = folder(a);
    write_file(&f, "sizes.h", "constexpr double SIDE = 4;\n");
    write_file(&f, "math.h", "#error a part's own math.h must not stand in for the system's\n");
    Built built = build(&f, HEAD "#include \"sizes.h\"\n"
                                 "Shape part(void) {\n"
                                 "    Shape unused = box(1, 1, 1);\n"
                                 "    int forgotten = 0;\n"
                                 "    return box(SIDE, SIDE, SIDE);\n"
                                 "}\n");
    CHECK_INT(built.code, 0);
    const Json *warnings = json_get(&built.answer, "warnings");
    CHECK(str_has(json_text(a, warnings), S("the compiler warns: part.c:5:")));
    CHECK(str_has(json_text(a, warnings), S("forgotten")));
    remove_folder(&f);
    arena_free(a);
}

TEST(a_failed_build_leaves_the_last_one) {
    Arena *a = arena_new();
    Folder f = folder(a);
    CHECK_INT(build(&f, BLOCK).code, 0);
    Str step = {}, stl = {}, now = {};
    Err err = {};
    REQUIRE(file_read(a, path_join(a, f.out, S("part.step")), SIZE_MAX, &step, &err));
    REQUIRE(file_read(a, path_join(a, f.out, S("part.stl")), SIZE_MAX, &stl, &err));
    static const char *const broken[] = {
        HEAD "Shape part(void) { return box(10, 10); }\n",
        HEAD "Shape part(void) { return fillet(box(10, 10, 10), edges(box(10, 10, 10)), 40); }\n",
        HEAD "Shape part(void) {\n    int *volatile p = nullptr;\n    *p = 0;\n    return box(1, 1, 1);\n}\n",
    };
    for (size_t i = 0; i < sizeof broken / sizeof *broken; i++) {
        CHECK_INT(build(&f, broken[i]).code, 1);
        CHECK(file_read(a, path_join(a, f.out, S("part.step")), SIZE_MAX, &now, &err) && str_eq(now, step));
        CHECK(file_read(a, path_join(a, f.out, S("part.stl")), SIZE_MAX, &now, &err) && str_eq(now, stl));
        CHECK(nothing_left_over(&f));
    }
    // The next good one is compared with it, in a child of its own.
    Built built = build(&f, HEAD "Shape part(void) { return box(10, 10, 20); }\n");
    CHECK_INT(built.code, 0);
    CHECK(str_has(json_text(a, json_get(&built.answer, "change")), S("\"material_added\"")));
    remove_folder(&f);
    arena_free(a);
}

TEST(parts_of_a_design_are_checked_for_clashes) {
    Arena *a = arena_new();
    Folder f = folder(a);
    Built built = build(&f, HEAD "Shape part(void) {\n"
                                 "    Shape post = label(box(10, 10, 20), \"post\", nullptr);\n"
                                 "    Shape arm = label(box(20, 4, 4), \"arm\", nullptr);\n"
                                 "    return group(\"stand\", post, move(arm, 8, 0, 8));\n"
                                 "}\n");
    CHECK_INT(built.code, 0);
    Str clashes = json_text(a, json_get(&built.answer, "clashes"));
    CHECK(str_has(clashes, S("post")) && str_has(clashes, S("arm")) && !str_has(clashes, S("not checked")));
    CHECK(file_exists(path_join(a, f.out, S("parts/arm.stl"))));
    remove_folder(&f);
    arena_free(a);
}

TEST(processes_a_part_leaves_are_killed) {
    Arena *a = arena_new();
    Folder f = folder(a);
#ifdef _WIN32
    Built built = build(&f, HEAD "#include <process.h>\n"
                                 "__declspec(dllimport) unsigned long __stdcall GetProcessId(void *process);\n"
                                 "Shape part(void) {\n"
                                 "    intptr_t child = _spawnlp(_P_NOWAIT, \"ping\", \"ping\", \"-n\", \"60\", "
                                 "\"127.0.0.1\", nullptr);\n"
                                 "    FILE *file = fopen(\"pid\", \"w\");\n"
                                 "    fprintf(file, \"%lu\", GetProcessId((void *)child));\n"
                                 "    fclose(file);\n"
                                 "    return box(1, 1, 1);\n"
                                 "}\n");
#else
    Built built = build(&f, HEAD "#include <stdlib.h>\n"
                                 "#include <unistd.h>\n"
                                 "Shape part(void) {\n"
                                 "    pid_t child = fork();\n"
                                 "    if (child == 0) {\n"
                                 "        sleep(60);\n"
                                 "        _exit(0);\n"
                                 "    }\n"
                                 "    FILE *file = fopen(\"pid\", \"w\");\n"
                                 "    fprintf(file, \"%d\", (int)child);\n"
                                 "    fclose(file);\n"
                                 "    return box(1, 1, 1);\n"
                                 "}\n");
#endif
    CHECK_INT(built.code, 0);
    Str text = {};
    Err err = {};
    int64_t pid = 0;
    REQUIRE(file_read(a, path_join(a, f.root, S("pid")), 64, &text, &err) && str_to_i64(text, &pid) && pid > 1);
    uint64_t start;
    CHECK(!proc_alive((uint32_t)pid, &start));
    remove_folder(&f);
    arena_free(a);
}

int main(int argc, char **argv) {
    if (getenv(AS_PROGRAM)) cad_main(argc, argv);
    return test_run(argc, argv);
}
