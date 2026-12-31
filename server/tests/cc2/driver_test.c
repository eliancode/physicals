// What the transcripts cannot show: the ping at a short interval, connections that drop in the middle of a request or
// an upload, refused and full printers, many callers at once, how fast the threads end, and input nobody would send.
#include "_fake.h"

#include <sys/socket.h>
#include <unistd.h>

#define COMPONENT "cc2-test"

typedef struct Rig {
    Arena *a;
    Fake fake;
    Proxy *mqtt, *http;
    Str code_path;
    Driver *driver;
    Json config;
    Printer *printer;
    Sub *sub;
} Rig;

// The fake printer behind two proxies, and a driver whose time limits a test may shorten before rig_connect.
static void rig_new(Rig *r) {
    *r = (Rig){.a = arena_new()};
    fake_start(r->a, &r->fake, nullptr, nullptr);
    r->mqtt = proxy_new(r->fake.mqtt);
    r->http = proxy_new(r->fake.http);
    r->code_path = secret_file(r->a, ACCESS_CODE "\n");
    r->driver = cc2_driver_new_for_test(proxy_port(r->mqtt), proxy_port(r->http), r->fake.camera, r->fake.discovery);
    r->config = make_config(r->a, r->code_path, 1, 1, 1, 1);
}

static bool rig_connect(Rig *r) {
    Err err = {};
    r->printer = r->driver->connect(r->driver, r->a, S("dev_cc2"), S("cc2"), &r->config, &err);
    if (!r->printer) {
        CHECK_FAILED("connect: %.*s", STR_ARG(err.msg));
        return false;
    }
    r->sub = topic_subscribe(r->printer->updates);
    return true;
}

// Connected, with the first poll behind it.
static bool rig_up(Rig *r) {
    rig_new(r);
    if (!rig_connect(r)) return false;
    sleep_ms(200);
    return true;
}

// Milliseconds the last unref took.
static int64_t rig_drop(Rig *r) {
    if (r->sub) sub_free(r->sub);
    r->sub = nullptr;
    int64_t start = mono_ms();
    printer_unref(r->printer);
    r->printer = nullptr;
    return mono_ms() - start;
}

static void rig_end(Rig *r) {
    rig_drop(r);
    r->driver->free(r->driver);
    proxy_free(r->mqtt);
    proxy_free(r->http);
    fake_end(&r->fake);
    Err err = {};
    remove_tree(r->a, path_dir(r->code_path), &err);
    arena_free(r->a);
}

static Str error_of(Arena *a, bool ok, const Err *err) { return ok ? S("ok") : device_error_text(a, err); }

// One call in a thread of its own.
typedef struct Call {
    Rig *rig;
    int method; // M_START, M_PAUSE, M_STATUS, or 0 for an upload of `data`
    Str name, data;
    Cancel *cancel;
    Arena *a;
    Str result; // "ok" or the error text; a status: its message or "ok"
    int64_t took;
    Thread *thread;
} Call;

static void run_call(void *arg) {
    Call *c = arg;
    Printer *p = c->rig->printer;
    Err err = {};
    int64_t start = mono_ms();
    bool ok;
    if (c->method == M_START) {
        ok = printer_start(p, c->a, S("part.gcode"), (StartOptions){}, &err);
    } else if (c->method == M_PAUSE) {
        ok = printer_pause(p, c->a, &err);
    } else if (c->method == M_STATUS) {
        DeviceStatus s;
        ok = printer_status(p, c->a, &s, &err);
        if (ok && s.state == PRINTER_OFFLINE) {
            c->result = str_dup(c->a, s.message);
            c->took = mono_ms() - start;
            return;
        }
    } else {
        ok = printer_upload(p, c->a, c->name, c->data, c->cancel, &err);
    }
    c->result = error_of(c->a, ok, &err);
    c->took = mono_ms() - start;
}

static void begin(Call *c) {
    c->a = arena_new();
    c->thread = thread_start("call", run_call, c);
}

static void finish_call(Call *c) {
    thread_join(c->thread);
    c->thread = nullptr;
}

