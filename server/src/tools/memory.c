// `record_observation` and `recall_observations`: the memory of the physical world (world.c).
//
// Open in every mode and never ask the person: they only add to and read a file of the server's own. An agent names its
// project by folder; the folder is resolved like any other path, so the same project always gets the same key.
#include "tools/internal.h"
#include <locale.h>
#include <wctype.h>

#define COMPONENT "physical_tools"
// One fact per observation: long enough for a sentence or three, short enough to scan a list of them.
#define MAX_TEXT_CHARS 500
#define MAX_NAME_CHARS 100
#define DEFAULT_LIMIT 50
#define MAX_LIMIT 200

#define RECORD_OBSERVATION_DESCRIPTION                                                                                 \
    "Add one fact about the physical world to the memory every agent thread on this machine shares: how a print "      \
    "turned out (from the person or a photo, never assumed), a physical object that now exists and where it is, "      \
    "a measured size, how the printer or a filament behaves, the workshop. Record it as soon as you learn it, "        \
    "without asking the person; one call per fact. With `project` it belongs to that project; without, to the "        \
    "whole machine (printers, filament, the room). The server already records each print that ends, so add what "      \
    "it cannot see: the result. When the person says how a print turned out, record it with that print's "             \
    "`print_request_id`."
#define RECORD_OBSERVATION_SCHEMA                                                                                      \
    "{\"type\": \"object\", \"required\": [\"kind\", \"text\"], \"properties\": {\"kind\": {\"type\": "                \
    "\"string\", \"enum\": [\"print\", \"object\", \"printer\", \"filament\", \"workshop\", \"other\"], "              \
    "\"description\": \"`print`: how a print turned out. `object`: a physical thing, where it is, its real "           \
    "sizes. `printer`: how a printer behaves. `filament`: how a material behaves. `workshop`: the room and the "       \
    "setup. `other`.\"}, \"text\": {\"type\": \"string\", \"description\": \"The fact, at most 500 characters, "       \
    "plain and specific: what, how much, who said so. E.g. \\\"Hook v3 (preq_…) printed fine; the 6 mm hole is "       \
    "0.3 mm tight, the person drilled it out.\\\"\"}, \"project\": {\"type\": \"string\", \"description\": "           \
    "\"Optional: the absolute path of your project's folder, when the fact is about this project. Leave it out "       \
    "for facts about the printers, filament or workshop that every project should know.\"}, "                          \
    "\"print_request_id\": {\"type\": \"string\", \"description\": \"Optional: the print request it is "               \
    "about.\"}, \"thread_id\": {\"type\": \"string\", \"description\": \"Optional: your thread id (`echo "             \
    "$T3CODE_THREAD_ID`).\"}}, \"additionalProperties\": false}"
#define RECALL_OBSERVATIONS_DESCRIPTION                                                                                \
    "Read the shared memory of the physical world, newest first: what has been printed and how it turned out, "        \
    "objects that exist, how the printers and filaments behave. Call it before designing or printing, with your "      \
    "project's folder: you get that project's observations and the machine-wide ones. Without `project` you get "      \
    "every project's. Narrow it with `kind` or `query` (words that must all appear)."
#define RECALL_OBSERVATIONS_SCHEMA                                                                                     \
    "{\"type\": \"object\", \"properties\": {\"project\": {\"type\": \"string\", \"description\": \"Optional: "        \
    "the absolute path of your project's folder. Returns its observations and the machine-wide ones.\"}, "             \
    "\"kind\": {\"type\": \"string\", \"enum\": [\"print\", \"object\", \"printer\", \"filament\", \"workshop\", "     \
    "\"other\"], \"description\": \"Optional: only this kind.\"}, \"query\": {\"type\": \"string\", "                  \
    "\"description\": \"Optional: words that must all appear in the text, any case, e.g. \\\"hook petg\\\".\"}, "      \
    "\"limit\": {\"type\": \"integer\", \"minimum\": 1, \"maximum\": 200, \"description\": \"Optional: how many "      \
    "of the newest matches to return; default 50.\"}}, \"additionalProperties\": false}"

static const EnumName kind_names[] = {{OBS_PRINT, "print"},
                                      {OBS_OBJECT, "object"},
                                      {OBS_PRINTER, "printer"},
                                      {OBS_FILAMENT, "filament"},
                                      {OBS_WORKSHOP, "workshop"},
                                      {OBS_OTHER, "other"},
                                      {0, nullptr}};
static const Type T_KIND = {
    .kind = K_ENUM, .name = "ObservationKind", .size = sizeof(ObservationKind), .names = kind_names};
