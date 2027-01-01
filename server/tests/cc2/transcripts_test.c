// Every scenario of tests/golden/cc2/transcripts, replayed against the fake printer: the same results, the same status
// updates, and, through a recording proxy, the same frames from the driver in the same order.
//
// keepalive and ping_unanswered take a minute at the printer's ping interval; driver_test.c covers them with a short
// one.
#include "_fake.h"
#include "base/hash.h"

#include <unistd.h>

#define COMPONENT "cc2-test"

typedef struct Run {
    Arena *a;
    Json golden;
    Str name;
    Fake fake;
    Proxy *mqtt, *http, *camera;
    int held; // a port held closed
    uint16_t camera_port, http_port;
    Str code_path;
    Driver *driver;
    Printer *printer;
    Sub *sub;
    LIST(Json) events;
    size_t connects;
} Run;

static Str text_of(const Json *v, const char *key) { return json_str(json_get(v, key)); }

// The tail after these comes from the libraries and the OS.
static Str without_tail(Arena *a, Str s) {
    static const char *const PREFIXES[] = {"connection to the printer lost: ", "upload failed at byte ", "I/O: "};
    for (size_t i = 0; i < COUNT_OF(PREFIXES); i++) {
        ptrdiff_t at = str_find(s, str_from(PREFIXES[i]));
        if (at < 0) continue;
        size_t keep = (size_t)at + strlen(PREFIXES[i]);
        while (i == 1 && keep < s.len && s.ptr[keep] != ':') keep++;
        return str_fmt(a, "%.*s*", (int)keep, s.ptr);
    }
    return s;
}

static void trim_tails(Arena *a, Json *v) {
    if (v->type == J_STR) v->s = without_tail(a, v->s);
    if (v->type == J_ARR)
        for (size_t i = 0; i < v->arr.len; i++) trim_tails(a, &v->arr.items[i]);
    if (v->type == J_OBJ)
        for (size_t i = 0; i < v->obj.len; i++) trim_tails(a, &v->obj.fields[i].value);
}

// The golden value as it compares with ours: our ports for its placeholders.
static Str wanted(Run *r, const Json *v) {
    Json copy = json_copy(r->a, v);
    trim_tails(r->a, &copy);
    Str text = json_text(r->a, &copy);
    text = str_replace(r->a, text, S("{HTTP_PORT}"), str_fmt(r->a, "%u", r->http_port));
    return str_replace(r->a, text, S("{CAMERA_PORT}"), str_fmt(r->a, "%u", r->camera_port));
}

static void drain(Run *r) {
    Msg *m;
    uint64_t missed;
    while (r->sub && sub_recv(r->sub, 0, &m, &missed) == SUB_OK) {
        list_push(r->a, &r->events, status_value(r->a, msg_data(m)));
        msg_unref(m);
    }
}

static void drop_printer(Run *r) {
    drain(r);
    if (r->sub) sub_free(r->sub);
    r->sub = nullptr;
    printer_unref(r->printer);
    r->printer = nullptr;
}

static Json error_value(Run *r, const Err *err) {
    const char *kind = err->kind == DEVICE_UNREACHABLE ? "unreachable"
                       : err->kind == DEVICE_REFUSED   ? "refused"
                                                       : "other";
    Json e = json_obj(), out = json_obj();
    json_set(r->a, &e, "kind", json_lit(kind));
    json_set(r->a, &e, "text", json_from_str(device_error_text(r->a, err)));
    json_set(r->a, &out, "error", e);
    return out;
}

static Json done(Run *r, bool ok, const Err *err) {
    if (!ok) return error_value(r, err);
    Json out = json_obj();
    json_set(r->a, &out, "ok", json_from_bool(true));
    return out;
}

static void connect_printer(Run *r, Json *result) {
    if (r->printer) drop_printer(r);
    const Json *given = json_get(&r->golden, "driver_config");
    uint16_t discovery = json_get(given, "discovery_port") ? r->fake.discovery : 1;
    Json config = make_config(r->a, r->code_path, proxy_port(r->mqtt), r->http_port, r->camera_port, discovery);
    if (!json_get(given, "serial"))
        json_remove(&config, "serial");
    else
        json_set(r->a, &config, "serial", *json_get(given, "serial"));
    json_set(r->a, &config, "poll_interval_ms", *json_get(given, "poll_interval_ms"));
    json_set(r->a, &config, "request_timeout_ms", *json_get(given, "request_timeout_ms"));
    r->connects++;
    Err err = {};
    r->printer = r->driver->connect(r->driver, r->a, S("dev_cc2"), S("cc2"), &config, &err);
    *result = done(r, r->printer != nullptr, &err);
    if (!r->printer) return;
    r->sub = topic_subscribe(r->printer->updates);
    sleep_ms(300); // the first poll
}

