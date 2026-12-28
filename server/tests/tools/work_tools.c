// The Rust tests of the print, manage, device, filament, time-lapse, slice, feedback and memory tools.
#include "base/hash.h"
#include "test.h"
#include "tools/_core_kit.h"
#include "tools/_work_printer.h"
#include "workers/workers.h"
#include <sys/stat.h>
#include <unistd.h>

typedef struct Call {
    bool ok;
    Json out;
    Err err;
} Call;

static ToolRegistry *registry(Kit *k) {
    ToolRegistry *r = tools_new();
    add_device_tools(r, &k->deps);
    add_time_lapse_tools(r, &k->deps);
    add_print_tools(r, &k->deps);
    add_manage_tools(r, &k->deps);
    add_slice_tools(r, &k->deps);
    add_filament_tools(r, &k->deps);
    add_feedback_tools(r, &k->deps);
    add_memory_tools(r, &k->deps);
    return r;
}

// `json` with ' for ", and %s for the arguments.
[[gnu::format(printf, 4, 5)]] static Call call(Kit *k, const ToolContext *ctx, const char *name, const char *json,
                                               ...) {
    va_list args;
    va_start(args, json);
    Str text = str_vfmt(k->a, json, args);
    va_end(args);
    text = str_replace(k->a, text, S("'"), S("\""));
    Json input;
    Call c = {};
    if (!json_parse(k->a, text, &input, &c.err)) die("test input: %.*s", STR_ARG(c.err.msg));
    ToolRegistry *r = registry(k);
    c.ok = tools_invoke(r, ctx, k->a, str_from(name), &input, &c.out, &c.err);
    tools_free(r);
    return c;
}

static Str text_at(const Json *v, const char *path) { return json_str(json_path(v, path)); }
static double number_at(const Json *v, const char *path) {
    double d = -1;
    json_f64(json_path(v, path), &d);
    return d;
}
#define CHECK_OK(c)                                                                                                    \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(c).ok) FAILED("refused: %.*s", STR_ARG((c).err.msg));                                                    \
    } while (0)
static void check_refused(Kit *k, Call c, int kind, const char *part, int line) {
    test_checks++;
    if (!c.ok && c.err.kind == kind && str_has(c.err.msg, str_from(part))) return;
    Str got = c.ok ? json_text(k->a, &c.out) : c.err.msg;
    FAILED("line %d: want a refusal with \"%s\", got %.*s", line, part, STR_ARG(got));
}
#define CHECK_REFUSED(c, kind_, part) check_refused(k, (c), (kind_), (part), __LINE__)

static SpoolList spools(Kit *k) {
    SpoolList list = {};
    print_spools(k->printing, k->a, &list);
    return list;
}

static QueueView queue(Kit *k) {
    QueueView view = {};
    print_queue(k->printing, k->a, &view);
    return view;
}

static size_t starts(Kit *k) {
    FakeStartList list = {};
    fake_starts(k->printer, k->a, &list);
    return list.len;
}

static const char *cstr(Kit *k, Str s) { return str_c(k->a, s); }

// ---- filament -------------------------------------------------------------------------------------------------------

TEST(add_load_and_remove_a_spool) {
    Kit *k = kit_new();
    Call added =
        call(k, &k->ctx, "add_spool", "{'material': ' PETG ', 'color': 'black', 'initial_g': 1000, 'brand': '  '}");
    CHECK_OK(added);
    const char *id = cstr(k, text_at(&added.out, "spool_id"));
    CHECK_STR(text_at(&added.out, "spool.material"), S("PETG"));
    CHECK(number_at(&added.out, "spool.remaining_g") == 1000);
    CHECK(json_is(json_path(&added.out, "spool.brand"), J_NULL)); // a blank brand is no brand

    Call loaded = call(k, &k->ctx, "load_spool", "{'spool_id': '%s', 'device_id': 'dev_one'}", id);
    CHECK_OK(loaded);
    CHECK_STR(text_at(&loaded.out, "message"), S("The spool is recorded as loaded."));
    CHECK_STR(spools(k).items[0].loaded_in, S("dev_one"));
    Call unloaded = call(k, &k->ctx, "load_spool", "{'spool_id': '%s'}", id);
    CHECK_OK(unloaded);
    CHECK_STR(text_at(&unloaded.out, "message"), S("The spool is recorded as unloaded."));
    CHECK(!str_is_some(spools(k).items[0].loaded_in));
    CHECK_OK(call(k, &k->ctx, "remove_spool", "{'spool_id': '%s'}", id));
    CHECK_INT(spools(k).len, 0);
    kit_free(k);
}

TEST(bad_spools_are_refused_with_what_to_do) {
    Kit *k = kit_new();
    static const char *const BAD[] = {
        "{'material': 'PLA', 'color': '', 'initial_g': 1000}",
        "{'material': 'PLA', 'color': 'red', 'initial_g': 0}",
        "{'material': 'PLA', 'color': 'red', 'initial_g': 50000}",
        "{'material': 'PLA', 'color': 'red', 'initial_g': 1000, 'diameter_mm': 0.5}",
        "{'material': 'PLA', 'color': 'red', 'initial_g': 1000, 'diameter_mm': 5.0}",
    };
    for (size_t i = 0; i < COUNT_OF(BAD); i++) {
        Call c = call(k, &k->ctx, "add_spool", "%s", BAD[i]);
        CHECK(!c.ok && c.err.kind == TOOL_INVALID);
    }
    CHECK_INT(spools(k).len, 0);
    CHECK_REFUSED(call(k, &k->ctx, "load_spool", "{'spool_id': 'spool_none'}"), TOOL_INVALID, "list_filament");
    CHECK_REFUSED(call(k, &k->ctx, "load_spool", "{'spool_id': 'spool_none', 'device_id': 'dev_nope'}"), TOOL_INVALID,
                  "list_devices");
    CHECK_REFUSED(call(k, &k->ctx, "remove_spool", "{'spool_id': 'spool_none'}"), TOOL_INVALID, "spool_none");
    kit_free(k);
}

