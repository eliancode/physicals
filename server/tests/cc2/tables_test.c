// The golden tables of tests/golden/cc2/tables: inputs and what the Rust driver made of them.
#include "_fake.h"
#include "base/hash.h"

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define COMPONENT "cc2-test"

static Json table(Arena *a, const char *name) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, name), &v, &err)) die("%s: %.*s", name, STR_ARG(err.msg));
    return v;
}

static Str text_of(const Json *v, const char *key) { return json_str(json_get(v, key)); }

static int64_t int_of(const Json *v, const char *key) {
    int64_t n = 0;
    json_i64(json_get(v, key), &n);
    return n;
}

static Str unhex(Arena *a, Str hex) {
    Str out;
    if (!hex_decode(a, hex, &out)) die("bad hex in a golden");
    return out;
}

// The error of a golden, `{kind, text}`, against ours.
static void check_error(Arena *a, const Json *want, const Err *got, Str text) {
    const char *kind = got->kind == DEVICE_UNREACHABLE ? "unreachable"
                       : got->kind == DEVICE_REFUSED   ? "refused"
                       : got->kind == DEVICE_OTHER     ? "other"
                                                       : "?";
    CHECK_STR(str_from(kind), text_of(want, "kind"));
    CHECK_STR(device_error_text(a, got), text);
}

static Str state_name(PrinterState s) { return str_from(enum_name(&T_PRINTER_STATE, s)); }

TEST(codes) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/codes.json");
    CHECK_INT(int_of(&t, "composing_machine_status"), CC2_COMPOSING);
    const Json *methods = json_get(&t, "methods");
    CHECK_INT(int_of(methods, "status"), M_STATUS);
    CHECK_INT(int_of(methods, "start"), M_START);
    CHECK_INT(int_of(methods, "pause"), M_PAUSE);
    CHECK_INT(int_of(methods, "stop"), M_STOP);
    CHECK_INT(int_of(methods, "resume"), M_RESUME);
    CHECK_INT(int_of(methods, "history"), M_HISTORY);
    CHECK_INT(int_of(methods, "camera_stream"), M_CAMERA_STREAM);
    CHECK_INT(int_of(methods, "file_detail"), M_FILE_DETAIL);
    CHECK_INT(int_of(methods, "render_time_lapse"), M_RENDER_TIME_LAPSE);
    const Json *list = json_get(&t, "machine_status");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        PrinterState state;
        const char *label = cc2_machine_status(int_of(c, "code"), &state);
        CHECK_STR(state_name(state), text_of(c, "state"));
        CHECK_STR(str_from(label), text_of(c, "label"));
    }
    list = json_get(&t, "print_sub_status");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        PrinterState state = PRINTER_OFFLINE;
        const char *label = cc2_print_sub_status(int_of(c, "code"), &state);
        CHECK_STR(str_from(label), text_of(c, "label"));
        CHECK_STR(state_name(state), text_of(c, "state"));
    }
    list = json_get(&t, "error_text");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        CHECK_STR(str_from(cc2_error_text(int_of(c, "code"))), text_of(c, "text"));
    }
    CHECK_STR(str_from(cc2_error_text(123456)), text_of(&t, "error_text_otherwise"));
    list = json_get(&t, "classify");
    CHECK(json_len(list) > 100);
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        PrinterState state;
        Str message;
        bool cancelled;
        cc2_classify(a, int_of(c, "machine"), int_of(c, "sub"), text_of(c, "print_state"), &state, &message,
                     &cancelled);
        CHECK_STR(state_name(state), text_of(c, "state"));
        CHECK_STR(message, text_of(c, "message"));
        CHECK_INT(cancelled, json_bool(json_get(c, "job_cancelled"), false));
    }
    arena_free(a);
}