static Json upload(Run *r, const Json *what) {
    int64_t len = 0;
    json_i64(json_get(what, "len"), &len);
    char *data = arena_alloc(r->a, (size_t)len + 1);
    for (int64_t i = 0; i < len; i++) data[i] = (char)(i % 251);
    Err err = {};
    bool ok = printer_upload(r->printer, r->a, text_of(what, "file_name"), (Str){data, (size_t)len}, nullptr, &err);
    return done(r, ok, &err);
}

static Json snapshot(Run *r) {
    Str jpeg;
    Err err = {};
    if (!printer_snapshot(r->printer, r->a, &jpeg, &err)) return error_value(r, &err);
    Json out = json_obj();
    json_set(r->a, &out, "jpeg_hex", json_from_str(hex_encode(r->a, jpeg.ptr, jpeg.len)));
    return out;
}

static Json time_lapse(Run *r, Str file_name) {
    TimeLapseState state;
    Str video = STR_NONE;
    Err err = {};
    if (!printer_time_lapse(r->printer, r->a, file_name, &state, &video, &err)) return error_value(r, &err);
    Json out = json_obj();
    json_set(r->a, &out, "time_lapse",
             json_lit(state == TIME_LAPSE_READY       ? "ready"
                      : state == TIME_LAPSE_RENDERING ? "rendering"
                                                      : "not_recorded"));
    if (state == TIME_LAPSE_READY) json_set(r->a, &out, "video_text", json_from_str(video));
    return out;
}

// One step of the scenario. False for a step without a result.
static bool step(Run *r, const Json *what, Json *result) {
    Str name = json_str(what);
    Err err = {};
    if (json_is(what, J_STR)) {
        if (str_eq(name, S("connect"))) {
            connect_printer(r, result);
        } else if (str_eq(name, S("status"))) {
            DeviceStatus s;
            bool ok = printer_status(r->printer, r->a, &s, &err);
            if (!ok) {
                *result = error_value(r, &err);
            } else {
                *result = json_obj();
                json_set(r->a, result, "status", status_value(r->a, &s));
            }
        } else if (str_eq(name, S("pause"))) {
            *result = done(r, printer_pause(r->printer, r->a, &err), &err);
        } else if (str_eq(name, S("resume"))) {
            *result = done(r, printer_resume(r->printer, r->a, &err), &err);
        } else if (str_eq(name, S("stop"))) {
            *result = done(r, printer_stop(r->printer, r->a, &err), &err);
        } else if (str_eq(name, S("snapshot"))) {
            *result = snapshot(r);
        } else if (str_eq(name, S("drop the device"))) {
            drop_printer(r);
            return false;
        } else if (str_has(name, S("the broker now wants another code"))) {
            proxy_reject_login(r->mqtt, 4);
            proxy_kill(r->mqtt);
            return false;
        } else if (str_has(name, S("drops the connection and closes new ones"))) {
            proxy_refuse(r->mqtt, true);
            proxy_kill(r->mqtt);
            return false;
        } else if (str_has(name, S("lets connections through again"))) {
            proxy_refuse(r->mqtt, false);
            return false;
        } else if (str_has(name, S("closes every new HTTP connection"))) {
            proxy_refuse(r->http, true);
            return false;
        } else {
            CHECK(str_has(name, S("drops every SUBACK"))); // the fake was started without them
            return false;
        }
        return true;
    }
    const Json *arg;
    if ((arg = json_get(what, "fake_set"))) {
        fake_apply(r->a, &r->fake, arg);
        return false;
    }
    if ((arg = json_get(what, "start"))) {
        StartOptions o = {json_bool(json_get(arg, "level_bed"), false), json_bool(json_get(arg, "time_lapse"), false)};
        *result = done(r, printer_start(r->printer, r->a, text_of(arg, "file_name"), o, &err), &err);
    } else if ((arg = json_get(what, "upload"))) {
        *result = upload(r, arg);
    } else {
        arg = json_get(what, "time_lapse");
        CHECK(arg != nullptr);
        *result = time_lapse(r, json_str(arg));
    }
    return true;
}

