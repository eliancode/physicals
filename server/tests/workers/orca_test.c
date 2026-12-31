// Slicing with the stub CLI of tests/golden/workers/orca/: command lines, files, results and errors.
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/hash.h"
#include "test.h"
#include "workers/_fake_orca.h"
#include "workers/internal.h"

static Json golden_json(Arena *a, const char *path) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &v, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
    return v;
}
static Str text_of(const Json *v, const char *key) { return json_str(json_get(v, key)); }

static void put_file(Arena *a, Str path, Str data, mode_t mode) {
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0777, &err) || !file_write(a, path, data, mode, &err))
        die("%.*s", STR_ARG(err.msg));
    chmod(str_c(a, path), mode);
}

// A fresh root with the stub, its preview project and a record folder.
typedef struct Root {
    Arena *a;
    Str root, fake, work;
    BlobStore *blobs;
} Root;

static Root new_root(Arena *a) {
    Root r = {.a = a, .root = path_real(a, temp_dir(a, "physical-orca-test-"))};
    r.fake = fake_orca(a, path_join(a, r.root, S("orca-slicer")));
    r.work = path_join(a, r.root, S("work"));
    put_file(a, path_join(a, r.root, S("preview-project.3mf")), golden_read(a, "workers/orca/preview-project.3mf"),
             0644);
    Err err = {};
    if (!make_dirs(a, path_join(a, r.root, S("record")), 0777, &err)) die("record");
    r.blobs = blobs_open(a, path_join(a, r.root, S("blobs")), &err);
    if (!r.blobs) die("%.*s", STR_ARG(err.msg));
    return r;
}

static void drop_root(Root *r) {
    blobs_close(r->blobs);
    Err err = {};
    CHECK(remove_tree(r->a, r->root, &err));
}

static BlobRef put_model(Root *r, const char *text, const char *name) {
    BlobRef ref;
    Err err = {};
    if (!blob_put(r->a, r->blobs, str_from(text), str_from(name), S("model/stl"), &ref, &err))
        die("%.*s", STR_ARG(err.msg));
    return ref;
}

static SliceRequest request_for(BlobRef model) {
    return (SliceRequest){
        .model = model, .preset_family = S("elegoo-cc2"), .material = S("PLA"), .quality = QUALITY_FINE};
}

static Orca *orca_at(const Root *r, Str binary, int64_t timeout_ms) {
    OrcaConfig config = {.binary = binary, .work_root = r->work, .timeout_ms = timeout_ms};
    return orca_new(r->blobs, &config);
}

static size_t work_dirs_left(const Root *r) {
    StrList names = {};
    Err err = {};
    return list_dir(r->a, r->work, &names, &err) ? names.len : 0;
}

// `root/work/slice-<pid>-<n>-<nanos>` becomes `$WORK`, the rest of `root` becomes `$ROOT`.
static Str clean(Arena *a, Str text, Str root) {
    Str prefix = str_fmt(a, "%.*s/work/slice-", STR_ARG(root));
    for (ptrdiff_t at; (at = str_find(text, prefix)) >= 0;) {
        size_t end = (size_t)at + prefix.len;
        while (end < text.len && ((text.ptr[end] >= '0' && text.ptr[end] <= '9') || text.ptr[end] == '-')) end++;
        text = str_fmt(a, "%.*s$WORK%.*s", (int)at, text.ptr, (int)(text.len - end), text.ptr + end);
    }
    return str_replace(a, text, root, S("$ROOT"));
}

// The zip library's own words after `unreadable: ` differ; the rest of the line has to match.
static Str without_library_detail(Arena *a, Str log) {
    Buf b = {};
    Str line;
    while (str_next_line(&log, &line)) {
        ptrdiff_t at = str_find(line, S("unreadable: "));
        buf_str(&b, at < 0 ? line : str_sub(line, 0, (size_t)at + 12));
        buf_char(&b, '\n');
    }
    return buf_take(&b, a);
}

