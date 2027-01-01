// The print log: the lines it writes are the Rust server's, and nothing it writes can leave its folder.
#include "test.h"
#include "tools/internal.h"

#include <sys/stat.h>

static const PrintRequest *request(Arena *a, const char *id, const char *title) {
    PrintRequest *r = NEW(a, PrintRequest);
    *r = (PrintRequest){
        .id = str_from(id),
        .device_id = S("dev_cc2"),
        .title = str_from(title),
        .note = S(""),
        .summary = {.weight_g = 12.5F,
                    .time_s = 1800,
                    .layers = 120,
                    .material = S("PETG"),
                    .nozzle_c = 240,
                    .bed_c = 80,
                    .preset_family = S("elegoo-cc2"),
                    .size_mm = {true, {40, 20, 12.5F}}},
        .state = PRINT_DONE,
    };
    strmap_set(a, &r->summary.settings, S("infill"), S("20"));
    return r;
}

static const DeviceInfo device = {.id = S("dev_cc2"),
                                  .kind = DEVICE_PRINTER,
                                  .driver = S("elegoo-cc2"),
                                  .name = S("Centauri Carbon 2"),
                                  .model = S("Elegoo Centauri Carbon 2")};

static PrintLogEntry print_entry(Arena *a, const char *id, PrintOutcome outcome) {
    PrintLogEntry e = {.kind = LOG_PRINT};
    print_record_init(a, &e.print, request(a, id, "Hook v3"), outcome, STR_NONE, &device, nullptr, 1000);
    return e;
}

static PrintLogEntry outcome_entry(Arena *a, const char *id, const char *text) {
    PrintLogEntry e = {.kind = LOG_OUTCOME};
    outcome_record_init(a, &e.outcome, str_from(id), str_from(text), 2000);
    return e;
}

static void append(PrintLog *l, Arena *a, PrintLogEntry e) {
    Err err = {};
    if (!print_log_append(l, a, &e, &err)) die("%.*s", STR_ARG(err.msg));
}