// ---- the frames -----------------------------------------------------------------------------------------------------

typedef struct Names {
    Str client_id, request_id;
    int requests;
} Names;

static uint16_t be16(Str s, size_t at) {
    return at + 2 <= s.len ? (uint16_t)((uint8_t)s.ptr[at] << 8 | (uint8_t)s.ptr[at + 1]) : 0;
}

static Str take_string(Str body, size_t *at) {
    size_t len = be16(body, *at);
    Str out = str_sub(body, *at + 2, *at + 2 + len);
    *at += 2 + len;
    return out;
}

static void set_int(Arena *a, Json *o, const char *key, int64_t v) { json_set(a, o, key, json_from_i64(v)); }

// One MQTT packet the driver sent, described as the goldens describe it.
static Json decode_packet(Arena *a, uint8_t first, Str body, size_t connection, Names *names) {
    Json d = json_obj();
    size_t at = 0;
    int type = first >> 4;
    if (type == 1) {
        json_set(a, &d, "type", json_lit("CONNECT"));
        json_set(a, &d, "protocol", json_from_str(take_string(body, &at)));
        uint8_t level = (uint8_t)body.ptr[at], flags = (uint8_t)body.ptr[at + 1];
        set_int(a, &d, "level", level);
        set_int(a, &d, "connect_flags", flags);
        at += 2;
        set_int(a, &d, "keep_alive_s", be16(body, at));
        at += 2;
        names->client_id = str_dup(a, take_string(body, &at));
        json_set(a, &d, "client_id", json_from_str(str_fmt(a, "{CLIENT_ID_%zu}", connection)));
        json_set(a, &d, "username", json_from_str(take_string(body, &at)));
        json_set(a, &d, "password", json_from_str(take_string(body, &at)));
        CHECK_INT(at, body.len);
        CHECK_INT(names->client_id.len, 10);
        CHECK(str_starts(names->client_id, S("0cli")));
    } else if (type == 8) {
        CHECK_INT(first, 0x82);
        json_set(a, &d, "type", json_lit("SUBSCRIBE"));
        set_int(a, &d, "packet_id", be16(body, 0));
        at = 2;
        Json filters = json_arr(), filter = json_obj();
        json_set(a, &filter, "topic", json_from_str(take_string(body, &at)));
        set_int(a, &filter, "qos", body.ptr[at]);
        CHECK_INT(at + 1, body.len);
        json_push(a, &filters, filter);
        json_set(a, &d, "filters", filters);
    } else if (type == 3) {
        json_set(a, &d, "type", json_lit("PUBLISH"));
        set_int(a, &d, "qos", (first >> 1) & 3);
        set_int(a, &d, "retain", first & 1);
        set_int(a, &d, "dup", (first >> 3) & 1);
        Str topic = take_string(body, &at);
        json_set(a, &d, "topic", json_from_str(topic));
        set_int(a, &d, "packet_id", be16(body, at));
        at += 2;
        Str payload = str_from_pos(body, at);
        Json v = json_null();
        Err err = {};
        CHECK(json_parse(a, str_dup(a, payload), &v, &err));
        CHECK_STR(json_text(a, &v), payload); // compact
        if (str_ends(topic, S("/api_register"))) {
            names->request_id = str_dup(a, json_str(json_get(&v, "request_id")));
            CHECK_INT(names->request_id.len, 16);
        }
        if (str_ends(topic, S("/api_request"))) {
            json_set(a, &v, "id", json_from_str(str_fmt(a, "{ID_%d}", ++names->requests)));
        }
        json_set(a, &d, "payload", v);
    } else if (type == 4) {
        json_set(a, &d, "type", json_lit("PUBACK"));
        set_int(a, &d, "packet_id", be16(body, 0));
    } else if (type == 12) {
        json_set(a, &d, "type", json_lit("PINGREQ"));
    } else {
        CHECK_INT(type, 14); // DISCONNECT, which may or may not be sent
        return json_null();
    }
    return d;
}

