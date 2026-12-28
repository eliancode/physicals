// The tool registry and the one place permissions are enforced, and the small helpers the tools share.
#include "base/hash.h"
#include "tools/internal.h"

#include <math.h>

struct ToolRegistry {
    Arena *a;
    LIST(Tool) tools; // sorted by name
};

ToolRegistry *tools_new(void) {
    ToolRegistry *r = xmalloc(sizeof *r);
    r->a = arena_new();
    return r;
}

void tools_free(ToolRegistry *r) {
    if (!r) return;
    arena_free(r->a);
    free(r);
}

Arena *tools_arena(ToolRegistry *r) { return r->a; }

// Where a tool of this name is, or belongs.
static size_t position(const ToolRegistry *r, Str name, bool *found) {
    size_t from = 0, to = r->tools.len;
    *found = false;
    while (from < to) {
        size_t mid = from + (to - from) / 2;
        int order = str_cmp(str_from(r->tools.items[mid].name), name);
        if (order == 0) *found = true;
        if (order == 0) return mid;
        if (order < 0)
            from = mid + 1;
        else
            to = mid;
    }
    return from;
}

static const char *keep(ToolRegistry *r, const char *text) { return text ? str_c(r->a, str_from(text)) : nullptr; }

bool tools_add(ToolRegistry *r, const Tool *t, Err *err) {
    if (!t->name || !t->name[0]) return fail(r->a, err, TOOL_FAILED, "a tool needs a name");
    bool found;
    size_t at = position(r, str_from(t->name), &found);
    if (found) return fail(r->a, err, TOOL_FAILED, "a tool named `%s` is already registered", t->name);
    Tool own = {
        .name = keep(r, t->name),
        .capability = t->capability,
        .description = keep(r, t->description),
        .input_schema = keep(r, t->input_schema),
        .annotations = keep(r, t->annotations),
        .meta = keep(r, t->meta),
        .call = t->call,
    };
    list_push(r->a, &r->tools, own);
    memmove(r->tools.items + at + 1, r->tools.items + at, (r->tools.len - 1 - at) * sizeof *r->tools.items);
    r->tools.items[at] = own;
    return true;
}

const Tool *tools_get(const ToolRegistry *r, Str name) {
    bool found;
    size_t at = position(r, name, &found);
    return found ? &r->tools.items[at] : nullptr;
}

void tools_names(const ToolRegistry *r, Arena *a, StrList *out) {
    *out = (StrList){};
    list_for(const Tool, t, &r->tools) list_push(a, out, str_from(t->name));
}

Json tools_describe(const ToolRegistry *r, Arena *a) {
    Json list = json_arr();
    list_for(const Tool, t, &r->tools) {
        Json v = json_obj();
        json_set(a, &v, "name", json_lit(t->name));
        json_set(a, &v, "description", json_lit(t->description));
        json_set(a, &v, "inputSchema", json_const(a, t->input_schema));
        if (t->annotations) json_set(a, &v, "annotations", json_const(a, t->annotations));
        if (t->meta) json_set(a, &v, "_meta", json_const(a, t->meta));
        json_push(a, &list, v);
    }
    return list;
}

bool tools_invoke(const ToolRegistry *r, const ToolContext *ctx, Arena *a, Str name, const Json *input, Json *out,
                  Err *err) {
    const Tool *tool = tools_get(r, name);
    if (!tool) {
        StrList names;
        tools_names(r, a, &names);
        Str list = str_join(a, names.items, names.len, S(", "));
        return fail(a, err, TOOL_UNKNOWN, "There is no tool named `%.*s`. The tools that exist are: %.*s.",
                    STR_ARG(name), STR_ARG(list));
    }

    Json empty = json_obj();
    if (!input || input->type == J_NULL) input = &empty;
    Json schema = json_const(a, tool->input_schema);
    StrList problems;
    schema_problems(a, &schema, input, &problems);
    if (problems.len) {
        Str list = str_join(a, problems.items, problems.len, S("; "));
        return fail(a, err, TOOL_INVALID, "The input to `%s` is not valid: %.*s. Fix these and call the tool again.",
                    tool->name, STR_ARG(list));
    }

    if (!permissions_allow(ctx->permissions, tool->capability))
        return fail(a, err, TOOL_DENIED,
                    "`%s` needs the `%s` capability, which this server's permission mode (`%s`) does not grant. The "
                    "person sets the mode in the server config. Do not retry this call unchanged; tell the person what "
                    "you wanted to do, or carry on without it.",
                    tool->name, capability_name(tool->capability), mode_name(ctx->permissions.mode));

    *out = json_null();
    return tool->call(ctx, a, input, out, err);
}