typedef struct OptKind {
    bool has;
    ObservationKind v;
} OptKind;
static const Type T_OPT_KIND = {.kind = K_OPT, .size = sizeof(OptKind), .item = &T_KIND};
// A table of its own, so a wrong `limit` is refused with the Rust server's word for the type.
typedef struct OptLimit {
    bool has;
    size_t v;
} OptLimit;
static const Type T_OPT_LIMIT = {.kind = K_OPT, .size = sizeof(OptLimit), .item = &T_USIZE};

typedef struct RecordInput {
    ObservationKind kind;
    Str text;
    Str project, print_request_id, thread_id; // optional
} RecordInput;
static const Field record_fields[] = {
    FIELD(RecordInput, kind, T_KIND),         FIELD(RecordInput, text, T_STR),
    FIELD(RecordInput, project, T_OPT_STR),   FIELD(RecordInput, print_request_id, T_OPT_STR),
    FIELD(RecordInput, thread_id, T_OPT_STR), FIELDS_END,
};
static const Type T_RECORD_INPUT = TYPE_STRICT(RecordInput, record_fields);

typedef struct RecallInput {
    Str project; // optional
    OptKind kind;
    Str query; // optional
    OptLimit limit;
} RecallInput;
static const Field recall_fields[] = {
    FIELD(RecallInput, project, T_OPT_STR),
    FIELD_F(RecallInput, kind, T_OPT_KIND, F_DEFAULT),
    FIELD(RecallInput, query, T_OPT_STR),
    FIELD_F(RecallInput, limit, T_OPT_LIMIT, F_DEFAULT),
    FIELDS_END,
};
static const Type T_RECALL_INPUT = TYPE_STRICT(RecallInput, recall_fields);

// The project's folder as a stable key: canonical, inside the server's roots, and a folder. STR_NONE without one.
static bool project_key(const ToolContext *ctx, Arena *a, Str project, Str *key, Err *err) {
    *key = STR_NONE;
    if (!str_is_some(project)) return true;
    project = str_trim(project);
    if (project.len == 0) return true;
    Str path;
    if (!resolve_existing(a, &ctx->roots, project, &path, err)) return false;
    if (!dir_exists(path))
        return fail(a, err, TOOL_INVALID,
                    "`project` must be your project's folder, and `%.*s` is a file. Pass the folder, e.g. the "
                    "repository's root.",
                    STR_ARG(path));
    *key = utf8_lossy(a, path);
    return true;
}

static bool trimmed(Arena *a, const char *field, Str text, size_t max, Str *out, Err *err) {
    *out = str_is_some(text) ? str_trim(text) : S("");
    size_t len = utf8_count(*out);
    if (len > max)
        return fail(a, err, TOOL_INVALID,
                    "`%s` is %zu characters; the limit is %zu. Record one fact per observation: split it up or "
                    "shorten it, and call the tool again.",
                    field, len, max);
    return true;
}

static bool optional_name(Arena *a, const char *field, Str text, Str *out, Err *err) {
    if (!trimmed(a, field, text, MAX_NAME_CHARS, out, err)) return false;
    if (out->len == 0) *out = STR_NONE;
    return true;
}

static bool record_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    RecordInput in = {};
    if (!tool_input(a, "record_observation", &T_RECORD_INPUT, input, &in, err)) return false;
    Str text, request_id, project, thread_id;
    if (!trimmed(a, "text", in.text, MAX_TEXT_CHARS, &text, err)) return false;
    if (text.len == 0) return fail(a, err, TOOL_INVALID, "`text` must not be empty.");
    if (!optional_name(a, "print_request_id", in.print_request_id, &request_id, err)) return false;
    if (str_is_some(request_id) && !str_starts(request_id, S(PRINT_REQUEST_PREFIX)))
        return fail(a, err, TOOL_INVALID,
                    "`print_request_id` `%.*s` is not a print request id; they start with `" PRINT_REQUEST_PREFIX "`.",
                    STR_ARG(request_id));
    if (!project_key(ctx, a, in.project, &project, err)) return false;
    Observation o = {};
    observation_init(a, &o, BY_AGENT, in.kind, text);
    o.project = project;
    o.print_request_id = request_id;
    if (!optional_name(a, "thread_id", in.thread_id, &thread_id, err)) return false;
    o.thread_id = thread_id;
    Err e = {};
    if (!world_append(ctx->deps->world, a, &o, &e))
        return fail(a, err, TOOL_FAILED, "Saving the observation: %.*s", STR_ARG(e.msg));
    // The observation is saved; a print log that cannot be written must not make the call look failed, or the agent
    // records the same fact again.
    Str warning = STR_NONE;
    if (ctx->deps->print_log && str_is_some(o.print_request_id)) {
        PrintLogEntry line = {.kind = LOG_OUTCOME};
        outcome_record_init(a, &line.outcome, o.print_request_id, o.text, o.at);
        if (!print_log_append(ctx->deps->print_log, a, &line, &e)) {
            log_warn("print log: %.*s", STR_ARG(e.msg));
            warning = str_fmt(a,
                              "The observation is saved, but the print log could not be written: %.*s. Do not record "
                              "it again; tell the person, who can check the server's data folder.",
                              STR_ARG(e.msg));
        }
    }
    Str scope = str_is_some(o.project) ? str_fmt(a, "the project at %.*s", STR_ARG(o.project)) : S("the whole machine");
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "observation_id", json_from_str(o.id));
    json_set(a, out, "scope", json_from_str(scope));
    if (str_is_some(warning)) json_set(a, out, "warning", json_from_str(warning));
    return true;
}