static Str file_of(Arena *a, size_t len) {
    char *data = arena_alloc(a, len + 1);
    for (size_t i = 0; i < len; i++) data[i] = (char)(i % 251);
    return (Str){data, len};
}

static size_t count_of(Str hay, const char *two_bytes) {
    size_t n = 0;
    for (size_t i = 0; i + 1 < hay.len; i++)
        if (hay.ptr[i] == two_bytes[0] && hay.ptr[i + 1] == two_bytes[1]) n++, i++;
    return n;
}

// ---- the ping -------------------------------------------------------------------------------------------------------

TEST(keepalive) {
    Rig r;
    rig_new(&r);
    cc2_driver_timings(r.driver)->keep_alive_s = 1;
    if (rig_connect(&r)) {
        sleep_ms(3400);
        Str sent = proxy_sent(r.a, r.mqtt, 0);
        // Empty payload, so the two bytes are the whole packet; a ping at every interval.
        CHECK(count_of(sent, "\xC0\x00") >= 3);
        CHECK_INT(proxy_connections(r.mqtt), 1);
        DeviceStatus s;
        Err err = {};
        CHECK(printer_status(r.printer, r.a, &s, &err));
        CHECK_INT(s.state, PRINTER_IDLE);
    }
    rig_end(&r);
}

// A mute printer: polls report it offline while the link still counts as up, then the unanswered ping ends the session.
TEST(ping_unanswered) {
    Rig r;
    rig_new(&r);
    cc2_driver_timings(r.driver)->keep_alive_s = 1;
    json_set(r.a, &r.config, "poll_interval_ms", json_from_u64(500));
    json_set(r.a, &r.config, "request_timeout_ms", json_from_u64(300));
    if (rig_connect(&r)) {
        sleep_ms(100);
        proxy_swallow(r.mqtt, true);
        StrList messages = {};
        int64_t until = mono_ms() + 5000;
        bool lost = false;
        while (!lost && mono_ms() < until) {
            Msg *m;
            uint64_t missed;
            if (sub_recv(r.sub, 200, &m, &missed) != SUB_OK) continue;
            const DeviceStatus *s = msg_data(m);
            if (s->state == PRINTER_OFFLINE) {
                list_push(r.a, &messages, str_dup(r.a, s->message));
                lost = str_starts(s->message, S("connection to the printer lost: "));
            }
            msg_unref(m);
        }
        CHECK(lost);
        REQUIRE(messages.len >= 2);
        CHECK_STR(messages.items[0], S("the printer did not answer method 1002 within 300ms"));
        CHECK(str_has(messages.items[messages.len - 1], S("ping")));
    }
    rig_end(&r);
}

// ---- connections that drop ------------------------------------------------------------------------------------------

TEST(dropped_in_the_middle_of_a_request) {
    Rig r;
    if (rig_up(&r)) {
        fake_set_text(r.a, &r.fake, "{\"silent\":[1021]}");
        json_set(r.a, &r.config, "request_timeout_ms", json_from_u64(30000));
        rig_drop(&r);
        if (rig_connect(&r)) {
            sleep_ms(200);
            Call c = {.rig = &r, .method = M_PAUSE};
            begin(&c);
            sleep_ms(300);
            proxy_kill(r.mqtt);
            finish_call(&c);
            CHECK_STR(c.result, S("device unreachable: the connection to the printer was lost before it answered"));
            CHECK(c.took < 2000);
            arena_free(c.a);
            // And it comes back by itself.
            CHECK(wait_state(r.sub, PRINTER_IDLE, 4000));
            CHECK_INT(fake_requests(r.a, &r.fake, 1021), 1);
        }
    }
    rig_end(&r);
}

