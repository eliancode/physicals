// The enforcement point: tools_invoke, the schema check, and that every standard tool is refused without its
// capability.
#include "test.h"
#include "tools/_core_kit.h"

// ---- a tool that counts its calls
// ------------------------------------------------------------------------------------

static int calls;

static bool counting(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    calls++;
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    return true;
}

static Tool counting_tool(const char *name, Capability cap) {
    return (Tool){.name = name,
                  .capability = cap,
                  .description = "test",
                  .input_schema =
                      "{\"type\":\"object\",\"required\":[\"x\"],\"properties\":{\"x\":{\"type\":\"string\"}}}",
                  .call = counting};
}

static bool invoke(const ToolRegistry *r, const ToolContext *ctx, Arena *a, const char *name, const char *input,
                   Json *out, Err *err) {
    Json v = input ? json_const(a, input) : json_null();
    return tools_invoke(r, ctx, a, str_from(name), input ? &v : nullptr, out, err);
}

static ToolContext plain_ctx(PermissionMode mode, uint32_t extra) {
    return (ToolContext){.permissions = {.mode = mode, .extra = extra}};
}

TEST(every_capability_is_enforced_in_every_mode) {
    Arena *a = arena_new();
    // What each mode grants, spelled out. Start and camera are granted by no mode.
    for (PermissionMode mode = MODE_ASK; mode <= MODE_PLAN; mode++) {
        for (Capability cap = 0; cap < CAP_COUNT; cap++) {
            bool granted;
            if (cap == CAP_READ_DEVICES || cap == CAP_READ_WORKSPACE || cap == CAP_FEEDBACK || cap == CAP_MEMORY)
                granted = true;
            else if (cap == CAP_CAMERA || cap == CAP_START_PRINT || mode == MODE_ASK)
                granted = false;
            else
                granted = mode == MODE_PLAN || cap != CAP_REQUEST_PRINT;
            for (int extra = 0; extra < 2; extra++) {
                ToolRegistry *r = tools_new();
                Tool t = counting_tool("counting", cap);
                Err err = {};
                REQUIRE(tools_add(r, &t, &err));
                ToolContext ctx = plain_ctx(mode, extra ? 1U << cap : 0);
                Json out;
                int before = calls;
                bool ok = invoke(r, &ctx, a, "counting", "{\"x\":\"a\"}", &out, &err);
                test_context = str_c(a, str_fmt(a, "%s %s extra=%d", mode_name(mode), capability_name(cap), extra));
                CHECK(ok == (granted || extra));
                CHECK_INT(calls - before, granted || extra ? 1 : 0);
                if (!ok) {
                    CHECK_INT(err.kind, TOOL_DENIED);
                    CHECK(str_has(err.msg, str_fmt(a, "`counting` needs the `%s` capability", capability_name(cap))));
                    CHECK(str_has(err.msg, str_fmt(a, "(`%s`)", mode_name(mode))));
                    CHECK(str_has(err.msg, S("server config")));
                }
                tools_free(r);
            }
        }
    }
    arena_free(a);
}

TEST(a_bad_input_is_refused_before_the_permission_check) {
    Arena *a = arena_new();
    ToolRegistry *r = tools_new();
    Tool t = counting_tool("counting", CAP_SLICE);
    Err err = {};
    REQUIRE(tools_add(r, &t, &err));
    ToolContext ctx = plain_ctx(MODE_ASK, 0);
    Json out;
    int before = calls;
    CHECK(!invoke(r, &ctx, a, "counting", "{}", &out, &err));
    CHECK_INT(err.kind, TOOL_INVALID);
    CHECK_STR(err.msg, S("The input to `counting` is not valid: `input.x` is required but missing. Fix these and call "
                         "the tool again."));
    CHECK(!invoke(r, &ctx, a, "counting", nullptr, &out, &err)); // null is {}
    CHECK_INT(err.kind, TOOL_INVALID);
    CHECK(!invoke(r, &ctx, a, "counting", "[1]", &out, &err));
    CHECK(str_has(err.msg, S("`input` must be of type object but is array")));
    CHECK_INT(calls, before);
    tools_free(r);
    arena_free(a);
}