static void mqtt_frames(Run *r, size_t conn, Str sent, StrList *out) {
    Arena *a = r->a;
    Names names = {};
    StrList texts = {};
    for (size_t at = 0; at + 2 <= sent.len;) {
        uint8_t first = (uint8_t)sent.ptr[at++];
        size_t len = 0;
        for (int shift = 0; at < sent.len && shift < 28; shift += 7) {
            uint8_t byte = (uint8_t)sent.ptr[at++];
            len |= (size_t)(byte & 127) << shift;
            if (!(byte & 128)) break;
        }
        Json d = decode_packet(a, first, str_sub(sent, at, at + len), conn + 1, &names);
        at += len;
        if (!json_is(&d, J_NULL)) list_push(a, &texts, json_text(a, &d));
    }
    // The request id is in a topic the driver subscribes before it sends the id itself, so replace at the end.
    list_for(Str, t, &texts) {
        Str text = *t;
        if (names.client_id.len) text = str_replace(a, text, names.client_id, str_fmt(a, "{CLIENT_ID_%zu}", conn + 1));
        if (names.request_id.len)
            text = str_replace(a, text, names.request_id, str_fmt(a, "{REQUEST_ID_%zu}", conn + 1));
        list_push(a, out, text);
    }
}

// The requests of one HTTP connection: start line, headers, and the body's size and hash.
static void http_frames(Run *r, Str sent, StrList *out) {
    Arena *a = r->a;
    while (sent.len) {
        ptrdiff_t end = str_find(sent, S("\r\n\r\n"));
        if (end < 0) break;
        Str head = str_sub(sent, 0, (size_t)end), line, rest = head;
        sent = str_from_pos(sent, (size_t)end + 4);
        REQUIRE(str_cut(rest, S("\r\n"), &line, &rest));
        Json d = json_obj(), headers = json_arr();
        json_set(a, &d, "start_line", json_from_str(line));
        Buf rebuilt = {};
        buf_str(&rebuilt, line);
        uint64_t len = 0;
        while (rest.len) {
            Str header, name, value;
            if (!str_cut(rest, S("\r\n"), &header, &rest)) rest = S("");
            REQUIRE(str_cut(header, S(": "), &name, &value));
            if (str_eq(name, S("Content-Length"))) str_to_u64(value, &len);
            Json pair = json_arr();
            json_push(a, &pair, json_from_str(name));
            json_push(a, &pair, json_from_str(value));
            json_push(a, &headers, pair);
            buf_fmt(&rebuilt, "\r\n%.*s: %.*s", STR_ARG(name), STR_ARG(value));
        }
        CHECK_STR(buf_view(&rebuilt), head);
        buf_free(&rebuilt);
        json_set(a, &d, "headers", headers);
        Str body = str_sub(sent, 0, (size_t)len);
        sent = str_from_pos(sent, body.len);
        if (body.len == len) {
            set_int(a, &d, "body_len", (int64_t)len);
            json_set(a, &d, "body_md5", json_from_str(md5_hex(a, body)));
        }
        list_push(a, out, json_text(a, &d));
    }
}

// What the golden says the driver sent on one connection of a channel.
static void golden_frames(Run *r, const char *channel, size_t conn, StrList *out, size_t *truncated) {
    Arena *a = r->a;
    const Json *frames = json_get(&r->golden, "frames");
    *truncated = SIZE_MAX;
    for (size_t i = 0; i < json_len(frames); i++) {
        const Json *f = json_at(frames, i), *d = json_get(f, "decoded");
        int64_t n = -1;
        json_i64(json_get(f, "conn"), &n);
        if (!str_eq(text_of(f, "channel"), str_from(channel)) || !str_eq(text_of(f, "dir"), S("c2s")) ||
            n != (int64_t)conn || !d || str_eq(text_of(d, "type"), S("DISCONNECT")))
            continue;
        Json copy = json_copy(a, d);
        if (strcmp(channel, "mqtt") != 0) {
            Json http = json_obj();
            json_set(a, &http, "start_line", *json_get(&copy, "start_line"));
            json_set(a, &http, "headers", *json_get(&copy, "headers"));
            if (json_bool(json_get(f, "truncated"), false)) {
                *truncated = out->len;
            } else {
                json_set(a, &http, "body_len", *json_get(&copy, "body_len"));
                json_set(a, &http, "body_md5", *json_get(&copy, "body_md5"));
            }
            copy = http;
        }
        Str text = json_text(a, &copy);
        list_push(a, out, str_replace(a, text, S("{HTTP_PORT}"), str_fmt(a, "%u", r->http_port)));
    }
}

