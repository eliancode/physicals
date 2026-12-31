// The print, device, filament, slice, feedback and memory tools against the answers the Rust server gave
// (tests/golden/server/transcripts): the same calls in the same order, on the same printer and files. The transcripts
// hold JSON with sorted keys, so the order of the keys is not compared here.
#include "base/hash.h"
#include "test.h"
#include "tools/_work_printer.h"
#include "tools/internal.h"
#include "workers/_fake_orca.h"
#include "workers/workers.h"
#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct World {
    Arena *a;
    Str root; // <TMP>
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    WorkPrinter *printer;
    PrintManager *printing;
    Orca *orca;
    ToolDeps deps;
    ToolContext ctx;
    ToolRegistry *tools;
    StrList ids, placeholders; // what the server made, and what the transcript calls it
} World;

static void put(World *w, const char *rel, Str data) {
    Str path = path_join(w->a, w->root, str_from(rel));
    Err err = {};
    if (!make_dirs(w->a, path_dir(path), 0755, &err) || !file_write(w->a, path, data, 0644, &err))
        die("%.*s", STR_ARG(err.msg));
}

static World *world_open(void) {
    Arena *a = arena_new();
    World *w = NEW(a, World);
    w->a = a;
    w->root = path_real(a, temp_dir(a, "tools-work-"));
    Err err = {};
    Str project = path_join(a, w->root, S("project"));
    if (!make_dirs(a, project, 0755, &err)) die("%.*s", STR_ARG(err.msg));
    if (!make_dirs(a, path_join(a, w->root, S("data")), 0755, &err)) die("%.*s", STR_ARG(err.msg));
    w->events = events_open_memory();
    w->blobs = blobs_open(a, path_join(a, w->root, S("data/blobs")), &err);
    if (!w->blobs) die("%.*s", STR_ARG(err.msg));
    w->devices = devices_new(0);
    w->printer = work_printer_add(w->devices, S("dev_mock"), S("Mock"));
    PrintConfig config = print_config_default();
    config.queue_automation = false;
    w->printing = print_open(a, w->events, w->blobs, w->devices, &config, &err);
    if (!w->printing) die("%.*s", STR_ARG(err.msg));

    Str orca = fake_orca(a, path_join(a, w->root, S("orca/orca-slicer")));
    OrcaConfig slicer = {.binary = orca, .work_root = path_join(a, w->root, S("data/slicer-work"))};
    w->orca = orca_new(w->blobs, &slicer);

    w->deps = (ToolDeps){
        .blobs = w->blobs,
        .printing = w->printing,
        .devices = w->devices,
        .slicer = w->orca,
        .world = world_new(path_join(a, w->root, S("data/observations.jsonl"))),
        .print_log = print_log_new(path_join(a, w->root, S("data/print-log.jsonl")), STR_NONE),
        .feedback_file = path_join(a, w->root, S("data/feedback.jsonl")),
        .pictures_dir = path_join(a, w->root, S("data/pictures")),
    };
    w->ctx = (ToolContext){.permissions = {.mode = MODE_PLAN}, .deps = &w->deps};
    list_push(a, &w->ctx.roots, project);
    w->tools = tools_new();
    add_device_tools(w->tools, &w->deps);
    add_time_lapse_tools(w->tools, &w->deps);
    add_print_tools(w->tools, &w->deps);
    add_manage_tools(w->tools, &w->deps);
    add_slice_tools(w->tools, &w->deps);
    add_filament_tools(w->tools, &w->deps);
    add_feedback_tools(w->tools, &w->deps);
    add_memory_tools(w->tools, &w->deps);
    return w;
}

static void world_close(World *w) {
    tools_free(w->tools);
    print_close(w->printing);
    devices_free(w->devices);
    orca_free(w->orca);
    world_free(w->deps.world);
    print_log_free(w->deps.print_log);
    blobs_close(w->blobs);
    events_close(w->events);
    Err err = {};
    CHECK(remove_tree(w->a, w->root, &err));
    arena_free(w->a);
}

// ---- the transcript's words for what differs between runs -----------------------------------------------------------

static bool hex32(Str s) {
    if (s.len < 32) return false;
    for (size_t i = 0; i < 32; i++)
        if (!isxdigit((unsigned char)s.ptr[i])) return false;
    return true;
}