TEST(a_weight_is_set_and_the_history_read) {
    Kit *k = kit_new();
    Call added = call(k, &k->ctx, "add_spool", "{'material': 'PLA', 'color': 'black', 'initial_g': 1000}");
    CHECK_OK(added);
    const char *id = cstr(k, text_at(&added.out, "spool_id"));
    Call set = call(k, &k->ctx, "set_spool_weight", "{'spool_id': '%s', 'remaining_g': 640, 'note': 'scale'}", id);
    CHECK_OK(set);
    CHECK(number_at(&set.out, "spool.remaining_g") == 640);
    CHECK_REFUSED(call(k, &k->ctx, "set_spool_weight", "{'spool_id': '%s', 'remaining_g': 1200}", id), TOOL_FAILED,
                  "refused");
    Call read = call(k, &k->ctx, "spool_history", "{'spool_id': '%s'}", id);
    CHECK_OK(read);
    CHECK_STR(text_at(&read.out, "spool.id"), str_from(id));
    CHECK(number_at(&read.out, "recalculated_g") == 640);
    CHECK(str_find_char(text_at(&read.out, "entries.0.ts"), 'T') == 10); // a time a person reads
    CHECK_REFUSED(call(k, &k->ctx, "set_spool_weight", "{'spool_id': 'spool_none', 'remaining_g': 1}"), TOOL_INVALID,
                  "list_filament");
    CHECK_REFUSED(call(k, &k->ctx, "spool_history", "{'spool_id': 'spool_none'}"), TOOL_INVALID, "list_filament");
    kit_free(k);
}

// ---- filing and the queue
// --------------------------------------------------------------------------------------------

// The input of a filing; `extra` is more fields, each with a leading comma.
static Call file_part(Kit *k, const ToolContext *ctx, const char *source, const char *extra) {
    return call(
        k, ctx, "file_print_request",
        "{'device_id': 'dev_one', 'title': 'Bracket v2', 'file_name': 'bracket', 'note': 'Test fit; PETG please',"
        " 'material': 'PETG', 'preset_family': 'elegoo-cc2', 'settings': {'quality': 'standard', 'infill': 20}"
        "%s%s}",
        source, extra);
}

static const char *by_path(Kit *k) {
    return cstr(k, str_fmt(k->a, ", 'gcode_path': '%.*s', 'model_path': '%.*s'", STR_ARG(kit_path(k, "part.gcode")),
                           STR_ARG(kit_path(k, "part.stl"))));
}

TEST(files_a_request_into_the_queue_and_starts_nothing) {
    Kit *k = kit_new();
    Call c = file_part(k, &k->ctx, by_path(k), "");
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "state"), S("queued"));
    CHECK(str_has(text_at(&c.out, "message"), S("Nothing has been printed")));
    CHECK(str_has(text_at(&c.out, "message"), S("start_print")));
    Str sha = text_at(&c.out, "gcode.sha256");
    Json viewer = viewer_ref(k->a, "gcode", sha);
    CHECK(json_eq(json_get(&c.out, "viewer"), &viewer));
    CHECK_STR(text_at(&c.out, "summary.printer"), S("Printer dev_one"));
    CHECK_STR(text_at(&c.out, "printer_file"), S("bracket.gcode"));
    CHECK_STR(text_at(&c.out, "summary.preset"), S("elegoo-cc2"));
    CHECK_STR(text_at(&c.out, "summary.print_time"), S("1 h 0 min"));
    CHECK_STR(text_at(&c.out, "summary.state"), S("queued"));
    CHECK_STR(text_at(&c.out, "settings.infill"), S("20"));
    CHECK_INT(number_at(&c.out, "position"), 1);
    CHECK(json_is(json_get(&c.out, "picture"), J_NULL));
    QueueView view = queue(k);
    CHECK_INT(view.queue.len, 1);
    CHECK(view.queue.len == 1 && view.queue.items[0].model && blob_exists(k->blobs, view.queue.items[0].gcode.sha256));
    CHECK_INT(starts(k), 0);
    Call q = call(k, &k->ctx, "queue_status", "{}");
    CHECK_OK(q);
    CHECK_INT(json_len(json_get(&q.out, "queue")), 1);
    CHECK(!json_get(&q.out, "request"));
    kit_free(k);
}

TEST(a_time_lapse_is_off_by_default_and_needs_the_camera_capability) {
    Kit *k = kit_new();
    Call c = file_part(k, &k->ctx, by_path(k), "");
    CHECK_OK(c);
    CHECK(!json_bool(json_get(&c.out, "time_lapse"), true));
    CHECK_REFUSED(file_part(k, &k->ctx, by_path(k), ", 'time_lapse': true"), TOOL_DENIED, "camera");
    CHECK_INT(queue(k).queue.len, 1);
    ToolContext camera = kit_ctx(k, MODE_PLAN, 1U << CAP_CAMERA);
    Call recorded = file_part(k, &camera, by_path(k), ", 'time_lapse': true");
    CHECK_OK(recorded);
    CHECK(json_bool(json_get(&recorded.out, "time_lapse"), false));
    Call q = call(k, &camera, "queue_status", "{}");
    CHECK(json_bool(json_path(&q.out, "queue.1.time_lapse"), false));
    kit_free(k);
}

TEST(queue_status_follows_a_request_by_id_after_it_leaves_the_lists) {
    Kit *k = kit_new();
    Call c = file_part(k, &k->ctx, by_path(k), "");
    CHECK_OK(c);
    const char *id = cstr(k, text_at(&c.out, "request_id"));
    CHECK_OK(call(k, &k->ctx, "remove_from_queue", "{'request_id': '%s'}", id));
    Call q = call(k, &k->ctx, "queue_status", "{'request_id': '%s'}", id);
    CHECK_OK(q);
    CHECK_STR(text_at(&q.out, "request.state"), S("cancelled"));
    CHECK_STR(text_at(&q.out, "request.meaning"), S("cancelled"));
    CHECK_INT(json_len(json_get(&q.out, "queue")), 0);
    CHECK_REFUSED(call(k, &k->ctx, "queue_status", "{'request_id': 'preq_nope'}"), TOOL_INVALID, "preq_nope");
    kit_free(k);
}

