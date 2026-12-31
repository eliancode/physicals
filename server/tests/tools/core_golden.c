// The Rust server's transcripts (tests/golden/server) of everything /mcp, the viewer and the card answer, replayed over
// a real HTTP server on a port the kernel picks. Only what needs the rest of the server is left out.
#include "codec/codec.h"
#include "test.h"
#include "tools/_core_kit.h"

#include "base/hash.h"

#include <stdatomic.h>

#define GOLDEN "server/transcripts/"

// ---- a printer that answers as the transcripts' mock did: printing from the moment it is started
// ----------------------

typedef struct Mock {
    Printer base;
    Arena *a;
    Mutex mutex;
    Str job;
} Mock;

static bool mock_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    Mock *m = (Mock *)p;
    lock(&m->mutex);
    *out = status_offline(p->info.id);
    out->state = str_is_some(m->job) ? PRINTER_PRINTING : PRINTER_IDLE;
    out->nozzle_c = out->bed_c = SOME(OptF32, 25.0F);
    if (str_is_some(m->job)) {
        out->job_file = str_dup(a, m->job);
        out->progress = SOME(OptF32, 0.0F);
    }
    unlock(&m->mutex);
    return true;
}

static bool mock_upload(Printer *p, Arena *a, Str name, Str data, Cancel *cancel, Err *err) { return true; }

static bool mock_start(Printer *p, Arena *a, Str name, StartOptions options, Err *err) {
    Mock *m = (Mock *)p;
    lock(&m->mutex);
    m->job = str_dup(m->a, name);
    unlock(&m->mutex);
    return true;
}

static void mock_free(Printer *p) {
    Mock *m = (Mock *)p;
    topic_free(p->updates);
    arena_free(m->a);
    free(m);
}

static const PrinterOps mock_ops = {
    .status = mock_status, .upload = mock_upload, .start = mock_start, .free = mock_free};

static Printer *mock_new(void) {
    static Str materials[] = {{"PLA", 3}};
    Mock *m = xmalloc(sizeof *m);
    m->a = arena_new();
    mutex_init(&m->mutex);
    m->base.ops = &mock_ops;
    atomic_init(&m->base.refs, 1);
    m->base.updates = topic_new(16);
    m->base.info =
        (DeviceInfo){.id = S("dev_mock"), .driver = S("mock"), .name = S("Mock"), .model = S("Mock Printer")};
    m->base.profile = (PrinterProfile){
        .bed_mm = {180, 180, 150}, .nozzle_mm = 0.4F, .preset_family = S("mock"), .materials = {materials, 1, 1}};
    return &m->base;
}

// ---- the replay
// ------------------------------------------------------------------------------------------------------

typedef struct Replay {
    Arena *a;
    Cancel *shutdown;
    HttpServer *server;
    HttpClient *client;
    uint16_t port;
    // Applied to what the server answers (`key` becomes `value`) and backwards to what is sent.
    LIST(StrPair) literals;
} Replay;

static void literal(Replay *r, Str actual, const char *placeholder) {
    list_push(r->a, &r->literals, ((StrPair){str_dup(r->a, actual), str_from(placeholder)}));
}

static Str as_golden(const Replay *r, Arena *a, Str s) {
    s = str_replace(a, s, S("cad_guide, "), S("")); // the one tool the rewrite added
    list_for(const StrPair, it, &r->literals) s = str_replace(a, s, it->key, it->value);
    return s;
}

static Str as_sent(const Replay *r, Arena *a, Str s) {
    list_for(const StrPair, it, &r->literals) s = str_replace(a, s, it->value, it->key);
    return s;
}

static Replay *replay_start(const Router *router) {
    Arena *a = arena_new();
    Replay *r = NEW(a, Replay);
    r->a = a;
    Err err = {};
    int fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    r->port = socket_port(fd);
    if (r->port == 7878) die("that port belongs to the real server");
    r->shutdown = cancel_new();
    r->server = http_serve(fd, router, 0, r->shutdown);
    r->client = http_client_new();
    literal(r, str_fmt(a, "127.0.0.1:%u", r->port), "127.0.0.1:<PORT>");
    return r;
}

static void replay_stop(Replay *r) {
    http_client_free(r->client);
    cancel_fire(r->shutdown);
    http_server_join(r->server, 2000);
    cancel_unref(r->shutdown);
    arena_free(r->a);
}