// The server's text in the transcript's words.
static Str normalize(World *w, Str text) {
    Arena *a = w->a;
    static const struct {
        const char *prefix, *kind;
    } KINDS[] = {{"preq_", "preq"}, {"spool_", "spool"}, {"fb_", "fb"}, {"obs_", "obs"}};
    text = str_replace(a, text, w->root, S("<TMP>"));
    text = str_replace(a, text, S("pid=1"), S("pid=<PID>"));
    text = str_replace(a, text, S("`" OUTSIDE_FOLDER "`"), S("`/etc`"));
    Buf out = {};
    for (size_t i = 0; i < text.len;) {
        size_t taken = 0;
        for (size_t k = 0; k < COUNT_OF(KINDS) && !taken; k++) {
            Str rest = str_from_pos(text, i), prefix = str_from(KINDS[k].prefix);
            if (!str_starts(rest, prefix) || !hex32(str_from_pos(rest, prefix.len))) continue;
            Str id = str_sub(rest, 0, prefix.len + 32), name = STR_NONE;
            size_t of_kind = 0;
            for (size_t n = 0; n < w->ids.len; n++) {
                if (str_eq(w->ids.items[n], id)) name = w->placeholders.items[n];
                if (str_starts(w->ids.items[n], prefix)) of_kind++;
            }
            if (!str_is_some(name)) {
                name = str_fmt(a, "<%s-%zu>", KINDS[k].kind, of_kind + 1);
                list_push(a, &w->ids, str_dup(a, id));
                list_push(a, &w->placeholders, name);
            }
            buf_str(&out, name);
            taken = id.len;
        }
        if (taken)
            i += taken;
        else
            buf_char(&out, text.ptr[i++]);
    }
    return buf_take(&out, a);
}

// The transcript's words in this run's: the arguments of the next call.
static Str concrete(World *w, Str text) {
    text = str_replace(w->a, text, S("<TMP>"), w->root);
    for (size_t n = 0; n < w->ids.len; n++) text = str_replace(w->a, text, w->placeholders.items[n], w->ids.items[n]);
    return text;
}

// The arguments as they were sent: the transcript writes floats as "f:1.5".
static Json arguments(World *w, const Json *v) {
    Arena *a = w->a;
    if (!v) return json_null();
    if (v->type == J_STR) {
        Str s = concrete(w, v->s);
        double f;
        if (str_eq(s, S("/etc"))) return json_lit(OUTSIDE_FOLDER);
        if (str_starts(s, S("f:")) && str_to_f64(str_from_pos(s, 2), &f)) return json_from_f64(f);
        return json_from_str(s);
    }
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, arguments(w, &v->arr.items[i]));
        return out;
    }
    if (v->type == J_OBJ) {
        Json out = json_obj();
        for (size_t i = 0; i < v->obj.len; i++)
            json_set_str(a, &out, v->obj.fields[i].key, arguments(w, &v->obj.fields[i].value));
        return out;
    }
    return *v;
}

static void compare(World *w, const Json *got, const Json *want, const char *at) {
    Arena *a = w->a;
    if (json_is(want, J_STR)) {
        Str s = want->s;
        if (str_eq(s, S("<TS>")) || str_eq(s, S("<TIME>"))) {
            CHECK(got && got->type != J_NULL);
            return;
        }
        if (str_eq(s, S("<VERSION>"))) s = S(PHYSICAL_VERSION);
        if (str_eq(s, S(PHYSICAL_VERSION))) {
            CHECK_STR(json_str(got), s);
            return;
        }
        if (str_starts(s, S("f:"))) {
            CHECK(json_is(got, J_FLOAT));
            if (json_is(got, J_FLOAT)) CHECK_STR(json_text(a, got), str_from_pos(s, 2));
            return;
        }
    }
    test_checks++;
    if (!got || (got->type != want->type && !(got->type == J_UINT && want->type == J_INT))) {
        CHECK_FAILED("%s: got %.*s, want %.*s", at, STR_ARG(got ? json_text(a, got) : S("nothing")),
                     STR_ARG(json_text(a, want)));
        return;
    }
    if (want->type == J_OBJ) {
        for (size_t i = 0; i < want->obj.len; i++) {
            Str key = want->obj.fields[i].key;
            compare(w, json_get_str(got, key), &want->obj.fields[i].value,
                    str_c(a, str_fmt(a, "%s.%.*s", at, STR_ARG(key))));
        }
        for (size_t i = 0; i < got->obj.len; i++)
            if (!json_get_str(want, got->obj.fields[i].key))
                CHECK_FAILED("%s: an extra key %.*s", at, STR_ARG(got->obj.fields[i].key));
    } else if (want->type == J_ARR) {
        CHECK_INT(got->arr.len, want->arr.len);
        for (size_t i = 0; i < want->arr.len && i < got->arr.len; i++)
            compare(w, &got->arr.items[i], &want->arr.items[i], str_c(a, str_fmt(a, "%s[%zu]", at, i)));
    } else if (want->type == J_STR) {
        CHECK_STR(got->s, want->s);
    } else if (!json_eq(got, want)) {
        CHECK_FAILED("%s: got %.*s, want %.*s", at, STR_ARG(json_text(a, got)), STR_ARG(json_text(a, want)));
    }
}

