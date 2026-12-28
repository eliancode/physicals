// `record_print_summary`: the golden transcript's calls and the Rust tests.
#include "tools/_build_replay.h"

typedef struct Summary {
    Kit *k;
    ToolRegistry *r;
    Str id; // a print that ended and is in the log
} Summary;

static Summary summaries_on(void) {
    Summary s = {.k = kit_new()};
    Arena *a = s.k->a;
    s.k->deps.print_log = print_log_new(path_join(a, s.k->dir, S("print-log.jsonl")), STR_NONE);
    s.k->deps.agent_summary_model = S("haiku");
    s.r = tools_new();
    add_summary_tools(s.r, &s.k->deps);
    PrintRequest request = kit_file(s.k, "Hook");
    s.id = request.id;
    PrintLogEntry entry = {.kind = LOG_PRINT};
    print_record_init(a, &entry.print, &request, OUTCOME_DONE, STR_NONE, nullptr, nullptr, 1000);
    Err err = {};
    if (!print_log_append(s.k->deps.print_log, a, &entry, &err)) die("%.*s", STR_ARG(err.msg));
    return s;
}

static void summaries_off(Summary *s) {
    tools_free(s->r);
    print_log_free(s->k->deps.print_log);
    kit_free(s->k);
}

static JoinedPrintList joined(Summary *s) {
    JoinedPrintList out = {};
    Err err = {};
    if (!print_log_joined(s->k->deps.print_log, s->k->a, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

TEST(without_the_flag_or_the_log_the_tool_does_not_exist) {
    Kit *k = kit_new();
    ToolRegistry *r = tools_new();
    k->deps.print_log = print_log_new(path_join(k->a, k->dir, S("log")), STR_NONE);
    add_summary_tools(r, &k->deps);
    CHECK(tools_get(r, S("record_print_summary")) == nullptr);
    print_log_free(k->deps.print_log);
    k->deps.print_log = nullptr;
    k->deps.agent_summary_model = S("haiku");
    add_summary_tools(r, &k->deps);
    CHECK(tools_get(r, S("record_print_summary")) == nullptr);
    tools_free(r);
    kit_free(k);
}

TEST(the_golden_transcript) {
    Summary s = summaries_on();
    BuildReplay replay = {.registry = s.r, .kit = s.k};
    strmap_set(s.k->a, &replay.names, S("<preq-1>"), s.id);
    CHECK_INT(build_replay(&replay, "print_done"), 11);
    CHECK_INT(joined(&s).items[0].summaries.len, 1);
    summaries_off(&s);
}

TEST(a_summary_keeps_the_numbers_and_works_out_the_differences) {
    Summary s = summaries_on();
    Arena *a = s.k->a;
    Json input = build_json(a, "{\"came_out\":\"flawed\",\"person_said\":\" Fits, but the hole is tight. \","
                               "\"measurements\":[{\"what\":\"hole diameter\",\"designed_mm\":6.0,\"measured_mm\":5.7,"
                               "\"with\":\"calipers\"},{\"what\":\"height\",\"measured_mm\":12.4}],"
                               "\"text\":\"PETG at 240 °C. The hole came out 0.3 mm small.\"}");
    json_set(a, &input, "print_request_id", json_from_str(s.id));
    Str error;
    ToolContext ask = kit_ctx(s.k, MODE_ASK, 0);
    Json out = build_call(s.k, s.r, &ask, "record_print_summary", &input, &error);
    CHECK_STR(error, STR_NONE);
    CHECK_STR(json_text(a, json_get(&out, "differences")), S("[{\"what\":\"hole diameter\",\"difference_mm\":-0.3}]"));
    JoinedPrintList list = joined(&s);
    const SummaryRecord *m = &list.items[0].summaries.items[0];
    CHECK_STR(m->model_asked, S("haiku"));
    CHECK_INT(m->came_out, CAME_OUT_FLAWED);
    CHECK_STR(m->person_said, S("Fits, but the hole is tight."));
    CHECK(!m->measurements.items[1].difference_mm.has);
    CHECK(!str_is_some(m->measurements.items[1].with));
    summaries_off(&s);
}

TEST_MAIN