static bool alive(Str pid) {
    uint64_t number, start;
    return str_to_u64(str_trim(pid), &number) && proc_alive((uint32_t)number, &start);
}

// The goldens were made on Linux.
static Str with_our_hint(Arena *a, Str text) {
    ptrdiff_t at = str_find(text, S("; install OrcaSlicer 2.5.2"));
    return at < 0 ? text : str_fmt(a, "%.*s; " ORCA_INSTALL_HINT, (int)at, text.ptr);
}

static bool runs_here(const Json *c) {
#ifdef _WIN32
    // No signals, no modes, no scripts that are programs.
    static const char *const elsewhere[] = {"not_executable", "bad_interpreter", "wrong_local_path", "put_fails"};
    Str kind = text_of(c, "binary"), store = text_of(c, "store");
    for (size_t i = 0; i < COUNT_OF(elsewhere); i++)
        if (str_eq(kind, str_from(elsewhere[i])) || str_eq(store, str_from(elsewhere[i]))) return false;
    return !str_has(text_of(c, "model_text"), S("SIGNAL"));
#else
    return c != nullptr;
#endif
}

static Str record(Root *r, const char *name) {
    Str out;
    Err err = {};
    if (!file_read(r->a, path_join(r->a, r->root, str_fmt(r->a, "record/%s", name)), 1 << 20, &out, &err))
        return STR_NONE;
    return out;
}

static void check_calls(Root *r, const Json *calls) {
    Arena *a = r->a;
    size_t made = 0;
    for (int n = 1; n <= 2; n++) {
        Str argv = record(r, str_c(a, str_fmt(a, "pass%d.argv", n)));
        if (!str_is_some(argv)) continue;
        const Json *want = json_at(calls, made++);
        if (!want) continue;
        Json got = json_arr();
        Str rest = argv, line;
        while (str_next_line(&rest, &line)) json_push(a, &got, json_from_str(clean(a, line, r->root)));
        CHECK_STR(json_text(a, &got), json_text(a, json_get(want, "argv")));
        CHECK_STR(clean(a, str_trim(record(r, str_c(a, str_fmt(a, "pass%d.cwd", n)))), r->root), text_of(want, "cwd"));
        CHECK_STR(record(r, str_c(a, str_fmt(a, "pass%d.env", n))), text_of(want, "APPIMAGE_EXTRACT_AND_RUN"));
        Json holds = json_arr();
        rest = record(r, str_c(a, str_fmt(a, "pass%d.ls", n)));
        while (str_next_line(&rest, &line)) json_push(a, &holds, json_from_str(line));
        CHECK_STR(json_text(a, &holds), json_text(a, json_get(want, "work_dir_holds")));
    }
    CHECK_INT(made, json_len(calls));
}

static void check_picture_sizes(Root *r, const BlobRef *gcode, const Json *sizes) {
    Str text, line;
    Err err = {};
    REQUIRE(blob_get(r->a, r->blobs, gcode->sha256, &text, &err));
    Json got = json_arr();
    while (str_next_line(&text, &line)) {
        if (!str_starts(line, S("; thumbnail begin "))) continue;
        Str size, length;
        str_cut(str_from_pos(line, 18), S(" "), &size, &length);
        json_push(r->a, &got, json_from_str(size));
    }
    CHECK_STR(json_text(r->a, &got), json_text(r->a, sizes));
}

