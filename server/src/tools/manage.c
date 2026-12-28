// Arranging the print queue and starting or cancelling prints.
//
// - `reorder_queue`, `remove_from_queue` and `unschedule_print` need CAP_REQUEST_PRINT (Plan grants it). None of them
//   can make a printer move, or stop one.
// - `start_print` and `cancel_print` need CAP_START_PRINT. No mode grants it; the config's `extra` must list it, and
//   T3 Code asks the person to approve each call. Starting, now or later, also takes the person's word that the bed is
//   clear and the filament is loaded, passed as two booleans that must both be true.
#include "tools/internal.h"

#define DESTRUCTIVE "{\"destructiveHint\":true,\"readOnlyHint\":false}"

#define UNSCHEDULE_PRINT_DESCRIPTION                                                                                   \
    "Call off a printer's scheduled start (set with `start_print` and `not_before`). The request stays in the "        \
    "queue and nothing starts. Use it when the person says not to print at that time after all."
#define UNSCHEDULE_PRINT_SCHEMA                                                                                        \
    "{\"type\": \"object\", \"required\": [\"device_id\"], \"properties\": {\"device_id\": {\"type\": "                \
    "\"string\", \"description\": \"The printer's id from `list_devices`.\"}}, \"additionalProperties\": false}"
#define START_PRINT_DESCRIPTION                                                                                        \
    "Start a REAL print on a real printer, now or at a later time. Only call it when the person has asked you to "     \
    "print this request ('print it', 'bed is clear, next one'). T3 Code asks the person to approve the call; "         \
    "their approval confirms that the print bed is clear and the right filament is loaded. Set `bed_clear` and "       \
    "`filament_loaded` to true only when the person has told you so; both must be true or nothing starts. If the "     \
    "person says the bed is clear but not to print before some time ('start it at 7'), pass `not_before`: the "        \
    "server starts it then, by itself. It starts ahead of anything else queued. `level_bed` makes the printer "        \
    "level its bed first (default false). The server sends nothing back when the print ends: do not poll or wait "     \
    "for it."
#define START_PRINT_SCHEMA                                                                                             \
    "{\"type\": \"object\", \"required\": [\"request_id\", \"bed_clear\", \"filament_loaded\"], \"properties\": "      \
    "{\"request_id\": {\"type\": \"string\", \"description\": \"The `request_id` from `file_print_request`.\"}, "      \
    "\"bed_clear\": {\"type\": \"boolean\", \"description\": \"Must be true: the person confirmed the print bed "      \
    "is clear.\"}, \"filament_loaded\": {\"type\": \"boolean\", \"description\": \"Must be true: the person "          \
    "confirmed the filament for this print is loaded.\"}, \"level_bed\": {\"type\": \"boolean\", "                     \
    "\"description\": \"Optional: level the bed before printing. Default false.\"}, \"not_before\": {\"type\": "       \
    "\"string\", \"description\": \"Optional: do not start before this time, at most 48 h ahead, as RFC 3339 "         \
    "with offset, e.g. `2026-12-11T07:00:00+01:00` (`queue_status` gives `now` in the same form).\"}}, "               \
    "\"additionalProperties\": false}"
#define CANCEL_PRINT_DESCRIPTION                                                                                       \
    "Stop a running print. For one that still waits in the queue use `remove_from_queue`, which needs no "             \
    "approval. Use this only when the person asks you to stop or cancel it. T3 Code asks the person to approve "       \
    "the call. The request ends as cancelled; tell the person immediately if the printer did not confirm the "         \
    "stop. A finished print cannot be cancelled."
#define CANCEL_PRINT_SCHEMA                                                                                            \
    "{\"type\": \"object\", \"required\": [\"request_id\"], \"properties\": {\"request_id\": {\"type\": "              \
    "\"string\", \"description\": \"The `request_id` of the print to stop.\"}}, \"additionalProperties\": false}"
#define REORDER_QUEUE_DESCRIPTION                                                                                      \
    "Change the print order of the queue. Give `order`: the request ids in the order they should print, first to "     \
    "print first, using the ids `queue_status` shows. Only do this when the person asks for a different order. "       \
    "Returns the queue after the change."