static Json transcript(Arena *a, const char *name) {
    Str text = golden_read(a, str_c(a, str_fmt(a, GOLDEN "%s.json", name)));
    Json v;
    Err err = {};
    // The files nest deeper than the parser allows for a request, so only the steps are read one by one.
    if (!json_parse(a, text, &v, &err)) die("%s: %.*s", name, STR_ARG(err.msg));
    return v;
}

// A golden value back to what was sent: "f:1.5" is a float, {"$json": v} is JSON inside a string.
static Json unconvert(const Replay *r, Arena *a, const Json *v) {
    if (v->type == J_STR) {
        double number;
        if (str_starts(v->s, S("f:")) && str_to_f64(str_from_pos(v->s, 2), &number)) return json_from_f64(number);
        return json_from_str(as_sent(r, a, v->s));
    }
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, unconvert(r, a, &v->arr.items[i]));
        return out;
    }
    if (v->type == J_OBJ) {
        const Json *inner = json_get(v, "$json");
        if (inner) {
            Json value = unconvert(r, a, inner);
            return json_from_str(json_text(a, &value));
        }
        Json out = json_obj();
        for (size_t i = 0; i < v->obj.len; i++)
            json_set_str(a, &out, as_sent(r, a, v->obj.fields[i].key), unconvert(r, a, &v->obj.fields[i].value));
        return out;
    }
    return *v;
}

// The texts too long for a transcript are beside it, compressed.
static Str large(Arena *a, Str hash) {
    Str packed = golden_read(a, str_c(a, str_fmt(a, GOLDEN "large/%.*s.gz", STR_ARG(hash))));
    Str out;
    Err err = {};
    if (!reader_all(a, reader_gzip(a, reader_mem(a, packed)), 1 << 24, &out, &err))
        die("large: %.*s", STR_ARG(err.msg));
    return out;
}

static void same_text(Arena *a, Str got, Str want, Str where) {
    test_checks++;
    if (str_eq(got, want)) return;
    size_t at = 0;
    while (at < got.len && at < want.len && got.ptr[at] == want.ptr[at]) at++;
    size_t from = at < 60 ? 0 : at - 60;
    Str g = str_sub(got, from, at + 100), w = str_sub(want, from, at + 100);
    CHECK_FAILED("%.*s: differs at byte %zu (%zu and %zu bytes)\n   got  %.*s\n   want %.*s", STR_ARG(where), at,
                 got.len, want.len, STR_ARG(g), STR_ARG(w));
}