static void check_channel(Run *r, const char *channel, Proxy *proxy) {
    // A connection the proxy refused records nothing; where the recorder's did, the scenario says so in its results.
    bool refused_http = str_eq(r->name, S("upload_disconnect")) && strcmp(channel, "http") == 0;
    size_t conns = proxy ? proxy_connections(proxy) : 0, golden_conns = 0;
    for (size_t conn = 0; conn < 64; conn++) {
        StrList want = {};
        size_t truncated;
        golden_frames(r, channel, conn, &want, &truncated);
        if (!want.len) continue;
        golden_conns++;
        if (conn >= conns) {
            if (!refused_http) CHECK_FAILED("%s connection %zu was not made", channel, conn);
            continue;
        }
        StrList got = {};
        Str sent = proxy_sent(r->a, proxy, conn);
        if (strcmp(channel, "mqtt") == 0)
            mqtt_frames(r, conn, sent, &got);
        else
            http_frames(r, sent, &got);
        // A chunk whose connection the printer had already closed may or may not get out.
        bool cut = str_eq(r->name, S("upload_disconnect")) && strcmp(channel, "http") == 0;
        // How many polls fit between two steps of status_polling is a matter of milliseconds.
        if (str_eq(r->name, S("status_polling")))
            CHECK(got.len + 1 >= want.len && got.len <= want.len + 1);
        else if (!cut)
            CHECK_INT(got.len, want.len);
        for (size_t i = 0; i < MIN(got.len, want.len); i++) {
            Str mine = got.items[i], theirs = want.items[i];
            bool partial = cut && i > 0;
            if (i == truncated || partial) { // compare the head only
                ptrdiff_t at = str_find(mine, S(",\"body_len\""));
                if (at >= 0) mine = str_fmt(r->a, "%.*s}", (int)at, mine.ptr);
                at = str_find(theirs, S(",\"body_len\""));
                if (at >= 0) theirs = str_fmt(r->a, "%.*s}", (int)at, theirs.ptr);
            }
            CHECK_STR(mine, theirs);
        }
    }
    if (!refused_http && golden_conns) CHECK_INT(conns, golden_conns);
}

// The golden's updates include the first poll, which ours may have sent before anyone could subscribe.
static void check_events(Run *r) {
    const Json *events = json_get(&r->golden, "status_events");
    size_t skipped = 0, at = 0;
    for (size_t i = 0; i < json_len(events); i++) {
        Str want = wanted(r, json_get(json_at(events, i), "status"));
        Json mine = at < r->events.len ? json_copy(r->a, &r->events.items[at]) : json_null();
        trim_tails(r->a, &mine);
        if (str_eq(json_text(r->a, &mine), want))
            at++;
        else if (skipped++ >= r->connects)
            CHECK_FAILED("status update %zu: got %.*s, want %.*s", i, STR_ARG(json_text(r->a, &mine)), STR_ARG(want));
    }
    CHECK_INT(at, r->events.len);
}

// ---- running one ----------------------------------------------------------------------------------------------------

static Str code_of(Arena *a, const Json *golden) {
    Str spec = text_of(json_get(golden, "driver_config"), "access_code_file"), before, rest, code;
    if (!str_cut(spec, S("\""), &before, &rest) || !str_cut(rest, S("\\n\""), &code, &before)) die("no access code");
    return str_fmt(a, "%.*s\n", STR_ARG(code));
}