TEST(unknown_and_duplicate_tools) {
    Arena *a = arena_new();
    ToolRegistry *r = tools_new();
    Err err = {};
    const char *names[] = {"zeta", "alpha", "mid"};
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        Tool t = counting_tool(names[i], CAP_SLICE);
        REQUIRE(tools_add(r, &t, &err));
    }
    Tool again = counting_tool("mid", CAP_SLICE);
    CHECK(!tools_add(r, &again, &err));
    CHECK_STR(err.msg, S("a tool named `mid` is already registered"));
    Tool nameless = counting_tool("", CAP_SLICE);
    CHECK(!tools_add(r, &nameless, &err));
    ToolContext ctx = plain_ctx(MODE_PLAN, 0);
    Json out;
    CHECK(!invoke(r, &ctx, a, "start_print", "{}", &out, &err));
    CHECK_INT(err.kind, TOOL_UNKNOWN);
    CHECK_STR(err.msg, S("There is no tool named `start_print`. The tools that exist are: alpha, mid, zeta."));
    CHECK(tools_get(r, S("alpha")) && tools_get(r, S("zeta")) && !tools_get(r, S("beta")) && !tools_get(r, S("")));
    Json listed = tools_describe(r, a);
    CHECK_STR(
        json_text(a, json_at(&listed, 0)),
        S("{\"name\":\"alpha\",\"description\":\"test\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"x\"],"
          "\"properties\":{\"x\":{\"type\":\"string\"}}}}"));
    tools_free(r);
    arena_free(a);
}

TEST(schema_problems_name_the_place) {
    Arena *a = arena_new();
    Json schema = json_const(a, "{\"type\":\"object\",\"required\":[\"name\",\"quality\"],\"properties\":{"
                                "\"name\":{\"type\":\"string\"},"
                                "\"quality\":{\"type\":\"string\",\"enum\":[\"fine\",\"draft\"]},"
                                "\"count\":{\"type\":\"integer\"},"
                                "\"size\":{\"type\":[\"number\",\"string\"]},"
                                "\"level\":{\"enum\":[1,2]},"
                                "\"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}");
    static const struct {
        const char *input, *want;
    } cases[] = {
        {"{\"name\":\"x\",\"quality\":\"fine\",\"count\":3,\"tags\":[\"a\"]}", ""},
        {"{\"name\":\"x\",\"quality\":\"fine\",\"count\":3.0,\"other\":1,\"tags\":null}", ""},
        {"{\"quality\":\"best\",\"count\":\"3\"}",
         "`input.name` is required but missing|`input.quality` must be one of: fine, draft|`input.count` must be of type "
         "integer but is string"},
        {"{\"name\":null,\"quality\":\"fine\",\"count\":1.5}",
         "`input.name` is required but missing|`input.count` must be of type integer but is number"},
        {"{\"name\":\"x\",\"quality\":\"fine\",\"tags\":[\"a\",1,true]}",
         "`input.tags[1]` must be of type string but is integer|`input.tags[2]` must be of type string but is boolean"},
        {"{\"name\":\"x\",\"quality\":\"fine\",\"size\":{}}",
         "`input.size` must be of type number or string but is object"},
        {"{\"name\":\"x\",\"quality\":\"fine\",\"level\":3}", "`input.level` must be one of: 1, 2"},
        {"\"nope\"", "`input` must be of type object but is string"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].input;
        Json input = json_const(a, cases[i].input);
        StrList problems;
        schema_problems(a, &schema, &input, &problems);
        CHECK_STR(str_join(a, problems.items, problems.len, S("|")), str_from(cases[i].want));
    }
    arena_free(a);
}

TEST(input_is_read_or_explained) {
    Arena *a = arena_new();
    typedef struct In {
        Str name;
    } In;
    static const Field fields[] = {FIELD(In, name, T_STR), FIELDS_END};
    static const Type type = TYPE_STRUCT(In, fields);
    In in = {};
    Err err = {};
    Json good = json_const(a, "{\"name\":\"x\",\"more\":1}");
    CHECK(tool_input(a, "t", &type, &good, &in, &err));
    CHECK_STR(in.name, S("x"));
    Json bad = json_const(a, "{\"name\":1}");
    CHECK(!tool_input(a, "t", &type, &bad, &in, &err));
    CHECK_INT(err.kind, TOOL_INVALID);
    CHECK_STR(err.msg, S("The input to `t` could not be read: invalid type: integer `1`, expected a string. Check the "
                         "field names and types against the tool's input schema."));
    arena_free(a);
}