// Lower case for all of Unicode, as Rust's str::to_lowercase: a capital sigma that ends a word becomes a final one.
static Str lowercase(Arena *a, Str s, locale_t locale) {
    Buf out = {};
    uint32_t before = 0;
    for (size_t pos = 0; pos < s.len;) {
        uint32_t cp = utf8_next(s, &pos), low = cp;
        if (cp == 0x130) { // the one character whose lower case is two
            buf_str(&out, S("i\xcc\x87"));
            before = cp;
            continue;
        }
        if (cp < 0x80) {
            if (cp >= 'A' && cp <= 'Z') low = cp + ('a' - 'A');
        } else if (cp == 0x3A3) {
            size_t peek = pos;
            bool ends = peek >= s.len || !iswalpha_l((wint_t)utf8_next(s, &peek), locale);
            low = ends && before && iswalpha_l((wint_t)before, locale) ? 0x3C2 : 0x3C3;
        } else if (locale) {
            low = (uint32_t)towlower_l((wint_t)cp, locale);
        }
        char bytes[4];
        buf_add(&out, bytes, utf8_encode(low, bytes));
        before = cp;
    }
    return buf_take(&out, a);
}

static bool recall_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    RecallInput in = {};
    if (!tool_input(a, "recall_observations", &T_RECALL_INPUT, input, &in, err)) return false;
    Str project;
    if (!project_key(ctx, a, in.project, &project, err)) return false;
    locale_t locale = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    StrList words = {};
    Str rest = str_is_some(in.query) ? in.query : S(""), word;
    while (str_next_word(&rest, &word)) list_push(a, &words, lowercase(a, word, locale));
    uint64_t limit = in.limit.has ? in.limit.v : DEFAULT_LIMIT;
    limit = limit < 1 ? 1 : MIN(limit, MAX_LIMIT);
    ObservationList all = {};
    Err e = {};
    if (!world_read(ctx->deps->world, a, &all, &e)) {
        if (locale) freelocale(locale);
        return fail(a, err, TOOL_FAILED, "Reading the observations: %.*s", STR_ARG(e.msg));
    }
    size_t matching = 0;
    Json shown = json_arr();
    for (size_t i = all.len; i > 0; i--) {
        const Observation *o = &all.items[i - 1];
        if (str_is_some(project) && str_is_some(o->project) && !str_eq(project, o->project)) continue;
        if (in.kind.has && in.kind.v != o->kind) continue;
        bool every = true;
        if (words.len) {
            Str text = lowercase(a, o->text, locale);
            list_for(Str, w, &words) every = every && str_has(text, *w);
        }
        if (!every) continue;
        matching++;
        if (shown.arr.len >= limit) continue;
        Json v = json_obj();
        json_set(a, &v, "id", json_from_str(o->id));
        json_set(a, &v, "at", json_from_str(local_time_text(a, o->at)));
        json_set(a, &v, "kind", type_to_json(a, &T_KIND, &o->kind));
        json_set(a, &v, "by", json_lit(o->by == BY_SERVER ? "server" : "agent"));
        json_set(a, &v, "text", json_from_str(o->text));
        json_set(a, &v, "scope", json_lit(str_is_some(o->project) ? "project" : "machine"));
        if (!str_is_some(project) && str_is_some(o->project)) json_set(a, &v, "project", json_from_str(o->project));
        if (str_is_some(o->print_request_id)) json_set(a, &v, "print_request_id", json_from_str(o->print_request_id));
        json_push(a, &shown, v);
    }
    if (locale) freelocale(locale);
    *out = json_obj();
    json_set(a, out, "matching", json_from_u64(matching));
    json_set(a, out, "observations", shown);
    return true;
}

static const Tool TOOLS[] = {
    {"record_observation", CAP_MEMORY, RECORD_OBSERVATION_DESCRIPTION, RECORD_OBSERVATION_SCHEMA,
     "{\"destructiveHint\":false,\"readOnlyHint\":false}", nullptr, record_call},
    {"recall_observations", CAP_MEMORY, RECALL_OBSERVATIONS_DESCRIPTION, RECALL_OBSERVATIONS_SCHEMA, READ_ONLY, nullptr,
     recall_call},
};

void add_memory_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
