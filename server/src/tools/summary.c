// `record_print_summary`: one print's data from G-code to the real part, written by the agent's cheapest model.
//
// Only registered when the person set `[print_log] agent_summary = true` (and the print log is on), so without it the
// tool does not exist and costs no tokens. Like `record_observation` it only adds to a file of the server's own, so it
// is open in every mode and never asks.
//
// The G-code side of a summary is not written by the model: it is the print's own `print` line. The model adds what the
// server cannot see: what the person said and the measurements. The tool keeps those as structured fields, so there is
// no place for advice, and works out every difference itself.
#include "tools/internal.h"

#include <math.h>

#define MAX_TEXT_CHARS 800
#define MAX_SAID_CHARS 500
#define MAX_NAME_CHARS 100
#define MAX_MEASUREMENTS 20
// The largest size a printer in this world makes is well under this; a bigger number is a unit mistake.
#define MAX_MM 5000

static const EnumName came_out_enum[] = {{CAME_OUT_GOOD, "good"},
                                         {CAME_OUT_FLAWED, "flawed"},
                                         {CAME_OUT_UNUSABLE, "unusable"},
                                         {CAME_OUT_NOT_SAID, "not_said"},
                                         {0, nullptr}};
static const Type came_out_type = TYPE_ENUM(CameOut, came_out_enum);

typedef struct MeasurementInput {
    Str what;
    OptF64 designed_mm;
    double measured_mm;
    Str with;
} MeasurementInput;
static const Field measurement_fields[] = {
    FIELD(MeasurementInput, what, T_STR), FIELD(MeasurementInput, designed_mm, T_OPT_F64),
    FIELD(MeasurementInput, measured_mm, T_F64), FIELD(MeasurementInput, with, T_OPT_STR), FIELDS_END};
static const Type measurement_type = {.kind = K_STRUCT,
                                      .name = "MeasurementInput",
                                      .size = sizeof(MeasurementInput),
                                      .fields = measurement_fields,
                                      .deny_unknown = true};
static const Type measurement_list = TYPE_LIST(measurement_type);

typedef struct SummaryInput {
    Str print_request_id;
    CameOut came_out;
    Str person_said;
    LIST(MeasurementInput) measurements;
    Str text;
} SummaryInput;
static const Field summary_fields[] = {FIELD(SummaryInput, print_request_id, T_STR),
                                       FIELD(SummaryInput, came_out, came_out_type),
                                       FIELD(SummaryInput, person_said, T_OPT_STR),
                                       FIELD_F(SummaryInput, measurements, measurement_list, F_DEFAULT),
                                       FIELD(SummaryInput, text, T_STR),
                                       FIELDS_END};
static const Type summary_input = {
    .kind = K_STRUCT, .name = "Input", .size = sizeof(SummaryInput), .fields = summary_fields, .deny_unknown = true};

static bool within(Arena *a, const char *field, Str text, size_t max, Str *out, Err *err) {
    Str t = str_trim(text);
    size_t len = utf8_count(t);
    if (len > max)
        return fail(a, err, TOOL_INVALID,
                    "`%s` is %zu characters; the limit is %zu. Shorten it and call the tool again.", field, len, max);
    *out = t;
    return true;
}

static bool millimetres(Arena *a, const char *field, double v, Err *err) {
    if (isfinite(v) && v > 0 && v <= MAX_MM) return true;
    Buf number = {};
    buf_f64(&number, v);
    Str text = buf_take(&number, a);
    return fail(a, err, TOOL_INVALID, "`%s` is %.*s; give millimetres, above 0 and at most %d.", field, STR_ARG(text),
                MAX_MM);
}