static void run_scenario(const char *scenario) {
    Run r = {.a = arena_new(), .name = str_from(scenario), .held = -1};
    Err err = {};
    Str file = golden_read(r.a, str_c(r.a, str_fmt(r.a, "cc2/transcripts/%s.json", scenario)));
    REQUIRE(json_parse(r.a, file, &r.golden, &err));
    bool camera_off = str_eq(r.name, S("camera_off_then_on")), refused = str_eq(r.name, S("camera_refused"));
    bool no_suback = str_eq(r.name, S("register_without_suback"));
    bool timed = str_eq(r.name, S("reconnect_after_drop")) || str_eq(r.name, S("code_changed")) ||
                 str_eq(r.name, S("status_polling"));
    fake_start(r.a, &r.fake,
               camera_off  ? "--camera"
               : no_suback ? "--no-suback"
                           : nullptr,
               camera_off ? "off" : nullptr);
    r.mqtt = proxy_new(r.fake.mqtt);
    r.http = proxy_new(r.fake.http);
    // No proxy can stand in front of a port that has to refuse.
    if (!camera_off && !refused) r.camera = proxy_new(r.fake.camera);
    r.camera_port = r.camera ? proxy_port(r.camera) : camera_off ? r.fake.camera : closed_port(&r.held);
    r.http_port = proxy_port(r.http);
    int port_held = -1;
    if (str_eq(r.name, S("upload_port_closed"))) r.http_port = closed_port(&port_held);
    r.code_path = secret_file(r.a, str_c(r.a, code_of(r.a, &r.golden)));
    r.driver = cc2_driver_new_for_test(proxy_port(r.mqtt), r.http_port, r.camera_port, r.fake.discovery);

    const Json *steps = json_get(&r.golden, "steps");
    int64_t start = mono_ms();
    for (size_t i = 0; i < json_len(steps); i++) {
        const Json *s = json_at(steps, i), *want = json_get(s, "result");
        int64_t at = 0;
        json_i64(json_get(s, "t_ms"), &at);
        // Where the printer stays away, the recorded times are what the backoff is measured against.
        if (timed && at > mono_ms() - start) sleep_ms(at - (mono_ms() - start));
        test_context =
            str_c(r.a, str_fmt(r.a, "%s step %zu %.*s", scenario, i, STR_ARG(json_text(r.a, json_get(s, "do")))));
        Json got = json_null();
        if (step(&r, json_get(s, "do"), &got)) {
            REQUIRE(want != nullptr);
            Json expect = json_copy(r.a, want);
            json_remove(&expect, "took_ms");
            trim_tails(r.a, &got);
            Str text = json_text(r.a, &got);
#ifdef _WIN32 // which tries a port that refuses for 2 s, longer than the camera may take here
            if (refused) text = str_replace(r.a, text, S("no frame arrived in time"), S("connection refused"));
#endif
            CHECK_STR(text, wanted(&r, &expect));
        }
        drain(&r);
    }
    test_context = scenario;
    // These depend on timing and are compared by their steps only.
    bool timing = str_eq(r.name, S("status_polling"));
    if (r.printer) sleep_ms(50);
    drain(&r);
    if (!timing) check_events(&r);
    check_channel(&r, "mqtt", r.mqtt);
    check_channel(&r, "http", r.http);
    check_channel(&r, "camera", r.camera);

    drop_printer(&r);
    r.driver->free(r.driver);
    proxy_free(r.mqtt);
    proxy_free(r.http);
    if (r.camera) proxy_free(r.camera);
    fake_end(&r.fake);
    if (r.held >= 0) close(r.held);
    if (port_held >= 0) close(port_held);
    remove_tree(r.a, path_dir(r.code_path), &err);
    arena_free(r.a);
}

// clang-format off
#define SCENARIOS(X)                                                                                                   \
    X(camera_off_then_on) X(camera_refused) X(camera_snapshot) X(code_changed) X(connect_and_register)                 \
    X(discover_then_connect) X(pause_resume_cancel) X(reconnect_after_drop) X(register_never_answered)                 \
    X(register_refused) X(register_too_many) X(register_without_suback) X(start_errors) X(start_options)               \
    X(status_polling) X(time_lapse) X(time_lapse_download) X(upload_disconnect) X(upload_multi_chunk)                  \
    X(upload_port_closed) X(upload_printer_refuses) X(upload_small) X(upload_verify_fails) X(wrong_access_code)
// clang-format on

#define SCENARIO_TEST(name)                                                                                            \
    TEST(name) { run_scenario(#name); }
SCENARIOS(SCENARIO_TEST)

// A scenario added later must not go unnoticed.
TEST(every_transcript_is_replayed) {
    Arena *a = arena_new();
#define SCENARIO_NAME(name) #name ".json",
    static const char *const RUN[] = {SCENARIOS(SCENARIO_NAME) "keepalive.json", "ping_unanswered.json"};
    StrList files = {};
    Err err = {};
    REQUIRE(list_dir(a, golden(a, "cc2/transcripts"), &files, &err));
    list_for(Str, f, &files) {
        bool known = false;
        for (size_t i = 0; i < COUNT_OF(RUN); i++) known = known || str_eq(*f, str_from(RUN[i]));
        if (!known) CHECK_FAILED("no test replays %.*s", STR_ARG(*f));
    }
    CHECK_INT(files.len, COUNT_OF(RUN));
    arena_free(a);
}

TEST_MAIN