TEST(accepts_a_blob_sha_from_slice_model) {
    Kit *k = kit_new();
    BlobRef blob;
    Err err = {};
    REQUIRE(blob_put(k->a, k->blobs, S("G28\nG1 X1 E1\n"), STR_NONE, STR_NONE, &blob, &err));
    Str field = str_fmt(k->a, ", 'gcode_sha256': '%.*s'", STR_ARG(blob.sha256));
    CHECK_OK(file_part(k, &k->ctx, cstr(k, field), ""));
    CHECK_STR(queue(k).queue.items[0].gcode.sha256, blob.sha256);
    kit_free(k);
}

TEST(rejects_bad_inputs_without_filing) {
    Kit *k = kit_new();
    Str part = kit_path(k, "part.gcode");
    Str path = str_fmt(k->a, ", 'gcode_path': '%.*s'", STR_ARG(part));
    Str hex = str_fmt(k->a, "%064d", 0);
    const Str sources[] = {
        str_fmt(k->a, "%.*s, 'gcode_sha256': '%.*s'", STR_ARG(path), STR_ARG(hex)),
        S(""),
        S(", 'gcode_sha256': '../../etc/passwd'"),
        str_fmt(k->a, ", 'gcode_sha256': '%.*s'", STR_ARG(hex)),
        S(", 'gcode_path': 'part.gcode'"),
        str_fmt(k->a, ", 'gcode_path': '%.*s/../part.gcode'", STR_ARG(k->workspace)),
    };
    for (size_t i = 0; i < COUNT_OF(sources); i++) {
        Call c = file_part(k, &k->ctx, cstr(k, sources[i]), "");
        CHECK(!c.ok && c.err.kind == TOOL_INVALID);
    }
    static const char *const OVER[] = {", 'device_id': 'dev_nope'",
                                       ", 'file_name': 'Bracket v2, standard settings (reprint)'", ", 'note': '   '",
                                       ", 'file_name': null"};
    for (size_t i = 0; i < COUNT_OF(OVER); i++) { // a repeated key takes the last value
        Call c = file_part(k, &k->ctx, cstr(k, path), OVER[i]);
        CHECK(!c.ok && c.err.kind == TOOL_INVALID);
    }
    CHECK_INT(queue(k).queue.len, 0);
    kit_free(k);
}

TEST(the_picture_in_the_gcode_is_saved_for_agents_without_cards) {
    Kit *k = kit_new();
    Str png = S("\x89PNG a picture long enough to be wrapped over several comment lines");
    Str small = base64_encode(k->a, S("\x89PNG small")), data = base64_encode(k->a, png);
    Str gcode = str_fmt(k->a,
                        "; thumbnail begin 16x16 1\n; %.*s\n; thumbnail end\n; thumbnail begin 144x144 2\n; %.*s\n; "
                        "%.*s\n; thumbnail end\nG28\n",
                        STR_ARG(small), 40, data.ptr, STR_ARG(str_from_pos(data, 40)));
    Err err = {};
    REQUIRE(file_write(k->a, kit_path(k, "part.gcode"), gcode, 0644, &err));
    Call c = file_part(k, &k->ctx, by_path(k), "");
    CHECK_OK(c);
    Str saved;
    REQUIRE(file_read(k->a, text_at(&c.out, "picture"), 4096, &saved, &err));
    CHECK_STR(saved, png);
    REQUIRE(file_write(k->a, kit_path(k, "part.gcode"), S("; thumbnail begin 1x1 4\n; %%%%\n; thumbnail end\nG28\n"),
                       0644, &err));
    Call none = file_part(k, &k->ctx, by_path(k), "");
    CHECK_OK(none);
    CHECK(json_is(json_get(&none.out, "picture"), J_NULL));
    kit_free(k);
}

// ---- starting, cancelling, arranging
// ---------------------------------------------------------------------------------

static ToolContext with_start(Kit *k) { return kit_ctx(k, MODE_PLAN, 1U << CAP_START_PRINT); }

static Call start(Kit *k, const ToolContext *ctx, Str id, const char *extra) {
    return call(k, ctx, "start_print", "{'request_id': '%.*s', 'bed_clear': true, 'filament_loaded': true%s}",
                STR_ARG(id), extra);
}

TEST(start_refuses_unless_both_things_are_confirmed) {
    Kit *k = kit_new();
    Str id = kit_file(k, "one").id;
    ToolContext ctx = with_start(k);
    static const char *const BAD[] = {"'bed_clear': false, 'filament_loaded': true",
                                      "'bed_clear': true, 'filament_loaded': false"};
    for (size_t i = 0; i < COUNT_OF(BAD); i++) {
        Call c = call(k, &ctx, "start_print", "{'request_id': '%.*s', %s}", STR_ARG(id), BAD[i]);
        CHECK_REFUSED(c, TOOL_INVALID, "`bed_clear` and `filament_loaded` must be true");
    }
    CHECK_INT(starts(k), 0);
    CHECK_INT(kit_state(k, id), PRINT_QUEUED);
    kit_free(k);
}

TEST(start_is_refused_without_the_capability_in_every_mode) {
    static const PermissionMode MODES[] = {MODE_ASK, MODE_DESIGN, MODE_PLAN};
    for (size_t i = 0; i < COUNT_OF(MODES); i++) {
        Kit *k = kit_new();
        Str id = kit_file(k, "one").id;
        ToolContext ctx = kit_ctx(k, MODES[i], 0);
        CHECK_REFUSED(start(k, &ctx, id, ""), TOOL_DENIED, "`start_print`");
        CHECK_REFUSED(call(k, &ctx, "cancel_print", "{'request_id': '%.*s'}", STR_ARG(id)), TOOL_DENIED,
                      "`cancel_print`");
        CHECK_INT(kit_state(k, id), PRINT_QUEUED);
        CHECK_INT(starts(k), 0);
        kit_free(k);
    }
}