// A start the printer did not answer is never sent again: not on the timeout, not after a reconnect.
TEST(start_is_sent_once) {
    Rig r;
    rig_new(&r);
    cc2_driver_timings(r.driver)->backoff_initial_ms = 50;
    if (rig_connect(&r)) {
        fake_set_text(r.a, &r.fake, "{\"silent\":[1020]}");
        Err err = {};
        bool ok = printer_start(r.printer, r.a, S("part.gcode"), (StartOptions){}, &err);
        CHECK_STR(error_of(r.a, ok, &err), S("device unreachable: the printer did not answer method 1020 within 1s"));

        Call c = {.rig = &r, .method = M_START};
        begin(&c);
        sleep_ms(200);
        proxy_kill(r.mqtt);
        finish_call(&c);
        CHECK_STR(c.result, S("device unreachable: the connection to the printer was lost before it answered"));
        arena_free(c.a);
        CHECK(wait_state(r.sub, PRINTER_IDLE, 4000));
        sleep_ms(300);
        CHECK_INT(fake_requests(r.a, &r.fake, 1020), 2); // one for each call

        // The same with every answer lost, the acknowledgement included.
        proxy_swallow(r.mqtt, true);
        ok = printer_start(r.printer, r.a, S("part.gcode"), (StartOptions){}, &err);
        CHECK(!ok);
        sleep_ms(300);
        CHECK_INT(fake_requests(r.a, &r.fake, 1020), 3);
    }
    rig_end(&r);
}

TEST(dropped_in_the_middle_of_an_upload) {
// Without a reply; while the chunk is still going out; in the middle of the reply.
#define HALF_A_REPLY "HTTP/1.1 200 OK\\r\\nContent-Length: 40\\r\\n\\r\\n{"
    static const char *const FAULTS[] = {
        "{\"http_faults\":[{\"at\":1,\"close\":true}]}",
        "{\"http_faults\":[{\"at\":1,\"after_head\":true,\"close\":true}]}",
        "{\"http_faults\":[{\"at\":1,\"raw\":\"" HALF_A_REPLY "\",\"close\":true}]}",
    };
    for (size_t i = 0; i < COUNT_OF(FAULTS); i++) {
        test_context = FAULTS[i];
        Rig r;
        if (rig_up(&r)) {
            fake_set_text(r.a, &r.fake, "{\"files\":{\"part.gcode\":3000000}}");
            fake_set_text(r.a, &r.fake, FAULTS[i]);
            Err err = {};
            bool ok = printer_upload(r.printer, r.a, S("part.gcode"), file_of(r.a, 3000000), nullptr, &err);
            Str text = error_of(r.a, ok, &err);
            if (!str_starts(text, S("device unreachable: upload failed at byte 1048576: ")) ||
                !str_ends(text, S(" (not retried)")))
                CHECK_FAILED("got %.*s", STR_ARG(text));
            // One connection, nothing tried again, nothing verified.
            CHECK_INT(proxy_connections(r.http), 1);
            CHECK_INT(fake_requests(r.a, &r.fake, 1046), 0);
        }
        rig_end(&r);
    }
}

TEST(dropped_while_verifying_an_upload) {
    Rig r;
    if (rig_up(&r)) {
        fake_set_text(r.a, &r.fake, "{\"silent\":[1046],\"files\":{\"part.gcode\":100}}");
        Call c = {.rig = &r, .name = S("part.gcode"), .data = file_of(r.a, 100)};
        begin(&c);
        sleep_ms(400);
        proxy_kill(r.mqtt);
        finish_call(&c);
        CHECK_STR(c.result, S("device error: the upload finished but could not be verified: "
                              "the connection to the printer was lost before it answered"));
        arena_free(c.a);
    }
    rig_end(&r);
}

// An upload that hangs ends when it is cancelled, and its connection with it.
TEST(upload_cancelled) {
    Arena *a = arena_new();
    Script silent = {.body_bytes = ANY_REQUEST};
    OneShot *server = one_shot(&silent);
    Rig r;
    rig_new(&r);
    r.driver->free(r.driver);
    r.driver = cc2_driver_new_for_test(proxy_port(r.mqtt), one_shot_port(server), r.fake.camera, r.fake.discovery);
    if (rig_connect(&r)) {
        Cancel *cancel = cancel_new();
        Call c = {.rig = &r, .name = S("part.gcode"), .data = file_of(r.a, 100), .cancel = cancel};
        begin(&c);
        sleep_ms(200);
        // A second one waits for its turn, and gives that up when cancelled.
        Cancel *other = cancel_new();
        Call waiting = {.rig = &r, .name = S("two.gcode"), .data = file_of(r.a, 100), .cancel = other};
        begin(&waiting);
        sleep_ms(200);
        cancel_fire(other);
        finish_call(&waiting);
        CHECK_STR(waiting.result, S("device error: the upload was cancelled before it began"));
        cancel_fire(cancel);
        finish_call(&c);
        CHECK(str_starts(c.result, S("device unreachable: upload failed at byte 0: ")));
        CHECK(c.took < 2000);
        arena_free(c.a);
        arena_free(waiting.a);
        cancel_unref(cancel);
        cancel_unref(other);
    }
    rig_end(&r);
    one_shot_free(server);
    arena_free(a);
}