static void match(const Replay *r, Arena *a, const Json *want, const Json *got, Str where) {
    if (!got) {
        test_checks++;
        CHECK_FAILED("%.*s: missing", STR_ARG(where));
        return;
    }
    if (want->type == J_STR) {
        Str w = want->s;
        double number;
        if (str_starts(w, S("f:")) && str_to_f64(str_from_pos(w, 2), &number)) {
            test_checks++;
            if (got->type != J_FLOAT || got->f != number) {
                Str text = json_text(a, got);
                CHECK_FAILED("%.*s: got %.*s, want %.*s", STR_ARG(where), STR_ARG(text), STR_ARG(w));
            }
            return;
        }
        if (str_eq(w, S("<TIME>")) || str_eq(w, S("<VERSION>")) || str_eq(w, S("<TS>"))) {
            test_checks++;
            if (got->type != J_STR && got->type != J_INT) CHECK_FAILED("%.*s: not %.*s", STR_ARG(where), STR_ARG(w));
            return;
        }
        if (got->type != J_STR) {
            Str text = json_text(a, got);
            test_checks++;
            CHECK_FAILED("%.*s: got %.*s, want a string", STR_ARG(where), STR_ARG(text));
            return;
        }
        same_text(a, as_golden(r, a, got->s), w, where);
        return;
    }
    const Json *inner = json_get(want, "$json");
    if (inner) {
        Json parsed;
        Err err = {};
        test_checks++;
        if (got->type != J_STR || !json_parse(a, got->s, &parsed, &err))
            CHECK_FAILED("%.*s: not JSON in a string", STR_ARG(where));
        else
            match(r, a, inner, &parsed, where);
        return;
    }
    Str hash = json_str(json_get(want, "$large"));
    if (str_is_some(hash)) {
        test_checks++;
        if (got->type != J_STR)
            CHECK_FAILED("%.*s: not a string", STR_ARG(where));
        else
            same_text(a, as_golden(r, a, got->s), large(a, hash), where);
        return;
    }
    test_checks++;
    if (want->type == J_OBJ) {
        if (got->type != J_OBJ || got->obj.len != want->obj.len) {
            Str g = json_text(a, got), w = json_text(a, want);
            CHECK_FAILED("%.*s:\n   got  %.*s\n   want %.*s", STR_ARG(where), (int)MIN(g.len, 1500), g.ptr,
                         (int)MIN(w.len, 1500), w.ptr);
            return;
        }
        for (size_t i = 0; i < want->obj.len; i++) {
            Str key = want->obj.fields[i].key;
            match(r, a, &want->obj.fields[i].value, json_get_str(got, as_sent(r, a, key)),
                  str_fmt(a, "%.*s.%.*s", STR_ARG(where), STR_ARG(key)));
        }
    } else if (want->type == J_ARR) {
        if (got->type != J_ARR || got->arr.len != want->arr.len) {
            CHECK_FAILED("%.*s: got %zu items, want %zu", STR_ARG(where), json_len(got), want->arr.len);
            return;
        }
        for (size_t i = 0; i < want->arr.len; i++)
            match(r, a, &want->arr.items[i], &got->arr.items[i], str_fmt(a, "%.*s[%zu]", STR_ARG(where), i));
    } else if (!json_eq(want, got)) {
        Str g = json_text(a, got), w = json_text(a, want);
        CHECK_FAILED("%.*s: got %.*s, want %.*s", STR_ARG(where), STR_ARG(g), STR_ARG(w));
    }
}

// Sends a step's request (with `body` instead of the recorded one when it is set) and compares the answer.
static void step(Replay *r, const Json *entry, Str body) {
    Arena *a = arena_new();
    const Json *request = json_get(entry, "request"), *response = json_get(entry, "response");
    Str name = json_str(json_get(entry, "step"));
    test_context = str_c(r->a, name);

    Str method = json_str(json_get(request, "method"));
    Str path = as_sent(r, a, json_str(json_get(request, "path")));
    HttpCall call = {.method = str_c(a, method),
                     .url = str_fmt(a, "http://127.0.0.1:%u%.*s", r->port, STR_ARG(path)),
                     .max_body = 1 << 24};
    const Json *headers = json_get(request, "headers");
    for (size_t i = 0; headers && i < headers->obj.len; i++)
        header_set(a, &call.headers, str_c(a, headers->obj.fields[i].key), headers->obj.fields[i].value.s);
    const Json *recorded = json_get(request, "body");
    if (str_is_some(body)) {
        // Bodies the harness could not write down were recorded without their headers too.
        if (!header_get(&call.headers, "content-type").ptr)
            header_set(a, &call.headers, "content-type", S("application/json"));
        call.body = body;
    } else if (json_get(recorded, "json")) {
        Json v = unconvert(r, a, json_get(recorded, "json"));
        call.body = json_text(a, &v);
    } else {
        call.body = as_sent(r, a, json_str(json_get(recorded, "text")));
    }

    HttpReply reply = {};
    Err err = {};
    test_checks++;
    if (!http_call(a, r->client, &call, &reply, &err)) {
        CHECK_FAILED("no answer: %.*s", STR_ARG(err.msg));
        arena_free(a);
        return;
    }
    int64_t status = 0;
    json_i64(json_get(response, "status"), &status);
    CHECK_INT(reply.status, status);

    const Json *want_headers = json_get(response, "headers");
    size_t expected = 0;
    for (size_t i = 0; want_headers && i < want_headers->obj.len; i++) {
        const JsonField *f = &want_headers->obj.fields[i];
        if (str_eq(f->key, S("connection"))) continue;
        expected++;
        Str got = header_get(&reply.headers, str_c(a, f->key));
        same_text(a, str_is_some(got) ? got : S("(none)"), f->value.s, str_fmt(a, "header %.*s", STR_ARG(f->key)));
    }
    size_t sent = 0;
    list_for(const Header, h, &reply.headers) if (!str_eq_nocase(h->name, S("date")) &&
                                                  !str_eq_nocase(h->name, S("content-length")) &&
                                                  !str_eq_nocase(h->name, S("connection"))) sent++;
    CHECK_INT(sent, expected);

    const Json *want = json_get(response, "body");
    if (!want || want->type == J_NULL) {
        CHECK_STR(reply.body, S(""));
    } else if (json_get(want, "json")) {
        Json got;
        if (!json_parse(a, reply.body, &got, &err))
            CHECK_FAILED("the body is not JSON: %.*s", (int)MIN(reply.body.len, 300), reply.body.ptr);
        else
            match(r, a, json_get(want, "json"), &got, S("body"));
    } else if (json_get(want, "text")) {
        same_text(a, as_golden(r, a, reply.body), json_str(json_get(want, "text")), S("body"));
    } else {
        int64_t bytes = 0;
        json_i64(json_get(want, "bytes"), &bytes);
        CHECK_INT(reply.body.len, bytes);
        CHECK_STR(sha256_hex(a, reply.body), json_str(json_get(want, "sha256")));
    }
    arena_free(a);
}