TEST(start_starts_exactly_that_request_and_cancel_stops_it) {
    Kit *k = kit_new();
    Str first = kit_file(k, "first").id, second = kit_file(k, "second").id;
    ToolContext ctx = with_start(k);
    Call c = start(k, &ctx, second, "");
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "state"), S("running"));
    FakeStartList sent = {};
    fake_starts(k->printer, k->a, &sent);
    CHECK_INT(sent.len, 1);
    CHECK(sent.len == 1 && !sent.items[0].level_bed);
    CHECK_INT(kit_state(k, first), PRINT_QUEUED);

    CHECK_REFUSED(call(k, &ctx, "remove_from_queue", "{'request_id': '%.*s'}", STR_ARG(second)), TOOL_INVALID,
                  "cancel_print");
    Call stopped = call(k, &ctx, "cancel_print", "{'request_id': '%.*s'}", STR_ARG(second));
    CHECK_OK(stopped);
    CHECK_STR(text_at(&stopped.out, "state"), S("cancelled"));
    CHECK_REFUSED(call(k, &ctx, "remove_from_queue", "{'request_id': '%.*s'}", STR_ARG(second)), TOOL_INVALID,
                  "not in the queue");
    kit_free(k);
}

TEST(level_bed_is_passed_on_as_said) {
    Kit *k = kit_new();
    Str id = kit_file(k, "one").id;
    ToolContext ctx = with_start(k);
    CHECK_OK(start(k, &ctx, id, ", 'level_bed': true"));
    FakeStartList sent = {};
    fake_starts(k->printer, k->a, &sent);
    CHECK(sent.len == 1 && sent.items[0].level_bed);
    kit_free(k);
}

TEST(cancel_print_passes_on_an_unconfirmed_stop) {
    Kit *k = kit_new();
    Str id = kit_file(k, "one").id;
    ToolContext ctx = with_start(k);
    CHECK_OK(start(k, &ctx, id, ""));
    fake_inject_error(k->printer, FAKE_STOP, DEVICE_UNREACHABLE, S("no answer"));
    Call c = call(k, &ctx, "cancel_print", "{'request_id': '%.*s'}", STR_ARG(id));
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "state"), S("cancelled"));
    CHECK(str_is_some(text_at(&c.out, "reason")) && str_has(text_at(&c.out, "message"), text_at(&c.out, "reason")));
    kit_free(k);
}

// Scheduled starts need queue automation, which the kit's manager has off. No watchers run either way.
static void allow_schedules(Kit *k) {
    print_close(k->printing);
    PrintConfig config = print_config_default();
    Err err = {};
    k->printing = print_open(k->a, k->events, k->blobs, k->devices, &config, &err);
    if (!k->printing) die("%.*s", STR_ARG(err.msg));
    k->deps.printing = k->printing;
}

TEST(start_with_a_later_time_schedules_instead_of_starting) {
    Kit *k = kit_new();
    Str id = kit_file(k, "one").id;
    allow_schedules(k);
    ToolContext ctx = with_start(k);
    Str later = local_time_text(k->a, now_ms() + 3600000);
    Call c = start(k, &ctx, id, cstr(k, str_fmt(k->a, ", 'not_before': '%.*s'", STR_ARG(later))));
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "scheduled_for"), later);
    CHECK_STR(text_at(&c.out, "state"), S("queued"));
    CHECK_INT(queue(k).scheduled.len, 1);
    CHECK_INT(starts(k), 0);
    Call off = call(k, &k->ctx, "unschedule_print", "{'device_id': 'dev_one'}");
    CHECK_OK(off);
    CHECK_STR(text_at(&off.out, "called_off.request_id"), id);
    CHECK_STR(text_at(&off.out, "called_off.was_for"), later);
    CHECK_INT(queue(k).scheduled.len, 0);
    kit_free(k);
}

TEST(an_invalid_start_time_never_starts_the_request) {
    Kit *k = kit_new();
    Str id = kit_file(k, "one").id;
    ToolContext ctx = with_start(k);
    static const char *const BAD[] = {"7am", "2020-01-01T07:00:00+01:00", "2999-01-01T07:00:00+01:00", "  "};
    for (size_t i = 0; i < COUNT_OF(BAD); i++) {
        Call c = start(k, &ctx, id, cstr(k, str_fmt(k->a, ", 'not_before': '%s'", BAD[i])));
        CHECK_REFUSED(c, TOOL_INVALID, "Nothing was started");
        CHECK_INT(kit_state(k, id), PRINT_QUEUED);
    }
    CHECK_INT(queue(k).scheduled.len, 0);
    CHECK_INT(starts(k), 0);
    kit_free(k);
}

TEST(queue_status_counts_each_printers_line_separately) {
    Kit *k = kit_new();
    work_printer_add(k->devices, S("dev_two"), S("Two"))->base.profile.preset_family = S("elegoo-cc2");
    Str a = kit_file(k, "a").id;
    CHECK_OK(call(k, &k->ctx, "file_print_request",
                  "{'device_id': 'dev_two', 'title': 'b', 'file_name': 'b', 'note': 'n', 'material': 'PLA', "
                  "'preset_family': 'elegoo-cc2', 'gcode_path': '%.*s'}",
                  STR_ARG(kit_path(k, "part.gcode"))));
    Str c = kit_file(k, "c").id;
    Call q = call(k, &k->ctx, "queue_status", "{}");
    CHECK_OK(q);
    CHECK_STR(text_at(&q.out, "queue.0.request_id"), a);
    CHECK_STR(text_at(&q.out, "queue.2.request_id"), c);
    CHECK_INT(number_at(&q.out, "queue.0.position"), 1);
    CHECK_INT(number_at(&q.out, "queue.1.position"), 1);
    CHECK_INT(number_at(&q.out, "queue.2.position"), 2);
    kit_free(k);
}

TEST(start_refuses_requests_that_are_not_queued_and_says_what_stays_queued) {
    Kit *k = kit_new();
    Str gone = kit_file(k, "gone").id, id = kit_file(k, "stays").id;
    ToolContext ctx = with_start(k);
    CHECK_OK(call(k, &k->ctx, "remove_from_queue", "{'request_id': '%.*s'}", STR_ARG(gone)));
    CHECK_REFUSED(start(k, &ctx, gone, ""), TOOL_INVALID, "is cancelled and cannot be started");
    fake_set_state(k->printer, PRINTER_BUSY);
    CHECK_REFUSED(start(k, &ctx, id, ""), TOOL_FAILED, "still in the queue");
    CHECK_INT(kit_state(k, id), PRINT_QUEUED);
    CHECK_INT(starts(k), 0);
    kit_free(k);
}

