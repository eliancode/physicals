// Filament tools: record a spool that was added, loaded or used up (CAP_MANAGE_FILAMENT; Design and Plan grant it).
//
// The server deducts grams from the loaded spool after each print, also one that ended early, so the person only needs
// to say what they added, loaded or removed. That is an estimate: `set_spool_weight` puts it right, and
// `spool_history` shows how it came about and works it out again.
#include "tools/internal.h"
#include <math.h>

#define ADD_SPOOL_DESCRIPTION                                                                                          \
    "Record a new filament spool the person has added to their stock. Use it when the person says they bought or "     \
    "added a spool. Give the `material` (PLA, PETG, ...), its `color`, and `initial_g`, the grams of filament on "     \
    "it when new (net, without the spool; the label says it). Optional: `brand` and `diameter_mm` (1.75 is the "       \
    "usual size). Returns the spool's `id` for `load_spool`. The server deducts what each print used from the "        \
    "loaded spool, so the remaining weight stays current."
#define ADD_SPOOL_SCHEMA                                                                                               \
    "{\"type\": \"object\", \"required\": [\"material\", \"color\", \"initial_g\"], \"properties\": "                  \
    "{\"material\": {\"type\": \"string\", \"description\": \"Filament material, e.g. `PLA` or `PETG`.\"}, "           \
    "\"color\": {\"type\": \"string\", \"description\": \"Colour as the person names it, e.g. `black`.\"}, "           \
    "\"initial_g\": {\"type\": \"number\", \"exclusiveMinimum\": 0, \"maximum\": 20000, \"description\": \"Grams "     \
    "of filament when new, without the spool.\"}, \"brand\": {\"type\": \"string\", \"description\": \"Optional "      \
    "brand name.\"}, \"diameter_mm\": {\"type\": \"number\", \"minimum\": 1, \"maximum\": 3, \"description\": "        \
    "\"Optional filament diameter in mm. Usually 1.75.\"}}, \"additionalProperties\": false}"
#define LOAD_SPOOL_DESCRIPTION                                                                                         \
    "Record that a spool is loaded in a printer, or unloaded back onto the shelf. Use it when the person says "        \
    "they put a spool on or took it off a printer. Give the spool's `spool_id` (from `add_spool` or "                  \
    "`list_filament`) and `device_id` (from `list_devices`) to mark it loaded in that printer, or omit "               \
    "`device_id` to mark it unloaded. The next print on that printer uses the loaded spool's grams."
#define LOAD_SPOOL_SCHEMA                                                                                              \
    "{\"type\": \"object\", \"required\": [\"spool_id\"], \"properties\": {\"spool_id\": {\"type\": \"string\", "      \
    "\"description\": \"The spool's id from `list_filament`.\"}, \"device_id\": {\"type\": \"string\", "               \
    "\"description\": \"Optional: the printer the spool is loaded in, from `list_devices`. Omit to mark the "          \
    "spool unloaded.\"}}, \"additionalProperties\": false}"
#define SET_SPOOL_WEIGHT_DESCRIPTION                                                                                   \
    "Set how many grams of filament are left on a spool, replacing the server's estimate. Use it when the person "     \
    "weighed the spool or says how much is left, or agrees to the `recalculated_g` of `spool_history`. Never "         \
    "make a number up. `remaining_g` is the filament alone: if the person put the whole spool on a scale, ask "        \
    "what the empty spool weighs and subtract it. Say in `note` how the number was found, e.g. `812 g on the "         \
    "scale, empty spool 172 g`. Refused while a print runs from the spool. The old balance stays in the history."
#define SET_SPOOL_WEIGHT_SCHEMA                                                                                        \
    "{\"type\": \"object\", \"required\": [\"spool_id\", \"remaining_g\"], \"properties\": {\"spool_id\": "            \
    "{\"type\": \"string\", \"description\": \"The spool's id from `list_filament`.\"}, \"remaining_g\": "             \
    "{\"type\": \"number\", \"minimum\": 0, \"maximum\": 20000, \"description\": \"Grams of filament left, "           \
    "without the empty spool.\"}, \"note\": {\"type\": \"string\", \"maxLength\": 300, \"description\": \"How "        \
    "the number was found.\"}}, \"additionalProperties\": false}"
#define SPOOL_HISTORY_DESCRIPTION                                                                                      \
    "Everything logged about one spool, oldest first, and its balance worked out again from that. Read-only. Use "     \
    "it when the person asks where the filament went or doubts a balance. Each entry has the balance after it "        \
    "(`remaining_g`). A `print` entry has the `grams` deducted, how far the print got (`reach`) and the `basis`: "     \
    "`whole_print` is the sliced weight, `layer` is worked out from the G-code up to the layer it reached, "           \
    "`progress` is a rough share, `unknown` means nothing was deducted. `recalculated_g` at the top starts from "      \
    "the last time the weight was set by hand; `unknown_prints` counts prints it could not include, so the real "      \
    "balance is lower. To record it, ask the person, then call `set_spool_weight`. Works for removed spools too."
