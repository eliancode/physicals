// The run scenarios the Rust server was recorded with (tests/golden/sims/runs.json), against the same scripts.
#include "sims/internal.h"
#include "test.h"

#include <unistd.h>

void fixture_new(Arena *a, const Json *runs, Str *root, SimStore *store, Str *work);
void fixture_catalog(Arena *a, Catalog *out);
void golden_runs_json(Arena *a, Json *out);

typedef struct Fx {
    Arena *a;
    Json runs;
    Str root, work;
    SimStore store;
    Catalog catalog;
    SimRuns *m;
} Fx;

static void fx_new(Fx *f, size_t max) {
    f->a = arena_new();
    golden_runs_json(f->a, &f->runs);
    fixture_new(f->a, &f->runs, &f->root, &f->store, &f->work);
    fixture_catalog(f->a, &f->catalog);
    f->m = sim_runs_new(&f->store, &f->catalog, max);
}

static void fx_free(Fx *f) {
    sim_runs_free(f->m);
    remove_tree(f->a, f->root, nullptr);
    arena_free(f->a);
}

static const Json *scenario(Fx *f, const char *name) {
    for (size_t i = 0; i < json_len(&f->runs); i++)
        if (str_eq(json_str(json_get(json_at(&f->runs, i), "name")), str_from(name))) return json_at(&f->runs, i);
    die("no scenario %s", name);
}

static SimRunRequest request(Fx *f, const char *program, double timeout) {
    return (SimRunRequest){.simulator = S("fake"),
                           .program = str_from(program),
                           .cwd = f->work,
                           .timeout = timeout,
                           .purpose = {S("  Does it work?  "), S("If not, fix it."), S("A test.\n")}};
}

// Replaces what differs from run to run, as the recorder does.
static void mask(Arena *a, Json *v) {
    if (v->type == J_ARR)
        for (size_t i = 0; i < v->arr.len; i++) mask(a, &v->arr.items[i]);
    if (v->type != J_OBJ) return;
    for (size_t i = 0; i < v->obj.len; i++) {
        JsonField *x = &v->obj.fields[i];
        bool varies =
            str_eq(x->key, S("pid")) || str_eq(x->key, S("pid_start_time")) || str_eq(x->key, S("duration_s"));
        bool time = str_eq(x->key, S("started_at")) || str_eq(x->key, S("ended_at"));
        if (x->value.type != J_NULL && (varies || (time && !str_starts(json_str(&x->value), S("2026-12-08")))))
            x->value = json_from_str(str_fmt(a, "<%.*s>", STR_ARG(x->key)));
        else
            mask(a, &x->value);
    }
}

static Str scrubbed(Fx *f, const Type *t, const void *value, Str run_id) {
    Json v = type_to_json(f->a, t, value);
    Str text = str_replace(f->a, json_text(f->a, &v), f->root, S("{ROOT}"));
    if (run_id.len && !str_starts(run_id, S("run_fixed"))) text = str_replace(f->a, text, run_id, S("<run_id>"));
    Json parsed;
    Err err = {};
    if (!json_parse(f->a, text, &parsed, &err)) die("%.*s", STR_ARG(err.msg));
    mask(f->a, &parsed);
    return json_text(f->a, &parsed);
}

static Str golden_text(Fx *f, const Json *v) { return json_text(f->a, v); }