TEST(reorder_queue_puts_the_list_in_order_and_refuses_repeats) {
    Kit *k = kit_new();
    Str a = kit_file(k, "a").id, b = kit_file(k, "b").id;
    Call twice = call(k, &k->ctx, "reorder_queue", "{'order': ['%.*s', '%.*s']}", STR_ARG(a), STR_ARG(a));
    CHECK_REFUSED(twice, TOOL_INVALID, "twice");
    CHECK_STR(queue(k).queue.items[0].id, a);
    Call c = call(k, &k->ctx, "reorder_queue", "{'order': ['%.*s', '%.*s']}", STR_ARG(b), STR_ARG(a));
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "queue.0.request_id"), b);
    CHECK_STR(queue(k).queue.items[0].id, b);
    kit_free(k);
}

// ---- devices
// ----------------------------------------------------------------------------------------------------------

TEST(a_snapshot_is_an_image) {
    Kit *k = kit_new();
    WorkPrinter *p = work_printer_add(k->devices, S("dev_cam"), S("Cam"));
    p->snapshot = S("\xff\xd8 jpeg");
    ToolContext ctx = kit_ctx(k, MODE_PLAN, 1U << CAP_CAMERA);
    Call c = call(k, &ctx, "printer_snapshot", "{'device_id': 'dev_cam'}");
    CHECK_OK(c);
    CHECK_INT(number_at(&c.out, "size_bytes"), 7);
    CHECK_STR(text_at(&c.out, "image.mime_type"), S("image/jpeg"));
    CHECK_STR(text_at(&c.out, "image.data"), base64_encode(k->a, p->snapshot));
    CHECK_REFUSED(call(k, &ctx, "printer_snapshot", "{}"), TOOL_INVALID, "There are several printers");
    CHECK_REFUSED(call(k, &k->ctx, "printer_snapshot", "{'device_id': 'dev_cam'}"), TOOL_DENIED, "camera");
    kit_free(k);
}

// ---- time-lapse
// -------------------------------------------------------------------------------------------------------

// A request for the recording printer that has ended (withdrawn, which counts), or is still waiting.
static Str recorded_request(Kit *k, bool time_lapse, bool ended) {
    Call c = call(k,
                  &(ToolContext){.permissions = {.mode = MODE_PLAN, .extra = 1U << CAP_CAMERA},
                                 .roots = k->ctx.roots,
                                 .deps = &k->deps},
                  "file_print_request",
                  "{'device_id': 'dev_lapse', 'title': 't', 'file_name': 'bracket', 'note': 'n', 'material': 'PLA', "
                  "'preset_family': 'elegoo-cc2', 'gcode_path': '%.*s', 'time_lapse': %s}",
                  STR_ARG(kit_path(k, "part.gcode")), time_lapse ? "true" : "false");
    CHECK_OK(c);
    Str id = text_at(&c.out, "request_id");
    if (ended) CHECK_OK(call(k, &k->ctx, "remove_from_queue", "{'request_id': '%.*s'}", STR_ARG(id)));
    return id;
}

static WorkPrinter *recorder(Kit *k) {
    WorkPrinter *p = work_printer_add(k->devices, S("dev_lapse"), S("Lapse"));
    p->base.profile.preset_family = S("elegoo-cc2");
    p->base.profile.time_lapse = true;
    p->has_time_lapse_support = true;
    return p;
}

static Call export(Kit *k, const ToolContext *ctx, Str id, Str folder) {
    return call(k, ctx, "export_time_lapse", "{'request_id': '%.*s', 'folder': '%.*s'}", STR_ARG(id), STR_ARG(folder));
}

TEST(saves_only_the_clip_of_the_given_print_and_never_replaces_a_file) {
    Kit *k = kit_new();
    WorkPrinter *p = recorder(k);
    ToolContext ctx = kit_ctx(k, MODE_PLAN, 1U << CAP_CAMERA);
    Str id = recorded_request(k, true, true);
    Call c = export(k, &ctx, id, k->workspace);
    CHECK_OK(c);
    CHECK_STR(text_at(&c.out, "status"), S("not_recorded"));
    p->time_lapse = TIME_LAPSE_RENDERING;
    Call rendering = export(k, &ctx, id, k->workspace);
    CHECK_STR(text_at(&rendering.out, "status"), S("rendering"));
    Str target = kit_path(k, "bracket-time-lapse.mp4");
    CHECK(!file_exists(target));
    p->time_lapse = TIME_LAPSE_READY;
    p->video = S("video");
    Call saved = export(k, &ctx, id, k->workspace);
    CHECK_OK(saved);
    CHECK_STR(text_at(&saved.out, "status"), S("saved"));
    CHECK_STR(text_at(&saved.out, "path"), target);
    CHECK_INT(number_at(&saved.out, "size_bytes"), 5);
    Str data;
    Err err = {};
    REQUIRE(file_read(k->a, target, 100, &data, &err));
    CHECK_STR(data, S("video"));
    CHECK_INT(p->asked.len, 3);
    CHECK(p->asked.len == 3 && str_eq(p->asked.items[2], S("bracket.gcode")));
    REQUIRE(file_write(k->a, target, S("mine"), 0644, &err));
    CHECK_REFUSED(export(k, &ctx, id, k->workspace), TOOL_INVALID, "was not replaced");
    REQUIRE(file_read(k->a, target, 100, &data, &err));
    CHECK_STR(data, S("mine"));
    kit_free(k);
}