static void run_case(const Json *c) {
    Arena *a = arena_new();
    test_context = str_c(a, text_of(c, "name"));
    Root r = new_root(a);
    Str binary = r.fake, kind = text_of(c, "binary"), store = text_of(c, "store");
    if (str_eq(kind, S("missing"))) binary = path_join(a, r.root, S("no-such-orca"));
    if (str_eq(kind, S("directory"))) binary = r.root;
    if (str_eq(kind, S("not_executable"))) {
        binary = path_join(a, r.root, S("plain"));
        put_file(a, binary, S("#!/bin/sh\n"), 0644);
    }
    if (str_eq(kind, S("bad_interpreter"))) {
        binary = path_join(a, r.root, S("broken"));
        put_file(a, binary, S("#!/nonexistent/sh\n"), 0755);
    }
    SliceRequest request;
    Err err = {};
    if (!type_read(a, &T_SLICE_REQUEST, json_get(c, "request"), &request, &err)) die("%.*s", STR_ARG(err.msg));
    Json written = type_to_json(a, &T_SLICE_REQUEST, &request);
    CHECK_STR(json_text(a, &written), json_text(a, json_get(c, "request")));

    Str model = text_of(c, "model_text");
    if (!str_eq(store, S("no_local_path"))) {
        BlobRef ref;
        REQUIRE(blob_put(a, r.blobs, model, STR_NONE, STR_NONE, &ref, &err));
        CHECK_STR(ref.sha256, request.model.sha256);
        Str path;
        REQUIRE(blob_path(a, r.blobs, ref.sha256, &path, &err));
        // Stands for a blob that cannot be read.
        if (str_eq(store, S("wrong_local_path"))) chmod(str_c(a, path), 0);
    }
    Str tmp_blobs = path_join(a, r.root, S("blobs/.tmp"));
    if (str_eq(store, S("put_fails"))) chmod(str_c(a, tmp_blobs), 0500);
    bool work_is_a_file = json_bool(json_get(c, "work_root_is_a_file"), false);
    if (work_is_a_file) put_file(a, r.work, S("a file"), 0644);

    uint64_t timeout = 0;
    json_u64(json_get(c, "timeout_ms"), &timeout);
    Orca *orca = orca_at(&r, binary, (int64_t)timeout);
    SliceResult result = {};
    Err failure = {};
    bool ok = orca_slice(orca, a, &request, nullptr, &result, &failure);
    chmod(str_c(a, tmp_blobs), 0700);

    const Json *want = json_get(c, "result"), *error = json_get(want, "error");
    CHECK_INT(ok, !error);
    if (!ok && error) {
        Str text = clean(a, failure.msg, r.root), expected = with_our_hint(a, text_of(error, "text"));
        // The real store words these differently from the one that recorded the goldens.
        if (str_eq(store, S("no_local_path")))
            expected = str_replace(a, expected, S("not found: "), S("not found: blob "));
        if (str_eq(store, S("wrong_local_path")))
            expected = str_replace(a, expected, S("No such file or directory (os error 2)"),
                                   S("Permission denied (os error 13)"));
        if (str_eq(store, S("put_fails"))) {
            expected = str_replace(a, expected, S("disk full"), S(""));
            text = str_sub(text, 0, expected.len);
        }
        CHECK_STR(text, expected);
        Str names[] = {S("reported"), S("unavailable"), S("timeout")};
        int kinds[] = {WORKER_REPORTED, WORKER_UNAVAILABLE, WORKER_TIMEOUT};
        for (size_t i = 0; i < COUNT_OF(names); i++)
            if (str_eq(text_of(error, "kind"), names[i])) CHECK_INT(failure.kind, kinds[i]);
    } else if (ok && !error) {
        const Json *good = json_get(want, "ok"), *gcode = json_get(good, "gcode");
        if (json_get(good, "picture_sizes")) {
            check_picture_sizes(&r, &result.gcode, json_get(good, "picture_sizes"));
        } else {
            CHECK_STR(result.gcode.sha256, text_of(gcode, "sha256"));
            uint64_t size = 0;
            json_u64(json_get(gcode, "size"), &size);
            CHECK_INT(result.gcode.size, size);
        }
        CHECK_STR(result.gcode.name, text_of(gcode, "name"));
        CHECK_STR(result.gcode.media_type, text_of(gcode, "media_type"));
        CHECK(blob_exists(r.blobs, result.gcode.sha256));
        CHECK_STR(without_library_detail(a, clean(a, result.log, r.root)),
                  without_library_detail(a, text_of(c, "log")));
    } else if (!ok) {
        CHECK_FAILED("%.*s", STR_ARG(failure.msg));
    }
    check_calls(&r, json_get(c, "calls"));
    const Json *files = json_get(c, "files");
    for (size_t i = 0; i < json_len(files); i++) {
        Str name = files->obj.fields[i].key, file = json_str(&files->obj.fields[i].value);
        CHECK_STR(record(&r, str_c(a, name)), golden_read(a, str_c(a, str_fmt(a, "workers/orca/%.*s", STR_ARG(file)))));
    }
    if (!work_is_a_file) CHECK_INT(work_dirs_left(&r), 0);
    if (json_get(c, "grandchild_alive_after")) {
        Str pid = record(&r, "sleep.pid");
        REQUIRE(str_is_some(pid));
        sleep_ms(100);
        CHECK_INT(alive(pid), json_bool(json_get(c, "grandchild_alive_after"), true));
    }
    orca_free(orca);
    drop_root(&r);
    arena_free(a);
}