// Runs that end by themselves or by their time limit.
static void ends(const char *name, const char *program, double timeout, const char *const *args) {
    Fx f;
    fx_new(&f, 2);
    test_context = name;
    const Json *k = scenario(&f, name);
    SimRunRequest q = request(&f, program, timeout);
    for (size_t i = 0; args && args[i]; i++) list_push(f.a, &q.args, str_from(args[i]));
    Err err = {};
    RunRecord started;
    int64_t began = mono_ms();
    if (!sim_run_start(f.m, f.a, &q, &started, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        fx_free(&f);
        return;
    }
    CHECK_STR(scrubbed(&f, &T_RUN_RECORD, &started, started.id), golden_text(&f, json_get(k, "started_record")));
    RunView view;
    REQUIRE(sim_run_wait(f.m, f.a, started.id, 40000, nullptr, &view, &err));
    double took = (double)(mono_ms() - began) / 1000, about = 0;
    json_f64(json_get(k, "about_seconds"), &about);
    CHECK(took > about - 0.6 && took < about + 2.5);
    if (strcmp(name, "environment_of_a_run") == 0) {
        StrList kept = {};
        list_for(Str, l, &view.stdout_tail) if (!str_starts(*l, S("SHLVL=")) && !str_starts(*l, S("_=")))
            list_push(f.a, &kept, *l);
        view.stdout_tail = kept;
    }
    CHECK_STR(scrubbed(&f, &T_RUN_VIEW, &view, started.id), golden_text(&f, json_get(k, "final_view")));
    fx_free(&f);
}

TEST(ends) {
    static const char *const args[] = {"-a", "b c", "$HOME", "", "é", nullptr};
    ends("succeeded_with_changed_files", "work", 600, nullptr);
    ends("failed_exit_3", "fail", 600, nullptr);
    ends("environment_of_a_run", "envprint", 600, nullptr);
    ends("arguments_cwd_and_stdin", "args", 600, args);
    ends("died_by_sigkill", "selfkill", 600, nullptr);
    ends("died_by_sigterm", "selfterm", 600, nullptr);
    ends("log_more_than_40_lines", "loglong", 600, nullptr);
    ends("log_long_lines_crlf_and_bad_utf8", "logwide", 600, nullptr);
    ends("log_over_256_kib", "loghuge", 600, nullptr);
    ends("files_changed_truncated_at_200", "manyfiles", 600, nullptr);
    ends("files_scan_rules", "tree", 600, nullptr);
}

TEST(time_limits) {
    ends("timed_out", "sleepy", 1, nullptr);
    ends("timed_out_fractional", "sleepy", 0.5, nullptr);
    ends("timed_out_but_exits_0_on_term", "polite", 1, nullptr);
    ends("timed_out_ignoring_term_gets_kill_after_10s", "stubborn", 1, nullptr);
    ends("timed_out_child_ignoring_term_outlives_leader", "orphan", 1, nullptr);
}

TEST(cancel) {
    static const char *const cases[][2] = {
        {"cancelled", "sleepy"}, {"cancelled_exits_0_on_term", "polite"}, {"cancelled_ignoring_term", "stubborn"}};
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        Fx f;
        fx_new(&f, 2);
        test_context = cases[i][0];
        const Json *k = scenario(&f, cases[i][0]);
        // The cancel scenarios carry their scripts, not requests, so the fixture does not know their programs.
        Str path = path_join(f.a, sim_env_dir(f.a, &f.store, S("fake")), str_fmt(f.a, "bin/%s", cases[i][1]));
        Err err = {};
        REQUIRE(file_write(f.a, path, json_str(json_get(k, "script")), 0755, &err));
        SimRunRequest q = request(&f, cases[i][1], 600);
        RunRecord started;
        REQUIRE(sim_run_start(f.m, f.a, &q, &started, &err));
        sleep_ms(300);
        RunView view;
        REQUIRE(sim_run_cancel(f.m, f.a, started.id, &view, &err));
        CHECK_STR(scrubbed(&f, &T_RUN_VIEW, &view, started.id), golden_text(&f, json_get(k, "final_view")));
        CHECK(!sim_run_cancel(f.m, f.a, started.id, &view, &err));
        CHECK_STR(str_replace(f.a, err.msg, started.id, S("<run_id>")), json_str(json_get(k, "second_cancel_error")));
        CHECK_INT(err.kind, SIM_RUN_NOT_RUNNING);
        fx_free(&f);
    }
}

