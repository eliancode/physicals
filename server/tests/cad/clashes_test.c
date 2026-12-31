// The clash search against the recorded answers, the folder it reads, and the lines it is reported in.
#include "cad/_scene.h"

static bool search(Arena *a, Str folder, Json *out, Err *err) { return clashes_json(a, folder, out, err); }

TEST(recorded_searches) {
    Arena *a = lib_arena();
    StrList names = case_names(a);
    int cases = 0;
    list_for(Str, name, &names) {
        if (!case_has(a, name->ptr, "clashes.json")) continue;
        test_context = name->ptr;
        int64_t from = mono_ms();
        Json want = case_answer(a, name->ptr, "clashes.json"), got;
        Err err = {};
        bool good = search(a, case_file(a, name->ptr, "model/clashes"), &got, &err);
        if (!good) CHECK_FAILED("%.*s", STR_ARG(err.msg));
        if (good) CHECK_NEAR(&want, &got);
        fprintf(stderr, "  %.*s: %lld ms\n", STR_ARG(*name), (long long)(mono_ms() - from));
        cases++;
    }
    CHECK_INT(cases, 12);
}

TEST(recorded_lines) {
    Arena *a = lib_arena();
    StrList names = case_names(a);
    int cases = 0;
    list_for(Str, name, &names) {
        if (!case_has(a, name->ptr, "clashes.json") || !case_has(a, name->ptr, "model/scene.json")) continue;
        test_context = name->ptr;
        Scene scene = scene_load(a, name->ptr);
        Json found = case_answer(a, name->ptr, "clashes.json"), answer = case_answer(a, name->ptr, "build.json");
        StrList lines = clash_lines(a, &found, &scene.of, &scene.plans);
        Json got = json_arr();
        list_for(Str, line, &lines) json_push(a, &got, json_from_str(*line));
        const Json *want = json_get(&answer, "clashes");
        REQUIRE(want != nullptr);
        CHECK_NEAR(want, &got);
        cases++;
    }
    CHECK(cases >= 10);
}

TEST(lines_beyond_twelve_are_counted) {
    Arena *a = lib_arena();
    Assembly of = {};
    list_push(a, &of.kinds, (CadKind){S("peg"), nullptr, STR_NONE, 2});
    list_push(a, &of.instances, (CadInstance){.kind = 0});
    list_push(a, &of.instances, (CadInstance){.kind = 0});
    Json found = parse_text(a, S("{\"at_rest\":[],\"moves\":[]}"));
    Json *at_rest = (Json *)json_get(&found, "at_rest");
    for (int i = 0; i < 15; i++)
        json_push(a, at_rest, parse_text(a, S("{\"parts\":[0,1],\"mm3\":2.0,\"at\":[1.5,0.0,-2.25]}")));
    CheckedPlans plans = {.moves = json_arr()};
    StrList lines = clash_lines(a, &found, &of, &plans);
    REQUIRE(lines.len == 13);
    CHECK_STR(lines.items[0], S("peg and peg overlap: 2 mm3 at (1.5, 0, -2.25)"));
    CHECK_STR(lines.items[12], S("and 3 more"));

    Json moving =
        parse_text(a, S("{\"moves\":[{\"move\":0,\"parts\":[0,7],\"mm3\":1.25,\"from\":0.574,\"at\":[0,0,0]}]}"));
    plans.moves = parse_text(a, S("[{\"name\":\"Swing\",\"parts\":[]}]"));
    lines = clash_lines(a, &moving, &of, &plans);
    REQUIRE(lines.len == 1);
    CHECK_STR(lines.items[0], S("Swing: peg and ? collide from 57% of the move, up to 1.2 mm3 at (0, 0, 0)"));
}

// What the parent writes is what the child read when the goldens were recorded.
TEST(prepared_folder) {
    Arena *a = lib_arena();
    const char *names[] = {"arm_clash", "assembly_full", "copies_built_twice"};
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        test_context = names[i];
        Scene scene = scene_load(a, names[i]);
        Str folder = path_join(a, temp_dir(a, "clashes"), S("made"));
        Err err = {};
        REQUIRE(clashes_prepare(a, &scene.of, &scene.plans, folder, &err));
        Json want = parse_text(a, read_text(a, case_file(a, names[i], "model/clashes/job.json")));
        Json got = parse_text(a, read_text(a, path_join(a, folder, S("job.json"))));
        CHECK_NEAR(&want, &got);
        Json found, recorded = case_answer(a, names[i], "clashes.json");
        REQUIRE(search(a, folder, &found, &err));
        CHECK_NEAR(&recorded, &found);
        remove_tree(a, path_dir(folder), &err);
    }
}

TEST(damaged_job_files_are_refused) {
    Arena *a = lib_arena();
    Str folder = temp_dir(a, "clashes");
    Err err = {};
    Str brep = read_text(a, case_file(a, "arm_clash", "model/clashes/0.brep"));
    for (int i = 0; i < 3; i++)
        REQUIRE(file_write(a, path_join(a, folder, str_fmt(a, "%d.brep", i)), brep, 0644, &err));
    Str job = read_text(a, case_file(a, "arm_clash", "model/clashes/job.json")),
        path = path_join(a, folder, S("job.json"));
    Arena *scratch = arena_new();
    Json out;
    for (size_t cut = 0; cut < job.len; cut += 7) {
        REQUIRE(file_write(a, path, str_sub(job, 0, cut), 0644, &err));
        Err why = {};
        CHECK(!clashes_json(scratch, folder, &out, &why));
        arena_reset(scratch);
    }
    static const char mutations[] = "0-9[]{},\"xe";
    unsigned state = 7;
    for (int round = 0; round < 250; round++) {
        char *text = str_c(scratch, job);
        state = state * 1103515245U + 12345;
        text[(state >> 8) % job.len] = mutations[(state >> 4) % (sizeof mutations - 1)];
        REQUIRE(file_write(a, path, (Str){text, job.len}, 0644, &err));
        Err why = {};
        if (!clashes_json(scratch, folder, &out, &why)) CHECK(why.msg.len > 0);
        arena_reset(scratch);
    }
    const char *bad[] = {
        "{\"kinds\":1,\"instances\":[[1,[[1,0,0,0],[0,1,0,0],[0,0,1,0],[0,0,0,1]]]],\"moves\":[]}",
        "{\"kinds\":1,\"instances\":[],\"moves\":[{\"parts\":[{\"instances\":[0],\"during\":[0,1]}]}]}",
        "{\"kinds\":9999999999,\"instances\":[],\"moves\":[]}",
        "{\"kinds\":5,\"instances\":[],\"moves\":[]}",
        "{}",
    };
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        REQUIRE(file_write(a, path, str_from(bad[i]), 0644, &err));
        Err why = {};
        CHECK(!clashes_json(scratch, folder, &out, &why));
    }
    arena_free(scratch);
    remove_tree(a, folder, &err);
}

TEST_MAIN
