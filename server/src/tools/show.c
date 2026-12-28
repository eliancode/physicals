// `show_card`: put a card in the chat because the person asked to see something. The reading tools draw none, so an
// agent can check the printer or rebuild a model as often as it needs without filling the chat.
//
// The queue, printers and filament views are what `queue_status`, `list_devices` and `list_filament` answer. Their
// functions are taken from the registry when this tool is added; they are the same for every registry, so keeping them
// in `views` is the one piece of state of this file.
#include "tools/internal.h"

#include <stdatomic.h>

typedef bool (*ToolCall)(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err);

typedef enum View { VIEW_PRINT, VIEW_QUEUE, VIEW_PRINTERS, VIEW_FILAMENT, VIEW_MODEL, VIEW_DESIGN } View;
typedef enum Tab { TAB_PARTS, TAB_MOVES, TAB_STEPS } Tab; // what a design card opens with

static const char *const view_tools[] = {
    [VIEW_QUEUE] = "queue_status", [VIEW_PRINTERS] = "list_devices", [VIEW_FILAMENT] = "list_filament"};
static _Atomic(ToolCall) views[COUNT_OF(view_tools)];

static const EnumName view_names[] = {{VIEW_PRINT, "print"},
                                      {VIEW_QUEUE, "queue"},
                                      {VIEW_PRINTERS, "printers"},
                                      {VIEW_FILAMENT, "filament"},
                                      {VIEW_MODEL, "model"},
                                      {VIEW_DESIGN, "design"},
                                      {0, nullptr}};
static const Type T_VIEW = TYPE_ENUM(View, view_names);
static const EnumName tab_names[] = {{TAB_PARTS, "parts"}, {TAB_MOVES, "moves"}, {TAB_STEPS, "steps"}, {0, nullptr}};
static const Type T_TAB = TYPE_ENUM(Tab, tab_names);
typedef struct OptTab {
    bool has;
    Tab v;
} OptTab;
static const Type T_OPT_TAB = {.kind = K_OPT, .name = "Tab", .size = sizeof(OptTab), .item = &T_TAB};