static Json transcript(Arena *a, const char *name) {
    Json v;
    Err err = {};
    Str path = str_fmt(a, "server/transcripts/%s.json", name);
    if (!json_parse(a, golden_read(a, str_c(a, path)), &v, &err)) die("%s: %.*s", name, STR_ARG(err.msg));
    return v;
}

static const Json *step_named(const Json *steps, const char *name) {
    for (size_t i = 0; i < steps->arr.len; i++)
        if (str_eq(json_str(json_get(&steps->arr.items[i], "step")), str_from(name))) return &steps->arr.items[i];
    die("no step %s", name);
}

// Makes the call of one step and compares the answer.
static void replay_step(World *w, const Json *step) {
    Arena *a = w->a;
    const Json *params = json_path(step, "request.body.json.params");
    const Json *result = json_path(step, "response.body.json.result");
    if (!params || !result) return;
    Str name = json_str(json_get(params, "name"));
    if (!tools_get(w->tools, name)) return; // another component's tool
    test_context = str_c(a, json_str(json_get(step, "step")));
    Json input = arguments(w, json_get(params, "arguments"));
    Json out = json_null();
    Err err = {};
    bool ok = tools_invoke(w->tools, &w->ctx, a, name, &input, &out, &err);
    bool refused = json_bool(json_get(result, "isError"), false);
    CHECK_INT(!ok, refused);
    if (ok && !refused) {
        Str text = normalize(w, json_text(a, &out));
        Json got;
        Err e = {};
        CHECK(json_parse(a, text, &got, &e));
        compare(w, &got, json_get(result, "structuredContent"), "result");
    } else if (!ok && refused) {
        Str want = json_str(json_get(json_at(json_get(result, "content"), 0), "text"));
        Str got = str_fmt(a, "%s. %.*s", err.kind == TOOL_DENIED ? "DENIED" : "ERROR", STR_ARG(err.msg));
        CHECK_STR(normalize(w, got), want);
    } else if (!ok) {
        CHECK_FAILED("unexpected refusal: %.*s", STR_ARG(err.msg));
    }
}

// The calls of a transcript whose step names are not skipped, in order.
static void replay(World *w, const char *name) {
    Json steps = transcript(w->a, name);
    for (size_t i = 0; i < steps.arr.len; i++) replay_step(w, &steps.arr.items[i]);
}

// The lines of a file the server wrote, against the transcript's.
static void compare_log(World *w, const char *name, const char *step, const char *file) {
    Arena *a = w->a;
    Json steps = transcript(a, name);
    const Json *want = json_get(step_named(&steps, step), "lines");
    Str text;
    Err err = {};
    test_context = step;
    REQUIRE(file_read(a, path_join(a, w->root, str_from(file)), 1 << 20, &text, &err));
    text = normalize(w, text);
    Str line;
    size_t n = 0;
    for (; str_next_line(&text, &line); n++) {
        Json got;
        CHECK(json_parse(a, line, &got, &err));
        if (n < json_len(want)) compare(w, &got, &want->arr.items[n], "line");
    }
    CHECK_INT(n, json_len(want));
}

TEST(filament) {
    World *w = world_open();
    replay(w, "tool_filament");
    world_close(w);
}