TEST(refuses_a_print_nobody_asked_to_record_one_that_waits_and_a_folder_outside) {
    Kit *k = kit_new();
    WorkPrinter *p = recorder(k);
    ToolContext ctx = kit_ctx(k, MODE_PLAN, 1U << CAP_CAMERA);
    CHECK_REFUSED(export(k, &ctx, recorded_request(k, false, true), k->workspace), TOOL_INVALID, "`time_lapse`");
    CHECK_REFUSED(export(k, &ctx, recorded_request(k, true, false), k->workspace), TOOL_INVALID, "has not ended");
    CHECK_REFUSED(export(k, &ctx, recorded_request(k, true, true), S("/")), TOOL_INVALID, "outside the folders");
    CHECK_REFUSED(export(k, &ctx, S("preq_nope"), k->workspace), TOOL_INVALID, "preq_nope");
    CHECK_INT(p->asked.len, 0);
    kit_free(k);
}

// ---- slicing
// ----------------------------------------------------------------------------------------------------------

static Orca *slicer(Kit *k) {
    Str binary = path_join(k->a, k->dir, S("orca-slicer"));
    Err err = {};
    if (!file_write(k->a, binary, golden_read(k->a, "workers/orca/fake-orca.sh"), 0755, &err)) die("orca");
    chmod(str_c(k->a, binary), 0755);
    OrcaConfig config = {.binary = binary, .work_root = path_join(k->a, k->dir, S("work"))};
    k->deps.slicer = orca_new(k->blobs, &config);
    return k->deps.slicer;
}

static Call slice(Kit *k, Str path, const char *over) {
    return call(k, &k->ctx, "slice_model",
                "{'model_path': '%.*s', 'preset_family': 'elegoo-cc2', 'material': 'pla', 'quality': 'standard', "
                "'supports': true, 'overrides': {'sparse_infill_density': '15%%', 'wall_loops': 3}%s}",
                STR_ARG(path), over);
}

TEST(slices_stores_blobs_and_writes_the_gcode_next_to_the_model) {
    Kit *k = kit_new();
    Orca *orca = slicer(k);
    Str sub = kit_path(k, "sub");
    Err err = {};
    REQUIRE(make_dirs(k->a, sub, 0755, &err));
    REQUIRE(file_write(k->a, path_join(k->a, sub, S("arm.stl")), S("solid arm"), 0644, &err));
    Call c = slice(k, path_join(k->a, sub, S("arm.stl")), "");
    CHECK_OK(c);
    Str out = text_at(&c.out, "gcode_path");
    CHECK(str_ends(out, S("sub/arm.gcode")));
    Str gcode;
    REQUIRE(file_read(k->a, out, 1 << 20, &gcode, &err));
    CHECK(str_has(gcode, S("fake orca gcode")));
    Str sha = text_at(&c.out, "gcode.sha256");
    Json viewer = viewer_ref(k->a, "gcode", sha);
    CHECK(json_eq(json_get(&c.out, "viewer"), &viewer));
    CHECK_STR(text_at(&c.out, "summary.material"), S("PLA")); // the preset's spelling
    CHECK_STR(text_at(&c.out, "summary.supports"), S("yes"));
    CHECK_STR(text_at(&c.out, "summary.file"), S("arm.gcode"));
    CHECK_INT(number_at(&c.out, "summary.gcode_bytes"), gcode.len);
    CHECK(!json_bool(json_get(&c.out, "printer_preview"), true));
    CHECK(str_has(text_at(&c.out, "slicer_log_tail"), S("sliced")));
    CHECK(blob_exists(k->blobs, sha) && blob_exists(k->blobs, text_at(&c.out, "model.sha256")));
    orca_free(orca);
    kit_free(k);
}

TEST(rejects_paths_outside_the_project_folders_and_other_files_and_presets) {
    Kit *k = kit_new();
    Orca *orca = slicer(k);
    Err err = {};
    Str secret = path_join(k->a, k->dir, S("secret.stl"));
    REQUIRE(file_write(k->a, secret, S("solid"), 0644, &err));
    CHECK_REFUSED(slice(k, secret, ""), TOOL_INVALID, "outside the folders");
    CHECK_REFUSED(slice(k, str_fmt(k->a, "%.*s/../secret.stl", STR_ARG(k->workspace)), ""), TOOL_INVALID,
                  "outside the folders");
    Str link = kit_path(k, "link.stl");
    REQUIRE(symlink(str_c(k->a, secret), str_c(k->a, link)) == 0);
    CHECK_REFUSED(slice(k, link, ""), TOOL_INVALID, "outside");
    CHECK_REFUSED(slice(k, S("part.stl"), ""), TOOL_INVALID, "ABSOLUTE");
    CHECK(!file_exists(path_join(k->a, k->dir, S("secret.gcode"))));
    REQUIRE(file_write(k->a, kit_path(k, "notes.txt"), S("hi"), 0644, &err));
    CHECK_REFUSED(slice(k, kit_path(k, "notes.txt"), ""), TOOL_INVALID, "STL or 3MF");
    Str part = kit_path(k, "part.stl");
    CHECK_REFUSED(slice(k, part, ", 'preset_family': 'nope'"), TOOL_INVALID, "elegoo-cc2");
    CHECK_REFUSED(slice(k, part, ", 'material': 'unobtanium'"), TOOL_INVALID, "Available: PLA, PETG");
    REQUIRE(file_write(k->a, part, S("FAIL"), 0644, &err));
    Call failed = slice(k, part, "");
    CHECK_REFUSED(failed, TOOL_FAILED, "bad model");
    CHECK_REFUSED(failed, TOOL_FAILED, "Nothing was printed");
    CHECK(!file_exists(kit_path(k, "part.gcode.bak")));
    orca_free(orca);
    kit_free(k);
}

TEST(list_presets_returns_metadata_and_filters_by_query) {
    Kit *k = kit_new();
    Call all = call(k, &k->ctx, "list_presets", "{}");
    CHECK_OK(all);
    CHECK(number_at(&all.out, "count") > 1);
    Call hit = call(k, &k->ctx, "list_presets", "{'query': 'Centauri Carbon 2'}");
    CHECK_OK(hit);
    CHECK_INT(number_at(&hit.out, "count"), 1);
    CHECK_STR(text_at(&hit.out, "families.0.preset_family"), S("elegoo-cc2"));
    CHECK(number_at(&hit.out, "families.0.build_volume_mm.x") == 256);
    CHECK(number_at(&hit.out, "families.0.nozzle_diameter_mm") == (double)0.4F);
    Call miss = call(k, &k->ctx, "list_presets", "{'query': 'nonexistent'}");
    CHECK_INT(number_at(&miss.out, "count"), 0);
    CHECK_INT(json_len(json_get(&miss.out, "families")), 0);
    kit_free(k);
}