#define SPOOL_HISTORY_SCHEMA                                                                                           \
    "{\"type\": \"object\", \"required\": [\"spool_id\"], \"properties\": {\"spool_id\": {\"type\": \"string\", "      \
    "\"description\": \"The spool's id from `list_filament`.\"}}, \"additionalProperties\": false}"
#define REMOVE_SPOOL_DESCRIPTION                                                                                       \
    "Remove a spool from the stock records. Use it when the person says a spool is used up and gone, or was "          \
    "recorded by mistake. Give its `spool_id` from `list_filament`. The record is removed; past prints keep "          \
    "their history."
#define REMOVE_SPOOL_SCHEMA                                                                                            \
    "{\"type\": \"object\", \"required\": [\"spool_id\"], \"properties\": {\"spool_id\": {\"type\": \"string\", "      \
    "\"description\": \"The spool's id from `list_filament`.\"}}, \"additionalProperties\": false}"

typedef struct AddInput {
    Str material, color;
    float initial_g;
    Str brand; // optional
    OptF32 diameter_mm;
} AddInput;
static const Field add_fields[] = {
    FIELD(AddInput, material, T_STR),  FIELD(AddInput, color, T_STR),           FIELD(AddInput, initial_g, T_F32),
    FIELD(AddInput, brand, T_OPT_STR), FIELD(AddInput, diameter_mm, T_OPT_F32), FIELDS_END,
};
static const Type T_ADD_INPUT = TYPE_STRUCT(AddInput, add_fields);

typedef struct LoadInput {
    Str spool_id, device_id; // device_id optional
} LoadInput;
static const Field load_fields[] = {FIELD(LoadInput, spool_id, T_STR), FIELD(LoadInput, device_id, T_OPT_STR),
                                    FIELDS_END};
static const Type T_LOAD_INPUT = TYPE_STRUCT(LoadInput, load_fields);

typedef struct WeightInput {
    Str spool_id;
    float remaining_g;
    Str note; // optional
} WeightInput;
static const Field weight_fields[] = {FIELD(WeightInput, spool_id, T_STR), FIELD(WeightInput, remaining_g, T_F32),
                                      FIELD(WeightInput, note, T_OPT_STR), FIELDS_END};
static const Type T_WEIGHT_INPUT = TYPE_STRUCT(WeightInput, weight_fields);

typedef struct SpoolIdInput {
    Str spool_id;
} SpoolIdInput;
static const Field spool_id_fields[] = {FIELD(SpoolIdInput, spool_id, T_STR), FIELDS_END};
static const Type T_SPOOL_ID_INPUT = TYPE_STRUCT(SpoolIdInput, spool_id_fields);

static bool no_such_spool(Arena *a, Str id, const char *also, Err *err) {
    return fail(a, err, TOOL_INVALID, "There is no spool `%.*s`. Call `list_filament` for the spool ids%s.",
                STR_ARG(id), also);
}

static bool add_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    AddInput in = {};
    if (!tool_input(a, "add_spool", &T_ADD_INPUT, input, &in, err)) return false;
    Str material = str_trim(in.material), color = str_trim(in.color);
    if (material.len == 0 || color.len == 0)
        return fail(a, err, TOOL_INVALID,
                    "`material` and `color` must not be empty. Say what the spool is, e.g. material `PLA`, color "
                    "`black`.");
    if (!(in.initial_g > 0.0F && in.initial_g <= 20000.0F))
        return fail(a, err, TOOL_INVALID,
                    "`initial_g` must be the grams on the spool when new, more than 0 and at most 20000. Read it off "
                    "the label.");
    if (in.diameter_mm.has && !(isfinite(in.diameter_mm.v) && in.diameter_mm.v >= 1.0F && in.diameter_mm.v <= 3.0F))
        return fail(a, err, TOOL_INVALID, "`diameter_mm` must be between 1 and 3 mm (1.75 is the usual size).");
    Str brand = str_is_some(in.brand) ? str_trim(in.brand) : STR_NONE;
    AddSpool n = {.material = material,
                  .color = color,
                  .brand = brand.len ? brand : STR_NONE,
                  .diameter_mm = in.diameter_mm,
                  .initial_g = in.initial_g};
    Spool spool;
    Err e = {};
    if (!print_add_spool(ctx->deps->printing, a, &n, &spool, &e))
        return print_tool_error(a, "Adding the spool", &e, err);
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "spool_id", json_from_str(spool.id));
    json_set(a, out, "spool", type_to_json(a, &T_SPOOL, &spool));
    json_set(a, out, "message",
             json_lit("The spool is recorded. Load it into a printer with `load_spool` when the person puts it on."));
    return true;
}