TEST(status) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/status.json");
    CHECK(json_len(&t) > 150);
    for (size_t i = 0; i < json_len(&t); i++) {
        const Json *c = json_at(&t, i);
        test_context = str_c(a, text_of(c, "case"));
        DeviceStatus s = cc2_map_status(a, S("dev_cc2"), json_get(c, "input"));
        Json got = status_value(a, &s);
        CHECK_STR(json_text(a, &got), json_text(a, json_get(c, "output")));
    }
    arena_free(a);
}

TEST(config) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/config.json");
    const Json *list = json_get(&t, "from_json");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        test_context = str_c(a, json_text(a, json_get(c, "input")));
        Cc2Config config;
        Err err = {};
        bool ok = cc2_config_read(a, json_get(c, "input"), &config, &err);
        const Json *want = json_get(c, "ok");
        CHECK_INT(ok, want != nullptr);
        if (ok && want) {
            CHECK_STR(config.host, text_of(want, "host"));
            CHECK_STR(config.serial, text_of(want, "serial"));
            CHECK_STR(config.access_code_file, text_of(want, "access_code_file"));
            CHECK_STR(config.access_code_env, text_of(want, "access_code_env"));
            CHECK_INT(config.mqtt_port, int_of(want, "mqtt_port"));
            CHECK_INT(config.http_port, int_of(want, "http_port"));
            CHECK_INT(config.discovery_port, int_of(want, "discovery_port"));
            CHECK_INT(config.camera_port, int_of(want, "camera_port"));
            CHECK_INT(config.poll_interval_ms, int_of(want, "poll_interval_ms"));
            CHECK_INT(config.request_timeout_ms, int_of(want, "request_timeout_ms"));
        } else if (!ok && !want) {
            const Json *error = json_get(c, "error");
            Str text = text_of(error, "text");
            // serde's own wording of type errors is not part of the contract; the prefix is.
            Str typed = S("device error: invalid elegoo-cc2 config: invalid ");
            if (str_starts(text, typed)) {
                CHECK_INT(err.kind, DEVICE_OTHER);
                CHECK(str_starts(device_error_text(a, &err), S("device error: invalid elegoo-cc2 config: ")));
            } else {
                check_error(a, error, &err, text);
            }
        }
    }
    arena_free(a);
}

TEST(access_code) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/config.json");
    const Json *list = json_get(&t, "load_access_code");
    Str dir = temp_dir(a, "cc2-code");
    CHECK(json_len(list) >= 10);
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        Cc2Config config = {};
        Str file = text_of(c, "file"), env = text_of(c, "env"), path = STR_NONE;
        test_context = str_c(a, str_is_some(file) ? file : env);
        if (str_is_some(file)) {
            path = str_eq(file, S("a directory")) ? dir : path_join(a, dir, file);
            Str hex = text_of(c, "content_hex");
            Err err = {};
            if (str_is_some(hex)) CHECK(file_write(a, path, unhex(a, hex), 0600, &err));
            config.access_code_file = path;
        } else {
            config.access_code_env = env;
            Str value = text_of(c, "value");
            if (str_is_some(value)) setenv(str_c(a, env), str_c(a, value), 1);
        }
        Str code = STR_NONE;
        Err err = {};
        bool ok = cc2_access_code(a, &config, &code, &err);
        const Json *error = json_get(c, "error");
        CHECK_INT(ok, error == nullptr);
        if (ok && !error) CHECK_STR(code, text_of(c, "code"));
        if (!ok && error) check_error(a, error, &err, str_replace(a, text_of(error, "text"), S("{DIR}"), dir));
    }
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST(helpers) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/helpers.json");
    const Json *list = json_get(&t, "validate_file_name");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        Err err = {};
        bool ok = cc2_check_file_name(a, text_of(c, "name"), &err);
        const Json *error = json_get(c, "error");
        CHECK_INT(ok, error == nullptr);
        if (!ok && error) check_error(a, error, &err, text_of(error, "text"));
    }
    list = json_get(&t, "md5");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        size_t len = (size_t)int_of(c, "len");
        char *data = arena_alloc(a, len + 1);
        for (size_t k = 0; k < len; k++) data[k] = (char)(k % 251);
        CHECK_STR(md5_hex(a, (Str){data, len}), text_of(c, "md5"));
    }
    list = json_get(&t, "start_params");
    CHECK_INT(json_len(list), 4);
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        StartOptions o = {json_bool(json_get(c, "level_bed"), false), json_bool(json_get(c, "time_lapse"), false)};
        Json params = cc2_start_params(a, S("part.gcode"), o);
        CHECK_STR(json_text(a, &params), json_text(a, json_get(c, "params")));
    }
    PrinterProfile profile = cc2_profile(a);
    Json got;
    Err err = {};
    CHECK(json_parse(a, type_to_text(a, &T_PRINTER_PROFILE, &profile), &got, &err));
    CHECK(json_eq(&got, json_get(&t, "profile")));
    Driver *d = cc2_driver_new();
    PrinterProfile known;
    CHECK(d->static_profile(d, a, &known));
    CHECK(type_eq(&T_PRINTER_PROFILE, &known, &profile));
    CHECK_STR(d->id, S("elegoo-cc2"));
    d->free(d);
    arena_free(a);
}

