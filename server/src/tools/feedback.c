// `file_feedback` and `list_feedback`: agents' complaints and feature requests about physical-tools itself.
//
// Open in every mode and never ask the person: they only add to and read a file of the server's own. The file is
// `<data_dir>/feedback.jsonl`, one JSON object per line, outside any repository, because what an agent writes may name
// the person's other projects. Each line is one append, so calls from several threads never interleave.
#include "tools/internal.h"
#include <errno.h>

#define MAX_TITLE_CHARS 120
#define MAX_DETAILS_CHARS 4000
#define MAX_NAME_CHARS 100 // for `tool` and `thread_id`, which are names
// `list_feedback` shows this many of the newest reports, with this much of each one's details: enough to recognise a
// duplicate without filling the agent's context.
#define MAX_LISTED 100
#define EXCERPT_CHARS 300

#define FILE_FEEDBACK_DESCRIPTION                                                                                      \
    "File a complaint or a feature request about these physical tools, for the people who maintain them. Use it "      \
    "freely, without asking the person: when a tool failed or surprised you, an error or description misled you, "     \
    "you had to work around something, or a tool or option you needed does not exist. One call per problem, with "     \
    "what you were doing and what would have helped. Check `list_feedback` first and do not file what is already "     \
    "there. It does not fix anything now, so carry on with your task."
#define FILE_FEEDBACK_SCHEMA                                                                                           \
    "{\"type\": \"object\", \"required\": [\"kind\", \"title\", \"details\"], \"properties\": {\"kind\": "             \
    "{\"type\": \"string\", \"enum\": [\"complaint\", \"feature_request\"], \"description\": \"`complaint`: "          \
    "something that exists is broken, confusing or in the way. `feature_request`: something is missing.\"}, "          \
    "\"title\": {\"type\": \"string\", \"description\": \"The problem or wish in one line, at most 120 "               \
    "characters.\"}, \"details\": {\"type\": \"string\", \"description\": \"What you were doing, what happened, "      \
    "and what would have helped. At most 4000 characters. No secrets.\"}, \"tool\": {\"type\": \"string\", "           \
    "\"description\": \"Optional: the tool it is about, e.g. `slice_model`.\"}, \"thread_id\": {\"type\": "            \
    "\"string\", \"description\": \"Optional: your thread id (`echo $T3CODE_THREAD_ID`), so the maintainer can "       \
    "see what happened.\"}}, \"additionalProperties\": false}"
#define LIST_FEEDBACK_DESCRIPTION                                                                                      \
    "List the complaints and feature requests already filed about these physical tools, newest first. Call it "        \
    "before `file_feedback`, so the same problem is not filed twice. Long details are cut short."
#define LIST_FEEDBACK_SCHEMA "{\"type\": \"object\", \"properties\": {}, \"additionalProperties\": false}"

typedef enum FeedbackKind { FEEDBACK_COMPLAINT, FEEDBACK_FEATURE_REQUEST } FeedbackKind;
static const EnumName kind_names[] = {
    {FEEDBACK_COMPLAINT, "complaint"}, {FEEDBACK_FEATURE_REQUEST, "feature_request"}, {0, nullptr}};
static const Type T_KIND = {.kind = K_ENUM, .name = "Kind", .size = sizeof(FeedbackKind), .names = kind_names};

typedef struct Input {
    FeedbackKind kind;
    Str title, details, tool, thread_id; // the last two optional
} Input;
static const Field input_fields[] = {
    FIELD(Input, kind, T_KIND),    FIELD(Input, title, T_STR),         FIELD(Input, details, T_STR),
    FIELD(Input, tool, T_OPT_STR), FIELD(Input, thread_id, T_OPT_STR), FIELDS_END,
};
static const Type T_INPUT = TYPE_STRUCT(Input, input_fields);

// One line of the file.
typedef struct Entry {
    Str id;
    int64_t at; // Unix time in milliseconds
    Str server_version;
    FeedbackKind kind;
    Str title, details, tool, thread_id;
} Entry;
static const Field entry_fields[] = {
    FIELD(Entry, id, T_STR),
    FIELD(Entry, at, T_I64),
    FIELD(Entry, server_version, T_STR),
    FIELD(Entry, kind, T_KIND),
    FIELD(Entry, title, T_STR),
    FIELD(Entry, details, T_STR),
    FIELD_F(Entry, tool, T_OPT_STR, F_SKIP_NONE),
    FIELD_F(Entry, thread_id, T_OPT_STR, F_SKIP_NONE),
    FIELDS_END,
};
static const Type T_ENTRY = TYPE_STRUCT(Entry, entry_fields);