static bool load_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    LoadInput in = {};
    if (!tool_input(a, "load_spool", &T_LOAD_INPUT, input, &in, err)) return false;
    Str spool_id = str_trim(in.spool_id);
    Str device_id = str_is_some(in.device_id) ? str_trim(in.device_id) : STR_NONE;
    if (device_id.len == 0) device_id = STR_NONE;
    if (str_is_some(device_id)) {
        Printer *p = devices_get(ctx->deps->devices, device_id);
        if (!p)
            return fail(a, err, TOOL_INVALID, "There is no printer with id `%.*s`. Call `list_devices` for the ids.",
                        STR_ARG(device_id));
        printer_unref(p);
    }
    Err e = {};
    if (!print_load_spool(ctx->deps->printing, a, spool_id, device_id, &e)) {
        if (e.kind == PRINT_NOT_FOUND) return no_such_spool(a, spool_id, ", or `add_spool` to record one", err);
        return print_tool_error(a, "Loading the spool", &e, err);
    }
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "spool_id", json_from_str(spool_id));
    json_set(a, out, "device_id", json_from_str(device_id));
    json_set(
        a, out, "message",
        json_lit(str_is_some(device_id) ? "The spool is recorded as loaded." : "The spool is recorded as unloaded."));
    return true;
}

static bool spool_error(Arena *a, const char *what, Str id, const Err *cause, Err *err) {
    if (cause->kind == PRINT_NOT_FOUND) return no_such_spool(a, id, "", err);
    if (cause->kind == PRINT_REFUSED)
        return fail(a, err, TOOL_FAILED, "%s was refused: %.*s.", what, STR_ARG(cause->msg));
    return print_tool_error(a, what, cause, err);
}

static bool set_weight_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    WeightInput in = {};
    if (!tool_input(a, "set_spool_weight", &T_WEIGHT_INPUT, input, &in, err)) return false;
    Str id = str_trim(in.spool_id);
    Spool spool;
    Err e = {};
    if (!print_set_spool_weight(ctx->deps->printing, a, id, in.remaining_g, in.note, ACTOR_AGENT, &spool, &e))
        return spool_error(a, "Setting the weight", id, &e, err);
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "spool", type_to_json(a, &T_SPOOL, &spool));
    json_set(a, out, "message", json_lit("The weight is recorded."));
    return true;
}

static bool history_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SpoolIdInput in = {};
    if (!tool_input(a, "spool_history", &T_SPOOL_ID_INPUT, input, &in, err)) return false;
    Str id = str_trim(in.spool_id);
    SpoolHistory history = {};
    Err e = {};
    if (!print_spool_history(ctx->deps->printing, a, id, &history, &e))
        return spool_error(a, "Reading the history", id, &e, err);
    *out = type_to_json(a, &T_SPOOL_HISTORY, &history);
    // The times as this machine's clock reads them.
    const Json *entries = json_get(out, "entries");
    for (size_t i = 0; i < history.entries.len && i < json_len(entries); i++)
        json_set(a, &entries->arr.items[i], "ts", json_from_str(local_time_text(a, history.entries.items[i].ts)));
    return true;
}

static bool remove_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SpoolIdInput in = {};
    if (!tool_input(a, "remove_spool", &T_SPOOL_ID_INPUT, input, &in, err)) return false;
    Str id = str_trim(in.spool_id);
    Err e = {};
    if (!print_remove_spool(ctx->deps->printing, a, id, &e)) {
        if (e.kind == PRINT_NOT_FOUND) return no_such_spool(a, id, "", err);
        return print_tool_error(a, "Removing the spool", &e, err);
    }
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "spool_id", json_from_str(id));
    json_set(a, out, "message", json_lit("The spool is removed from the stock."));
    return true;
}

static const Tool TOOLS[] = {
    {"add_spool", CAP_MANAGE_FILAMENT, ADD_SPOOL_DESCRIPTION, ADD_SPOOL_SCHEMA, nullptr, nullptr, add_call},
    {"load_spool", CAP_MANAGE_FILAMENT, LOAD_SPOOL_DESCRIPTION, LOAD_SPOOL_SCHEMA, nullptr, nullptr, load_call},
    {"set_spool_weight", CAP_MANAGE_FILAMENT, SET_SPOOL_WEIGHT_DESCRIPTION, SET_SPOOL_WEIGHT_SCHEMA, nullptr, nullptr,
     set_weight_call},
    {"spool_history", CAP_READ_DEVICES, SPOOL_HISTORY_DESCRIPTION, SPOOL_HISTORY_SCHEMA, READ_ONLY, nullptr,
     history_call},
    {"remove_spool", CAP_MANAGE_FILAMENT, REMOVE_SPOOL_DESCRIPTION, REMOVE_SPOOL_SCHEMA, nullptr, nullptr, remove_call},
};

void add_filament_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