TEST(helpers) {
    Arena *a = arena_new();
    CHECK_STR(print_time_text(a, 3600), S("1 h 0 min"));
    CHECK_STR(print_time_text(a, 3725), S("1 h 2 min"));
    CHECK_STR(print_time_text(a, 720), S("12 min"));
    CHECK_STR(print_time_text(a, 59), S("0 min"));
    CHECK(round2(1.005) == 1.0 && round2(2.675001) == 2.68 && round2(-1.239) == -1.24);
    CHECK(is_sha256(S("0123456789abcdefABCDEF0123456789abcdefABCDEF0123456789abcdefABCD")));
    CHECK(!is_sha256(S("abc")) && !is_sha256(S("g123456789abcdefABCDEF0123456789abcdefABCDEF0123456789abcdefABCD")));
    StrMap map;
    Err err = {};
    Json settings = json_const(a, "{\"b\":2.5,\"a\":\"x\",\"c\":true,\"d\":1.0,\"e\":-3}");
    REQUIRE(stringify_map(a, "settings", &settings, &map, &err));
    CHECK_INT(map.len, 5);
    CHECK_STR(strmap_get(&map, S("b")), S("2.5"));
    CHECK_STR(strmap_get(&map, S("c")), S("true"));
    CHECK_STR(strmap_get(&map, S("d")), S("1.0"));
    CHECK_STR(strmap_get(&map, S("e")), S("-3"));
    Json nested = json_const(a, "{\"z\":[],\"b\":{},\"y\":null}");
    CHECK(!stringify_map(a, "settings", &nested, &map, &err));
    CHECK_STR(err.msg, S("`settings.b` must be a string, number or true/false."));
    CHECK(stringify_map(a, "settings", nullptr, &map, &err) && map.len == 0);
    BlobRef blob = {.sha256 = S("ab"), .size = 7};
    Json view = blob_view(a, &blob);
    CHECK_STR(json_text(a, &view), S("{\"sha256\":\"ab\",\"size_bytes\":7,\"name\":null}"));
    Json ref = viewer_ref(a, "model", S("cd"));
    CHECK_STR(json_text(a, &ref), S("{\"kind\":\"model\",\"data_tool\":\"preview_data\",\"args\":{\"kind\":\"model\","
                                    "\"sha256\":\"cd\"}}"));
    Ts at;
    CHECK(parse_time(S(" 2026-12-11T07:00:00+01:00 "), &at));
    Ts again;
    CHECK(parse_time(local_time_text(a, at), &again) && again == at);
    CHECK(parse_time(S("2026-12-11T06:00:00Z"), &again) && again == at);
    CHECK(!parse_time(S("7am"), &again) && !parse_time(S("2026-12-11T07:00:00"), &again)); // no offset, no guess
    arena_free(a);
}

// ---- the standard tool set
// -------------------------------------------------------------------------------------------

typedef struct Expected {
    const char *name;
    Capability capability;
    const char *input; // fits the schema; a refused call never reads further
} Expected;