// ---- a printer that says no -----------------------------------------------------------------------------------------

TEST(unauthorized) {
    Rig r;
    rig_new(&r);
    static const struct {
        int code;
        const char *name;
    } LOGINS[] = {{4, "BadUserNamePassword"}, {5, "NotAuthorized"}};
    for (size_t i = 0; i < COUNT_OF(LOGINS); i++) {
        proxy_reject_login(r.mqtt, LOGINS[i].code);
        Err err = {};
        Printer *p = r.driver->connect(r.driver, r.a, S("dev_cc2"), S("cc2"), &r.config, &err);
        CHECK(p == nullptr);
        CHECK_INT(err.kind, DEVICE_REFUSED);
        CHECK_STR(err.msg,
                  str_fmt(r.a, "the printer refused the MQTT login (%s): check the access code", LOGINS[i].name));
        CHECK(!str_has(err.msg, S(ACCESS_CODE)));
        printer_unref(p);
    }
    proxy_reject_login(r.mqtt, 0);
    if (rig_connect(&r)) {
        fake_set_text(r.a, &r.fake,
                      "{\"http_faults\":[{\"at\":0,\"raw\":\"HTTP/1.1 401 Unauthorized\\r\\n"
                      "Content-Length: 0\\r\\n\\r\\n\"}]}");
        Err err = {};
        bool ok = printer_upload(r.printer, r.a, S("part.gcode"), file_of(r.a, 100), nullptr, &err);
        CHECK_STR(error_of(r.a, ok, &err), S("device refused: the printer answered the upload at byte 0 with HTTP 401 "
                                             "(access code rejected)"));
    }
    rig_end(&r);
}

TEST(session_full) {
    Rig r;
    rig_new(&r);
    fake_set_text(r.a, &r.fake, "{\"register_error\":\"too many clients\"}");
    Err err = {};
    Printer *p = r.driver->connect(r.driver, r.a, S("dev_cc2"), S("cc2"), &r.config, &err);
    CHECK(p == nullptr);
    CHECK_STR(error_of(r.a, p != nullptr, &err),
              S("device unreachable: the printer refused registration: too many clients "
                "(close other apps connected to the printer)"));
    printer_unref(p);
    // The other app closes: the next connect gets in.
    fake_set_text(r.a, &r.fake, "{\"register_error\":null}");
    if (rig_connect(&r)) {
        fake_set_text(r.a, &r.fake,
                      "{\"http_faults\":[{\"at\":0,\"raw\":\"HTTP/1.1 429 Too Many Requests\\r\\n"
                      "Content-Length: 0\\r\\n\\r\\n\"}]}");
        bool ok = printer_upload(r.printer, r.a, S("part.gcode"), file_of(r.a, 2000000), nullptr, &err);
        CHECK_STR(error_of(r.a, ok, &err), S("device refused: the printer answered the upload at byte 0 with HTTP 429 "
                                             "(printer busy; not retried, a retried chunk corrupts the file)"));
        CHECK_INT(proxy_connections(r.http), 1);
    }
    rig_end(&r);
}

// ---- many callers ---------------------------------------------------------------------------------------------------

#define CALLERS 8

static void call_often(void *arg) {
    Printer *p = arg;
    Arena *a = arena_new();
    for (int i = 0; i < 25; i++) {
        arena_reset(a);
        Err err = {};
        DeviceStatus s;
        CHECK(printer_status(p, a, &s, &err));
        CHECK_INT(s.state, PRINTER_IDLE);
        if (i % 5 == 0) CHECK(printer_pause(p, a, &err));
    }
    arena_free(a);
}