static bool is_step(const Json *entry, const char *name) {
    return str_eq(json_str(json_get(entry, "step")), str_from(name));
}

static const Json *find_step(const Json *list, const char *name) {
    for (size_t i = 0; i < json_len(list); i++)
        if (is_step(json_at(list, i), name)) return json_at(list, i);
    die("no step %s", name);
}

// ---- the server under test
// -------------------------------------------------------------------------------------------

// A registry, the viewer's resource and the routes of this component, on the kit's stores.
typedef struct Server {
    Kit *k;
    ToolRegistry *registry;
    ViewerApp app;
    McpResource resource;
    Router *router;
    SimStore sims;
    Catalog catalog;
    Str instructions;
} Server;

typedef struct Options {
    const char *instructions;
    const char *card_token; // non-null: the card's routes are mounted and the resource carries it
    bool standard;          // every tool, not only this component's
    bool everything;        // summaries and photos, with `folder` for the print log
    const char *folder;
    const char *server_url;
} Options;

static Server *server_new(Options o) {
    Kit *k = kit_new();
    Server *s = NEW(k->a, Server);
    s->k = k;
    Err err = {};
    s->sims.root = path_join(k->a, k->dir, S("sims"));
    if (!catalog_builtin(k->a, &s->catalog, &err)) die("%.*s", STR_ARG(err.msg));
    k->deps.sim_store = &s->sims;
    k->deps.sim_catalog = &s->catalog;
    k->deps.sim_runs = sim_runs_new(&s->sims, &s->catalog, 2);
    k->deps.sim_installs = sim_installs_new();
    OrcaConfig orca = {.work_root = path_join(k->a, k->dir, S("orca"))};
    k->deps.slicer = orca_new(k->blobs, &orca);
    k->deps.cad_program = S("/bin/false");
    if (o.folder) {
        k->deps.print_log = print_log_new(path_join(k->a, k->dir, S("print-log.jsonl")), str_from(o.folder));
        k->deps.agent_summary_model = o.everything ? S("haiku") : STR_NONE;
        k->deps.show_photos_to_agent = false;
    }
    s->registry = tools_new();
    if (o.standard) {
        tools_standard(s->registry, &k->deps);
    } else {
        add_briefing_tools(s->registry, &k->deps);
        add_preview_tools(s->registry, &k->deps);
        add_show_tools(s->registry, &k->deps);
    }
    s->instructions = str_from(o.instructions ? o.instructions : "");
    Str url = str_from(o.server_url ? o.server_url : "http://127.0.0.1:59999");
    viewer_app(k->a, url, &s->app);
    viewer_resource(k->a, &s->app, str_from(o.card_token ? o.card_token : ""), &s->resource);
    s->router = router_new(k->a);
    mcp_routes(s->router, s->registry, &k->ctx, s->instructions, &s->resource, 1);
    viewer_routes(s->router, &s->app);
    if (o.card_token) card_routes(s->router, k->printing, k->devices, str_from(o.card_token));
    return s;
}

static void server_free(Server *s) {
    Kit *k = s->k;
    tools_free(s->registry);
    sim_installs_free(k->deps.sim_installs);
    sim_runs_free(k->deps.sim_runs);
    orca_free(k->deps.slicer);
    print_log_free(k->deps.print_log);
    kit_free(k);
}