#define REORDER_QUEUE_SCHEMA                                                                                           \
    "{\"type\": \"object\", \"required\": [\"order\"], \"properties\": {\"order\": {\"type\": \"array\", "             \
    "\"minItems\": 1, \"items\": {\"type\": \"string\"}, \"description\": \"Request ids in print order, first to "     \
    "print first. No repeats.\"}}, \"additionalProperties\": false}"
#define REMOVE_FROM_QUEUE_DESCRIPTION                                                                                  \
    "Take a print out of the queue, whoever filed it, and call off its scheduled start if it has one. Use it "         \
    "when the person wants a print gone from the queue, or when a queued print of your own is wrong or out of "        \
    "date (then file the corrected one). No approval is asked. It never stops a running print (that is "               \
    "`cancel_print`), and it cannot be undone: to print it after all, file it again. Returns the queue after the "     \
    "change."
#define REMOVE_FROM_QUEUE_SCHEMA                                                                                       \
    "{\"type\": \"object\", \"required\": [\"request_id\"], \"properties\": {\"request_id\": {\"type\": "              \
    "\"string\", \"description\": \"The `request_id` of the queued print, as `queue_status` shows it.\"}}, "           \
    "\"additionalProperties\": false}"

typedef struct DeviceInput {
    Str device_id;
} DeviceInput;
static const Field device_fields[] = {FIELD(DeviceInput, device_id, T_STR), FIELDS_END};
static const Type T_DEVICE_INPUT = TYPE_STRUCT(DeviceInput, device_fields);

typedef struct RequestIdInput {
    Str request_id;
} RequestIdInput;
static const Field request_id_fields[] = {FIELD(RequestIdInput, request_id, T_STR), FIELDS_END};
static const Type T_REQUEST_ID_INPUT = TYPE_STRUCT(RequestIdInput, request_id_fields);

static Json queue_viewer(Arena *a) {
    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("queue"));
    return viewer;
}

static bool unschedule_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    DeviceInput in = {};
    if (!tool_input(a, "unschedule_print", &T_DEVICE_INPUT, input, &in, err)) return false;
    bool had = false;
    ScheduledStart start = {};
    Err e = {};
    if (!print_unschedule(ctx->deps->printing, a, str_trim(in.device_id), S(UNSCHEDULED_BY_PERSON), &had, &start, &e))
        return print_tool_error(a, "Calling off the scheduled start", &e, err);
    Json called_off = json_null();
    if (had) {
        called_off = json_obj();
        json_set(a, &called_off, "request_id", json_from_str(start.request_id));
        json_set(a, &called_off, "was_for", json_from_str(local_time_text(a, start.at)));
    }
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "called_off", called_off);
    json_set(a, out, "viewer", queue_viewer(a));
    json_set(
        a, out, "message",
        json_lit(had ? "Called off. The request is still in the queue." : "Nothing was scheduled on that printer."));
    return true;
}

// ---- start and cancel -------------------------------------------------------------------------------------------