// The files of the scenario `tool_file_print_request`, made from the fixture as the scenario made them.
static void filing_files(World *w) {
    Arena *a = w->a;
    Str cube = golden_read(a, "server/fixtures/cube.gcode");
    put(w, "project/cube.gcode", cube);
    put(w, "outside/far.gcode", cube);
    Str link = path_join(a, w->root, S("project/link.gcode"));
    CHECK(symlink(str_c(a, path_join(a, w->root, S("outside/far.gcode"))), str_c(a, link)) == 0);
    put(w, "project/nothing.gcode", S("; no moves\n"));
    put(w, "project/binary.gcode", (Str){"\xff\xfe\0", 3});
    put(w, "project/cold.gcode",
        str_replace(a, str_replace(a, cube, S("M109 S"), S("; M109 S")), S("M104 S"), S("; M104 S")));
    put(w, "project/far.gcode", str_replace(a, cube, S("X118"), S("X918")));
    put(w, "project/part.stl",
        S("solid part\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 5\n"
          "  endloop\n endfacet\nendsolid part\n"));
    put(w, "project/part.3mf", S("PK-not-really"));
    Str png = S("\x89PNG\r\n\x1a\ngolden-png");
    ptrdiff_t end = str_find_char(cube, '\n');
    Str block = str_fmt(a, "\n; thumbnail begin 1x1 24\n; %.*s\n; thumbnail end\n", STR_ARG(base64_encode(a, png)));
    put(w, "project/thumb.gcode",
        str_fmt(a, "%.*s%.*s%.*s", (int)end, cube.ptr, STR_ARG(block), STR_ARG(str_from_pos(cube, (size_t)end + 1))));
}

TEST(file_print_request) {
    World *w = world_open();
    filing_files(w);
    replay(w, "tool_file_print_request");
    // The picture of the last one was written where the transcript says.
    Json steps = transcript(w->a, "tool_file_print_request");
    const Json *names = json_get(step_named(&steps, "pictures written"), "names");
    StrList written = {};
    Err err = {};
    CHECK(list_dir(w->a, path_join(w->a, w->root, S("data/pictures")), &written, &err));
    CHECK_INT(written.len, json_len(names));
    if (written.len == 1) CHECK_STR(written.items[0], json_str(json_at(names, 0)));
    world_close(w);
}

TEST(feedback_and_memory) {
    World *w = world_open();
    put(w, "project/a.txt", S("x"));
    replay(w, "tool_feedback_and_memory");
    compare_log(w, "tool_feedback_and_memory", "feedback file", "data/feedback.jsonl");
    compare_log(w, "tool_feedback_and_memory", "observations file", "data/observations.jsonl");
    compare_log(w, "tool_feedback_and_memory", "print log file", "data/print-log.jsonl");
    world_close(w);
}

TEST(reads) {
    World *w = world_open();
    // The scenario grants everything that can be granted.
    w->ctx.permissions.extra = (1U << CAP_START_PRINT) | (1U << CAP_CAMERA) | (1U << CAP_SIMULATE);
    Json steps = transcript(w->a, "tool_reads");
    for (size_t i = 0; i < steps.arr.len; i++) {
        const Json *step = &steps.arr.items[i];
        Str name = json_str(json_get(step, "step"));
        // What the scenario told the printer plugin to pretend before a step.
        if (str_eq(name, S("list_devices while printing"))) {
            w->printer->state = PRINTER_PRINTING;
            w->printer->progress = SOME(OptF32, 0.5F);
            w->printer->job_file = S("dir/thing.gcode");
        }
        if (str_eq(name, S("list_devices, status fails"))) w->printer->status_fails = S("broken");
        if (str_eq(name, S("queue_status empty"))) {
            w->printer->status_fails = STR_NONE;
            w->printer->state = PRINTER_IDLE;
            w->printer->progress = (OptF32){};
            w->printer->job_file = STR_NONE;
        }
        replay_step(w, step);
    }
    world_close(w);
}