// ---- feedback
// ---------------------------------------------------------------------------------------------------------

static Str file_text(Kit *k, const char *name) {
    Str out = STR_NONE;
    Err err = {};
    if (!file_read(k->a, path_join(k->a, k->dir, str_from(name)), 1 << 20, &out, &err)) return STR_NONE;
    return out;
}

TEST(empty_and_oversized_feedback_is_refused_and_not_written) {
    Kit *k = kit_new();
    char long_title[130] = {}, long_details[4100] = {}, long_tool[110] = {};
    memset(long_title, 'x', 121);
    memset(long_details, 'x', 4001);
    memset(long_tool, 'x', 101);
    const Str bad[] = {
        S("'title': '  ', 'details': 'x'"),
        S("'title': 'x', 'details': ''"),
        str_fmt(k->a, "'title': '%s', 'details': 'x'", long_title),
        str_fmt(k->a, "'title': 'x', 'details': '%s'", long_details),
        str_fmt(k->a, "'title': 'x', 'details': 'x', 'tool': '%s'", long_tool),
    };
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        Call c = call(k, &k->ctx, "file_feedback", "{'kind': 'complaint', %.*s}", STR_ARG(bad[i]));
        CHECK(!c.ok && c.err.kind == TOOL_INVALID);
    }
    CHECK(!str_is_some(file_text(k, "feedback.jsonl")));
    kit_free(k);
}

TEST(each_feedback_appends_one_line_and_the_list_is_newest_first_and_short) {
    Kit *k = kit_new();
    ToolContext ask = kit_ctx(k, MODE_ASK, 0);
    Call empty = call(k, &ask, "list_feedback", "{}");
    CHECK_OK(empty);
    CHECK_STR(json_text(k->a, &empty.out), S("{\"total\":0,\"feedback\":[]}"));
    CHECK_OK(
        call(k, &ask, "file_feedback",
             "{'kind': 'complaint', 'title': ' Slicing is slow ', 'details': 'two\\nlines', 'tool': 'slice_model', "
             "'thread_id': ' '}"));
    Buf umlauts = {};
    for (int i = 0; i < 400; i++) buf_str(&umlauts, S("ü"));
    Str long_details = buf_take(&umlauts, k->a);
    Call second = call(k, &ask, "file_feedback", "{'kind': 'feature_request', 'title': 'new', 'details': '%.*s'}",
                       STR_ARG(long_details));
    CHECK_OK(second);
    Str text = file_text(k, "feedback.jsonl"), rest = text, line;
    Json lines[2] = {};
    size_t n = 0;
    Err err = {};
    for (; str_next_line(&rest, &line); n++)
        if (n < 2) CHECK(json_parse(k->a, line, &lines[n], &err));
    CHECK_INT(n, 2);
    CHECK_STR(text_at(&lines[0], "title"), S("Slicing is slow"));
    CHECK_STR(text_at(&lines[0], "details"), S("two\nlines"));
    CHECK_STR(text_at(&lines[0], "server_version"), S(PHYSICAL_VERSION));
    CHECK(!json_get(&lines[0], "thread_id") && !json_get(&lines[1], "tool"));
    CHECK_STR(text_at(&lines[1], "id"), text_at(&second.out, "feedback_id"));

    REQUIRE(file_append(k->a, path_join(k->a, k->dir, S("feedback.jsonl")), S("a note by hand\n\xff\n"), &err));
    Call list = call(k, &ask, "list_feedback", "{}");
    CHECK_OK(list);
    CHECK_INT(number_at(&list.out, "total"), 2);
    CHECK_STR(text_at(&list.out, "feedback.0.title"), S("new"));
    CHECK_STR(text_at(&list.out, "feedback.0.details"), str_fmt(k->a, "%.*s…", 600, long_details.ptr));
    CHECK_STR(text_at(&list.out, "feedback.1.details"), S("two\nlines"));
    kit_free(k);
}

// ---- memory
// -----------------------------------------------------------------------------------------------------------

TEST(observations_are_shared_per_project_and_machine_wide) {
    Kit *k = kit_new();
    ToolContext ask = kit_ctx(k, MODE_ASK, 0);
    Str other = kit_path(k, "other");
    Err err = {};
    REQUIRE(make_dirs(k->a, other, 0755, &err));
    CHECK_OK(call(k, &ask, "record_observation", "{'kind': 'printer', 'text': 'The bed runs 5 C cold.'}"));
    CHECK_OK(call(k, &ask, "record_observation",
                  "{'kind': 'print', 'text': ' Hook v1 came out fine. ', 'project': '%.*s/'}", STR_ARG(k->workspace)));
    CHECK_OK(call(k, &ask, "record_observation",
                  "{'kind': 'object', 'text': 'Shelf bracket sits in the hall.', 'project': '%.*s'}", STR_ARG(other)));
    Call mine = call(k, &ask, "recall_observations", "{'project': '%.*s'}", STR_ARG(k->workspace));
    CHECK_OK(mine);
    CHECK_INT(number_at(&mine.out, "matching"), 2);
    CHECK_STR(text_at(&mine.out, "observations.0.text"), S("Hook v1 came out fine."));
    CHECK_STR(text_at(&mine.out, "observations.0.scope"), S("project"));
    CHECK(!json_path(&mine.out, "observations.0.project"));
    CHECK_STR(text_at(&mine.out, "observations.1.scope"), S("machine"));
    CHECK_STR(text_at(&mine.out, "observations.1.by"), S("agent"));
    Call all = call(k, &ask, "recall_observations", "{}");
    CHECK_INT(number_at(&all.out, "matching"), 3);
    CHECK(str_ends(text_at(&all.out, "observations.0.project"), S("/other")));
    Call found = call(k, &ask, "recall_observations", "{'query': 'BED  cold', 'kind': 'printer', 'limit': 1}");
    CHECK_INT(number_at(&found.out, "matching"), 1);
    CHECK_STR(text_at(&found.out, "observations.0.kind"), S("printer"));
    CHECK_OK(call(k, &ask, "record_observation", "{'kind': 'other', 'text': 'Größe: ÜBER 5 mm'}"));
    Call umlaut = call(k, &ask, "recall_observations", "{'query': 'über GRÖße'}");
    CHECK_INT(number_at(&umlaut.out, "matching"), 1);
    kit_free(k);
}