static bool record_print_summary(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    const ToolDeps *d = ctx->deps;
    SummaryInput in = {};
    if (!tool_input(a, "record_print_summary", &summary_input, input, &in, err)) return false;
    Str id = str_trim(in.print_request_id);
    if (!str_starts(id, S(PRINT_REQUEST_PREFIX)))
        return fail(a, err, TOOL_INVALID,
                    "`print_request_id` `%.*s` is not a print request id; they start with `" PRINT_REQUEST_PREFIX "`.",
                    STR_ARG(id));
    Str text = {}, said = {};
    if (!within(a, "text", in.text, MAX_TEXT_CHARS, &text, err)) return false;
    if (!text.len) return fail(a, err, TOOL_INVALID, "`text` must not be empty.");
    Str given = str_is_some(in.person_said) ? in.person_said : S("");
    if (!within(a, "person_said", given, MAX_SAID_CHARS, &said, err)) return false;
    if (!said.len) said = STR_NONE;
    if (in.measurements.len > MAX_MEASUREMENTS)
        return fail(a, err, TOOL_INVALID, "At most %d measurements per summary.", MAX_MEASUREMENTS);

    MeasurementList measurements = {};
    list_for(MeasurementInput, m, &in.measurements) {
        Measurement row = {.measured_mm = m->measured_mm, .designed_mm = m->designed_mm};
        if (!within(a, "measurements.what", m->what, MAX_NAME_CHARS, &row.what, err)) return false;
        if (!row.what.len) return fail(a, err, TOOL_INVALID, "Each measurement needs `what` it measured.");
        if (!millimetres(a, "measurements.measured_mm", m->measured_mm, err)) return false;
        if (m->designed_mm.has) {
            if (!millimetres(a, "measurements.designed_mm", m->designed_mm.v, err)) return false;
            row.difference_mm = SOME(OptF64, m->measured_mm - m->designed_mm.v);
        }
        Str with = str_is_some(m->with) ? m->with : S("");
        if (!within(a, "measurements.with", with, MAX_NAME_CHARS, &row.with, err)) return false;
        if (!row.with.len) row.with = STR_NONE;
        list_push(a, &measurements, row);
    }

    // A summary without the print's own line would have no G-code side, which is what it is for.
    JoinedPrintList joined = {};
    Err e = {};
    if (!print_log_joined(d->print_log, a, &joined, &e))
        return fail(a, err, TOOL_FAILED, "Reading the print log: %.*s", STR_ARG(e.msg));
    bool known = false;
    list_for(JoinedPrint, j, &joined) known |= j->print && str_eq(j->request_id, id);
    if (!known)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is not in the print log: it has not ended yet, or the log was off when it did. Nothing was "
                    "recorded.",
                    STR_ARG(id));

    Json differences = json_arr();
    list_for(Measurement, m, &measurements) {
        if (!m->difference_mm.has) continue;
        Json row = json_obj();
        json_set(a, &row, "what", json_from_str(m->what));
        json_set(a, &row, "difference_mm", json_from_f64(round(m->difference_mm.v * 1000.0) / 1000.0));
        json_push(a, &differences, row);
    }
    PrintLogEntry entry = {.kind = LOG_SUMMARY,
                           .summary = {.at = local_time_text(a, now_ms()),
                                       .request_id = id,
                                       .model_asked = d->agent_summary_model,
                                       .came_out = in.came_out,
                                       .person_said = said,
                                       .measurements = measurements,
                                       .text = text}};
    if (!print_log_append(d->print_log, a, &entry, &e))
        return fail(a, err, TOOL_FAILED, "Saving the summary: %.*s", STR_ARG(e.msg));
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "differences", differences);
    json_set(a, out, "message", json_lit("Recorded. Do not write another summary for this print."));
    return true;
}

void add_summary_tools(ToolRegistry *r, const ToolDeps *d) {
    if (!d->print_log || !str_is_some(d->agent_summary_model)) return;
    static const Tool tool = {
        .name = "record_print_summary",
        .capability = CAP_MEMORY,
        .description =
            "Record the summary of one print that ended, after the person told you how it came out. The server adds the "
            "G-code side itself (settings, layers, temperatures, weight, time, size); you add the real world: the person's "
            "own words, every measurement of the printed part next to its designed value, and a short factual paragraph. "
            "Data only: no advice, no tips, no reasons the design works. Call it once per print, from the sub-agent on the "
            "cheapest model that `physical_briefing` says to use.",
        .input_schema =
            "{\"type\":\"object\",\"required\":[\"print_request_id\",\"came_out\",\"text\"],"
            "\"properties\":{\"print_request_id\":{\"type\":\"string\",\"description\":\"The print request it is about. It "
            "must have ended.\"},\"came_out\":{\"type\":\"string\",\"enum\":[\"good\",\"flawed\",\"unusable\",\"not_said\"],"
            "\"description\":\"How the PERSON judged the part. `not_said` if they did not; never your own judgement.\"},"
            "\"person_said\":{\"type\":\"string\",\"description\":\"The person's own words about the part, quoted, at most "
            "500 characters. Leave out if they said nothing.\"},\"measurements\":{\"type\":\"array\",\"maxItems\":20,"
            "\"description\":\"Measurements of the real part, in mm. Only numbers someone measured.\","
            "\"items\":{\"type\":\"object\",\"required\":[\"what\",\"measured_mm\"],"
            "\"properties\":{\"what\":{\"type\":\"string\",\"description\":\"What was measured, e.g. \\\"hole "
            "diameter\\\".\"},\"designed_mm\":{\"type\":\"number\",\"description\":\"The value in the design (from the CAD "
            "file), so the server can work out the difference.\"},\"measured_mm\":{\"type\":\"number\","
            "\"description\":\"What the person measured.\"},\"with\":{\"type\":\"string\",\"description\":\"The instrument, "
            "e.g. \\\"calipers\\\".\"}},\"additionalProperties\":false}},\"text\":{\"type\":\"string\",\"description\":\"One "
            "short paragraph of facts, at most 800 characters: what was printed with which settings, what the G-code said, "
            "what the real part showed. No advice and no reasons the design is good.\"}},\"additionalProperties\":false}",
        .annotations = "{\"destructiveHint\":false,\"readOnlyHint\":false}",
        .call = record_print_summary};
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