// The instructions the transcripts were recorded with: they are the server's to say, not this component's.
static const char *recorded_instructions(Arena *a) {
    Json list = transcript(a, "mcp_protocol");
    return str_c(a, json_str(json_path(json_at(&list, 0), "response.body.json.result.instructions")));
}

// ---- mcp
// -------------------------------------------------------------------------------------------------------------

TEST(mcp_protocol_transcript) {
    Arena *a = arena_new();
    Server *s = server_new((Options){.instructions = recorded_instructions(a)});
    Replay *r = replay_start(s->router);
    Buf deep = {}, big = {};
    for (int i = 0; i < 200; i++) buf_char(&deep, '[');
    for (int i = 0; i < 200; i++) buf_char(&deep, ']');
    buf_str(&big, S("{\"jsonrpc\": \"2.0\", \"method\": \"ping\", \"id\": 1, \"params\": {\"pad\": \""));
    for (int i = 0; i < 2 * 1024 * 1024; i++) buf_char(&big, 'x');
    buf_str(&big, S("\"}}"));
    const struct {
        const char *name;
        Str body;
    } bodies[] = {
        {"body: number", S("5")},        {"body: string", S("\"x\"")},
        {"body: null", S("null")},       {"body: bad json", S("{")},
        {"body: empty", S("")},          {"body: trailing", S("{} {}")},
        {"body: nan", S("NaN")},         {"body: not utf-8", S("{\"a\":\"\xff\"}")},
        {"body: deep", buf_view(&deep)}, {"oversized", buf_view(&big)},
    };
    Json list = transcript(a, "mcp_protocol");
    CHECK(json_len(&list) >= 49);
    for (size_t i = 0; i < json_len(&list); i++) {
        Str body = STR_NONE;
        for (size_t j = 0; j < COUNT_OF(bodies); j++)
            if (is_step(json_at(&list, i), bodies[j].name)) body = bodies[j].body;
        step(r, json_at(&list, i), body);
    }
    replay_stop(r);
    server_free(s);
    buf_free(&deep);
    buf_free(&big);
    arena_free(a);
}

TEST(mcp_lists_and_resources_transcript) {
    Arena *a = arena_new();
    // The resource holds the server's address, so the server must know the port before it listens: any will do, it is
    // replaced by the placeholder afterwards.
    Server *s = server_new((Options){.standard = true, .server_url = "http://127.0.0.1:59999"});
    Printer *mock = mock_new();
    devices_remove(s->k->devices, S("dev_one"));
    devices_add(s->k->devices, mock);
    Replay *r = replay_start(s->router);
    literal(r, S("127.0.0.1:59999"), "127.0.0.1:<PORT>");
    literal(r, s->app.version, "<APP_VERSION>");
    Json list = transcript(a, "mcp_lists_and_resources");
    for (size_t i = 0; i < json_len(&list); i++) {
        const Json *entry = json_at(&list, i);
        // The mock printer here does not say all that the transcript's plugin said; the briefing is tested below.
        if (is_step(entry, "tools/call arguments null") || is_step(entry, "briefing")) continue;
        if (str_starts(json_str(json_get(entry, "step")), S("tools/list"))) continue; // below, tool by tool
        step(r, entry, STR_NONE);
    }

    Json listed = tools_describe(s->registry, a);
    const Json *want = json_path(find_step(&list, "tools/list"), "response.body.json.result.tools");
    for (size_t i = 0; i < json_len(want); i++) {
        const Json *tool = json_at(want, i);
        Str name = json_str(json_get(tool, "name"));
        const Json *got = nullptr;
        for (size_t j = 0; j < json_len(&listed); j++)
            if (str_eq(json_str(json_get(json_at(&listed, j), "name")), name)) got = json_at(&listed, j);
        test_context = str_c(a, name);
        // The parts an agent writes are C now, so the CAD tools say something else.
        if (str_starts(name, S("cad_"))) continue;
        match(r, a, tool, got, name);
    }
    replay_stop(r);
    server_free(s);
    arena_free(a);
}