static PrintLogEntryList read_log(PrintLog *l, Arena *a) {
    PrintLogEntryList out = {};
    Err err = {};
    if (!print_log_read(l, a, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

static Str text_of(Arena *a, Str path) {
    Str out = S("");
    Err err = {};
    if (!file_read(a, path, SIZE_MAX, &out, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
    return out;
}

// The one entry of a folder.
static Str only_entry(Arena *a, Str dir) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, dir, &names, &err) || names.len != 1) {
        CHECK_FAILED("want one entry in %.*s, got %zu", STR_ARG(dir), names.len);
        return S("");
    }
    return path_join(a, dir, names.items[0]);
}

#define PRINT_LINE                                                                                                     \
    "{\"kind\":\"print\",\"at\":\"2026-12-20T15:00:00+01:00\",\"request_id\":\"preq_1\",\"title\":\"Test cube\","      \
    "\"outcome\":\"done\",\"reason\":null,\"printer\":{\"device_id\":\"dev_mock\",\"name\":\"Mock\",\"model\":"        \
    "\"Mock Printer\"},\"filament\":{\"material\":\"PLA\",\"color\":\"black\",\"brand\":null,\"diameter_mm\":1.75,"    \
    "\"spool_id\":\"spool_1\"},\"preset\":{\"family\":\"mock\",\"printer\":null,\"process\":null,\"filament\":null},"  \
    "\"settings_changed\":{},\"weight_g\":1.1007397,\"used_g\":1.1007397,\"print_time_s\":{\"estimated\":252,"         \
    "\"actual\":null},\"size_mm\":[20.0,20.0,3.8],\"layers\":20,\"nozzle_c\":210.0,\"bed_c\":60.0}"
#define OUTCOME_LINE                                                                                                   \
    "{\"kind\":\"outcome\",\"at\":\"2026-12-20T15:01:00+01:00\",\"request_id\":\"preq_1\",\"text\":\"Came out "        \
    "fine\",\"by\":\"agent\"}"
#define SUMMARY_LINE                                                                                                   \
    "{\"kind\":\"summary\",\"at\":\"2026-12-20T15:02:00+01:00\",\"request_id\":\"preq_1\",\"model_asked\":\"haiku\","  \
    "\"came_out\":\"flawed\",\"person_said\":\"a bit small\",\"measurements\":[{\"what\":\"width\",\"designed_mm\":"   \
    "20.0,\"measured_mm\":19.87,\"difference_mm\":-0.129999999999999,\"with\":\"calipers\"},{\"what\":\"height\","     \
    "\"designed_mm\":null,\"measured_mm\":4.0,\"difference_mm\":null,\"with\":null}],\"text\":\"PLA cube, 20 "         \
    "layers.\"}"

// The golden transcript `print_done` records this print's print.md.
TEST(lines_are_read_and_written_as_the_rust_server_did_and_print_md_is_the_golden_one) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "print-log-"), file = path_join(a, dir, S("print-log.jsonl"));
    Str folder = path_join(a, dir, S("prints"));
    PrintLog *log = print_log_new(file, folder);
    static const char *const lines[] = {PRINT_LINE, SUMMARY_LINE, OUTCOME_LINE};
    Buf want = {};
    for (size_t i = 0; i < COUNT_OF(lines); i++) {
        PrintLogEntry e = {};
        Err err = {};
        if (!type_parse(a, &T_PRINT_LOG_ENTRY, str_from(lines[i]), &e, &err)) die("%.*s", STR_ARG(err.msg));
        append(log, a, e);
        buf_fmt(&want, "%s\n", lines[i]);
    }
    CHECK_STR(text_of(a, file), buf_take(&want, a));

    Json steps;
    Err err = {};
    if (!json_parse(a, golden_read(a, "server/transcripts/print_done.json"), &steps, &err))
        die("%.*s", STR_ARG(err.msg));
    Str md = STR_NONE;
    for (size_t i = 0; i < json_len(&steps); i++)
        if (json_get(json_at(&steps, i), "print_md")) md = json_str(json_get(json_at(&steps, i), "print_md"));
    REQUIRE(str_is_some(md));
    md = str_replace(a, md, S("<preq-1>"), S("preq_1"));
    md = str_replace(a, md, S("Ended:** <TIME>"), S("Ended:** 2026-12-20T15:00:00+01:00"));
    md = str_replace(a, md, S("Summary (<TIME>"), S("Summary (2026-12-20T15:02:00+01:00"));
    md = str_replace(a, md, S("(<TIME>)"), S("(2026-12-20T15:01:00+01:00)"));
    Str made = only_entry(a, folder);
    CHECK_STR(text_of(a, path_join(a, made, S("print.md"))), md);
    CHECK(str_ends(made, S("_test-cube_preq_1")));
    print_log_free(log);
    remove_tree(a, dir, &(Err){});
    arena_free(a);
}

TEST(a_print_line_says_only_what_the_server_knows) {
    Arena *a = arena_new();
    PrintRecord r;
    print_record_init(a, &r, request(a, "preq_1", "Hook"), OUTCOME_FAILED, S("nozzle clog"), nullptr, nullptr, 0);
    CHECK_STR(r.printer.device_id, S("dev_cc2"));
    CHECK(!str_is_some(r.printer.name) && !str_is_some(r.printer.model));
    CHECK(!str_is_some(r.filament.color) && !str_is_some(r.filament.brand) && !r.filament.diameter_mm.has);
    CHECK(!str_is_some(r.filament.spool_id));
    CHECK_STR(r.filament.material, S("PETG"));
    CHECK(!str_is_some(r.preset.printer));
    CHECK_STR(r.preset.family, S("elegoo-cc2"));
    CHECK_INT(r.print_time_s.estimated, 1800);
    CHECK(!r.print_time_s.actual.has && !r.used_g.has);
    CHECK_STR(r.reason, S("nozzle clog"));
    PrintOutcome o;
    CHECK(print_outcome_of(PRINT_CANCELLED, &o) && o == OUTCOME_CANCELLED);
    CHECK(!print_outcome_of(PRINT_RUNNING, &o));
    CHECK(strcmp(came_out_label(CAME_OUT_NOT_SAID), "not said") == 0);

    Spool spool = {
        .id = S("spool_1"), .material = S("PETG"), .color = S("black"), .brand = S("Acme"), .diameter_mm = 1.75F};
    PrintRequest req = *request(a, "preq_2", "Bracket");
    req.spool_id = S("spool_1");
    print_record_init(a, &r, &req, OUTCOME_DONE, STR_NONE, &device, &spool, 0);
    CHECK_STR(r.printer.name, S("Centauri Carbon 2"));
    CHECK_STR(r.filament.color, S("black"));
    CHECK_STR(r.filament.brand, S("Acme"));
    CHECK_STR(r.filament.spool_id, S("spool_1"));
    arena_free(a);
}

