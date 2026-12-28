// show_card: which card each view draws, and that it asks for nothing it was not told.
#include "test.h"
#include "tools/_core_kit.h"

// Stands in for the three reading tools: what matters is that show_card answers with what theirs says.
static bool says_name(const char *name, Json *out) {
    *out = json_from_str(str_from(name));
    return true;
}
static bool queue_stub(const ToolContext *c, Arena *a, const Json *in, Json *out, Err *err) {
    return says_name("queue", out);
}
static bool printers_stub(const ToolContext *c, Arena *a, const Json *in, Json *out, Err *err) {
    return says_name("printers", out);
}
static bool filament_stub(const ToolContext *c, Arena *a, const Json *in, Json *out, Err *err) {
    return says_name("filament", out);
}

static ToolRegistry *registry(Kit *k) {
    ToolRegistry *r = tools_new();
    const struct {
        const char *name;
        bool (*call)(const ToolContext *, Arena *, const Json *, Json *, Err *);
    } stubs[] = {{"queue_status", queue_stub}, {"list_devices", printers_stub}, {"list_filament", filament_stub}};
    for (size_t i = 0; i < COUNT_OF(stubs); i++) {
        Tool tool = {.name = stubs[i].name,
                     .capability = CAP_READ_DEVICES,
                     .description = "stub",
                     .input_schema = "{\"type\":\"object\"}",
                     .call = stubs[i].call};
        Err err = {};
        if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
    }
    add_show_tools(r, &k->deps);
    return r;
}

static bool show(Kit *k, ToolRegistry *r, const char *input, Json *out, Err *err) {
    Json in;
    if (!json_parse(k->a, str_from(input), &in, err)) die("input");
    *err = (Err){};
    return tools_invoke(r, &k->ctx, k->a, S("show_card"), &in, out, err);
}

static void prints(FakePrinter *p, PrinterState state, const char *file) {
    DeviceStatus s = status_offline(((Printer *)p)->info.id);
    s.state = state;
    s.job_file = file ? str_from(file) : STR_NONE;
    fake_set_status(p, &s);
}

TEST(the_reading_views_answer_as_their_tools) {
    Kit *k = kit_new();
    ToolRegistry *r = registry(k);
    static const char *const views[] = {"queue", "printers", "filament"};
    for (size_t i = 0; i < COUNT_OF(views); i++) {
        Json out;
        Err err = {};
        REQUIRE(show(k, r, str_c(k->a, str_fmt(k->a, "{\"view\":\"%s\"}", views[i])), &out, &err));
        CHECK_STR(json_str(&out), str_from(views[i]));
    }
    tools_free(r);
    kit_free(k);
}

TEST(the_print_view_picks_the_running_print) {
    Kit *k = kit_new();
    ToolRegistry *r = registry(k);
    Json out;
    Err err = {};
    CHECK(!show(k, r, "{\"view\":\"print\"}", &out, &err));
    CHECK(str_starts(err.msg, S("Nothing is printing, so there is no card to show: tell the person. ")));
    CHECK(str_has(err.msg, S("Printer dev_one")));
    CHECK_INT(err.kind, TOOL_FAILED);
    CHECK(!show(k, r, "{\"view\":\"print\",\"device_id\":\"dev_nope\"}", &out, &err));

    prints(k->printer, PRINTER_PRINTING, "models/a.gcode");
    REQUIRE(show(k, r, "{\"view\":\"print\",\"device_id\":\"  \"}", &out, &err));
    CHECK_STR(json_str(json_get(&out, "device_id")), S("dev_one"));
    CHECK_STR(json_str(json_get(&out, "file")), S("a.gcode"));
    CHECK_STR(json_str(json_path(&out, "viewer.kind")), S("print"));

    FakePrinter *two = fake_printer_new(S("dev_two"), S("Two"), nullptr);
    devices_add(k->devices, (Printer *)two);
    // A print that is over gives way to the one that runs.
    prints(two, PRINTER_FINISHED, "b.gcode");
    REQUIRE(show(k, r, "{\"view\":\"print\"}", &out, &err));
    CHECK_STR(json_str(json_get(&out, "device_id")), S("dev_one"));

    prints(two, PRINTER_PRINTING, "b.gcode");
    CHECK(!show(k, r, "{\"view\":\"print\"}", &out, &err));
    CHECK_INT(err.kind, TOOL_INVALID);
    CHECK(str_has(err.msg, S("dev_one")) && str_has(err.msg, S("dev_two")));
    REQUIRE(show(k, r, "{\"view\":\"print\",\"device_id\":\"dev_two\"}", &out, &err));
    CHECK_STR(json_str(json_get(&out, "file")), S("b.gcode"));
    tools_free(r);
    kit_free(k);
}

TEST(a_model_or_design_needs_its_hash) {
    Kit *k = kit_new();
    ToolRegistry *r = registry(k);
    Json out;
    Err err = {};
    static const char *const refused[] = {
        "{\"view\":\"model\"}",
        "{\"view\":\"model\",\"model_sha256\":\"abc\"}",
        "{\"view\":\"model\",\"model_sha256\":\"../../etc/passwd\"}",
        "{\"view\":\"design\"}",
        "{\"view\":\"design\",\"design_sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"}",
        "{\"view\":\"nope\"}",
        "{}",
    };
    for (size_t i = 0; i < COUNT_OF(refused); i++) {
        test_context = refused[i];
        CHECK(!show(k, r, refused[i], &out, &err));
        CHECK_INT(err.kind, TOOL_INVALID);
    }
    BlobRef blob;
    REQUIRE(
        blob_put(k->a, k->blobs, S("{\"format\":\"physical-design\",\"version\":1}"), STR_NONE, STR_NONE, &blob, &err));
    Str upper = str_dup(k->a, blob.sha256);
    for (size_t i = 0; i < upper.len; i++)
        if (upper.ptr[i] >= 'a') ((char *)upper.ptr)[i] = (char)(upper.ptr[i] - 'a' + 'A');
    Str input = str_fmt(k->a, "{\"view\":\"design\",\"design_sha256\":\" %.*s \",\"tab\":\"moves\"}", STR_ARG(upper));
    REQUIRE(show(k, r, str_c(k->a, input), &out, &err));
    CHECK_STR(json_text(k->a, &out),
              str_fmt(k->a,
                      "{\"viewer\":{\"kind\":\"design\",\"data_tool\":\"preview_data\",\"args\":{\"kind\":\"design\","
                      "\"sha256\":\"%.*s\"}},\"tab\":\"moves\"}",
                      STR_ARG(blob.sha256)));
    input = str_fmt(k->a, "{\"view\":\"model\",\"model_sha256\":\"%.*s\"}", STR_ARG(blob.sha256));
    REQUIRE(show(k, r, str_c(k->a, input), &out, &err));
    CHECK_STR(json_str(json_path(&out, "viewer.kind")), S("model"));
    tools_free(r);
    kit_free(k);
}

TEST_MAIN
