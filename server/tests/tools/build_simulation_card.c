// `show_simulation` against a run of the stand-in simulator and small result files written into the workspace.
#include "tools/_build_sims_env.h"

#define TET                                                                                                            \
    "# vtk DataFile Version 3.0\ntet\nASCII\nDATASET UNSTRUCTURED_GRID\nPOINTS 4 float\n0 0 0\n10 0 0\n0 10 0\n"       \
    "0 0 10\nCELLS 1 5\n4 0 1 2 3\nCELL_TYPES 1\n10\nPOINT_DATA 4\nSCALARS T float 1\nLOOKUP_TABLE default\n"          \
    "20 30 40 50\nVECTORS DISP float\n0 0 0\n0 0 -0.1\n0 0 0\n0 0 0\n"

static Json run(BuildSims *s, const char *program, int wait_s) {
    Arena *a = s->k->a;
    Json in = build_json(a, "{\"simulator\":\"fake\",\"question\":\"Does the bracket hold 50 N?\","
                            "\"decision\":\"If not, add a rib.\",\"assumptions\":\"PETG.\"}");
    json_set(a, &in, "program", json_from_str(str_from(program)));
    json_set(a, &in, "cwd", json_from_str(s->k->workspace));
    json_set(a, &in, "wait_s", json_from_i64(wait_s));
    Str error;
    Json out = build_call(s->k, s->r, &s->k->ctx, "run_simulation", &in, &error);
    if (str_is_some(error)) die("%.*s", STR_ARG(error));
    return out;
}

static Str finished_run(BuildSims *s) {
    build_put(s->k->a, kit_path(s->k, "tet.vtk"), TET, 0644);
    Json out = run(s, "work", 30);
    return json_str(json_get(&out, "state")).len ? json_str(json_get(&out, "id")) : STR_NONE;
}

static Json field_card(BuildSims *s, Str id) {
    Arena *a = s->k->a;
    Json card = build_json(a, "{\"view\":\"field\",\"title\":\"Bracket, 50 N\",\"results\":[{\"path\":\"tet.vtk\"}],"
                              "\"fields\":[{\"array\":\"T\",\"label\":\"Temperature\",\"unit\":\"°C\"}],"
                              "\"deform\":{\"array\":\"DISP\"},\"scale\":{\"limit\":45},"
                              "\"labels\":[{\"at\":[0,0,10],\"text\":\"hottest\"}],\"verdict\":\"fails\","
                              "\"reason\":\"50 °C at the tip, limit 45 °C.\"}");
    Json *results = (Json *)json_get(&card, "results");
    json_set(a, &results->arr.items[0], "run_id", json_from_str(id));
    return card;
}

static Json show(BuildSims *s, Json card, Str *error) {
    return build_call(s->k, s->r, &s->k->ctx, "show_simulation", &card, error);
}

static bool says(Str error, const char *part) { return str_is_some(error) && str_has(error, str_from(part)); }

TEST(a_field_card_carries_the_runs_purpose_and_stores_the_converted_result) {
    BuildSims *s = build_sims_new(false);
    Arena *a = s->k->a;
    Str error;
    Json out = show(s, field_card(s, finished_run(s)), &error);
    CHECK_STR(error, STR_NONE);
    CHECK_STR(json_str(json_get(&out, "view")), S("field"));
    CHECK_STR(json_str(json_path(&out, "summary.question")), S("Does the bracket hold 50 N?"));
    CHECK_STR(json_str(json_path(&out, "summary.verdict")), S("fails"));
    CHECK_STR(json_str(json_path(&out, "display.field")), S("T"));
    CHECK_STR(json_str(json_path(&out, "display.scale.mode")), S("limit"));
    CHECK_STR(json_str(json_path(&out, "display.step")), S("last"));
    // Largest displacement 0.1 on a model 17 mm across: scaled so it shows.
    double scale = 0;
    CHECK(json_f64(json_path(&out, "display.deform.scale"), &scale));
    CHECK(scale >= 5 && scale <= 20);
    CHECK_STR(json_text(a, json_path(&out, "results.0.fields.0.range")), S("[20.0,50.0]"));
    CHECK_STR(json_str(json_path(&out, "viewer.variants.0.args.kind")), S("simulation"));

    Str sha = json_str(json_path(&out, "viewer.variants.0.args.sha256")), data = STR_NONE;
    Err err = {};
    REQUIRE(blob_get(a, s->k->blobs, sha, &data, &err));
    SimResult result;
    REQUIRE(simres_read(a, data, &result, &err));
    CHECK_INT(result.objects.items[0].role, ROLE_PART);
    CHECK_STR(result.fields.items[0].label, S("Temperature"));
    CHECK(result.objects.items[0].displacement.len > 0);
    build_sims_free(s);
}