TEST(lines_round_trip_and_join_per_print) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "print-log-"), file = path_join(a, dir, S("print-log.jsonl"));
    PrintLog *log = print_log_new(file, STR_NONE);
    CHECK_INT(read_log(log, a).len, 0);
    CHECK(!file_exists(file));

    append(log, a, print_entry(a, "preq_a", OUTCOME_DONE));
    append(log, a, outcome_entry(a, "preq_a", "Fits the drawer, the clip holds."));
    append(log, a, print_entry(a, "preq_b", OUTCOME_CANCELLED));
    append(log, a, outcome_entry(a, "preq_c", "Printed before the log was on."));
    // A line written by hand is skipped, not fatal.
    Err err = {};
    CHECK(file_append(a, file, S("a note by hand\n{\"kind\":\"weather\"}\n"), &err));
    append(log, a, outcome_entry(a, "preq_a", "Second look: the clip cracked."));

    PrintLogEntryList back = read_log(log, a);
    CHECK_INT(back.len, 5);
    CHECK(type_eq(&T_PRINT_LOG_ENTRY, &back.items[0], &(PrintLogEntry){}) == false);
    PrintLogEntry first = print_entry(a, "preq_a", OUTCOME_DONE);
    CHECK(type_eq(&T_PRINT_LOG_ENTRY, &back.items[0], &first));

    JoinedPrintList j = {};
    CHECK(print_log_joined(log, a, &j, &err));
    REQUIRE(j.len == 3);
    CHECK_STR(j.items[0].request_id, S("preq_a"));
    CHECK_STR(j.items[1].request_id, S("preq_c"));
    CHECK_STR(j.items[2].request_id, S("preq_b"));
    CHECK(j.items[0].print != nullptr);
    CHECK_INT(j.items[0].outcomes.len, 2);
    CHECK_STR(j.items[0].outcomes.items[0].text, S("Fits the drawer, the clip holds."));
    CHECK_INT(j.items[0].outcomes.items[0].by, BY_AGENT);
    CHECK(j.items[1].print == nullptr);
    CHECK_INT(j.items[2].print->outcome, OUTCOME_CANCELLED);
    CHECK_INT(j.items[2].outcomes.len, 0);
    CHECK(str_starts(type_to_text(a, &T_JOINED_PRINT, &j.items[1]),
                     S("{\"request_id\":\"preq_c\",\"print\":null,\"outcomes\":[{\"at\":")));
    CHECK(print_log_folder(log).ptr == nullptr);
    print_log_free(log);
    remove_tree(a, dir, &(Err){});
    arena_free(a);
}