// A second manager over the same store, as another process has. Unlike the Rust server it cancels without losing what
// the watcher knows: the record keeps the signal, the duration and the changed files.
TEST(other_manager) {
    Fx f;
    fx_new(&f, 1);
    const Json *k = scenario(&f, "other_process");
    SimRuns *other = sim_runs_new(&f.store, &f.catalog, 1);
    Err err = {};
    SimRunRequest q = request(&f, "sleepy", 600), second = request(&f, "work", 600);
    RunRecord started, refused;
    REQUIRE(sim_run_start(f.m, f.a, &q, &started, &err));
    RunView view;
    REQUIRE(sim_run_wait(other, f.a, started.id, 300, nullptr, &view, &err));
    CHECK_STR(scrubbed(&f, &T_RUN_VIEW, &view, started.id), golden_text(&f, json_get(k, "b_wait_view")));
    CHECK(!sim_run_start(other, f.a, &second, &refused, &err));
    CHECK_STR(str_replace(f.a, err.msg, started.id, S("<run_id>")), json_str(json_get(k, "b_start_error")));
    REQUIRE(sim_run_cancel(other, f.a, started.id, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.signal.has && view.record.signal.v == 15);
    CHECK(view.record.duration_s.has);
    REQUIRE(sim_run_get(f.m, f.a, started.id, &view, &err));
    CHECK_INT(view.record.state, RUN_CANCELLED);
    CHECK(view.record.signal.has);
    sim_runs_free(other);
    fx_free(&f);
}

TEST(lost) {
    Fx f;
    fx_new(&f, 2);
    const Json *k = scenario(&f, "lost_runs"), *cases = json_get(k, "cases");
    Err err = {};
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        Str name = json_str(json_get(c, "name"));
        test_context = str_c(f.a, name);
        Json before = json_copy(f.a, json_get(c, "record_before"));
        Str id = json_str(json_get(&before, "id"));
        // The pid of a case is a process that is gone, or one that is another by now.
        bool none = json_get(&before, "pid")->type == J_NULL;
        if (!none) {
            json_set(f.a, &before, "pid",
                     json_from_u64(str_eq(name, S("pid_reused")) ? (uint64_t)getpid() : 999999999));
            json_set(f.a, &before, "pid_start_time", json_from_u64(1));
        }
        json_set(f.a, &before, "cwd", json_from_str(f.work));
        Str dir = path_join(f.a, sim_runs_dir(f.a, &f.store), id);
        REQUIRE(make_dirs(f.a, dir, 0777, &err));
        Str path = path_join(f.a, dir, S("run.json"));
        REQUIRE(file_write(f.a, path, json_text(f.a, &before), 0644, &err));
        RunView view;
        REQUIRE(sim_run_get(f.m, f.a, id, &view, &err));
        CHECK_STR(scrubbed(&f, &T_RUN_VIEW, &view, id), golden_text(&f, json_get(c, "view")));
        Str after;
        REQUIRE(file_read(f.a, path, SIZE_MAX, &after, &err));
        CHECK(!str_ends(after, S("\n")) && str_starts(after, S("{\n  \"id\": ")));
        CHECK(!sim_run_cancel(f.m, f.a, id, &view, &err));
        CHECK_STR(err.msg, json_str(json_get(c, "cancel_error")));
    }
    test_context = "unreadable";
    Str broken = path_join(f.a, sim_runs_dir(f.a, &f.store), S("run_broken"));
    REQUIRE(make_dirs(f.a, broken, 0777, &err));
    REQUIRE(file_write(f.a, path_join(f.a, broken, S("run.json")), S("{"), 0644, &err));
    REQUIRE(make_dirs(f.a, path_join(f.a, sim_runs_dir(f.a, &f.store), S("not-a-run")), 0777, &err));
    RunView view;
    CHECK(!sim_run_get(f.m, f.a, S("run_broken"), &view, &err));
    CHECK_STR(str_replace(f.a, err.msg, f.root, S("{ROOT}")), json_str(json_get(k, "get_unreadable_record_error")));
    RunRecordList list;
    REQUIRE(sim_run_list(f.m, f.a, 10, &list, &err));
    CHECK_INT(list.len, 3);
    REQUIRE(sim_run_list(f.m, f.a, 2, &list, &err));
    CHECK_INT(list.len, 2);
    // Truncated records are errors, never anything worse.
    Str whole;
    REQUIRE(
        file_read(f.a, path_join(f.a, sim_runs_dir(f.a, &f.store), S("run_fixed1/run.json")), SIZE_MAX, &whole, &err));
    for (size_t cut = 0; cut < whole.len; cut += 2) {
        Arena *t = arena_new();
        REQUIRE(file_write(t, path_join(t, broken, S("run.json")), str_sub(whole, 0, cut), 0644, &err));
        CHECK(!sim_run_get(f.m, t, S("run_broken"), &view, &err) && err.kind == SIM_DATA);
        arena_free(t);
    }
    fx_free(&f);
}