TEST(mistakes_are_refused_with_what_to_do) {
    BuildSims *s = build_sims_new(false);
    Arena *a = s->k->a;
    Str id = finished_run(s), error;
    build_put(a, path_join(a, path_dir(s->k->workspace), S("beside.vtk")), TET, 0644);
    struct {
        const char *key, *value, *part;
    } cases[] = {
        {"fields", "[{\"array\":\"S\"}]", "no array `S`"},
        {"view", "\"compare\"", "2 to 4"},
        {"results", "[{\"run_id\":\"ID\",\"path\":\"../beside.vtk\"}]", "outside"},
        {"scale", "{\"mode\":\"fixed\",\"min\":3}", "`min` and `max`"},
        {"results", "[{\"run_id\":\"run_missing\",\"path\":\"tet.vtk\"}]", "run_missing"},
        {"title", "\"   \"", "`title` is empty."},
        {"reason", "\"a\\nb\"", "`reason` must be one line of at most 160 characters; it is 3."},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        Json card = field_card(s, id);
        Str value = str_replace(a, str_from(cases[i].value), S("ID"), id);
        json_set(a, &card, cases[i].key, build_json(a, str_c(a, value)));
        test_context = cases[i].part;
        show(s, card, &error);
        CHECK(says(error, cases[i].part));
    }
    build_sims_free(s);
}

TEST(compare_converts_every_variant_and_a_running_run_is_refused) {
    BuildSims *s = build_sims_new(false);
    Arena *a = s->k->a;
    Str id = finished_run(s), error;
    Json card = field_card(s, id);
    json_set(a, &card, "view", json_lit("compare"));
    Str results = str_fmt(a,
                          "[{\"run_id\":\"%.*s\",\"path\":\"tet.vtk\",\"label\":\"3 walls\"},"
                          "{\"run_id\":\"%.*s\",\"path\":\"%.*s/tet.vtk\"}]",
                          STR_ARG(id), STR_ARG(id), STR_ARG(s->k->workspace));
    json_set(a, &card, "results", build_json(a, str_c(a, results)));
    Json out = show(s, card, &error);
    CHECK_STR(error, STR_NONE);
    CHECK_STR(json_str(json_path(&out, "viewer.variants.0.label")), S("3 walls"));
    CHECK_STR(json_str(json_path(&out, "viewer.variants.1.label")), S("variant 2"));

    Json going = run(s, "sleepy", 0);
    Str running = json_str(json_get(&going, "id"));
    show(s, field_card(s, running), &error);
    CHECK(says(error, "still running"));
    Json cancel = json_obj();
    json_set(a, &cancel, "run_id", json_from_str(running));
    build_call(s->k, s->r, &s->k->ctx, "cancel_simulation", &cancel, &error);
    CHECK_STR(error, STR_NONE);
    build_sims_free(s);
}

TEST(a_plot_card_reads_csv) {
    BuildSims *s = build_sims_new(false);
    Str id = finished_run(s), error;
    build_put(s->k->a, kit_path(s->k, "force.csv"), "displacement [mm],force [N]\n0,0\n0.5,20\n1.0,35\n", 0644);
    Str card = str_fmt(s->k->a,
                       "{\"view\":\"plot\",\"title\":\"Snap fit force\",\"results\":[{\"run_id\":\"%.*s\",\"path\":"
                       "\"force.csv\"}],\"verdict\":\"ok\",\"reason\":\"35 N at full travel.\"}",
                       STR_ARG(id));
    Json out = show(s, build_json(s->k->a, str_c(s->k->a, card)), &error);
    CHECK_STR(error, STR_NONE);
    uint64_t series = 0;
    CHECK(json_u64(json_path(&out, "results.0.series"), &series));
    CHECK_INT(series, 1);
    build_sims_free(s);
}

TEST_MAIN