// The briefing is briefing.md as it is now (the rewrite changed how parts are written), followed by exactly what the
// Rust server appended for summaries and photos.
TEST(briefing_additions) {
    static const struct {
        const char *transcript, *step, *folder;
        bool summaries, photos;
    } cases[] = {
        {"briefing", "briefing", nullptr, false, false},
        {"briefing", "briefing with summaries only", "/golden/home/prints", true, false},
        {"mcp_lists_with_everything_on", "briefing with summaries and photos", "/golden/data/print-log", true, true},
    };
    Arena *a = arena_new();
    Str now = golden_read(a, "../../briefing.md");
    Str recorded = STR_NONE;
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        Server *s = server_new((Options){.folder = cases[i].folder, .everything = cases[i].summaries});
        s->k->deps.show_photos_to_agent = cases[i].photos;
        Json list = transcript(a, cases[i].transcript);
        const Json *entry = find_step(&list, cases[i].step);
        Str want = large(a, json_str(json_path(entry, "response.body.json.result.content.0.text.$large")));
        if (i == 0) recorded = want;
        REQUIRE(str_starts(want, recorded));

        ToolContext ctx = kit_ctx(s->k, MODE_PLAN, 0);
        Json out, input = json_obj();
        Err err = {};
        REQUIRE(tools_invoke(s->registry, &ctx, a, S("physical_briefing"), &input, &out, &err));
        Str got = str_replace(a, json_str(&out), S("/golden"), S("<TMP>"));
        REQUIRE(str_starts(got, now));
        same_text(a, str_from_pos(got, now.len), str_from_pos(want, recorded.len), str_from(cases[i].step));
        server_free(s);
    }
    arena_free(a);
}