typedef struct StartInput {
    Str request_id;
    bool bed_clear, filament_loaded, level_bed;
    Str not_before; // optional
} StartInput;
static const Field start_fields[] = {
    FIELD(StartInput, request_id, T_STR),
    FIELD(StartInput, bed_clear, T_BOOL),
    FIELD(StartInput, filament_loaded, T_BOOL),
    FIELD_F(StartInput, level_bed, T_BOOL, F_DEFAULT),
    FIELD_F(StartInput, not_before, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_START_INPUT = TYPE_STRUCT(StartInput, start_fields);

// A start that did not happen leaves the request queued. After a cancellation, or when the printer did not answer the
// start, it is not.
static bool start_error(const ToolContext *ctx, Arena *a, const char *what, Str id, const Err *cause, Err *err) {
    if (cause->kind == PRINT_NOT_FOUND) return print_tool_error(a, what, cause, err);
    PrintRequest r;
    Err e = {};
    bool queued = print_get(ctx->deps->printing, a, id, &r, &e) && r.state == PRINT_QUEUED;
    return fail(a, err, TOOL_FAILED, "%s %s: %.*s. %s", what, cause->kind == PRINT_REFUSED ? "was refused" : "failed",
                STR_ARG(cause->msg),
                queued ? "Nothing was started. The request is still in the queue, so do not file it again; starting it "
                         "again needs the person to confirm the bed again."
                       : "Check its current state with `queue_status`.");
}

static bool start_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    StartInput in = {};
    if (!tool_input(a, "start_print", &T_START_INPUT, input, &in, err)) return false;
    if (!(in.bed_clear && in.filament_loaded))
        return fail(a, err, TOOL_INVALID,
                    "Starting a print needs the person to confirm both things: `bed_clear` and "
                    "`filament_loaded` must be true. Ask the person to confirm the print bed is clear and the right "
                    "filament is loaded, then call again. Nothing was started.");
    bool later = str_is_some(in.not_before);
    Ts at = 0;
    Err e = {};
    if (later) {
        Str text = str_trim(in.not_before);
        if (!parse_time(text, &at))
            return fail(a, err, TOOL_INVALID,
                        "`not_before` is `%.*s`, which is not a time with an offset like "
                        "`2026-12-11T07:00:00+01:00`. Nothing was started.",
                        STR_ARG(text));
        Ts now = now_ms();
        if (!print_check_schedule_time(a, at, now, &e)) {
            Str why = print_error_text(a, &e), clock = local_time_text(a, now);
            return fail(a, err, TOOL_INVALID, "Invalid `not_before`: %.*s (it is %.*s now). Nothing was started.",
                        STR_ARG(why), STR_ARG(clock));
        }
    }
    Str id = str_trim(in.request_id);
    PrintRequest req;
    if (!request_or_explain(a, ctx->deps->printing, id, &req, err)) return false;
    if (req.state != PRINT_QUEUED)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is %s and cannot be started. Only a print that waits in the queue can be. Check its state "
                    "with `queue_status`.",
                    STR_ARG(id), print_state_name(req.state));

    // What the person confirmed, unchanged.
    StartPrint said = {.bed_clear = in.bed_clear, .filament_loaded = in.filament_loaded, .level_bed = in.level_bed};
    if (later) {
        ScheduledStart start;
        if (!print_schedule(ctx->deps->printing, a, id, at, said, &start, &e))
            return start_error(ctx, a, "Scheduling the print", id, &e, err);
        PrintState queued = PRINT_QUEUED;
        *out = json_obj();
        json_set(a, out, "ok", json_from_bool(true));
        json_set(a, out, "request_id", json_from_str(id));
        json_set(a, out, "state", type_to_json(a, &T_PRINT_STATE, &queued));
        json_set(a, out, "device_id", json_from_str(start.device_id));
        json_set(a, out, "scheduled_for", json_from_str(local_time_text(a, start.at)));
        json_set(a, out, "viewer", queue_viewer(a));
        json_set(a, out, "message",
                 json_lit("Scheduled, not started. The server starts it at that time by itself. It is dropped if "
                          "the printer is used before then or cannot start within 15 minutes of it. Tell the "
                          "person the time and that the bed must stay clear until then."));
        return true;
    }
    PrintRequest started;
    if (!print_start_request(ctx->deps->printing, a, id, said, &started, &e))
        return start_error(ctx, a, "Starting the print", id, &e, err);
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "request_id", json_from_str(started.id));
    json_set(a, out, "state", type_to_json(a, &T_PRINT_STATE, &started.state));
    json_set(a, out, "device_id", json_from_str(started.device_id));
    json_set(a, out, "viewer", queue_viewer(a));
    json_set(a, out, "message",
             json_lit("The print was sent to its printer. It is not finished. Do not poll or wait for it: tell the "
                      "person it is running and end your turn. Check `queue_status` when they next ask."));
    return true;
}

static bool cancel_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    RequestIdInput in = {};
    if (!tool_input(a, "cancel_print", &T_REQUEST_ID_INPUT, input, &in, err)) return false;
    // The person approves every call of this tool, so the cancel is theirs; the print manager only lets an agent on
    // its own take out what has not started.
    PrintRequest req;
    Err e = {};
    if (!print_cancel(ctx->deps->printing, a, str_trim(in.request_id), ACTOR_PERSON, &req, &e))
        return print_tool_error(a, "Cancelling the print", &e, err);
    Str message = str_is_some(req.reason)
                      ? str_fmt(a, "Request cancelled: %.*s. Tell the person now and record it in the part's log.",
                                STR_ARG(req.reason))
                      : S("The request was cancelled. Tell the person, and record it in the part's log.");
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "request_id", json_from_str(req.id));
    json_set(a, out, "state", type_to_json(a, &T_PRINT_STATE, &req.state));
    json_set(a, out, "reason", json_from_str(req.reason));
    json_set(a, out, "message", json_from_str(message));
    return true;
}