TEST(golden_slices) {
    Arena *a = arena_new();
    Json cases = golden_json(a, "workers/orca/cases.json");
    CHECK_INT(json_len(&cases), 44);
    for (size_t i = 0; i < json_len(&cases); i++)
        if (runs_here(json_at(&cases, i))) run_case(json_at(&cases, i));
    arena_free(a);
}

typedef struct Job {
    Orca *orca;
    SliceRequest request;
    Cancel *cancel;
    Arena *a;
    SliceResult result;
    Err err;
    bool ok;
} Job;

static void run_job(void *arg) {
    Job *j = arg;
    j->ok = orca_slice(j->orca, j->a, &j->request, j->cancel, &j->result, &j->err);
}

TEST(two_slices_at_once) {
    Arena *a = arena_new();
    Root r = new_root(a);
    Orca *orca = orca_at(&r, r.fake, 20000);
    Job jobs[4];
    Thread *threads[4];
    for (int i = 0; i < 4; i++) {
        jobs[i] = (Job){.orca = orca,
                        .a = arena_new(),
                        .request = request_for(put_model(&r, i % 2 ? "OK second" : "OK first", "part.stl"))};
        if (i % 2) jobs[i].request.quality = QUALITY_STANDARD;
    }
    for (int i = 0; i < 4; i++) threads[i] = thread_start("slice", run_job, &jobs[i]);
    for (int i = 0; i < 4; i++) thread_join(threads[i]);
    for (int i = 0; i < 4; i++) CHECK(jobs[i].ok);
    if (jobs[0].ok && jobs[1].ok && jobs[2].ok && jobs[3].ok) {
        CHECK_STR(jobs[0].result.gcode.sha256, jobs[2].result.gcode.sha256);
        CHECK_STR(jobs[1].result.gcode.sha256, jobs[3].result.gcode.sha256);
        CHECK(!str_eq(jobs[0].result.gcode.sha256, jobs[1].result.gcode.sha256));
    }
    CHECK_INT(work_dirs_left(&r), 0);
    for (int i = 0; i < 4; i++) arena_free(jobs[i].a);
    orca_free(orca);
    drop_root(&r);
    arena_free(a);
}

TEST(cancelling_in_the_middle) {
    Arena *a = arena_new();
    Root r = new_root(a);
    Orca *orca = orca_at(&r, r.fake, 60000);
    Job job = {.orca = orca,
               .a = arena_new(),
               .cancel = cancel_new(),
               .request = request_for(put_model(&r, "HANG", "part.stl"))};
    int64_t start = mono_ms();
    Thread *t = thread_start("slice", run_job, &job);
    Str pid = STR_NONE;
    while (!str_trim(pid).len && mono_ms() - start < 10000) {
        sleep_ms(20);
        pid = record(&r, "sleep.pid");
    }
    cancel_fire(job.cancel);
    thread_join(t);
    CHECK(mono_ms() - start < 15000);
    CHECK(!job.ok);
    CHECK_STR(job.err.msg, S("the slice was cancelled"));
    CHECK_INT(work_dirs_left(&r), 0);
    sleep_ms(100);
    CHECK(str_is_some(pid) && !alive(pid));
    // Already cancelled: nothing is run.
    CHECK(!orca_slice(orca, job.a, &job.request, job.cancel, &job.result, &job.err));
    CHECK_STR(job.err.msg, S("the slice was cancelled"));
    CHECK_INT(work_dirs_left(&r), 0);
    cancel_unref(job.cancel);
    arena_free(job.a);
    orca_free(orca);
    drop_root(&r);
    arena_free(a);
}

