// The recordings of the Rust server (tests/golden/server/transcripts), as far as they run without the whole server:
// its API requests against the router. Left out: /mcp and /viewer, raw bytes on the wire, the WebSocket frames
// (stream.c) and what needs the mock plugin.
#include "_harness.h"
#include "test.h"

typedef struct Ids {
    Harness *h;
    StrMap bound; // "<spool-1>" -> the id this run made
} Ids;

// The placeholders that stand for an id of this run.
static bool is_id(Str s) { return str_starts(s, S("<spool-")) || str_starts(s, S("<preq-")); }

static Str fill(Ids *ids, Str text) {
    list_for(const StrPair, it, &ids->bound) text = str_replace(ids->h->a, text, it->key, it->value);
    return text;
}

// A recorded value as it was sent or answered: floats were kept as "f:<digits>".
static Str request_text(Ids *ids, const Json *v) {
    Str text = json_text(ids->h->a, v);
    for (;;) {
        ptrdiff_t at = str_find(text, S("\"f:"));
        if (at < 0) return fill(ids, text);
        ptrdiff_t end = str_find_char(str_from_pos(text, (size_t)at + 3), '"');
        text = str_fmt(ids->h->a, "%.*s%.*s%.*s", STR_ARG(str_sub(text, 0, (size_t)at)),
                       STR_ARG(str_sub(text, (size_t)at + 3, (size_t)(at + 3 + end))),
                       STR_ARG(str_from_pos(text, (size_t)(at + 4 + end))));
    }
}

// Where serde says it stopped depends on the order of the request's keys, which the recording does not keep.
static Str without_place(Str s) {
    ptrdiff_t at = str_find(s, S(" at line "));
    return at < 0 ? s : str_sub(s, 0, (size_t)at);
}

// Whether `got` is what was recorded. Keys may be in any order here: the recording sorted them.
static bool matches(Ids *ids, const Json *want, const Json *got) {
    if (!got) return false;
    if (want->type == J_STR) {
        Str w = want->s;
        if (str_eq(w, S("<TS>"))) return got->type == J_STR || got->type == J_INT;
        if (str_eq(w, S("<VERSION>")) || str_eq(w, S("<UPTIME>")) || str_eq(w, S("<DISK>"))) return true;
        if (str_starts(w, S("f:"))) {
            double a, b;
            return got->type == J_FLOAT && str_to_f64(str_from_pos(w, 2), &a) && json_f64(got, &b) && a == b;
        }
        if (got->type != J_STR) return false;
        if (is_id(w) && !str_is_some(strmap_get(&ids->bound, w))) strmap_set(ids->h->a, &ids->bound, w, got->s);
        return str_eq(without_place(fill(ids, w)), without_place(got->s));
    }
    if (want->type != got->type) return false;
    if (want->type == J_ARR) {
        if (want->arr.len != got->arr.len) return false;
        for (size_t i = 0; i < want->arr.len; i++)
            if (!matches(ids, &want->arr.items[i], &got->arr.items[i])) return false;
        return true;
    }
    if (want->type == J_OBJ) {
        if (want->obj.len != got->obj.len) return false;
        for (size_t i = 0; i < want->obj.len; i++)
            if (!matches(ids, &want->obj.fields[i].value, json_get_str(got, want->obj.fields[i].key))) return false;
        return true;
    }
    return json_eq(want, got);
}

typedef struct Plan {
    const char *file;
    Options options;
    int rows_before; // rows in the log that the server's start had made
    bool loose;      // successful bodies hold what only the whole server can make
    int expected;    // how many requests the file runs here, so that none is skipped unnoticed
} Plan;