TEST(slice) {
    World *w = world_open();
    Arena *a = w->a;
    // The scenario's printer takes the bambu presets.
    w->printer->base.profile =
        (PrinterProfile){.bed_mm = {256, 256, 256}, .nozzle_mm = 0.4F, .preset_family = S("bambu-a1")};
    list_push(w->printer->a, &w->printer->base.profile.materials, S("PLA"));
    list_push(w->printer->a, &w->printer->base.profile.materials, S("PETG"));
    put(w, "project/bracket.stl",
        S("solid part\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 5\n"
          "  endloop\n endfacet\nendsolid part\n"));
    static const char *const MARKERS[] = {"FAIL", "FAILJSON", "STABILITY", "NOGCODE"};
    for (size_t i = 0; i < COUNT_OF(MARKERS); i++) {
        Str lower = str_lower(a, str_from(MARKERS[i]));
        put(w, str_c(a, str_fmt(a, "project/%.*s.3mf", STR_ARG(lower))), str_from(MARKERS[i]));
    }
    // The recorded slicer and its G-code are not this one's, so only the refusals are held against the transcript.
    Json steps = transcript(a, "tool_slice");
    for (size_t i = 0; i < steps.arr.len; i++) {
        const Json *step = &steps.arr.items[i];
        const Json *result = json_path(step, "response.body.json.result");
        Str text = json_str(json_get(json_at(json_get(result, "content"), 0), "text"));
        if (!json_bool(json_get(result, "isError"), false) || str_has(text, S("worker reported"))) continue;
        replay_step(w, step);
    }
    world_close(w);
}

static void check_listing(World *w, const char *name) {
    Arena *a = w->a;
    Json steps = transcript(a, name);
    size_t seen = 0;
    Json mine = tools_describe(w->tools, a);
    for (size_t i = 0; i < steps.arr.len; i++) {
        const Json *listed = json_path(&steps.arr.items[i], "response.body.json.result.tools");
        if (!json_is(listed, J_ARR)) continue;
        for (size_t t = 0; t < listed->arr.len; t++) {
            const Json *want = &listed->arr.items[t];
            Str tool = json_str(json_get(want, "name"));
            for (size_t m = 0; m < mine.arr.len; m++) {
                if (!str_eq(json_str(json_get(&mine.arr.items[m], "name")), tool)) continue;
                test_context = str_c(a, tool);
                compare(w, &mine.arr.items[m], want, "tool");
                seen++;
            }
        }
        CHECK_INT(seen, mine.arr.len);
        return;
    }
    CHECK_FAILED("%s has no tool list", name);
}

TEST(descriptions_and_schemas) {
    World *w = world_open();
    check_listing(w, "mcp_lists_and_resources");
    world_close(w);
    w = world_open();
    check_listing(w, "mcp_lists_with_everything_on");
    world_close(w);
}

// Every "is not valid" and "could not be read" answer of these tools. The valid inputs the transcript also sends are
// not replayed: they ran against the scenario's state.
TEST(input_validation) {
    World *w = world_open();
    w->ctx.permissions.extra = (1U << CAP_START_PRINT) | (1U << CAP_CAMERA) | (1U << CAP_SIMULATE);
    Json steps = transcript(w->a, "tool_input_validation");
    size_t replayed = 0;
    for (size_t i = 0; i < steps.arr.len; i++) {
        const Json *result = json_path(&steps.arr.items[i], "response.body.json.result");
        Str text = json_str(json_get(json_at(json_get(result, "content"), 0), "text"));
        if (!str_has(text, S("is not valid")) && !str_has(text, S("could not be read"))) continue;
        Str name = json_str(json_path(&steps.arr.items[i], "request.body.json.params.name"));
        if (!tools_get(w->tools, name)) continue;
        replay_step(w, &steps.arr.items[i]);
        replayed++;
    }
    CHECK(replayed > 50);
    world_close(w);
}

TEST(time_lapse) {
    World *w = world_open();
    put(w, "project/cube.gcode", golden_read(w->a, "server/fixtures/cube.gcode"));
    w->ctx.permissions.extra = 1U << CAP_CAMERA;
    Json steps = transcript(w->a, "time_lapse");
    // The plugin printer cannot record: the first steps are refusals, which this printer gives the same way.
    replay_step(w, step_named(&steps, "filed for a printer without time-lapse"));
    replay_step(w, step_named(&steps, "a plugin cannot offer time-lapses"));
    world_close(w);
}

TEST_MAIN