TEST(refusals) {
    Fx f;
    fx_new(&f, 2);
    const Json *k = scenario(&f, "refusals"), *cases = json_get(k, "cases");
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i), *r = json_get(c, "request"), *p = json_get(r, "purpose");
        test_context = str_c(f.a, json_str(json_get(c, "name")));
        SimRunRequest q = {.simulator = json_str(json_get(r, "simulator")),
                           .program = json_str(json_get(r, "program")),
                           .cwd = str_replace(f.a, json_str(json_get(r, "cwd")), S("{ROOT}"), f.root),
                           .purpose = {json_str(json_get(p, "question")), json_str(json_get(p, "decision")),
                                       json_str(json_get(p, "assumptions"))}};
        json_f64(json_get(r, "timeout"), &q.timeout);
        Err err = {};
        RunRecord record;
        CHECK(!sim_run_start(f.m, f.a, &q, &record, &err));
        CHECK_STR(str_replace(f.a, err.msg, f.root, S("{ROOT}")), json_str(json_get(c, "error")));
    }
    const Json *ids = json_get(k, "bad_run_ids");
    for (size_t i = 0; i < json_len(ids); i++) {
        Err err = {};
        RunView view;
        CHECK(!sim_run_get(f.m, f.a, json_str(json_get(json_at(ids, i), "id")), &view, &err));
        CHECK_STR(err.msg, json_str(json_get(json_at(ids, i), "error")));
    }
    Err err = {};
    StrList made = {};
    REQUIRE(list_dir(f.a, sim_runs_dir(f.a, &f.store), &made, &err));
    CHECK_INT(made.len, 0);
    fx_free(&f);
}

TEST(outdated) {
    Fx f;
    fx_new(&f, 2);
    const Json *k = scenario(&f, "outdated_install_runs_with_warning");
    SimRunRequest q = request(&f, "work", 600);
    q.simulator = S("old");
    Err err = {};
    RunRecord started;
    REQUIRE(sim_run_start(f.m, f.a, &q, &started, &err));
    RunView view;
    REQUIRE(sim_run_wait(f.m, f.a, started.id, 20000, nullptr, &view, &err));
    CHECK_STR(scrubbed(&f, &T_RUN_VIEW, &view, started.id), golden_text(&f, json_get(k, "final_view")));
    Str written;
    REQUIRE(file_read(f.a,
                      path_join(f.a, sim_runs_dir(f.a, &f.store), str_fmt(f.a, "%.*s/run.json", STR_ARG(started.id))),
                      SIZE_MAX, &written, &err));
    Json got, want;
    REQUIRE(json_parse(f.a, str_replace(f.a, str_replace(f.a, written, f.root, S("{ROOT}")), started.id, S("<run_id>")),
                       &got, &err));
    REQUIRE(json_parse(f.a, json_str(json_get(k, "run_json")), &want, &err));
    mask(f.a, &got);
    mask(f.a, &want);
    CHECK_STR(json_text_pretty(f.a, &got), json_text_pretty(f.a, &want));
    CHECK(str_has(written, S("\"timeout_s\": 600.0,\n")));
    fx_free(&f);
}

int main(int argc, char **argv) {
    // The environment the goldens were recorded with: only these reach a run.
    clear_env();
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("HOME", "/home/golden", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("SECRET_TOKEN", "must-not-reach-a-run", 1);
    return test_run(argc, argv);
}