void tools_standard(ToolRegistry *r, const ToolDeps *deps) {
    add_briefing_tools(r, deps);
    add_device_tools(r, deps);
    add_time_lapse_tools(r, deps);
    add_print_tools(r, deps);
    add_manage_tools(r, deps);
    add_slice_tools(r, deps);
    add_filament_tools(r, deps);
    add_preview_tools(r, deps);
    add_feedback_tools(r, deps);
    add_memory_tools(r, deps);
    add_cad_tools(r, deps);
    add_sim_tools(r, deps);
    add_simulation_card_tools(r, deps);
    if (deps->print_log && str_is_some(deps->agent_summary_model)) add_summary_tools(r, deps);
    // Last: the card shows what the reading tools above answer.
    add_show_tools(r, deps);
}

// ---- shared helpers -------------------------------------------------------------------------------------------------

Json viewer_ref(Arena *a, const char *kind, Str sha256) {
    Json args = json_obj();
    json_set(a, &args, "kind", json_from_str(str_dup(a, str_from(kind))));
    json_set(a, &args, "sha256", json_from_str(str_dup(a, sha256)));
    Json v = json_obj();
    json_set(a, &v, "kind", json_from_str(str_dup(a, str_from(kind))));
    json_set(a, &v, "data_tool", json_lit("preview_data"));
    json_set(a, &v, "args", args);
    return v;
}

Json blob_view(Arena *a, const BlobRef *b) {
    Json v = json_obj();
    json_set(a, &v, "sha256", json_from_str(str_dup(a, b->sha256)));
    json_set(a, &v, "size_bytes", json_from_u64(b->size));
    json_set(a, &v, "name", json_from_str(str_dup(a, b->name)));
    return v;
}

bool is_sha256(Str s) { return is_hex(s, 64); }

bool tool_input(Arena *a, const char *tool, const Type *t, const Json *input, void *out, Err *err) {
    Err cause = {};
    if (type_read(a, t, input, out, &cause)) return true;
    return fail(a, err, TOOL_INVALID,
                "The input to `%s` could not be read: %.*s. Check the field names and types against the tool's input "
                "schema.",
                tool, STR_ARG(cause.msg));
}

bool stringify_map(Arena *a, const char *what, const Json *map, StrMap *out, Err *err) {
    *out = (StrMap){};
    if (!map || map->type == J_NULL) return true;
    if (map->type != J_OBJ) return fail(a, err, TOOL_INVALID, "`%s` must be an object.", what);
    Str bad = STR_NONE; // the first one by name, so the message does not depend on the order in the input
    for (size_t i = 0; i < map->obj.len; i++) {
        const JsonField *f = &map->obj.fields[i];
        const Json *v = &f->value;
        if (v->type == J_STR)
            strmap_set(a, out, str_dup(a, f->key), str_dup(a, v->s));
        else if (v->type == J_BOOL || v->type == J_INT || v->type == J_UINT || v->type == J_FLOAT)
            strmap_set(a, out, str_dup(a, f->key), json_text(a, v));
        else if (!str_is_some(bad) || str_cmp(f->key, bad) < 0)
            bad = f->key;
    }
    if (str_is_some(bad))
        return fail(a, err, TOOL_INVALID, "`%s.%.*s` must be a string, number or true/false.", what, STR_ARG(bad));
    return true;
}

Str print_time_text(Arena *a, uint32_t seconds) {
    uint32_t h = seconds / 3600, m = seconds % 3600 / 60;
    return h ? str_fmt(a, "%u h %u min", h, m) : str_fmt(a, "%u min", m);
}

double round2(double v) { return round(v * 100.0) / 100.0; }
