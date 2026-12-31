// The simulation tools: the golden transcripts, and runs of a stand-in simulator.
#include "tools/_build_sims_env.h"

static Json call(BuildSims *s, const char *tool, const char *input, Str *error) {
    Json in = build_json(s->k->a, input);
    return build_call(s->k, s->r, &s->k->ctx, tool, &in, error);
}

static bool says(Str error, const char *part) { return str_is_some(error) && str_has(error, str_from(part)); }

TEST(the_golden_transcript_with_nothing_installed) {
    BuildSims *s = build_sims_new(true);
    BuildReplay replay = {.registry = s->r, .kit = s->k};
    int steps = 26;
#ifndef __linux__ // the recorded lists hold what only Linux has
    list_push(s->k->a, &replay.skip, S("list"));
    list_push(s->k->a, &replay.skip, S("list fea"));
    steps -= 2;
#endif
    CHECK_INT(build_replay(&replay, "sims_nothing_installed"), steps);
    build_sims_free(s);
}

#define VTK                                                                                                            \
    "# vtk DataFile Version 3.0\ntet\nASCII\nDATASET UNSTRUCTURED_GRID\nPOINTS 4 float\n0 0 0 1 0 0 0 1 0 0 0 1\n"     \
    "CELLS 1 5\n4 0 1 2 3\nCELL_TYPES 1\n10\nPOINT_DATA 4\nSCALARS stress float 1\nLOOKUP_TABLE default\n1 2 3 4\n"    \
    "VECTORS disp float\n0 0 0 0.1 0 0 0 0.1 0 0 0 0.1\n"

PROCESS(ccx) {
    Str first = args->len ? args->items[0] : S("");
    if (str_eq(first, S("-v"))) {
        puts("Version 2.24");
    } else if (str_eq(first, S("fail"))) {
        fputs("*ERROR: no\n", stderr);
        return 3;
    } else if (str_eq(first, S("slow"))) {
        sleep(30);
    } else {
        Str words = str_join(a, args->items, args->len, S(" "));
        printf("ran %.*s\n", STR_ARG(words));
        Err err = {};
        if (!file_write(a, S("job.vtk"), S(VTK), 0644, &err)) die("%.*s", STR_ARG(err.msg));
    }
    return 0;
}

static BuildSims *silent_runs; // the simulators of the replay below

// The recorder made two runs without writing them down.
static void silent_steps(BuildReplay *p, Str step) {
    bool failing = str_eq(step, S("status of the failed one")), slow = str_eq(step, S("show a running one"));
    if (!failing && !slow) return;
    Arena *a = p->kit->a;
    Json in = build_json(a, "{\"simulator\":\"calculix\",\"program\":\"ccx\",\"question\":\"Does it hold?\","
                            "\"decision\":\"If not, add a rib\",\"assumptions\":\"20 N\"}");
    json_set(a, &in, "args", build_json(a, failing ? "[\"fail\"]" : "[\"slow\"]"));
    json_set(a, &in, "cwd", json_from_str(p->kit->workspace));
    json_set(a, &in, "wait_s", json_from_i64(failing ? 30 : 0));
    Str error;
    Json out = build_call(p->kit, silent_runs->r, &p->kit->ctx, "run_simulation", &in, &error);
    CHECK_STR(error, STR_NONE);
    strmap_set(a, &p->names, failing ? S("<run-2>") : S("<run-3>"), json_str(json_get(&out, "id")));
}

TEST(the_golden_transcript_with_a_stand_in_calculix) {
    BuildSims *s = build_sims_new(true);
    Arena *a = s->k->a;
    Str env = sim_env_dir(a, &s->store, S("calculix"));
    stand_in_process(a, path_join(a, env, S("bin/ccx")), "ccx");
    build_put(a, sim_receipt_path(a, &s->store, S("calculix")),
              "{\"id\": \"calculix\", \"catalog_version\": \"2.24\", \"specs\": [\"calculix ==2.24\"], \"packages\": "
              "[], \"installed_at\": \"2026-12-01T10:00:00+00:00\", \"check_output\": \"Version 2.24\", "
              "\"size_bytes\": 1234, \"exclusive_bytes\": 1234}",
              0644);
    silent_runs = s;
    BuildReplay replay = {.registry = s->r, .kit = s->k, .before = silent_steps};
    CHECK_INT(build_replay(&replay, "sims_fake_engine"), 27);
    build_sims_free(s);
}

static Json run_input(BuildSims *s, const char *program, int wait_s) {
    Arena *a = s->k->a;
    Json in = build_json(a, "{\"simulator\":\"fake\",\"question\":\"Q?\",\"decision\":\"D.\",\"assumptions\":\"A.\"}");
    json_set(a, &in, "program", json_from_str(str_from(program)));
    json_set(a, &in, "cwd", json_from_str(s->k->workspace));
    json_set(a, &in, "wait_s", json_from_i64(wait_s));
    return in;
}

TEST(a_long_run_is_running_until_cancelled_and_holds_the_simulator) {
    BuildSims *s = build_sims_new(false);
    Str error;
    Json in = run_input(s, "sleepy", 0);
    Json out = build_call(s->k, s->r, &s->k->ctx, "run_simulation", &in, &error);
    CHECK_STR(error, STR_NONE);
    CHECK_STR(json_str(json_get(&out, "state")), S("running"));
    CHECK(json_get(&out, "pid") == nullptr && json_get(&out, "pid_start_time") == nullptr);
    CHECK(says(json_str(json_get(&out, "note")), "do not start it again"));
    Str id = json_str(json_get(&out, "id"));

    call(s, "uninstall_simulator", "{\"simulator\":\"fake\"}", &error);
    CHECK(str_is_some(error));
    Json cancel = json_obj();
    json_set(s->k->a, &cancel, "run_id", json_from_str(id));
    out = build_call(s->k, s->r, &s->k->ctx, "cancel_simulation", &cancel, &error);
    CHECK_STR(error, STR_NONE);
    CHECK_STR(json_str(json_get(&out, "state")), S("cancelled"));
    Json list = call(s, "simulation_status", "{}", &error);
    CHECK_STR(json_str(json_path(&list, "runs.0.state")), S("cancelled"));
    build_sims_free(s);
}

TEST(installing_what_is_installed_is_refused_and_ask_mode_refuses_to_run) {
    BuildSims *s = build_sims_new(false);
    Str error;
    call(s, "install_simulator", "{\"simulator\":\"fake\"}", &error);
    CHECK(says(error, "fake"));
    Json in = run_input(s, "work", 30);
    ToolContext ask = kit_ctx(s->k, MODE_ASK, 0);
    build_call(s->k, s->r, &ask, "run_simulation", &in, &error);
    CHECK(says(error, "`simulate`"));
    build_call(s->k, s->r, &ask, "install_simulator", &in, &error);
    CHECK(str_is_some(error));
    build_sims_free(s);
}

TEST_MAIN