#define ID "\"preq_0\""
static const Expected EXPECTED[] = {
    {"add_spool", CAP_MANAGE_FILAMENT, "{\"material\":\"PETG\",\"color\":\"black\",\"initial_g\":1000}"},
    {"cad_build", CAP_RUN_CAD, "{\"source\":\"/x/part.c\"}"},
    {"cad_guide", CAP_READ_WORKSPACE, "{}"}, // new with parts written in C
    {"cad_inspect", CAP_RUN_CAD, "{\"file\":\"/x/part.step\"}"},
    {"cad_look", CAP_RUN_CAD, "{\"file\":\"/x/part.step\",\"views\":[\"iso\"]}"},
    {"cancel_print", CAP_START_PRINT, "{\"request_id\":" ID "}"},
    {"cancel_simulation", CAP_SIMULATE, "{\"run_id\":\"run_missing\"}"},
    {"clean_simulator_cache", CAP_SIMULATE, "{}"},
    {"export_time_lapse", CAP_CAMERA, "{\"request_id\":" ID ",\"folder\":\"/x\"}"},
    {"file_feedback", CAP_FEEDBACK, "{\"kind\":\"complaint\",\"title\":\"Slow\",\"details\":\"It was slow.\"}"},
    {"file_print_request", CAP_REQUEST_PRINT,
     "{\"device_id\":\"dev_one\",\"title\":\"Part\",\"file_name\":\"bracket\",\"note\":\"A test part\","
     "\"gcode_path\":\"/x/part.gcode\",\"material\":\"PLA\",\"preset_family\":\"elegoo-cc2\"}"},
    {"install_simulator", CAP_SIMULATE, "{\"simulator\":\"fake\",\"wait_s\":30}"},
    {"list_devices", CAP_READ_DEVICES, "{}"},
    {"list_feedback", CAP_FEEDBACK, "{}"},
    {"list_filament", CAP_READ_DEVICES, "{}"},
    {"list_presets", CAP_READ_DEVICES, "{}"},
    {"list_simulators", CAP_READ_WORKSPACE, "{}"},
    {"load_spool", CAP_MANAGE_FILAMENT, "{\"spool_id\":\"spool_0\"}"},
    {"physical_briefing", CAP_READ_WORKSPACE, "{}"},
    {"preview_data", CAP_READ_WORKSPACE, "{\"kind\":\"model\",\"sha256\":\"ab\"}"},
    {"printer_snapshot", CAP_CAMERA, "{\"device_id\":\"dev_one\"}"},
    {"printer_status", CAP_READ_DEVICES, "{\"device_id\":\"dev_one\"}"},
    {"queue_status", CAP_READ_DEVICES, "{}"},
    {"recall_observations", CAP_MEMORY, "{}"},
    {"record_observation", CAP_MEMORY, "{\"kind\":\"printer\",\"text\":\"The bed runs 5 C cold.\"}"},
    {"record_print_summary", CAP_MEMORY, "{\"print_request_id\":" ID ",\"came_out\":\"good\",\"text\":\"It fits.\"}"},
    {"remove_from_queue", CAP_REQUEST_PRINT, "{\"request_id\":" ID "}"},
    {"remove_spool", CAP_MANAGE_FILAMENT, "{\"spool_id\":\"spool_0\"}"},
    {"reorder_queue", CAP_REQUEST_PRINT, "{\"order\":[" ID "]}"},
    {"run_simulation", CAP_SIMULATE,
     "{\"simulator\":\"fake\",\"program\":\"work\",\"args\":[\"-v\"],\"cwd\":\"/x\",\"wait_s\":30,"
     "\"question\":\"Does it run?\",\"decision\":\"Fix it.\",\"assumptions\":\"Test only.\"}"},
    {"set_spool_weight", CAP_MANAGE_FILAMENT, "{\"spool_id\":\"spool_0\",\"remaining_g\":640}"},
    {"show_card", CAP_READ_DEVICES, "{\"view\":\"queue\"}"},
    {"show_simulation", CAP_READ_WORKSPACE,
     "{\"view\":\"field\",\"title\":\"Fake result\",\"results\":[{\"run_id\":\"run_missing\",\"path\":\"/x/r.vtu\"}],"
     "\"verdict\":\"ok\",\"reason\":\"Test only.\"}"},
    {"simulation_status", CAP_READ_WORKSPACE, "{}"},
    {"simulator_info", CAP_READ_WORKSPACE, "{\"simulator\":\"fake\"}"},
    {"slice_model", CAP_SLICE,
     "{\"model_path\":\"/x/part.stl\",\"preset_family\":\"elegoo-cc2\",\"material\":\"PLA\",\"quality\":\"standard\","
     "\"supports\":false}"},
    {"spool_history", CAP_READ_DEVICES, "{\"spool_id\":\"spool_0\"}"},
    {"start_print", CAP_START_PRINT, "{\"request_id\":" ID ",\"bed_clear\":true,\"filament_loaded\":true}"},
    {"uninstall_simulator", CAP_SIMULATE, "{\"simulator\":\"fake\"}"},
    {"unschedule_print", CAP_REQUEST_PRINT, "{\"device_id\":\"dev_one\"}"},
};

// Everything the add_* functions may look at. The calls under test are all refused, so nothing of it is used.
static ToolRegistry *standard(Kit *k, bool summaries) {
    static SimStore sims;
    static Catalog catalog;
    Err err = {};
    sims.root = path_join(k->a, k->dir, S("sims"));
    if (!catalog_builtin(k->a, &catalog, &err)) die("%.*s", STR_ARG(err.msg));
    k->deps.sim_store = &sims;
    k->deps.sim_catalog = &catalog;
    k->deps.sim_runs = sim_runs_new(&sims, &catalog, 2);
    k->deps.sim_installs = sim_installs_new();
    OrcaConfig orca = {.work_root = path_join(k->a, k->dir, S("orca"))};
    k->deps.slicer = orca_new(k->blobs, &orca);
    k->deps.cad_program = S("/bin/false");
    if (summaries) {
        k->deps.print_log =
            print_log_new(path_join(k->a, k->dir, S("print-log.jsonl")), path_join(k->a, k->dir, S("prints")));
        k->deps.agent_summary_model = S("haiku");
    }
    ToolRegistry *r = tools_new();
    tools_standard(r, &k->deps);
    return r;
}