// ---- discovery ------------------------------------------------------------------------------------------------------

typedef struct Responder {
    int fd;
    uint16_t port;
    const Json *replies;
    Thread *thread;
    Cancel *stop;
    Buf request;
} Responder;

static void respond(void *arg) {
    Responder *r = arg;
    struct pollfd fds[2] = {{.fd = r->fd, .events = POLLIN}, {.fd = cancel_fd(r->stop), .events = POLLIN}};
    if (poll(fds, 2, -1) <= 0 || cancel_fired(r->stop)) return;
    char data[512];
    struct sockaddr_in from = {};
    socklen_t len = sizeof from;
    ssize_t n = recvfrom(r->fd, data, sizeof data, 0, (struct sockaddr *)&from, &len);
    if (n <= 0) return;
    buf_add(&r->request, data, (size_t)n);
    for (size_t i = 0; i < json_len(r->replies); i++) {
        Str reply = json_str(json_at(r->replies, i));
        sendto(r->fd, reply.ptr, reply.len, 0, (struct sockaddr *)&from, len);
    }
}

TEST(discovery_replies) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/discovery.json");
    CHECK_INT(int_of(&t, "default_port"), 52700);
    const Json *list = json_get(&t, "parse_reply");
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        Str reply = text_of(c, "reply");
        test_context = str_c(a, reply);
        Cc2Found found;
        bool ok = cc2_parse_reply(a, reply, text_of(c, "from"), &found);
        const Json *want = json_get(c, "parsed");
        CHECK_INT(ok, json_is(want, J_OBJ));
        if (!ok || !json_is(want, J_OBJ)) continue;
        CHECK_STR(found.ip, text_of(want, "ip"));
        CHECK_STR(found.serial, text_of(want, "serial"));
        CHECK_STR(found.name, text_of(want, "name"));
        CHECK_STR(found.machine, text_of(want, "machine"));
        CHECK_STR(found.protocol, text_of(want, "protocol"));
        CHECK_INT(found.needs_access_code, json_bool(json_get(want, "needs_access_code"), false));
        CHECK_INT(found.lan_only, json_bool(json_get(want, "lan_only"), false));
    }
    arena_free(a);
}