TEST(each_print_gets_a_private_folder_with_markdown_and_photos) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "print-log-"), folder = path_join(a, dir, S("prints"));
    PrintLog *log = print_log_new(path_join(a, dir, S("print-log.jsonl")), folder);
    const PrintRequest *req = request(a, "preq_a", "Hook v3");
    CHECK(!str_is_some(print_log_photos_dir(log, a, S("preq_a"))));
    CHECK(!dir_exists(folder));

    Err err = {};
    CHECK(print_log_save_photo(log, a, req, 1000, S("one"), &err));
    append(log, a, print_entry(a, "preq_a", OUTCOME_DONE));
    CHECK(print_log_save_after_photo(log, a, req, S("two"), &err));
    Str made = only_entry(a, folder), md = path_join(a, made, S("print.md"));
    CHECK(file_append(a, md, S("My own note.\n\n"), &err));
    append(log, a, outcome_entry(a, "preq_a", "Fits,\n# the clip holds."));

    CHECK_STR(only_entry(a, folder), made);
    CHECK(str_ends(made, S("_hook-v3_preq_a")));
    Str text = text_of(a, md);
    CHECK(str_starts(text, S("# Hook v3\n\n- **Result:** finished\n")));
    CHECK(str_has(text, S("- **Size:** 40.0 x 20.0 x 12.5 mm")));
    CHECK(str_has(text, S("![After the print](photos/after-print.jpg)")));
    CHECK(str_has(text, S("My own note.")));
    CHECK(str_ends(text, S("Fits, # the clip holds.\n\n")));

    Str photos = print_log_photos_dir(log, a, S("preq_a"));
    StrList names = {};
    CHECK(list_dir(a, photos, &names, &err));
    CHECK_INT(names.len, 2);
    CHECK_STR(text_of(a, path_join(a, photos, S(AFTER_PRINT_PHOTO))), S("two"));
    CHECK_STR(text_of(a, path_join(a, made, S(".gitignore"))), S("*\n"));
    const Str private[] = {folder, made, photos};
    for (size_t i = 0; i < COUNT_OF(private); i++) {
        struct stat st;
        CHECK(stat(str_c(a, private[i]), &st) == 0 && (st.st_mode & 077) == 0);
    }
    Str again;
    CHECK(print_log_make_photos_dir(log, a, req, &again, &err));
    CHECK_STR(again, photos);
    print_log_free(log);
    remove_tree(a, dir, &(Err){});
    arena_free(a);
}

TEST(an_id_an_agent_made_up_cannot_leave_the_folder) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "print-log-"), folder = path_join(a, dir, S("prints"));
    PrintLog *log = print_log_new(path_join(a, dir, S("print-log.jsonl")), folder);
    append(log, a, outcome_entry(a, "preq_/../../../escaped", "Good."));
    Str made = only_entry(a, folder);
    CHECK(file_exists(path_join(a, made, S("print.md"))));
    StrList top = {};
    Err err = {};
    CHECK(list_dir(a, dir, &top, &err));
    CHECK_INT(top.len, 2);
    print_log_free(log);
    remove_tree(a, dir, &(Err){});
    arena_free(a);
}

TEST(a_print_line_from_before_the_gcode_fields_still_reads) {
    Arena *a = arena_new();
    Str old = str_replace(a, S(PRINT_LINE), S(",\"layers\":20,\"nozzle_c\":210.0,\"bed_c\":60.0"), S(""));
    PrintLogEntry e = {};
    Err err = {};
    REQUIRE(type_parse(a, &T_PRINT_LOG_ENTRY, old, &e, &err));
    CHECK(!e.print.layers.has && !e.print.nozzle_c.has && !e.print.bed_c.has);
    arena_free(a);
}

// Lines of the file come from outside: cut and damaged ones are skipped, never a crash.
TEST(damaged_lines_are_survived) {
    static const char *const lines[] = {PRINT_LINE, SUMMARY_LINE, OUTCOME_LINE};
    Arena *a = arena_new();
    uint32_t seed = 1;
    for (size_t i = 0; i < COUNT_OF(lines); i++) {
        size_t len = strlen(lines[i]);
        for (size_t cut = 0; cut < len; cut++) {
            PrintLogEntry e = {};
            CHECK(!type_parse(a, &T_PRINT_LOG_ENTRY, (Str){lines[i], cut}, &e, &(Err){}));
        }
        for (int round = 0; round < 3000; round++) {
            char *copy = str_c(a, str_from(lines[i]));
            for (int n = 0; n < 3; n++) {
                seed = seed * 1103515245 + 12345;
                size_t at = (seed >> 8) % len;
                seed = seed * 1103515245 + 12345;
                copy[at] = (char)(seed >> 16);
            }
            PrintLogEntry e = {};
            if (type_parse(a, &T_PRINT_LOG_ENTRY, (Str){copy, len}, &e, &(Err){}))
                (void)type_to_text(a, &T_PRINT_LOG_ENTRY, &e);
            arena_reset(a);
        }
    }
    arena_free(a);
}

TEST_MAIN