static void standard_free(Kit *k, ToolRegistry *r) {
    tools_free(r);
    sim_installs_free(k->deps.sim_installs);
    sim_runs_free(k->deps.sim_runs);
    orca_free(k->deps.slicer);
    print_log_free(k->deps.print_log);
}

TEST(the_tool_set_is_exactly_the_expected_one) {
    for (int summaries = 0; summaries < 2; summaries++) {
        Kit *k = kit_new();
        ToolRegistry *r = standard(k, summaries);
        StrList names;
        tools_names(r, k->a, &names);
        size_t at = 0;
        for (size_t i = 0; i < COUNT_OF(EXPECTED); i++) {
            if (!summaries && strcmp(EXPECTED[i].name, "record_print_summary") == 0) continue;
            test_context = EXPECTED[i].name;
            REQUIRE(at < names.len);
            CHECK_STR(names.items[at], str_from(EXPECTED[i].name));
            const Tool *t = tools_get(r, names.items[at++]);
            REQUIRE(t);
            CHECK_INT(t->capability, EXPECTED[i].capability);
        }
        CHECK_INT(names.len, at);
        standard_free(k, r);
        kit_free(k);
    }
}

TEST(every_standard_tool_is_refused_without_its_capability) {
    Kit *k = kit_new();
    ToolRegistry *r = standard(k, true);
    kit_file(k, "waiting");
    QueueView before, after;
    print_queue(k->printing, k->a, &before);
    int refused = 0;
    for (PermissionMode mode = MODE_ASK; mode <= MODE_PLAN; mode++) {
        ToolContext ctx = kit_ctx(k, mode, 0);
        for (size_t i = 0; i < COUNT_OF(EXPECTED); i++) {
            Capability cap = EXPECTED[i].capability;
            if (permissions_allow(ctx.permissions, cap)) continue;
            test_context = str_c(k->a, str_fmt(k->a, "%s %s", mode_name(mode), EXPECTED[i].name));
            Json out;
            Err err = {};
            CHECK(!invoke(r, &ctx, k->a, EXPECTED[i].name, EXPECTED[i].input, &out, &err));
            CHECK_INT(err.kind, TOOL_DENIED);
            refused++;
        }
    }
    // ask: 19, design: 8, plan: 4 of 39
    CHECK(refused >= 30);
    print_queue(k->printing, k->a, &after);
    CHECK_INT(after.queue.len, before.queue.len);
    CHECK_INT(after.active.len, 0);
    CHECK(!file_exists(k->deps.feedback_file));
    standard_free(k, r);
    kit_free(k);
}

TEST(no_mode_grants_start_or_camera) {
    Kit *k = kit_new();
    ToolRegistry *r = standard(k, true);
    static const struct {
        const char *name;
        Capability cap;
    } person_only[] = {{"start_print", CAP_START_PRINT},
                       {"cancel_print", CAP_START_PRINT},
                       {"printer_snapshot", CAP_CAMERA},
                       {"export_time_lapse", CAP_CAMERA}};
    for (PermissionMode mode = MODE_ASK; mode <= MODE_PLAN; mode++) {
        CHECK(!(mode_capabilities(mode) & (1U << CAP_START_PRINT)));
        CHECK(!(mode_capabilities(mode) & (1U << CAP_CAMERA)));
        for (size_t i = 0; i < COUNT_OF(person_only); i++) {
            const Tool *t = tools_get(r, str_from(person_only[i].name));
            REQUIRE(t);
            CHECK_INT(t->capability, person_only[i].cap);
        }
    }
    standard_free(k, r);
    kit_free(k);
}

// Every tool with a card adds one to the chat on each call, so only the print request and the two `show_` tools have
// one.
TEST(only_the_print_request_and_the_show_tools_draw_a_card) {
    Kit *k = kit_new();
    ToolRegistry *r = standard(k, true);
    Json listed = tools_describe(r, k->a);
    StrList with_card = {};
    for (size_t i = 0; i < json_len(&listed); i++) {
        const Json *t = json_at(&listed, i);
        if (str_eq(json_str(json_path(t, "_meta.ui.resourceUri")), S(VIEWER_URI)) &&
            !json_path(t, "_meta.ui.visibility"))
            list_push(k->a, &with_card, json_str(json_get(t, "name")));
    }
    CHECK_STR(str_join(k->a, with_card.items, with_card.len, S(",")),
              S("file_print_request,show_card,show_simulation"));
    standard_free(k, r);
    kit_free(k);
}

TEST_MAIN