TEST(discovery_probe) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/discovery.json");
    const Json *list = json_get(&t, "probe");
    CHECK(json_len(list) >= 6);
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        test_context = str_c(a, text_of(c, "case"));
        Responder r = {.replies = json_get(c, "replies"), .stop = cancel_new()};
        r.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        REQUIRE(r.fd >= 0);
        struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        REQUIRE(bind(r.fd, (struct sockaddr *)&at, sizeof at) == 0);
        r.port = socket_port(r.fd);
        r.thread = thread_start("responder", respond, &r);
        Str serial = STR_NONE;
        Err err = {};
        bool ok = cc2_probe_serial(a, S("127.0.0.1"), r.port, 400, &serial, &err);
        cancel_fire(r.stop);
        thread_join(r.thread);
        CHECK_STR(buf_view(&r.request), unhex(a, text_of(c, "request_hex")));
        const Json *result = json_get(c, "result");
        CHECK_INT(ok, json_get(result, "serial") != nullptr);
        if (ok) CHECK_STR(serial, text_of(result, "serial"));
        if (!ok) {
            Str want = str_replace(a, text_of(result, "error"), S("{DISCOVERY_PORT}"), str_fmt(a, "%u", r.port));
            CHECK_STR(err.msg, want);
            CHECK_INT(err.kind, DEVICE_UNREACHABLE);
        }
        close(r.fd);
        cancel_unref(r.stop);
        buf_free(&r.request);
    }
    arena_free(a);
}

// ---- the upload's replies -------------------------------------------------------------------------------------------

TEST(http_replies) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/http_reply.json");
    const Json *list = json_get(&t, "cases");
    CHECK(json_len(list) >= 27);
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i);
        test_context = str_c(a, text_of(c, "case"));
        Str reply = text_of(c, "reply");
        Script script = {&reply, 1, 10, json_bool(json_get(c, "server_closes_after"), false)};
        OneShot *server = one_shot(&script);
        Cc2Http to = {.host = S("127.0.0.1"),
                      .code = S(ACCESS_CODE),
                      .port = one_shot_port(server),
                      .connect_ms = 2000,
                      .chunk_ms = 2000,
                      .download_ms = 2000};
        Err err = {};
        bool ok = cc2_upload(a, &to, S("part.gcode"), S("0123456789"), nullptr, &err);
        const Json *error = json_get(c, "error");
        CHECK_INT(ok, error == nullptr);
        if (!ok && error) check_error(a, error, &err, text_of(error, "text"));
        one_shot_free(server);
    }
    arena_free(a);
}

// ---- the camera -----------------------------------------------------------------------------------------------------

static Str camera_segments(Arena *a, const Json *c, StrList *out) {
    const Json *spec = json_get(c, "segments_hex");
    if (json_is(spec, J_ARR)) {
        for (size_t i = 0; i < json_len(spec); i++) list_push(a, out, unhex(a, json_str(json_at(spec, i))));
        return S("");
    }
    Str text = json_str(spec), before, rest;
    if (str_starts(text, S("each byte on its own: "))) {
        str_cut(text, S(": "), &before, &rest);
        Str bytes = unhex(a, rest);
        for (size_t i = 0; i < bytes.len; i++) list_push(a, out, str_sub(bytes, i, i + 1));
        return S("");
    }
    Buf data = {};
    if (str_has(text, S("17000"))) {
        buf_str(&data, S("HTTP/1.1 200 OK\r\n\r\n"));
        while (data.len < 17000) buf_char(&data, 'x');
    } else {
        CHECK(str_has(text, S("4227072 bytes of 0x11")));
        buf_str(&data, S("HTTP/1.1 200 OK\r\n\r\n--frame\r\nContent-Type: image/jpeg\r\n\r\n\xFF\xD8\xFF"));
        for (size_t i = 0; i < 4227072; i++) buf_char(&data, 0x11);
    }
    list_push(a, out, buf_take(&data, a));
    return S("");
}

