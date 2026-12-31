// The routes without a socket: the Rust tests of physical-api, and what the recordings do not reach.
#include "_harness.h"
#include "test.h"
#include <sqlite3.h>

static Str header(const Reply *r, const char *name) { return header_get(&r->headers, name); }

static const char *sha_path(Harness *h, Str sha) { return str_c(h->a, str_fmt(h->a, "/v1/blobs/%.*s", STR_ARG(sha))); }
static const char *pathf(Harness *h, const char *fmt, Str id) { return str_c(h->a, str_fmt(h->a, fmt, STR_ARG(id))); }

// ---- health and versions --------------------------------------------------------------------------------------------
TEST(health_reports_the_server) {
    Harness *h = harness_new((Options){});
    log_rows(h, 1);
    seed(h);
    Reply r = get(h, "/health");
    CHECK_INT(r.status, 200);
    CHECK_STR(field(&r, "ok"), S("true"));
    CHECK_STR(field(&r, "server_version"), S("9.9.9-test"));
    CHECK_STR(field(&r, "event_seq"), S("3")); // one row, and the two of filing
    CHECK_STR(field(&r, "print_requests_waiting"), S("1"));
    CHECK_STR(field(&r, "devices.0.device_id"), S("printer1"));
    CHECK_STR(field(&r, "devices.0.reachable"), S("true"));
    CHECK(json_is(json_get(&r.json, "disk_free_bytes"), J_INT));
    CHECK(str_starts(r.body, S("{\"ok\":true,\"server_version\":\"9.9.9-test\",\"uptime_s\":")));
    CHECK_STR(header(&r, "content-type"), S("application/json"));
    harness_free(h);
}

TEST(health_warns_about_an_unreachable_device_but_stays_ok) {
    Harness *h = harness_new((Options){});
    fake_set_state(h->printer, PRINTER_OFFLINE);
    Reply r = get(h, "/health");
    CHECK_STR(field(&r, "ok"), S("true"));
    CHECK_STR(field(&r, "devices.0.reachable"), S("false"));
    CHECK_STR(field(&r, "warnings.0"), S("device Demo printer is unreachable"));
    harness_free(h);
}

TEST(health_shows_the_servers_warnings_first) {
    Harness *h = harness_new((Options){});
    list_push(h->a, &h->state.warnings, S("the data folder is almost full"));
    h->state.data_dir = S("no/such/folder");
    Reply r = get(h, "/health");
    CHECK_STR(field(&r, "warnings.0"), S("the data folder is almost full"));
    CHECK_STR(field(&r, "warnings.1"), S("free disk space could not be read"));
    CHECK_STR(field(&r, "disk_free_bytes"), S("null"));
    harness_free(h);
}