// `text` trimmed, refused when it is longer than `max` characters.
static bool within(Arena *a, const char *field, Str text, size_t max, Str *out, Err *err) {
    *out = str_trim(text);
    size_t len = utf8_count(*out);
    if (len > max)
        return fail(a, err, TOOL_INVALID,
                    "`%s` is %zu characters; the limit is %zu. Shorten it and call the tool again.", field, len, max);
    return true;
}

// An optional name: absent or blank is STR_NONE.
static bool optional_name(Arena *a, const char *field, Str text, Str *out, Err *err) {
    if (!within(a, field, str_is_some(text) ? text : S(""), MAX_NAME_CHARS, out, err)) return false;
    if (out->len == 0) *out = STR_NONE;
    return true;
}

static bool file_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    Input in = {};
    if (!tool_input(a, "file_feedback", &T_INPUT, input, &in, err)) return false;
    Entry entry = {.server_version = S(PHYSICAL_VERSION), .kind = in.kind};
    if (!within(a, "title", in.title, MAX_TITLE_CHARS, &entry.title, err)) return false;
    if (!within(a, "details", in.details, MAX_DETAILS_CHARS, &entry.details, err)) return false;
    if (entry.title.len == 0 || entry.details.len == 0)
        return fail(a, err, TOOL_INVALID, "`title` and `details` must not be empty.");
    entry.id = id_new(a, "fb_");
    entry.at = now_ms();
    if (!optional_name(a, "tool", in.tool, &entry.tool, err)) return false;
    if (!optional_name(a, "thread_id", in.thread_id, &entry.thread_id, err)) return false;
    Str json = type_to_text(a, &T_ENTRY, &entry);
    Str line = str_fmt(a, "%.*s\n", STR_ARG(json));
    Err e = {};
    if (!file_append(a, ctx->deps->feedback_file, line, &e)) {
        Str why = os_error(a, e.kind);
        return fail(a, err, TOOL_FAILED, "Saving the feedback: %.*s", STR_ARG(why));
    }
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "feedback_id", json_from_str(entry.id));
    json_set(a, out, "message", json_lit("Recorded for the maintainers. Carry on with your task."));
    return true;
}

static bool list_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    Str text = S("");
    Err e = {};
    if (!file_read(a, ctx->deps->feedback_file, SIZE_MAX, &text, &e)) {
        if (e.kind != ENOENT) {
            Str why = os_error(a, e.kind);
            return fail(a, err, TOOL_FAILED, "Reading the feedback: %.*s", STR_ARG(why));
        }
        text = S("");
    }
    // The person may edit the file by hand, so a line that is not a report is skipped, not an error.
    LIST(Entry) entries = {};
    Str rest = utf8_lossy(a, text), line;
    while (str_next_line(&rest, &line)) {
        Entry entry = {};
        Err ignored = {};
        if (type_parse(a, &T_ENTRY, line, &entry, &ignored)) list_push(a, &entries, entry);
    }
    Json listed = json_arr();
    for (size_t i = entries.len; i > 0 && listed.arr.len < MAX_LISTED; i--) {
        const Entry *entry = &entries.items[i - 1];
        Str details = str_chars(entry->details, 0, EXCERPT_CHARS);
        if (details.len < entry->details.len) details = str_fmt(a, "%.*s…", STR_ARG(details));
        Json v = json_obj();
        json_set(a, &v, "id", json_from_str(entry->id));
        json_set(a, &v, "kind", type_to_json(a, &T_KIND, &entry->kind));
        json_set(a, &v, "tool", json_from_str(entry->tool));
        json_set(a, &v, "title", json_from_str(entry->title));
        json_set(a, &v, "details", json_from_str(details));
        json_push(a, &listed, v);
    }
    *out = json_obj();
    json_set(a, out, "total", json_from_u64(entries.len));
    json_set(a, out, "feedback", listed);
    return true;
}

static const Tool TOOLS[] = {
    {"file_feedback", CAP_FEEDBACK, FILE_FEEDBACK_DESCRIPTION, FILE_FEEDBACK_SCHEMA,
     "{\"destructiveHint\":false,\"readOnlyHint\":false}", nullptr, file_call},
    {"list_feedback", CAP_FEEDBACK, LIST_FEEDBACK_DESCRIPTION, LIST_FEEDBACK_SCHEMA, READ_ONLY, nullptr, list_call},
};

void add_feedback_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