TEST(mjpeg) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/mjpeg.json");
    CHECK(json_len(&t) >= 27);
    for (size_t i = 0; i < json_len(&t); i++) {
        const Json *c = json_at(&t, i);
        test_context = str_c(a, text_of(c, "case"));
        const Json *error = json_get(c, "error");
        StrList segments = {};
        OneShot *server = nullptr;
        Script script = {};
        uint16_t port;
        int held = -1;
        if (str_eq(text_of(c, "case"), S("closed port"))) {
            port = closed_port(&held);
        } else {
            camera_segments(a, c, &segments);
            script = (Script){segments.items, segments.len, 0, json_bool(json_get(c, "server_closes"), false)};
            server = one_shot(&script);
            port = one_shot_port(server);
        }
        Str jpeg = STR_NONE;
        Err err = {};
        int64_t limit = json_get(c, "timeout_ms") ? int_of(c, "timeout_ms") : 2000;
        bool ok = cc2_grab_jpeg(a, S("127.0.0.1"), port, limit, &jpeg, &err);
        CHECK_INT(ok, error == nullptr);
        if (ok && !error) CHECK_STR(jpeg, unhex(a, text_of(c, "frame_hex")));
        if (!ok && error) {
            Str want = str_replace(a, text_of(error, "text"), S("{CAMERA_PORT}"), str_fmt(a, "%u", port));
            check_error(a, error, &err, want);
        }
        if (server) {
            if (str_is_some(text_of(c, "request_text")) && script.count)
                CHECK_STR(one_shot_request(a, server), text_of(c, "request_text"));
            one_shot_free(server);
        }
        if (held >= 0) close(held);
    }
    arena_free(a);
}

// ---- failed logins --------------------------------------------------------------------------------------------------

TEST(connect_errors) {
    Arena *a = arena_new();
    Json t = table(a, "cc2/tables/connect_errors.json");
    Str code = secret_file(a, ACCESS_CODE "\n");
    CHECK(json_len(&t) >= 9);
    for (size_t i = 0; i < json_len(&t); i++) {
        const Json *c = json_at(&t, i);
        Str name = text_of(c, "case");
        test_context = str_c(a, name);
        char connack[4] = {0x20, 2, 0, 0};
        Str segment = {connack, sizeof connack};
        Script script = {&segment, 1, ANY_REQUEST, true};
        OneShot *server = nullptr;
        uint16_t port;
        int held = -1;
        if (str_starts(name, S("CONNACK "))) {
            connack[3] = (char)(name.ptr[name.len - 1] - '0');
        } else if (str_eq(name, S("closes without answering"))) {
            script.count = 0;
        } else if (str_starts(name, S("never answers"))) {
            script.count = 0;
            script.close = false;
        }
        if (str_eq(name, S("nothing listens"))) {
            port = closed_port(&held);
        } else {
            server = one_shot(&script);
            port = one_shot_port(server);
        }
        Driver *d = cc2_driver_new_for_test(port, 1, 1, 1);
        Json config = make_config(a, code, port, 1, 1, 1);
        Err err = {};
        Printer *p = d->connect(d, a, S("dev_cc2"), S("cc2"), &config, &err);
        CHECK(!p);
        const Json *error = json_get(c, "error");
        Str want = text_of(error, "text");
        if (str_eq(name, S("CONNACK 6"))) { // the library's wording
            CHECK_INT(err.kind, DEVICE_UNREACHABLE);
            CHECK(str_starts(device_error_text(a, &err), S("device unreachable: I/O: ")));
        } else {
            check_error(a, error, &err, want);
        }
        CHECK(!str_has(err.msg, S(ACCESS_CODE)));
        printer_unref(p);
        d->free(d);
        if (server) one_shot_free(server);
        if (held >= 0) close(held);
    }
    arena_free(a);
}

TEST(durations) {
    Arena *a = arena_new();
    CHECK_STR(cc2_duration(a, 1000), S("1s"));
    CHECK_STR(cc2_duration(a, 10000), S("10s"));
    CHECK_STR(cc2_duration(a, 300), S("300ms"));
    CHECK_STR(cc2_duration(a, 1500), S("1.5s"));
    CHECK_STR(cc2_duration(a, 1001), S("1.001s"));
    CHECK_STR(cc2_duration(a, 1050), S("1.05s"));
    CHECK_STR(cc2_duration(a, 1), S("1ms"));
    arena_free(a);
}

TEST_MAIN