TEST(health_is_503_when_the_event_log_fails) {
    Harness *h = harness_new((Options){});
    sqlite3 *db = nullptr;
    REQUIRE(sqlite3_open(str_c(h->a, h->events_path), &db) == SQLITE_OK);
    CHECK_INT(sqlite3_exec(db, "DROP TABLE events", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    Reply r = get(h, "/health");
    CHECK_INT(r.status, 503);
    CHECK_STR(field(&r, "ok"), S("false"));
    CHECK_STR(field(&r, "event_seq"), S("0"));
    CHECK_STR(field(&r, "warnings.0"), S("the event log is unavailable"));
    CHECK(!str_has(r.body, h->dir));
    CHECK(!str_has(r.body, S("table")));
    harness_free(h);
}

TEST(versions_lists_v1) {
    Harness *h = harness_new((Options){});
    Reply r = get(h, "/api/versions");
    CHECK_STR(r.body, S("{\"server_version\":\"9.9.9-test\",\"supported\":[\"v1\"]}"));
    harness_free(h);
}

TEST(unknown_routes_and_versions_get_json_errors) {
    Harness *h = harness_new((Options){});
    CHECK_ERROR(get(h, "/nope"), 404, "not_found");
    CHECK_ERROR(get(h, "/v1/nope"), 404, "not_found");
    CHECK_ERROR(get(h, "/v2/devices"), 404, "unsupported_version");
    CHECK_ERROR(get(h, "//v12"), 404, "unsupported_version");
    CHECK_STR(get(h, "/v7/x").body,
              S("{\"error\":\"this server does not serve API v7; it serves: v1\",\"code\":\"unsupported_version\"}"));
    Reply r = call(h, "DELETE", "/v1/devices", nullptr);
    CHECK_STR(header(&r, "allow"), S("GET,HEAD"));
    CHECK_STR(r.body, S("{\"error\":\"that method is not allowed on this route\",\"code\":\"method_not_allowed\"}"));
    harness_free(h);
}

// ---- devices --------------------------------------------------------------------------------------------------------
TEST(devices_list_and_status) {
    Harness *h = harness_new((Options){});
    Reply r = get(h, "/v1/devices");
    CHECK_STR(field(&r, "devices.0.info.id"), S("printer1"));
    CHECK_STR(field(&r, "devices.0.status.state"), S("idle"));
    CHECK(str_starts(r.body, S("{\"devices\":[{\"info\":{\"id\":\"printer1\",\"kind\":\"printer\",")));
    fake_set_state(h->printer, PRINTER_PRINTING);
    Reply s = get(h, "/v1/devices/printer1/status");
    CHECK_STR(field(&s, "state"), S("printing"));
    CHECK_ERROR(get(h, "/v1/devices/nope/status"), 404, "not_found");
    CHECK_STR(get(h, "/v1/devices/a%00b/status").json.obj.fields[0].value.s, S("device a\0b not found"));
    harness_free(h);
}

TEST(a_device_that_fails_is_offline) {
    Harness *h = harness_new((Options){});
    fake_inject_error(h->printer, FAKE_STATUS, DEVICE_UNREACHABLE, S("secret detail"));
    Reply r = get(h, "/v1/devices/printer1/status");
    CHECK_INT(r.status, 200);
    CHECK_STR(field(&r, "state"), S("offline"));
    CHECK_STR(field(&r, "message"), S("null"));
    CHECK(!str_has(r.body, S("secret")));
    harness_free(h);
}

static bool slow_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    sleep_ms(1500);
    *out = status_offline(p->info.id);
    out->state = PRINTER_IDLE;
    return true;
}

TEST(a_device_that_does_not_answer_in_time_is_offline) {
    static const PrinterOps ops = {.status = slow_status};
    static Printer slow;
    slow = (Printer){
        .ops = &ops, .refs = 1000, .info = {.id = S("slow"), .name = S("Slow"), .driver = S("t"), .model = S("t")}};
    slow.updates = topic_new(4);
    Harness *h = harness_new((Options){.no_printer = true});
    devices_add(h->devices, &slow);
    h->state.probe_timeout_ms = 50;
    int64_t began = mono_ms();
    Reply r = get(h, "/health");
    CHECK_STR(field(&r, "devices.0.reachable"), S("false"));
    Reply s = get(h, "/v1/devices");
    CHECK_STR(field(&s, "devices.0.status.state"), S("offline"));
    CHECK(mono_ms() - began < 1200);
    h->state.probe_timeout_ms = 0;
    s = get(h, "/v1/devices/slow/status");
    CHECK_STR(field(&s, "state"), S("idle"));
    sleep_ms(1600); // the late answers come in while everything is still there
    harness_free(h);
}

// ---- printing -------------------------------------------------------------------------------------------------------
static size_t starts(Harness *h) {
    FakeStartList list = {};
    fake_starts(h->printer, h->a, &list);
    return list.len;
}

TEST(print_request_queue_flow) {
    Harness *h = harness_new((Options){});
    Str a = seed(h), b = seed(h), c = seed(h);
    Reply q = get(h, "/v1/queue");
    CHECK_INT(json_len(json_get(&q.json, "queue")), 3);
    CHECK_STR(field(&q, "queue.0.id"), a);
    Reply r = get(h, pathf(h, "/v1/print-requests/%.*s", a));
    CHECK_STR(field(&r, "state"), S("queued"));
    r = post(h, pathf(h, "/v1/print-requests/%.*s/cancel", c), nullptr);
    CHECK_STR(field(&r, "state"), S("cancelled"));

    const char *order = str_c(h->a, str_fmt(h->a, "{\"order\":[\"%.*s\",\"%.*s\"]}", STR_ARG(b), STR_ARG(a)));
    CHECK_INT(post(h, "/v1/queue/reorder", order).status, 204);
    q = get(h, "/v1/queue");
    CHECK_STR(field(&q, "queue.0.id"), b);
    const char *one = str_c(h->a, str_fmt(h->a, "{\"order\":[\"%.*s\"]}", STR_ARG(b)));
    CHECK_ERROR(post(h, "/v1/queue/reorder", one), 409, "refused");
    const char *twice = str_c(h->a, str_fmt(h->a, "{\"order\":[\"%.*s\",\"%.*s\"]}", STR_ARG(b), STR_ARG(b)));
    CHECK_ERROR(post(h, "/v1/queue/reorder", twice), 422, "duplicate_ids");

    r = post(h, pathf(h, "/v1/print-requests/%.*s/cancel", b), nullptr);
    CHECK_STR(field(&r, "state"), S("cancelled"));
    CHECK_ERROR(get(h, "/v1/print-requests/preq_nope"), 404, "not_found");
    CHECK_ERROR(post(h, "/v1/print-requests/preq_nope/cancel", nullptr), 404, "not_found");
    CHECK_INT(starts(h), 0);
    harness_free(h);
}

TEST(start_next_needs_both_confirmations) {
    Harness *h = harness_new((Options){});
    seed(h);
    const char *uri = "/v1/devices/printer1/start-next";
    CHECK_ERROR(post(h, uri, nullptr), 415, "unsupported_media_type");
    CHECK_ERROR(post(h, uri, "{}"), 422, "invalid_body");
    CHECK_ERROR(post(h, uri, "{\"bed_clear\":true,\"filament_loaded\":false}"), 422, "confirmation_required");
    CHECK_ERROR(post(h, uri, "{\"bed_clear\":false,\"filament_loaded\":true}"), 422, "confirmation_required");
    CHECK_ERROR(post(h, uri, "{\"bed_clear\":false,\"filament_loaded\":false}"), 422, "confirmation_required");
    CHECK_ERROR(post(h, "/v1/devices/nope/start-next", "{\"bed_clear\":true,\"filament_loaded\":true}"), 404,
                "not_found");
    CHECK_INT(starts(h), 0);
    Reply r = post(h, uri, "{\"bed_clear\":true,\"filament_loaded\":true}");
    CHECK_INT(r.status, 200);
    CHECK_STR(field(&r, "state"), S("running"));
    FakeStartList list = {};
    fake_starts(h->printer, h->a, &list);
    REQUIRE(list.len == 1);
    CHECK(!list.items[0].level_bed);
    CHECK_ERROR(post(h, uri, "{\"bed_clear\":true,\"filament_loaded\":true}"), 409, "refused");
    CHECK_INT(starts(h), 1);
    harness_free(h);
}

TEST(level_bed_comes_from_the_query_or_the_body) {
    const char *calls[][2] = {
        {"/v1/devices/printer1/start-next?level_bed=true", "{\"bed_clear\":true,\"filament_loaded\":true}"},
        {"/v1/devices/printer1/start-next", "{\"bed_clear\":true,\"filament_loaded\":true,\"level_bed\":true}"},
    };
    for (size_t i = 0; i < COUNT_OF(calls); i++) {
        Harness *h = harness_new((Options){});
        seed(h);
        CHECK_INT(post(h, calls[i][0], calls[i][1]).status, 200);
        FakeStartList list = {};
        fake_starts(h->printer, h->a, &list);
        REQUIRE(list.len == 1);
        CHECK(list.items[0].level_bed);
        harness_free(h);
    }
}

TEST(no_other_route_starts_a_print) {
    Harness *h = harness_new((Options){});
    Str a = seed(h);
    const char *routes[] = {
        "/v1/devices", "/v1/devices/printer1/status", "/v1/queue", "/v1/queue/reorder", "/v1/spools", "/v1/stream"};
    const char *guesses[] = {pathf(h, "/v1/print-requests/%.*s/start", a),
                             pathf(h, "/v1/print-requests/%.*s/arm", a),
                             pathf(h, "/v1/print-requests/%.*s/run", a),
                             pathf(h, "/v1/print-requests/%.*s/approve", a),
                             "/v1/devices/printer1/start",
                             "/v1/devices/printer1/print",
                             "/v1/devices/printer1/arm",
                             "/v1/devices/printer1/start-next/",
                             "/v1/queue/start",
                             "/v1/queue/start-next",
                             "/v1/start-next",
                             "/v1/print",
                             "/v1/devices/printer1"};
    const char *methods[] = {"POST", "PUT", "PATCH", "GET", "DELETE"};
    const char *bodies[] = {nullptr, "{}", "{\"bed_clear\":true,\"filament_loaded\":true}"};
    for (size_t m = 0; m < COUNT_OF(methods); m++)
        for (size_t b = 0; b < COUNT_OF(bodies); b++) {
            for (size_t i = 0; i < COUNT_OF(routes); i++) call(h, methods[m], routes[i], bodies[b]);
            for (size_t i = 0; i < COUNT_OF(guesses); i++) {
                Reply r = call(h, methods[m], guesses[i], bodies[b]);
                CHECK(r.status == 404 || r.status == 405);
            }
        }
    post(h, pathf(h, "/v1/print-requests/%.*s/cancel", a), nullptr);
    CHECK_INT(starts(h), 0);
    harness_free(h);
}

// ---- spools ---------------------------------------------------------------------------------------------------------
TEST(spools_add_load_delete) {
    Harness *h = harness_new((Options){});
    Reply r =
        post(h, "/v1/spools",
             "{\"material\":\"PLA\",\"color\":\"white\",\"brand\":null,\"diameter_mm\":null,\"initial_g\":1000.0}");
    CHECK_INT(r.status, 201);
    Str id = str_dup(h->a, field(&r, "id"));
    r = get(h, "/v1/spools");
    CHECK_INT(json_len(json_get(&r.json, "spools")), 1);

    const char *bad[] = {"{\"material\":\"\",\"color\":\"white\",\"initial_g\":100.0}",
                         "{\"material\":\"PLA\",\"color\":\"white\",\"initial_g\":0.0}",
                         "{\"material\":\"PLA\",\"color\":\"white\",\"initial_g\":1e39}",
                         "{\"material\":\"PLA\",\"color\":\"white\",\"diameter_mm\":17.5,\"initial_g\":100.0}"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) CHECK_ERROR(post(h, "/v1/spools", bad[i]), 422, "invalid_spool");

    const char *load = pathf(h, "/v1/spools/%.*s/load", id);
    CHECK_ERROR(post(h, load, "{\"device_id\":\"nope\"}"), 404, "not_found");
    CHECK_INT(post(h, load, "{\"device_id\":\"printer1\"}").status, 204);
    r = get(h, "/v1/spools");
    CHECK_STR(field(&r, "spools.0.loaded_in"), S("printer1"));
    CHECK_INT(post(h, load, nullptr).status, 204); // unloading takes no body
    r = get(h, "/v1/spools");
    CHECK_STR(field(&r, "spools.0.loaded_in"), S("null"));

    const char *weight = pathf(h, "/v1/spools/%.*s/weight", id);
    r = post(h, weight, "{\"remaining_g\":640.0}");
    CHECK_INT(r.status, 200);
    CHECK_STR(field(&r, "remaining_g"), S("640.0"));
    CHECK_ERROR(post(h, weight, "{\"remaining_g\":1200.0}"), 409, "refused");
    r = get(h, pathf(h, "/v1/spools/%.*s/history", id));
    CHECK_STR(field(&r, "recalculated_g"), S("640.0"));
    CHECK_ERROR(get(h, "/v1/spools/nope/history"), 404, "not_found");

    const char *one = pathf(h, "/v1/spools/%.*s", id);
    CHECK_INT(call(h, "DELETE", one, nullptr).status, 204);
    CHECK_ERROR(call(h, "DELETE", one, nullptr), 404, "not_found");
    harness_free(h);
}

// ---- bodies and queries ---------------------------------------------------------------------------------------------
// The messages with their places, which the recordings' runner cannot compare.
TEST(bad_bodies_are_refused_with_serdes_words) {
    Harness *h = harness_new((Options){});
    static const struct {
        const char *path, *body;
        int status;
        const char *error;
    } cases[] = {
        {"/v1/spools", "{\"material\": \"PLA\", \"color\": \"black\", \"initial_g\": \"1000\"}", 422,
         "Failed to deserialize the JSON body into the target type: initial_g: invalid type: string \"1000\", "
         "expected f32 at line 1 column 57"},
        {"/v1/spools", "{\"material\": 3}", 422,
         "Failed to deserialize the JSON body into the target type: material: invalid type: integer `3`, expected a "
         "string at line 1 column 14"},
        {"/v1/spools", "[1, 2]", 422,
         "Failed to deserialize the JSON body into the target type: [0]: invalid type: integer `1`, expected a string "
         "at line 1 column 2"},
        {"/v1/spools", "\"PLA\"", 422,
         "Failed to deserialize the JSON body into the target type: invalid type: string \"PLA\", expected struct "
         "AddSpool at line 1 column 5"},
        {"/v1/spools", "{}", 422,
         "Failed to deserialize the JSON body into the target type: missing field `material` at line 1 column 2"},
        {"/v1/spools", "{} x", 422,
         "Failed to deserialize the JSON body into the target type: missing field `material` at line 1 column 2"},
        {"/v1/spools", "{nope", 400,
         "Failed to parse the request body as JSON: key must be a string at line 1 column 2"},
        {"/v1/spools", "{\"material\":", 400,
         "Failed to parse the request body as JSON: material: EOF while parsing a value at line 1 column 12"},
        {"/v1/spools", "", 400,
         "Failed to parse the request body as JSON: EOF while parsing a value at line 1 column 0"},
        {"/v1/queue/reorder", "{\"order\": [1]}", 422,
         "Failed to deserialize the JSON body into the target type: order[0]: invalid type: integer `1`, expected a "
         "string at line 1 column 12"},
        {"/v1/queue/reorder", "{\"order\": \"x\"}", 422,
         "Failed to deserialize the JSON body into the target type: order: invalid type: string \"x\", expected a "
         "sequence at line 1 column 13"},
        {"/v1/queue/reorder", "[", 400,
         "Failed to parse the request body as JSON: EOF while parsing a list at line 1 column 1"},
        {"/v1/spools/x/load", "{x", 400, "key must be a string at line 1 column 2"},
        {"/v1/spools/x/load", "{\"device_id\":5}", 422,
         "invalid type: integer `5`, expected a string at line 1 column 14"},
        {"/v1/spools/x/load", "[]", 422,
         "invalid length 0, expected struct LoadSpool with 1 element at line 1 column 2"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].body;
        Reply r = post(h, cases[i].path, cases[i].body);
        CHECK_INT(r.status, cases[i].status);
        CHECK_STR(field(&r, "error"), str_from(cases[i].error));
    }
    harness_free(h);
}

TEST(content_types_and_sizes) {
    Harness *h = harness_new((Options){});
    const char *good[] = {"application/json", "Application/JSON; charset=utf-8", "application/vnd.x+json"};
    const char *bad[] = {"text/plain", "application/jsonx", "application/json; x", "json", ""};
    for (size_t i = 0; i < COUNT_OF(good) + COUNT_OF(bad); i++) {
        bool ok = i < COUNT_OF(good);
        test_context = ok ? good[i] : bad[i - COUNT_OF(good)];
        Reply r = call_full(h, (Call){.method = "POST",
                                      .target = "/v1/queue/reorder",
                                      .body = S("{\"order\":[]}"),
                                      .content_type = test_context});
        CHECK_INT(r.status, ok ? 204 : 415);
    }
    Call big = {
        .method = "POST", .target = "/v1/spools", .body = S(""), .content_type = "application/json", .too_big = true};
    CHECK_ERROR(call_full(h, big), 413, "bad_body");
    big.content_type = nullptr;
    CHECK_ERROR(call_full(h, big), 415, "unsupported_media_type");
    big.target = "/v1/spools/x/load";
    CHECK_ERROR(call_full(h, big), 400, "bad_body");
    harness_free(h);
}

TEST(bad_queries) {
    Harness *h = harness_new((Options){});
    static const struct {
        const char *query, *error;
    } cases[] = {
        {"after=-1", "`after` cannot be negative"},
        {"after=abc", "Failed to deserialize query string: after: invalid digit found in string"},
        {"after=", "Failed to deserialize query string: after: cannot parse integer from empty string"},
        {"after=%2D", "Failed to deserialize query string: after: invalid digit found in string"},
        {"after=99999999999999999999",
         "Failed to deserialize query string: after: number too large to fit in target type"},
        {"after=-99999999999999999999",
         "Failed to deserialize query string: after: number too small to fit in target type"},
        {"after=1&x&after=2", "Failed to deserialize query string: duplicate field `after`"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].query;
        Reply r = get(h, str_c(h->a, str_fmt(h->a, "/v1/stream?%s", cases[i].query)));
        CHECK_INT(r.status, 422);
        CHECK_STR(field(&r, "error"), str_from(cases[i].error));
    }
    CHECK_ERROR(get(h, "/v1/stream?after=%2B5&other=1"), 400, "websocket_required");
    CHECK_ERROR(call(h, "HEAD", "/v1/stream", nullptr), 405, "websocket_required");
    CHECK_ERROR(post(h, "/v1/devices/printer1/start-next?level_bed=1", "{}"), 422, "invalid_query");
    harness_free(h);
}

// Whatever a body or a query holds, the answer is an error in the usual shape and nothing is started.
TEST(mutated_and_truncated_input) {
    Harness *h = harness_new((Options){});
    seed(h);
    const char *bodies[] = {"{\"bed_clear\":true,\"filament_loaded\":true,\"x\":[{\"y\":1.5e3}]}",
                            "{\"material\":\"PLA\",\"color\":\"a\\u00e9\",\"initial_g\":1}",
                            "{\"order\":[\"a\",\"b\"]}"};
    const char *paths[] = {"/v1/devices/nope/start-next", "/v1/spools", "/v1/queue/reorder"};
    const char bytes[] = "{}[]\":,0 -tnfx\\\x80\xff";
    uint32_t random = 7;
    for (size_t which = 0; which < COUNT_OF(bodies); which++) {
        Str body = str_from(bodies[which]);
        for (size_t cut = 0; cut < body.len; cut++) {
            Call c = {.method = "POST",
                      .target = paths[which],
                      .body = str_sub(body, 0, cut),
                      .content_type = "application/json"};
            Reply r = call_full(h, c);
            CHECK(r.status >= 400 && field(&r, "code").len);
        }
        for (int i = 0; i < 1500; i++) {
            char *copy = str_c(h->a, body);
            for (int change = 0; change < 3; change++) {
                random = random * 1103515245 + 12345;
                copy[(random >> 8) % body.len] = bytes[(random >> 3) % (sizeof bytes - 1)];
            }
            Call c = {
                .method = "POST", .target = paths[which], .body = {copy, body.len}, .content_type = "application/json"};
            Reply r = call_full(h, c);
            CHECK(r.status == 201 || r.status == 204 || (r.status >= 400 && field(&r, "code").len));
        }
    }
    CHECK_INT(starts(h), 0);
    harness_free(h);
}

// ---- blobs ----------------------------------------------------------------------------------------------------------
TEST(blobs_are_served_immutably_with_a_content_type) {
    Harness *h = harness_new((Options){});
    BlobRef step = put(h, S("ISO-10303-21;\nHEADER;"));
    Reply r = get(h, sha_path(h, step.sha256));
    CHECK_INT(r.status, 200);
    CHECK_STR(header(&r, "content-type"), S("model/step"));
    CHECK_STR(header(&r, "cache-control"), S("public, max-age=31536000, immutable"));
    CHECK_STR(header(&r, "x-content-type-options"), S("nosniff"));
    CHECK_STR(r.body, S("ISO-10303-21;\nHEADER;"));
    Str etag = header(&r, "etag");
    r = call_full(h, (Call){.method = "GET",
                            .target = sha_path(h, step.sha256),
                            .header_name = "if-none-match",
                            .header_value = str_c(h->a, etag)});
    CHECK_INT(r.status, 304);
    CHECK_INT(r.body.len, 0);
    CHECK_STR(header(&r, "etag"), etag);
    CHECK(!str_is_some(header(&r, "content-type")));

    CHECK_ERROR(get(h, sha_path(h, S("0000000000000000000000000000000000000000000000000000000000000000"))), 404,
                "not_found");
    CHECK_ERROR(get(h, "/v1/blobs/..%2F..%2Fetc%2Fpasswd"), 400, "invalid_blob_id");
    CHECK_ERROR(get(h, "/v1/blobs/ABC"), 400, "invalid_blob_id");

    Str file;
    Err err = {};
    REQUIRE(blob_path(h->a, h->blobs, step.sha256, &file, &err));
    REQUIRE(file_write(h->a, file, S("changed"), 0600, &err));
    CHECK_STR(get(h, sha_path(h, step.sha256)).body, S("{\"error\":\"internal error\",\"code\":\"internal\"}"));
    harness_free(h);
}

TEST(sniffing) {
    static const struct {
        Str bytes;
        const char *type;
    } cases[] = {
        {S(""), "application/octet-stream"},
        {S("ISO-10303-21;"), "model/step"},
        {S("glTF\2\0\0\0"), "model/gltf-binary"},
        {S("\x89PNG\r\n\x1a\nxx"), "image/png"},
        {S("  \n solid a\n facet normal 0 0 1"), "model/stl"},
        {S("solid a"), "application/octet-stream"},
        {S("; x\n  G28\n"), "text/x.gcode"},
        {S("G1 \n"), "text/x.gcode"},
        {S("M140 S60"), "text/x.gcode"},
        {S("G10"), "application/octet-stream"},
        {S("\xff G28\n"), "application/octet-stream"},
        {S("<html><script>x</script>"), "application/octet-stream"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].bytes.ptr;
        CHECK_STR(str_from(sniff_media_type(cases[i].bytes)), str_from(cases[i].type));
    }
}

TEST(mutated_queries_and_blobs) {
    Harness *h = harness_new((Options){});
    const char bytes[] = "&=%+-09afterlevl_\x80\xff";
    Str query = S("after=12&level_bed=true&%61fter=%2");
    uint32_t random = 11;
    for (int i = 0; i < 3000; i++) {
        char *copy = str_c(h->a, str_sub(query, 0, (size_t)i % (query.len + 1)));
        size_t len = strlen(copy);
        for (int change = 0; len && change < 2; change++) {
            random = random * 1103515245 + 12345;
            copy[(random >> 8) % len] = bytes[(random >> 3) % (sizeof bytes - 1)];
        }
        // Never an upgrade here, so every query ends in a refusal.
        Reply r = get(h, str_c(h->a, str_fmt(h->a, "/v1/stream?%s", copy)));
        CHECK((r.status == 400 || r.status == 422) && field(&r, "code").len);
    }
    Str stl = S("solid \xc3\xa9\n facet G28\n");
    for (size_t cut = 0; cut <= stl.len; cut++) CHECK(sniff_media_type(str_sub(stl, 0, cut)) != nullptr);
    for (size_t size = 0; size < 1200; size++) {
        char *blob = xmalloc(size); // exactly this long, so that a read past the end is seen
        for (size_t i = 0; i < size; i++) {
            random = random * 1103515245 + 12345;
            blob[i] = (char)(size % 2 ? random >> 16 : ' ');
        }
        CHECK(sniff_media_type((Str){blob, size}) != nullptr);
        free(blob);
    }
    harness_free(h);
}

TEST_MAIN