TEST(many_threads) {
    Rig r;
    if (rig_up(&r)) {
        Thread *threads[CALLERS];
        for (int i = 0; i < CALLERS; i++) threads[i] = thread_start("caller", call_often, r.printer);
        for (int i = 0; i < CALLERS; i++) thread_join(threads[i]);
        CHECK_INT(fake_requests(r.a, &r.fake, 1021), CALLERS * 5);

        // Two uploads at once take turns: one file's chunks are not mixed into the other's.
        fake_set_text(r.a, &r.fake, "{\"files\":{\"one.gcode\":2500000,\"two.gcode\":2500000}}");
        Call one = {.rig = &r, .name = S("one.gcode"), .data = file_of(r.a, 2500000)};
        Call two = {.rig = &r, .name = S("two.gcode"), .data = file_of(r.a, 2500000)};
        begin(&one);
        begin(&two);
        finish_call(&one);
        finish_call(&two);
        CHECK_STR(one.result, S("ok"));
        CHECK_STR(two.result, S("ok"));
        arena_free(one.a);
        arena_free(two.a);
        Json ask = json_const(r.a, "{\"cmd\":\"http_log\"}");
        Json reply = fake_command(r.a, &r.fake, &ask);
        const Json *log = json_get(&reply, "http");
        CHECK_INT(json_len(log), 6);
        for (size_t i = 0; i < json_len(log); i++) {
            const Json *first = json_get(json_get(json_at(log, i / 3 * 3), "headers"), "x-file-name");
            CHECK_STR(json_str(json_get(json_get(json_at(log, i), "headers"), "x-file-name")), json_str(first));
        }
    }
    rig_end(&r);
}

// ---- the last reference ---------------------------------------------------------------------------------------------

#define PROMPT_MS 500

TEST(unref_with_a_poll_waiting) {
    Rig r;
    rig_new(&r);
    fake_set_text(r.a, &r.fake, "{\"silent\":[1002]}");
    json_set(r.a, &r.config, "request_timeout_ms", json_from_u64(600000));
    if (rig_connect(&r)) {
        sleep_ms(200);
        CHECK(rig_drop(&r) < PROMPT_MS);
    }
    rig_end(&r);
}

TEST(unref_during_backoff) {
    Rig r;
    rig_new(&r);
    cc2_driver_timings(r.driver)->backoff_initial_ms = 600000;
    cc2_driver_timings(r.driver)->backoff_max_ms = 600000;
    if (rig_connect(&r)) {
        proxy_kill(r.mqtt);
        CHECK(wait_state(r.sub, PRINTER_OFFLINE, 2000));
        CHECK(rig_drop(&r) < PROMPT_MS);
    }
    rig_end(&r);
}

// connect() gives up while the session is still dialing or registering, and takes the threads with it.
TEST(connect_gives_up) {
    Rig r;
    rig_new(&r);
    cc2_driver_timings(r.driver)->first_wait_ms = 300;
    proxy_swallow(r.mqtt, true); // no CONNACK, for up to 5 s
    Err err = {};
    int64_t start = mono_ms();
    Printer *p = r.driver->connect(r.driver, r.a, S("dev_cc2"), S("cc2"), &r.config, &err);
    CHECK(p == nullptr);
    CHECK_STR(error_of(r.a, p != nullptr, &err),
              S("device unreachable: the printer at 127.0.0.1 did not connect within 300ms"));
    CHECK(mono_ms() - start < 300 + PROMPT_MS);
    printer_unref(p);
    rig_end(&r);

    // Logged in, but never registered: this printer has another serial number, so nobody answers.
    rig_new(&r);
    r.driver->free(r.driver);
    Fake quiet;
    fake_start(r.a, &quiet, "--serial", "OTHER");
    r.driver = cc2_driver_new_for_test(quiet.mqtt, quiet.http, quiet.camera, quiet.discovery);
    cc2_driver_timings(r.driver)->first_wait_ms = 600;
    start = mono_ms();
    p = r.driver->connect(r.driver, r.a, S("dev_cc2"), S("cc2"), &r.config, &err);
    CHECK(p == nullptr);
    CHECK_STR(error_of(r.a, p != nullptr, &err),
              S("device unreachable: the printer at 127.0.0.1 did not connect within 600ms"));
    CHECK(mono_ms() - start < 600 + PROMPT_MS);
    printer_unref(p);
    rig_end(&r);
    fake_end(&quiet);
}