// The resource a card is made from, with a token in it.
TEST(resource_with_the_card_token) {
    Arena *a = arena_new();
    Str token = S("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    Server *s = server_new((Options){.card_token = str_c(a, token), .server_url = "http://127.0.0.1:59999"});
    Replay *r = replay_start(s->router);
    literal(r, S("127.0.0.1:59999"), "127.0.0.1:<PORT>");
    literal(r, s->app.version, "<APP_VERSION>");
    literal(r, token, "<CARD_TOKEN>");
    Json list = transcript(a, "mcp_lists_with_everything_on");
    step(r, find_step(&list, "resources/read with the card token"), STR_NONE);
    replay_stop(r);
    server_free(s);
    arena_free(a);
}

// ---- the viewer
// ------------------------------------------------------------------------------------------------------

static Str put_blob(Server *s, Str data) {
    BlobRef out;
    Err err = {};
    if (!blob_put(s->k->a, s->k->blobs, data, STR_NONE, STR_NONE, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out.sha256;
}

TEST(viewer_app_and_data_transcript) {
    Arena *a = arena_new();
    Server *s = server_new((Options){.server_url = "http://127.0.0.1:59999"});
    put_blob(s, golden_read(a, "server/fixtures/cube.gcode"));
    put_blob(s, S("solid part\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 5\n"
                  "  endloop\n endfacet\nendsolid part\n"));
    put_blob(s, S("not a mesh"));
    Buf design = {};
    buf_str(&design, S("{\"format\": \"physical-design\", \"version\": 1, \"pad\": \""));
    for (int i = 0; i < 70000; i++) buf_str(&design, S("\\u00e9"));
    buf_str(&design, S("\"}"));
    CHECK_STR(put_blob(s, buf_view(&design)), S("da7c0d6785389c53d89bb5cc8c026d308e7c3a6aeb99b5da28815cd244aa0516"));
    buf_free(&design);
    Replay *r = replay_start(s->router);
    literal(r, S("127.0.0.1:59999"), "127.0.0.1:<PORT>");
    literal(r, s->app.version, "<APP_VERSION>");
    literal(r, s->app.version, "<VIEWER_VERSION>");
    CHECK_STR(s->app.version, sha256_hex(a, s->app.html)); // what the placeholders above stand for
    Json list = transcript(a, "viewer_app_and_data");
    int replayed = 0;
    for (size_t i = 0; i < json_len(&list); i++) {
        const Json *entry = json_at(&list, i);
        Str name = json_str(json_get(entry, "step"));
        // The hash check is in the tests of the app; the missing routes answer as the whole server does.
        if (!json_get(entry, "request") || str_ends(name, S("absent")) || str_has(name, S("routes are absent")) ||
            str_eq(name, S("file"))) // filing a print is tested with the tools that file
            continue;
        step(r, entry, STR_NONE);
        replayed++;
    }
    CHECK_INT(replayed, 24);
    replay_stop(r);
    server_free(s);
    arena_free(a);
}

// ---- the card
// --------------------------------------------------------------------------------------------------------

static Str file_cube(Server *s, Str title) {
    Kit *k = s->k;
    Str data = golden_read(k->a, "server/fixtures/cube.gcode");
    BlobRef gcode;
    Err err = {};
    if (!blob_put(k->a, k->blobs, data, S("cube.gcode"), STR_NONE, &gcode, &err)) die("%.*s", STR_ARG(err.msg));
    NewPrintRequest n = {.device_id = S("dev_mock"),
                         .title = title,
                         .file_name = S("cube"),
                         .note = S("test fit of the cube"),
                         .gcode = gcode,
                         .material = S("PLA"),
                         .preset_family = S("mock")};
    PrintRequest out = {};
    if (!print_file_request(k->printing, k->a, &n, &out, &err)) die("file: %.*s", STR_ARG(err.msg));
    return out.id;
}

TEST(viewer_queue_card_transcript) {
    Arena *a = arena_new();
    Str token = S("abababababababababababababababababababababababababababababababab");
    Server *s = server_new((Options){.card_token = str_c(a, token)});
    Kit *k = s->k;
    // The transcript's numbers come from the G-code itself.
    print_close(k->printing);
    Err err = {};
    PrintConfig config = print_config_default();
    k->printing = print_open(k->a, events_open_memory(), k->blobs, k->devices, &config, &err);
    REQUIRE(k->printing);
    devices_remove(k->devices, S("dev_one"));
    devices_add(k->devices, mock_new());
    s->router = router_new(k->a);
    card_routes(s->router, k->printing, k->devices, token);

    Replay *r = replay_start(s->router);
    literal(r, token, "<TOKEN>");
    literal(r, file_cube(s, S("Test cube")), "<preq-1>");
    literal(r, file_cube(s, S("Two")), "<preq-2>");
    print_stage_queue(k->printing);

    Json list = transcript(a, "viewer_queue_card");
    int replayed = 0;
    for (size_t i = 0; i < json_len(&list); i++) {
        const Json *entry = json_at(&list, i);
        if (is_step(entry, "file")) continue;
        Str body = STR_NONE;
        if (is_step(entry, "schedule")) {
            Str later = time_rfc3339(a, now_ms() + 3600 * 1000, false);
            body = str_fmt(a,
                           "{\"token\":\"%.*s\",\"request_id\":\"%.*s\",\"bed_clear\":true,\"filament_loaded\":true,"
                           "\"not_before\":\"%.*s\"}",
                           STR_ARG(token), STR_ARG(as_sent(r, a, S("<preq-1>"))), STR_ARG(later));
        }
        step(r, entry, body);
        replayed++;
    }
    CHECK_INT(replayed, (int)json_len(&list) - 2); // the two filings are done above
    replay_stop(r);
    server_free(s);
    arena_free(a);
}

// ---- methods
// ---------------------------------------------------------------------------------------------------------

TEST(methods_head_options_transcript) {
    Arena *a = arena_new();
    Server *s =
        server_new((Options){.card_token = "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd", .server_url = "http://127.0.0.1:59999"});
    devices_remove(s->k->devices, S("dev_one"));
    devices_add(s->k->devices, mock_new());
    Replay *r = replay_start(s->router);
    literal(r, S("127.0.0.1:59999"), "127.0.0.1:<PORT>");
    literal(r, s->app.version, "<APP_VERSION>");
    Json list = transcript(a, "methods_head_options");
    int replayed = 0;
    for (size_t i = 0; i < json_len(&list); i++) {
        const Json *entry = json_at(&list, i);
        Str path = json_str(json_path(entry, "request.path"));
        if (!str_starts(path, S("/mcp")) && !str_starts(path, S("/viewer"))) continue;
        step(r, entry, STR_NONE);
        replayed++;
    }
    CHECK_INT(replayed, 39);
    replay_stop(r);
    server_free(s);
    arena_free(a);
}

TEST_MAIN