TEST(bad_observations_are_refused_and_not_written) {
    Kit *k = kit_new();
    char long_text[520] = {};
    memset(long_text, 'x', 501);
    const Str bad[] = {
        S("'kind': 'print', 'text': '   '"),
        str_fmt(k->a, "'kind': 'print', 'text': '%s'", long_text),
        S("'kind': 'weather', 'text': 'x'"),
        S("'kind': 'print', 'text': 'x', 'project': 'relative/path'"),
        S("'kind': 'print', 'text': 'x', 'project': '/'"),
        str_fmt(k->a, "'kind': 'print', 'text': 'x', 'project': '%.*s'", STR_ARG(kit_path(k, "part.stl"))),
        S("'kind': 'print', 'text': 'x', 'print_request_id': 'abc'"),
    };
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        Call c = call(k, &k->ctx, "record_observation", "{%.*s}", STR_ARG(bad[i]));
        CHECK(!c.ok && c.err.kind == TOOL_INVALID);
    }
    CHECK(!str_is_some(file_text(k, "observations.jsonl")));
    kit_free(k);
}

TEST(an_outcome_for_a_print_goes_to_the_print_log_when_it_is_on) {
    Kit *k = kit_new();
    const char *const outcome = "{'kind': 'print', 'text': 'Hook fits.', 'print_request_id': 'preq_1'}";
    CHECK_OK(call(k, &k->ctx, "record_observation", "%s", outcome)); // off: nothing is written
    CHECK(!str_is_some(file_text(k, "print-log.jsonl")));
    k->deps.print_log = print_log_new(path_join(k->a, k->dir, S("print-log.jsonl")), STR_NONE);
    CHECK_OK(call(k, &k->ctx, "record_observation", "%s", outcome));
    CHECK_OK(call(k, &k->ctx, "record_observation", "{'kind': 'filament', 'text': 'The black PETG strings.'}"));
    PrintLogEntryList lines = {};
    Err err = {};
    REQUIRE(print_log_read(k->deps.print_log, k->a, &lines, &err));
    CHECK_INT(lines.len, 1); // only the observation that names a print
    if (lines.len == 1) {
        CHECK_INT(lines.items[0].kind, LOG_OUTCOME);
        CHECK_STR(lines.items[0].outcome.request_id, S("preq_1"));
        CHECK_INT(lines.items[0].outcome.by, BY_AGENT);
    }
    print_log_free(k->deps.print_log);

    // A folder where the file should be: appending fails, after the observation is saved.
    Str blocked = kit_path(k, "blocked-log");
    REQUIRE(make_dirs(k->a, blocked, 0755, &err));
    k->deps.print_log = print_log_new(blocked, STR_NONE);
    Call c = call(k, &k->ctx, "record_observation", "%s", outcome);
    CHECK_OK(c);
    CHECK(json_bool(json_get(&c.out, "ok"), false));
    CHECK(str_has(text_at(&c.out, "warning"), S("Do not record it again")));
    print_log_free(k->deps.print_log);
    kit_free(k);
}

// Whatever an agent sends, every tool answers or refuses: the sanitizers watch.
TEST(cut_and_mutated_inputs_are_refused_or_answered) {
    Kit *k = kit_new();
    Orca *orca = slicer(k);
    static const char *const NAMES[] = {
        "list_devices",  "printer_status",     "printer_snapshot",   "list_filament",    "export_time_lapse",
        "queue_status",  "file_print_request", "start_print",        "unschedule_print", "cancel_print",
        "reorder_queue", "remove_from_queue",  "list_presets",       "slice_model",      "add_spool",
        "load_spool",    "set_spool_weight",   "spool_history",      "remove_spool",     "file_feedback",
        "list_feedback", "record_observation", "recall_observations"};
    static const char *const VALUES[] = {
        "null",       "true", "0",      "-1", "1e308",        "\"\"",   "\" \"",
        "\"/\"",      "[]",   "[null]", "{}", "\"\\u0000x\"", "\"é…\"", "18446744073709551615",
        "{\"a\":[1]}"};
    static const char *const KEYS[] = {"device_id",  "request_id", "folder",        "title",        "file_name",
                                       "note",       "material",   "preset_family", "gcode_sha256", "gcode_path",
                                       "model_path", "settings",   "spool_id",      "time_lapse",   "bed_clear",
                                       "not_before", "order",      "query",         "quality",      "overrides",
                                       "initial_g",  "color",      "remaining_g",   "text",         "kind",
                                       "details",    "project",    "limit",         "thread_id",    "filament_loaded"};
    ToolRegistry *r = registry(k);
    ToolContext ctx = kit_ctx(k, MODE_PLAN, (1U << CAP_START_PRINT) | (1U << CAP_CAMERA));
    uint32_t seed = 1;
    for (int round = 0; round < 4000; round++) {
        Arena *a = arena_new();
        Json input = json_obj();
        for (int i = 0; i < 6; i++) {
            seed = seed * 1103515245 + 12345;
            Json value;
            Err err = {};
            if (json_parse(a, str_from(VALUES[(seed >> 8) % COUNT_OF(VALUES)]), &value, &err))
                json_set(a, &input, KEYS[(seed >> 16) % COUNT_OF(KEYS)], value);
        }
        Json out;
        Err err = {};
        tools_invoke(r, &ctx, a, str_from(NAMES[(size_t)round % COUNT_OF(NAMES)]), &input, &out, &err);
        arena_free(a);
    }
    test_checks++;
    CHECK_INT(starts(k), 0);
    tools_free(r);
    orca_free(orca);
    kit_free(k);
}

TEST_MAIN