// The waits between attempts are those of the golden, with a short unit in place of its second: doubling up to the
// limit, and from the start again after a session that got in.
TEST(backoff) {
    Rig r;
    rig_new(&r);
    Json table;
    Err err = {};
    REQUIRE(json_parse(r.a, golden_read(r.a, "cc2/tables/backoff.json"), &table, &err));
    const Json *attempts = json_get(&table, "attempts_ms");
    REQUIRE(json_len(attempts) == 8);
    int64_t waits[7], largest = 0;
    for (size_t i = 0; i < 7; i++) {
        int64_t from = 0, to = 0;
        CHECK(json_i64(json_at(attempts, i), &from) && json_i64(json_at(attempts, i + 1), &to));
        waits[i] = (to - from + 500) / 1000;
        largest = MAX(largest, waits[i]);
    }
    CHECK_INT(cc2_default_timings().backoff_initial_ms, waits[0] * 1000);
    CHECK_INT(cc2_default_timings().backoff_max_ms, largest * 1000);

    const int64_t unit = 20;
    Cc2Timings *t = cc2_driver_timings(r.driver);
    t->backoff_initial_ms = waits[0] * unit;
    t->backoff_max_ms = largest * unit;
    if (rig_connect(&r)) {
        for (int round = 0; round < 2; round++) {
            int64_t times[128];
            size_t before = proxy_accept_times(r.mqtt, times, COUNT_OF(times));
            proxy_refuse(r.mqtt, true);
            int64_t last = mono_ms();
            proxy_kill(r.mqtt);
            // The first round covers the whole table; the second only has to start small again.
            size_t expected = round ? 3 : 7;
            size_t after = 0;
            for (int64_t end = last + 15000; after < before + expected && mono_ms() < end; sleep_ms(10))
                after = proxy_accept_times(r.mqtt, times, COUNT_OF(times));
            REQUIRE(after >= before + expected);
            for (size_t i = 0; i < expected; i++) {
                int64_t gap = times[before + i] - last, want = waits[i] * unit;
                if (gap < want - 2 || gap > want + 500)
                    CHECK_FAILED("round %d, attempt %zu came after %lld ms, not %lld", round, i, (long long)gap,
                                 (long long)want);
                last = times[before + i];
            }
            proxy_refuse(r.mqtt, false);
            CHECK(wait_state(r.sub, PRINTER_OFFLINE, 2000));
            CHECK(wait_state(r.sub, PRINTER_IDLE, 2000));
        }
    }
    rig_end(&r);
}

// ---- input nobody would send ----------------------------------------------------------------------------------------

// Deterministic, so that a failure repeats.
static uint32_t next_random(uint32_t *seed) {
    *seed ^= *seed << 13;
    *seed ^= *seed >> 17;
    *seed ^= *seed << 5;
    return *seed;
}

// The text cut short, with bytes replaced, dropped or repeated.
static Str mutated(Arena *a, Str text, uint32_t *seed) {
    static const char ODD[] = "\0\x01\x7f\xff{}[]\",:-+.0123456789eE\r\n ";
    Buf out = {};
    buf_str(&out, text);
    for (uint32_t n = next_random(seed) % 4 + 1; n && out.len; n--) {
        size_t at = next_random(seed) % out.len;
        switch (next_random(seed) % 5) {
        case 0: out.len = at; break;
        case 1: out.ptr[at] = ODD[next_random(seed) % (sizeof ODD - 1)]; break;
        case 2:
            memmove(out.ptr + at, out.ptr + at + 1, out.len - at - 1);
            out.len--;
            break;
        case 3: {
            Str piece = str_dup(a, str_sub(buf_view(&out), at, at + next_random(seed) % 32 + 1));
            buf_str(&out, piece);
            break;
        }
        default: out.ptr[at] ^= (char)(1U << (next_random(seed) % 8)); break;
        }
    }
    return buf_take(&out, a);
}