// ---- the queue --------------------------------------------------------------------------------------------------

static Json queue_list(Arena *a, PrintManager *m) {
    QueueView view = {};
    print_queue(m, a, &view);
    Json list = json_arr();
    list_for(PrintRequest, r, &view.queue) {
        Json item = json_obj();
        json_set(a, &item, "request_id", json_from_str(r->id));
        json_set(a, &item, "device_id", json_from_str(r->device_id));
        json_set(a, &item, "title", json_from_str(r->title));
        json_push(a, &list, item);
    }
    return list;
}

typedef struct OrderInput {
    StrList order;
} OrderInput;
static const Field order_fields[] = {FIELD(OrderInput, order, T_STR_LIST), FIELDS_END};
static const Type T_ORDER_INPUT = TYPE_STRUCT(OrderInput, order_fields);

static bool reorder_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    OrderInput in = {};
    if (!tool_input(a, "reorder_queue", &T_ORDER_INPUT, input, &in, err)) return false;
    StrList ids = {};
    Index *seen = index_new(a, in.order.len);
    list_for(Str, text, &in.order) list_push(a, &ids, str_trim(*text));
    for (size_t i = 0; i < ids.len; i++)
        if (!index_put(seen, ids.items[i], i))
            return fail(a, err, TOOL_INVALID, "`%.*s` is listed twice in `order`. List each request once.",
                        STR_ARG(ids.items[i]));
    Err e = {};
    if (!print_reorder(ctx->deps->printing, a, &ids, &e)) return print_tool_error(a, "Reordering the queue", &e, err);
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "queue", queue_list(a, ctx->deps->printing));
    return true;
}

static bool remove_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    RequestIdInput in = {};
    if (!tool_input(a, "remove_from_queue", &T_REQUEST_ID_INPUT, input, &in, err)) return false;
    Str id = str_trim(in.request_id);
    PrintRequest req;
    if (!request_or_explain(a, ctx->deps->printing, id, &req, err)) return false;
    if (req.state == PRINT_ARMED || req.state == PRINT_RUNNING)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is already printing. Only `cancel_print` stops it, when the person asks.", STR_ARG(id));
    if (req.state != PRINT_QUEUED)
        return fail(a, err, TOOL_INVALID, "`%.*s` is not in the queue any more.", STR_ARG(id));
    PrintRequest removed;
    Err e = {};
    if (!print_remove_from_queue(ctx->deps->printing, a, id, ACTOR_AGENT, &removed, &e))
        return print_tool_error(a, "Removing the print from the queue", &e, err);
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "request_id", json_from_str(removed.id));
    json_set(a, out, "state", type_to_json(a, &T_PRINT_STATE, &removed.state));
    json_set(a, out, "queue", queue_list(a, ctx->deps->printing));
    return true;
}

static const Tool TOOLS[] = {
    {"start_print", CAP_START_PRINT, START_PRINT_DESCRIPTION, START_PRINT_SCHEMA, DESTRUCTIVE, nullptr, start_call},
    {"unschedule_print", CAP_REQUEST_PRINT, UNSCHEDULE_PRINT_DESCRIPTION, UNSCHEDULE_PRINT_SCHEMA, nullptr, nullptr,
     unschedule_call},
    {"cancel_print", CAP_START_PRINT, CANCEL_PRINT_DESCRIPTION, CANCEL_PRINT_SCHEMA, DESTRUCTIVE, nullptr, cancel_call},
    {"reorder_queue", CAP_REQUEST_PRINT, REORDER_QUEUE_DESCRIPTION, REORDER_QUEUE_SCHEMA, nullptr, nullptr,
     reorder_call},
    {"remove_from_queue", CAP_REQUEST_PRINT, REMOVE_FROM_QUEUE_DESCRIPTION, REMOVE_FROM_QUEUE_SCHEMA, DESTRUCTIVE,
     nullptr, remove_call},
};

void add_manage_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