TEST(a_timeout_in_seconds) {
    Arena *a = arena_new();
    Root r = new_root(a);
    Orca *orca = orca_at(&r, r.fake, 1200);
    SliceRequest request = request_for(put_model(&r, "HANG", "part.stl"));
    SliceResult result;
    Err err = {};
    CHECK(!orca_slice(orca, a, &request, nullptr, &result, &err));
    CHECK_STR(err.msg, S("worker timed out after 1.2s"));
    CHECK_INT(work_dirs_left(&r), 0);
    orca_free(orca);
    drop_root(&r);
    arena_free(a);
}

TEST(finding_the_program) {
    Arena *outer = arena_new();
    Str home = str_dup(outer, env_get(HOME_VAR)), path = str_dup(outer, env_get("PATH"));
    Json cases = golden_json(outer, "workers/orca/find_binary.json");
    CHECK_INT(json_len(&cases), 9);
    for (size_t i = 0; i < json_len(&cases); i++) {
        Arena *a = arena_new();
        const Json *c = json_at(&cases, i);
        test_context = str_c(a, text_of(c, "name"));
#ifndef __linux__
        // No AppImages, and names that differ in case only are one there.
        if (str_eq(text_of(c, "name"), S("last_appimage_by_name")) ||
            str_eq(text_of(c, "name"), S("path_second_name"))) {
            arena_free(a);
            continue;
        }
#endif
        Str root = temp_dir(a, "physical-find-");
        const Json *dirs = json_get(c, "directories"), *files = json_get(c, "files"), *entries = json_get(c, "PATH");
        Err err = {};
        for (size_t j = 0; j < json_len(dirs); j++)
            CHECK(make_dirs(a, path_join(a, root, json_str(json_at(dirs, j))), 0777, &err));
        for (size_t j = 0; j < json_len(files); j++)
            put_file(a, str_fmt(a, "%.*s/%.*s" EXE, STR_ARG(root), STR_ARG(json_str(json_at(files, j)))), S("x"), 0755);
        Buf joined = {};
        for (size_t j = 0; j < json_len(entries); j++) {
            if (j) buf_str(&joined, S(PATH_SEP));
            buf_str(&joined, path_join(a, root, json_str(json_at(entries, j))));
        }
        setenv(HOME_VAR, str_c(a, path_join(a, root, text_of(c, "HOME"))), 1);
        setenv("PATH", str_c(a, buf_view(&joined)), 1);
        buf_free(&joined);
        Str configured = text_of(c, "configured");
        OrcaConfig config = {.binary = STR_NONE};
        if (str_is_some(configured)) config.binary = str_fmt(a, "%.*s/%.*s" EXE, STR_ARG(root), STR_ARG(configured));
        Str binary;
        bool ok = orca_find(a, &config, &binary, &err);
        const Json *want = json_get(c, "result"), *error = json_get(want, "error");
        CHECK_INT(ok, !error);
        if (ok) {
            Str expected = str_fmt(a, "%.*s" EXE, STR_ARG(text_of(want, "ok")));
            CHECK(str_eq_nocase(clean(a, binary, root), expected));
        } else {
            CHECK_STR(str_replace(a, clean(a, err.msg, root), S(EXE " does not"), S(" does not")),
                      with_our_hint(a, text_of(error, "text")));
        }
        CHECK(remove_tree(a, root, &err));
        arena_free(a);
    }
    setenv(HOME_VAR, str_c(outer, home), 1);
    setenv("PATH", str_c(outer, path), 1);
    arena_free(outer);
}

TEST_MAIN