TEST(mutated_status) {
    Arena *seeds = arena_new(), *a = arena_new();
    Str golden_text = golden_read(seeds, "cc2/tables/status.json");
    Json cases;
    Err err = {};
    REQUIRE(json_parse(seeds, golden_text, &cases, &err));
    static const char *const HOSTILE[] = {
        "{\"machine_status\":{\"status\":1e308,\"sub_status\":-1e308,\"exception_status\":[1e308,-1e308,0.5]}}",
        ("{\"machine_status\":{\"status\":2,\"sub_status\":18446744073709551615,\"progress\":1e308},"
         "\"print_status\":{\"state\":[],\"filename\":\"a\",\"current_layer\":-1e308,\"total_layer\":1e308,"
         "\"remaining_time_sec\":1e308},\"extruder\":{\"temperature\":1e308},\"heater_bed\":[]}"),
        "{\"machine_status\":[],\"print_status\":\"\",\"extruder\":null}",
        "{\"machine_status\":{\"status\":2,\"exception_status\":{\"0\":1}},\"print_status\":{\"filename\":5}}",
        "[]",
        "{}",
    };
    uint32_t seed = 0x1234567;
    for (size_t i = 0; i < json_len(&cases) + COUNT_OF(HOSTILE); i++) {
        Str text = i < json_len(&cases) ? json_text(seeds, json_get(json_at(&cases, i), "input"))
                                        : str_from(HOSTILE[i - json_len(&cases)]);
        for (int round = 0; round < 300; round++) {
            arena_reset(a);
            Json v;
            if (!json_parse(a, round ? mutated(a, text, &seed) : str_dup(a, text), &v, &err)) continue;
            DeviceStatus s = cc2_map_status(a, S("dev_cc2"), &v);
            // Whatever came in, what goes out is a status that can be written.
            CHECK(!s.progress.has || (s.progress.v >= 0 && s.progress.v <= 1));
            CHECK(type_to_text(a, &T_DEVICE_STATUS, &s).len > 0);
        }
    }
    arena_free(a);
    arena_free(seeds);
}