typedef struct ShowInput {
    View view;
    Str model_sha256, design_sha256;
    OptTab tab;
    Str device_id;
} ShowInput;
static const Field show_fields[] = {
    FIELD(ShowInput, view, T_VIEW),
    FIELD_F(ShowInput, model_sha256, T_OPT_STR, F_DEFAULT),
    FIELD_F(ShowInput, design_sha256, T_OPT_STR, F_DEFAULT),
    FIELD_F(ShowInput, tab, T_OPT_TAB, F_DEFAULT),
    FIELD_F(ShowInput, device_id, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_SHOW_INPUT = TYPE_STRUCT(ShowInput, show_fields);

// A finished job stays on its printer until the next one; it does not compete with a running one.
static bool is_over(const Json *job) {
    Str state = json_str(json_get(job, "state"));
    return str_eq(state, S("finished")) || str_eq(state, S("stopped"));
}

// What `device_id` is printing, or the one printer that is printing when it is left out.
static bool print_card(const ToolContext *ctx, Arena *a, Str device_id, Json *out, Err *err) {
    PrinterRefs printers = {};
    if (str_is_some(device_id)) {
        Printer *one = pick_device(a, ctx->deps->devices, device_id, "nothing is printing", err);
        if (!one) return false;
        list_push(a, &printers, one);
    } else {
        devices_list(ctx->deps->devices, a, &printers);
    }
    Json jobs = json_arr();
    StrList without = {};
    Err cause = {};
    bool ok = true;
    list_for(Printer *, p, &printers) {
        Json now;
        ok = print_now(a, ctx->deps->printing, *p, &now, &cause);
        if (!ok) break;
        if (json_is(json_get(&now, "file"), J_NULL)) {
            Str printer = json_text(a, json_get(&now, "printer")), state = json_text(a, json_get(&now, "state"));
            list_push(a, &without, str_fmt(a, "%.*s is %.*s", STR_ARG(printer), STR_ARG(state)));
        } else {
            json_push(a, &jobs, now);
        }
    }
    printer_refs_free(&printers);
    if (!ok) return fail(a, err, TOOL_FAILED, "Could not read the print: %.*s", STR_ARG(cause.msg));

    bool any_running = false;
    for (size_t i = 0; i < jobs.arr.len; i++) any_running = any_running || !is_over(&jobs.arr.items[i]);
    Json chosen = json_arr();
    for (size_t i = 0; i < jobs.arr.len; i++)
        if (!any_running || !is_over(&jobs.arr.items[i])) json_push(a, &chosen, jobs.arr.items[i]);

    if (chosen.arr.len == 1) {
        *out = chosen.arr.items[0];
        return true;
    }
    if (!chosen.arr.len) {
        Str others = str_join(a, without.items, without.len, S(", "));
        return fail(a, err, TOOL_FAILED, "Nothing is printing, so there is no card to show: tell the person. %.*s",
                    STR_ARG(others));
    }
    StrList ids = {};
    for (size_t i = 0; i < chosen.arr.len; i++)
        list_push(a, &ids, json_text(a, json_get(&chosen.arr.items[i], "device_id")));
    Str list = str_join(a, ids.items, ids.len, S(", "));
    return fail(a, err, TOOL_INVALID, "Several printers are printing, so say which one with `device_id`: %.*s.",
                STR_ARG(list));
}

// The hash the agent gave for `view`, checked.
static bool given_hash(Arena *a, const char *view, const char *field, const char *from, Str given, Str *sha256,
                       Err *err) {
    if (str_is_some(given)) *sha256 = str_lower(a, str_trim(given));
    if (str_is_some(given) && is_sha256(*sha256)) return true;
    return fail(a, err, TOOL_INVALID, "`%s` needs `%s`: the `%s` from `cad_build`.", view, field, from);
}

static void card_of(Arena *a, const char *kind, Str sha256, Json *out) {
    *out = json_obj();
    json_set(a, out, "viewer", viewer_ref(a, kind, sha256));
}

static bool show_card(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    ShowInput in = {};
    if (!tool_input(a, "show_card", &T_SHOW_INPUT, input, &in, err)) return false;
    Str sha256 = {};
    switch (in.view) {
    case VIEW_PRINT: {
        Str device_id = str_is_some(in.device_id) && str_trim(in.device_id).len ? in.device_id : STR_NONE;
        return print_card(ctx, a, device_id, out, err);
    }
    case VIEW_QUEUE:
    case VIEW_PRINTERS:
    case VIEW_FILAMENT: {
        ToolCall call = atomic_load(&views[in.view]);
        if (!call) return fail(a, err, TOOL_FAILED, "`%s` is not part of this server", view_tools[in.view]);
        Json none = json_obj();
        return call(ctx, a, &none, out, err);
    }
    case VIEW_MODEL:
        if (!given_hash(a, "model", "model_sha256", "stl_sha256", in.model_sha256, &sha256, err)) return false;
        card_of(a, "model", sha256, out);
        return true;
    case VIEW_DESIGN: break;
    }
    if (!given_hash(a, "design", "design_sha256", "design_sha256", in.design_sha256, &sha256, err)) return false;
    Str stored;
    Err cause = {};
    if (!blob_get(a, ctx->deps->blobs, sha256, &stored, &cause) || !is_design(stored))
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is not a design. Pass the `design_sha256` of your last `cad_build`, not `stl_sha256`.",
                    STR_ARG(sha256));
    card_of(a, "design", sha256, out);
    json_set(a, out, "tab", json_lit(enum_name(&T_TAB, (int)(in.tab.has ? in.tab.v : TAB_PARTS))));
    return true;
}

void add_show_tools(ToolRegistry *r, const ToolDeps *d) {
    for (size_t i = 0; i < COUNT_OF(view_tools); i++) {
        const Tool *tool = view_tools[i] ? tools_get(r, str_from(view_tools[i])) : nullptr;
        if (tool) atomic_store(&views[i], tool->call);
    }
    Tool tool = {
        .name = "show_card",
        .capability = CAP_READ_DEVICES,
        .description =
            "Show the person a card in the chat (Claude and Codex threads only; in any other agent no card appears, so "
            "answer in words). Call it ONLY when they ask to see something, and at most once per answer. `view`: "
            "`print` (the print that is running, live: its layers in 3D with the unprinted ones as a ghost, percentage "
            "and time left; use it for \"how is the print going\" or \"show me the print\"), `queue` (the live print "
            "queue, with the buttons to start, reorder and remove), `printers`, `filament`, `design` or `model` (a 3D "
            "view they can rotate; give `model_sha256`, the `stl_sha256` from `cad_build`). `design` (give "
            "`design_sha256` from `cad_build`) is for anything you built: its parts and sizes, a section, measuring, "
            "how it works, how to put it together, and the person can point at a spot and send you a change. Also show "
            "it once, without being asked, when a design of several parts is ready for the person to judge, not after "
            "every build. `tab` is what it opens with: `parts`, `moves` or `steps`. To read any of this yourself use "
            "`queue_status`, `list_devices` or `list_filament`, which show nothing. A filed print request already has "
            "its own card: do not show another for it, except `print` while it runs.",
        .input_schema =
            "{\"type\":\"object\",\"required\":[\"view\"],\"properties\":{"
            "\"view\":{\"type\":\"string\",\"enum\":[\"print\",\"queue\",\"printers\",\"filament\",\"model\","
            "\"design\"]},"
            "\"model_sha256\":{\"type\":\"string\",\"description\":\"For `model`: the `stl_sha256` from "
            "`cad_build`.\"},"
            "\"design_sha256\":{\"type\":\"string\",\"description\":\"For `design`: the `design_sha256` from "
            "`cad_build`.\"},"
            "\"device_id\":{\"type\":\"string\",\"description\":\"For `print`: the printer. Needed only when several "
            "are printing.\"},"
            "\"tab\":{\"type\":\"string\",\"enum\":[\"parts\",\"moves\",\"steps\"],\"description\":\"For `design`: "
            "what the card opens with. Default `parts`.\"}},"
            "\"additionalProperties\":false}",
        .annotations = READ_ONLY,
        .meta = VIEWER_META,
        .call = show_card,
    };
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