static void run(const Plan *plan) {
    Harness *h = harness_new(plan->options);
    log_rows(h, plan->rows_before);
    Ids ids = {.h = h};
    Json doc;
    Err err = {};
    Str path = str_fmt(h->a, "server/transcripts/%s.json", plan->file);
    REQUIRE(json_parse(h->a, golden_read(h->a, str_c(h->a, path)), &doc, &err));
    int ran = 0, filed = 0;
    for (size_t i = 0; i < doc.arr.len; i++) {
        const Json *step = &doc.arr.items[i];
        if (!str_eq(json_str(json_get(step, "kind")), S("http"))) continue;
        const Json *request = json_get(step, "request"), *response = json_get(step, "response");
        Str name = json_str(json_get(step, "step")), target = json_str(json_get(request, "path"));
        test_context = str_c(h->a, str_fmt(h->a, "%s: %.*s", plan->file, STR_ARG(name)));
        // Filing is the agent's door (MCP): the request is made directly.
        if (str_eq(target, S("/mcp")) && str_eq(name, S("file"))) {
            Str id = seed(h);
            strmap_set(h->a, &ids.bound, str_fmt(h->a, "<preq-%d>", ++filed), id);
            continue;
        }
        if (str_starts(target, S("/mcp")) || str_starts(target, S("/viewer")) || json_get(request, "raw")) continue;
        int status = 0;
        int64_t recorded;
        if (json_i64(json_get(response, "status"), &recorded)) status = (int)recorded;

        Call c = {.method = str_c(h->a, json_str(json_get(request, "method"))),
                  .target = str_c(h->a, fill(&ids, target)),
                  .body = STR_NONE};
        const Json *body = json_get(request, "body"), *headers = json_get(request, "headers");
        if (json_get(body, "json")) c.body = request_text(&ids, json_get(body, "json"));
        if (json_get(body, "text")) c.body = json_str(json_get(body, "text"));
        for (size_t j = 0; j < json_len(headers); j++) {
            Str key = headers->obj.fields[j].key;
            const char *value = str_c(h->a, fill(&ids, headers->obj.fields[j].value.s));
            if (str_eq_nocase(key, S("content-type")))
                c.content_type = value;
            else if (str_eq_nocase(key, S("if-none-match")))
                c.header_name = "if-none-match", c.header_value = value;
        }

        // The recording only names the big body; the server's side of HTTP marks such a request.
        if (str_eq(name, S("oversized body"))) c.too_big = true, c.content_type = "application/json";

        const Json *want = json_get(response, "body");
        // A blob that the recording holds as text is stored first; one recorded only as a hash cannot be.
        bool blob = str_starts(target, S("/v1/blobs/")), empty = str_eq(name, S("empty"));
        if (blob && status == 200 && (json_get(want, "text") || empty))
            put(h, empty ? S("") : json_str(json_get(want, "text")));
        if (blob && (status == 500 || (status == 200 && json_get(want, "bytes")))) continue;
        if (str_eq(name, S("HEAD")) && str_starts(target, S("/v1/blobs/"))) continue;

        Reply r = call_full(h, c);
        ran++;
        test_checks++;
        if (r.status != status) {
            CHECK_FAILED("status %d, want %d: %.*s", r.status, status, STR_ARG(r.body));
            continue;
        }
        const Json *wanted_headers = json_get(response, "headers");
        const char *compared[] = {"content-type", "allow", "cache-control", "etag", "x-content-type-options"};
        for (size_t j = 0; j < COUNT_OF(compared); j++) {
            Str w = json_str(json_get(wanted_headers, compared[j]));
            if (str_is_some(w)) w = fill(&ids, w);
            CHECK_STR(header_get(&r.headers, compared[j]), w);
        }
        if (str_eq(json_str(json_get(request, "method")), S("HEAD"))) continue; // the server drops the body
        if (plan->loose && status < 300 && !str_eq(target, S("/health"))) continue;
        test_checks++;
        if (json_get(want, "json")) {
            if (!matches(&ids, json_get(want, "json"), &r.json))
                CHECK_FAILED("body %.*s, want %.*s", STR_ARG(r.body), STR_ARG(json_text(h->a, json_get(want, "json"))));
        } else if (json_get(want, "text")) {
            CHECK_STR(r.body, json_str(json_get(want, "text")));
        } else if (!want || want->type == J_NULL) {
            CHECK_INT(r.body.len, 0);
        }
    }
    test_context = plan->file;
    CHECK_INT(ran, plan->expected);
    harness_free(h);
}

static const Options mock = {.id = "dev_mock", .name = "Mock"};

TEST(health_and_routing) { run(&(Plan){"health_and_routing", mock, 2, false, 25}); }
TEST(methods_head_options) { run(&(Plan){"methods_head_options", mock, 2, true, 60}); }
TEST(blobs) { run(&(Plan){"blobs", mock, 0, false, 22}); }
TEST(spools) { run(&(Plan){"spools", mock, 0, false, 59}); }
TEST(queue_and_requests) { run(&(Plan){"queue_and_requests", mock, 2, true, 23}); }
TEST(start_next_errors) { run(&(Plan){"start_next_errors", mock, 0, false, 17}); }
TEST(stream_errors) { run(&(Plan){"stream_errors", mock, 0, false, 9}); }

TEST_MAIN