TEST(mutated_http_replies) {
    static const char *const REPLIES[] = {
        "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: keep-alive\r\n\r\n{\"error_code\":0}",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n8;x=1\r\n{\"error_\r\n8\r\ncode\":0}\r\n0\r\nA: b\r\n\r\n",
        "HTTP/1.0 200 OK\r\n\r\n{\"error_code\":0}",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\nx",
        "HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551615\r\n\r\nx",
    };
    Arena *a = arena_new();
    uint32_t seed = 0x7654321;
    for (size_t i = 0; i < COUNT_OF(REPLIES); i++) {
        for (int round = 0; round < 600; round++) {
            arena_reset(a);
            Str bytes = round ? mutated(a, str_from(REPLIES[i]), &seed) : str_from(REPLIES[i]);
            int fds[2];
            REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
            REQUIRE(!bytes.len || write(fds[1], bytes.ptr, bytes.len) == (ssize_t)bytes.len);
            close(fds[1]);
            Cc2Reader reader = {.conn = conn_from_fd(fds[0]), .deadline = mono_ms() + 1000};
            Cc2Reply reply = {};
            Err err = {};
            bool ok = cc2_read_reply(&reader, a, 1024, &reply, &err);
            CHECK(ok ? reply.body.len <= 1024 : err.msg.len > 0);
            buf_free(&reply.body);
            cc2_reader_free(&reader);
            conn_close(reader.conn);
        }
    }
    arena_free(a);
}

TEST(mutated_discovery_and_config) {
    Arena *a = arena_new(), *seeds = arena_new();
    Str answer =
        S("{\"id\":0,\"result\":{\"sn\":\"F012AB\",\"host_name\":\"CC2\",\"machine_model\":\"Centauri Carbon 2\","
          "\"protocol_version\":\"1.0.0\",\"token_status\":1,\"lan_status\":1}}");
    Json config = make_config(seeds, S("/nowhere"), 1, 2, 3, 4);
    Str config_text = json_text(seeds, &config);
    uint32_t seed = 0xABCDEF;
    for (int round = 0; round < 3000; round++) {
        arena_reset(a);
        Cc2Found found;
        if (cc2_parse_reply(a, mutated(a, answer, &seed), S("127.0.0.1"), &found)) CHECK(str_is_some(found.ip));
        Json v;
        Err err = {};
        if (!json_parse(a, mutated(a, config_text, &seed), &v, &err)) continue;
        Cc2Config c;
        if (cc2_config_read(a, &v, &c, &err))
            CHECK(c.host.len > 0 && c.poll_interval_ms >= 500);
        else
            CHECK(err.msg.len > 0);
    }
    arena_free(a);
    arena_free(seeds);
}

TEST(mutated_camera_streams) {
    static const char STREAM[] = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n"
                                 "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: 10\r\n\r\n"
                                 "\xFF\xD8\xFF\xDB\x00\x04\x01\x02\xFF\xD9\r\n--frame\r\n";
    Arena *a = arena_new();
    uint32_t seed = 0xC0FFEE;
    for (int round = 0; round < 300; round++) {
        arena_reset(a);
        Str whole = {STREAM, sizeof STREAM - 1};
        Str bytes = round ? mutated(a, whole, &seed) : whole;
        Script script = {.segments = &bytes, .count = 1, .body_bytes = ANY_REQUEST, .close = true};
        OneShot *server = one_shot(&script);
        Str jpeg = STR_NONE;
        Err err = {};
        bool ok = cc2_grab_jpeg(a, S("127.0.0.1"), one_shot_port(server), 2000, &jpeg, &err);
        if (round == 0) CHECK(ok);
        CHECK(ok ? str_starts(jpeg, S("\xFF\xD8")) && str_ends(jpeg, S("\xFF\xD9")) : err.msg.len > 0);
        one_shot_free(server);
    }
    arena_free(a);
}

// A printer that answers with anything at all: each call ends with a result or an error.
TEST(hostile_answers) {
    static const char *const SETTINGS[] = {
        "{\"status\":{\"machine_status\":{\"status\":\"2\"},\"print_status\":[]}}",
        "{\"status\":{\"error_code\":\"7\",\"machine_status\":null}}",
        "{\"status\":{\"error_code\":0,\"machine_status\":{\"status\":-9e99}}}",
        "{\"file_detail\":{\"size\":1e308}}",
        "{\"file_detail\":{\"size\":\"100\"}}",
        "{\"errors\":{\"1002\":9223372036854775807}}",
        "{\"history\":[null,1,{\"task_name\":1},{\"task_name\":\"part.gcode\",\"begin_time\":\"x\","
        "\"time_lapse_video_status\":1e308}]}",
        "{\"history\":[{\"task_name\":\"part.gcode\",\"time_lapse_video_status\":2,"
        "\"time_lapse_video_url\":\"http://\"}]}",
        "{\"history\":[{\"task_name\":\"part.gcode\",\"time_lapse_video_status\":2,"
        "\"time_lapse_video_url\":{}}]}",
    };
    Rig r;
    if (rig_up(&r)) {
        fake_set_text(r.a, &r.fake, "{\"files\":{\"part.gcode\":100}}");
        for (size_t i = 0; i < COUNT_OF(SETTINGS); i++) {
            test_context = SETTINGS[i];
            fake_set_text(r.a, &r.fake, "{\"status\":{},\"file_detail\":null,\"errors\":{},\"history\":[]}");
            fake_set_text(r.a, &r.fake, "{\"status\":{\"machine_status\":{\"status\":1}}}");
            fake_set_text(r.a, &r.fake, SETTINGS[i]);
            Err err = {};
            DeviceStatus s;
            bool ok = printer_status(r.printer, r.a, &s, &err);
            CHECK(ok || err.msg.len > 0);
            ok = printer_upload(r.printer, r.a, S("part.gcode"), file_of(r.a, 100), nullptr, &err);
            CHECK(ok || err.msg.len > 0);
            TimeLapseState state;
            Str video;
            ok = printer_time_lapse(r.printer, r.a, S("part.gcode"), &state, &video, &err);
            CHECK(ok || err.msg.len > 0);
        }
    }
    rig_end(&r);
}

TEST_MAIN
