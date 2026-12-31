// Putting the program together and running it: what app_start wires, and `serve` as a process of its own with signals,
// open connections and a print start under way. Every server here gets a temporary folder and a port the kernel picks.
#include "net/net.h"
#include "server/server.h"
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#define LIVE_PORT 7878 // the real server of this computer: never touched

static uint16_t free_port(void) {
    Arena *a = arena_new();
    uint16_t port = LIVE_PORT;
    while (port == LIVE_PORT) {
        Err err = {};
        int fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
        if (fd < 0) die("no free port: %.*s", STR_ARG(err.msg));
        port = socket_port(fd);
        close(fd);
    }
    arena_free(a);
    return port;
}

typedef struct World {
    Arena *a;
    Str dir, data, config;
    uint16_t port;
    pid_t pid; // 0: none runs
    Proc proc;
} World;

static Str in_world(World *w, const char *name) { return path_join(w->a, w->dir, str_from(name)); }

static void write_file(World *w, Str path, Str text) {
    Err err = {};
    if (!file_write(w->a, path, text, 0600, &err)) die("%.*s", STR_ARG(err.msg));
}

static Str read_file(World *w, Str path) {
    Str text = S("");
    Err err = {};
    return file_read(w->a, path, 1 << 20, &text, &err) ? text : S("");
}

// `sections` come after the settings every world has: a temporary data folder and no desktop notifications.
static void world_open(World *w, const char *sections) {
    *w = (World){.a = arena_new(), .port = free_port()};
    w->dir = temp_dir(w->a, "physical-serve-");
    w->data = in_world(w, "data");
    w->config = in_world(w, "server.toml");
    write_file(w, w->config,
               str_fmt(w->a,
                       "listen = \"127.0.0.1:%u\"\ndata_dir = \"%.*s\"\n[notify]\ndesktop = false\n[sims]\ndir = "
                       "\"%.*s/sims\"\n%s",
                       w->port, STR_ARG(w->data), STR_ARG(w->dir), sections));
}

static void world_close(World *w) {
    if (w->pid > 0) { proc_close(&w->proc); }
    Err err = {};
    remove_tree(w->a, w->dir, &err);
    arena_free(w->a);
}

// ---- a server in a child process
// -------------------------------------------------------------------------------------

PROCESS(server) {
    setvbuf(stderr, nullptr, _IONBF, 0);
    int code = serve(args->items[0], STR_NONE, str_eq(args->items[1], S("demo")));
    fflush(stdout);
    return code;
}

static void spawn(World *w, bool demo) {
    Str log = in_world(w, "server.log");
    int out = open(str_c(w->a, log), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (out < 0) die("cannot write the log");
    StrList args = {};
    list_push(w->a, &args, w->config);
    list_push(w->a, &args, demo ? S("demo") : S("real"));
    w->proc = process_start(w->a, "server", args, out);
    w->pid = w->proc.pid;
    close(out);
}

// The exit code, 1000 + the signal that ended it, or -1 when it still runs after `ms`.
static int wait_exit(World *w, int64_t ms) {
    int code = process_end(&w->proc, ms);
    if (code >= 0) w->pid = 0;
    return code;
}

// SIGTERM, which on Windows is an event the server waits for, or Ctrl-C.
static bool ask_to_end(World *w, int sig) {
#ifdef _WIN32
    proc_signal_pid((uint32_t)w->pid, sig);
    return true;
#else
    return kill(w->pid, sig) == 0;
#endif
}

typedef struct Answer {
    int status;
    Str body;
} Answer;

static Answer call(Arena *a, World *w, const char *method, const char *path, const char *body) {
    HttpClient *client = http_client_new();
    HttpCall c = {.method = method,
                  .url = str_fmt(a, "http://127.0.0.1:%u%s", w->port, path),
                  .body = body ? str_from(body) : STR_NONE,
                  .timeout_ms = 20000,
                  .no_retry = true};
    if (body) header_set(a, &c.headers, "content-type", S("application/json"));
    HttpReply reply = {};
    Err err = {};
    Answer out = {0, S("")};
    if (http_call(a, client, &c, &reply, &err)) out = (Answer){reply.status, str_dup(a, reply.body)};
    http_client_free(client);
    return out;
}

static bool ready(World *w) {
    for (int64_t until = mono_ms() + 20000; mono_ms() < until; sleep_ms(20)) {
        Answer health = call(w->a, w, "GET", "/health", nullptr);
        if (health.status == 200) return true;
        if (wait_exit(w, 0) >= 0) break;
    }
    Str log = read_file(w, in_world(w, "server.log"));
    fprintf(stderr, "the server did not start:\n%.*s\n", STR_ARG(log));
    return false;
}

static void stops_with_an_open_websocket(int sig, const char *said, bool demo) {
    World w;
    world_open(&w, "");
    spawn(&w, demo);
    if (!ready(&w)) {
        CHECK(false);
        world_close(&w);
        return;
    }
    Err err = {};
    Ws *ws = ws_dial(w.a, str_fmt(w.a, "ws://127.0.0.1:%u/v1/stream?after=0", w.port), 5000, &err);
    CHECK(ws != nullptr);
    Str data;
    int code = 0;
    if (ws) CHECK_INT(ws_recv(ws, w.a, &data, &code, 5000, -1), WS_TEXT);
    int64_t began = mono_ms();
    CHECK(ask_to_end(&w, sig));
    CHECK_INT(wait_exit(&w, 6000), 0);
    CHECK(mono_ms() - began < 5000);
    if (ws) {
        WsKind kind;
        do kind = ws_recv(ws, w.a, &data, &code, 2000, -1);
        while (kind == WS_TEXT);
        CHECK(kind == WS_CLOSE || kind == WS_GONE);
        ws_close(ws, 1000, S(""));
    }
    Str log = read_file(&w, in_world(&w, "server.log"));
    CHECK(str_has(log, str_from(said)));
    CHECK(str_has(log, S("stopped")));
    world_close(&w);
}

TEST(sigterm_stops_it_with_an_open_websocket) {
    stops_with_an_open_websocket(SIGTERM, "SIGTERM received, shutting down", false);
}

TEST(a_demo_server_stops_too) { stops_with_an_open_websocket(SIGTERM, "SIGTERM received, shutting down", true); }
#ifndef _WIN32 // where only a console sends it
TEST(sigint_stops_a_demo_server) { stops_with_an_open_websocket(SIGINT, "SIGINT received, shutting down", true); }
#endif

// A client that announced a body and sends none of it: the request stays under way.
static Conn *half_an_upload(World *w) {
    Err err = {};
    Conn *c = conn_dial(w->a, S("127.0.0.1"), w->port, false, 5000, nullptr, &err);
    if (!c) return nullptr;
    Str head = str_fmt(w->a,
                       "POST /v1/blobs HTTP/1.1\r\nhost: 127.0.0.1:%u\r\ncontent-type: model/stl\r\ncontent-length: "
                       "1000\r\n\r\nso",
                       w->port);
    CHECK(conn_write(c, head.ptr, head.len, 5000, nullptr, &err));
    sleep_ms(100);
    return c;
}

TEST(a_running_upload_does_not_hold_up_the_stop_for_long) {
    World w;
    world_open(&w, "");
    spawn(&w, false);
    if (ready(&w)) {
        Conn *upload = half_an_upload(&w);
        CHECK(upload != nullptr);
        int64_t began = mono_ms();
        ask_to_end(&w, SIGTERM);
        CHECK_INT(wait_exit(&w, 8000), 0);
        CHECK(mono_ms() - began < 6000);
        if (upload) conn_close(upload);
    } else {
        CHECK(false);
    }
    world_close(&w);
}

TEST(a_second_sigterm_changes_nothing) {
    World w;
    world_open(&w, "");
    spawn(&w, false);
    if (ready(&w)) {
        Conn *upload = half_an_upload(&w);
        CHECK(upload != nullptr);
        ask_to_end(&w, SIGTERM);
        CHECK_INT(wait_exit(&w, 300), -1); // it waits for the upload
        ask_to_end(&w, SIGTERM);
        CHECK_INT(wait_exit(&w, 300), -1);
        if (upload) conn_close(upload);
        CHECK_INT(wait_exit(&w, 3000), 0);
    } else {
        CHECK(false);
    }
    world_close(&w);
}

#ifndef _WIN32
TEST(a_second_ctrl_c_ends_it_at_once) {
    World w;
    world_open(&w, "");
    spawn(&w, false);
    if (ready(&w)) {
        Conn *upload = half_an_upload(&w);
        CHECK(upload != nullptr);
        ask_to_end(&w, SIGINT);
        CHECK_INT(wait_exit(&w, 300), -1); // it waits for the upload
        int64_t began = mono_ms();
        ask_to_end(&w, SIGINT);
        CHECK_INT(wait_exit(&w, 3000), 128 + SIGINT);
        CHECK(mono_ms() - began < 1000);
        if (upload) conn_close(upload);
    } else {
        CHECK(false);
    }
    world_close(&w);
}

#endif

TEST(a_port_that_is_taken_is_reported) {
    World w;
    world_open(&w, "");
    Err err = {};
    int holder = tcp_listen(w.a, S("127.0.0.1"), w.port, &err);
    CHECK(holder >= 0);
    spawn(&w, false);
    CHECK_INT(wait_exit(&w, 20000), 1);
    Str why = os_error(w.a, EADDRINUSE);
    Str want = str_fmt(w.a, "physical-server: cannot listen on 127.0.0.1:%u: %.*s\n", w.port, STR_ARG(why));
    Str log = read_file(&w, in_world(&w, "server.log"));
    if (!str_has(log, want)) CHECK_STR(log, want);
    if (holder >= 0) close(holder);
    world_close(&w);
}

// ---- a print start that is being sent
// --------------------------------------------------------------------------------

// A printer whose upload takes four seconds. It writes down what it was asked.
static const char SLOW_PRINTER[] =
    "import json, sys, time\n"
    "state, job = 'idle', None\n"
    "for line in sys.stdin:\n"
    "    ask = json.loads(line)\n"
    "    method, params = ask['method'], ask.get('params') or {}\n"
    "    with open(sys.argv[1], 'a') as log:\n"
    "        print(method, file=log)\n"
    "    result = {}\n"
    "    if method == 'info':\n"
    "        result = {'model': 'Slow', 'protocol': 1}\n"
    "    elif method == 'profile':\n"
    "        result = {'bed_mm': [180, 180, 150], 'nozzle_mm': 0.4, 'preset_family': 'mock', 'materials': ['PLA']}\n"
    "    elif method == 'status':\n"
    "        result = {'state': state, 'job_file': job}\n"
    "    elif method == 'upload':\n"
    "        time.sleep(4)\n"
    "    elif method == 'start':\n"
    "        state, job = 'printing', params['file_name']\n"
    "        with open(sys.argv[1], 'a') as log:\n"
    "            print('started', file=log)\n"
    "    print(json.dumps({'id': ask['id'], 'ok': True, 'result': result}), flush=True)\n";

// One request waiting in the queue, written to the log before the server runs.
static void queue_one(World *w) {
    Arena *a = w->a;
    Err err = {};
    BlobRef gcode;
    CHECK(make_dirs(a, w->data, 0700, &err));
    EventStore *events = events_open(a, path_join(a, w->data, S("events.sqlite")), &err);
    BlobStore *blobs = blobs_open(a, path_join(a, w->data, S("blobs")), &err);
    if (!events || !blobs || !blob_put(a, blobs, S("G28\n"), STR_NONE, S("text/x.gcode"), &gcode, &err))
        die("seed: %.*s", STR_ARG(err.msg));
    PrintRequest r = {
        .id = S("preq_queued"),
        .device_id = S("dev_slow"),
        .title = S("Egg"),
        .note = S("a test"),
        .gcode = gcode,
        .summary = {.weight_g = 1, .time_s = 60, .layers = 1, .material = S("PLA"), .preset_family = S("mock")},
        .state = PRINT_QUEUED,
        .created = now_ms(),
        .updated = now_ms()};
    Event filed = {.type = EVENT_PRINT_REQUEST_FILED, .print_request_filed = {r}};
    CHECK(events_append(a, events, (StreamId){STREAM_PRINT_REQUEST, r.id}, &filed, 1, nullptr, &err));
    events_close(events);
    blobs_close(blobs);
}

typedef struct Start {
    World *w;
    Arena *a;
    Answer answer;
} Start;

static void start_next(void *arg) {
    Start *s = arg;
    s->answer =
        call(s->a, s->w, "POST", "/v1/devices/dev_slow/start-next", "{\"bed_clear\":true,\"filament_loaded\":true}");
}

TEST(a_print_start_that_is_being_sent_is_finished_first) {
    World w;
    world_open(&w, "");
    Str script = in_world(&w, "printer.py"), asked = in_world(&w, "asked.log");
    write_file(&w, script, str_from(SLOW_PRINTER));
    Str toml = read_file(&w, w.config);
    write_file(&w, w.config,
               str_fmt(w.a,
                       "%.*s\n[[plugins]]\nid = \"slow\"\ncommand = [\"%.*s\", \"-I\", \"%.*s\", "
                       "\"%.*s\"]\n[[devices]]\nid = \"dev_slow\"\ndriver = \"slow\"\n",
                       STR_ARG(toml), STR_ARG(find_program(w.a, S("python3"), env_get("PATH"))), STR_ARG(script),
                       STR_ARG(asked)));
    queue_one(&w);
    spawn(&w, false);
    if (ready(&w)) {
        Start start = {.w = &w, .a = arena_new()};
        Thread *t = thread_start("start-next", start_next, &start);
        for (int64_t until = mono_ms() + 10000; mono_ms() < until; sleep_ms(20))
            if (str_has(read_file(&w, asked), S("upload"))) break;
        CHECK(str_has(read_file(&w, asked), S("upload")));
        ask_to_end(&w, SIGTERM);
        CHECK_INT(wait_exit(&w, 15000), 0);
        thread_join(t);
        CHECK_INT(start.answer.status, 200);
        CHECK(str_has(start.answer.body, S("\"running\"")));
        CHECK(str_has(read_file(&w, asked), S("started")));
        if (start.answer.status != 200) {
            Str log = read_file(&w, in_world(&w, "server.log"));
            fprintf(stderr, "%d %.*s\n%.*s\n", start.answer.status, STR_ARG(start.answer.body), STR_ARG(log));
        }
        arena_free(start.a);
    } else {
        CHECK(false);
    }
    world_close(&w);
}

// ---- what app_start puts together
// ------------------------------------------------------------------------------------

typedef struct Built {
    Arena *a;
    Config config;
    Router *router;
    Cancel *shutdown;
    App *app;
} Built;

static bool build(Built *b, World *w, bool demo) {
    *b = (Built){.a = arena_new(), .shutdown = cancel_new()};
    Err err = {};
    if (!config_parse(b->a, read_file(w, w->config), &b->config, &err)) die("config: %.*s", STR_ARG(err.msg));
    b->router = router_new(b->a);
    b->app = app_start(b->a, &b->config, demo, b->router, b->shutdown, &err);
    if (!b->app) fprintf(stderr, "app_start: %.*s\n", STR_ARG(err.msg));
    return b->app != nullptr;
}

static void unbuild(Built *b) {
    cancel_fire(b->shutdown);
    app_stop(b->app);
    cancel_unref(b->shutdown);
    arena_free(b->a);
}

static Answer dispatch(Built *b, const char *method, const char *path) {
    Arena *a = b->a;
    HttpReq req = {.a = a,
                   .method = str_from(method),
                   .target = str_from(path),
                   .path = str_from(path),
                   .query = STR_NONE,
                   .body = S(""),
                   .peer = S("127.0.0.1"),
                   .shutdown = b->shutdown};
    HttpRes res = {.a = a, .status = 200, .body = S("")};
    router_dispatch(b->router, &req, &res);
    return (Answer){res.status, res.body};
}

static Answer get(Built *b, const char *path) { return dispatch(b, "GET", path); }

TEST(a_demo_app_answers_and_keeps_nothing) {
    World w;
    world_open(&w, "");
    Built b;
    if (build(&b, &w, true)) {
        Answer health = get(&b, "/health");
        CHECK_INT(health.status, 200);
        CHECK(str_has(health.body, S("demo mode: everything is in memory and is gone when the server stops")));
        CHECK(str_has(health.body, S("Demo printer")));
        CHECK(str_has(health.body, S("\"event_seq\":1,")));
        CHECK_INT(get(&b, "/viewer/queue").status, 404);
    } else {
        CHECK(false);
    }
    unbuild(&b);
    CHECK(!dir_exists(w.data));
    world_close(&w);
}

TEST(only_the_api_says_why_a_method_is_not_allowed) {
    World w;
    world_open(&w, "[permissions]\nextra = [\"start_print\"]\n");
    Built b;
    if (build(&b, &w, false)) {
        static const char *bare[] = {"/mcp", "/viewer/app", "/viewer/data", "/viewer/queue", "/viewer/queue/print"};
        for (size_t i = 0; i < COUNT_OF(bare); i++) {
            Answer answer = dispatch(&b, "PUT", bare[i]);
            CHECK_INT(answer.status, 405);
            CHECK_INT(answer.body.len, 0);
        }
        Answer api = dispatch(&b, "PUT", "/health");
        CHECK_INT(api.status, 405);
        CHECK(str_has(api.body, S("\"method_not_allowed\"")));
    } else {
        CHECK(false);
    }
    unbuild(&b);
    world_close(&w);
}

TEST(the_card_token_is_made_once_and_kept_from_others) {
    World w;
    world_open(&w, "[permissions]\nextra = [\"start_print\"]\n");
    Str path = path_join(w.a, w.data, S("viewer-token"));
    Built b;
    CHECK(build(&b, &w, false));
    CHECK(get(&b, "/viewer/queue").status != 404);
    unbuild(&b);
    Str token = str_dup(w.a, read_file(&w, path));
    CHECK_INT(token.len, 64);
    for (size_t i = 0; i < token.len; i++) CHECK(strchr("0123456789abcdef", token.ptr[i]) != nullptr);
    struct stat st = {};
    CHECK_INT(stat(str_c(w.a, path), &st), 0);
    CHECK_INT(st.st_mode & 0777, 0600);

    CHECK(build(&b, &w, false)); // a valid one is used again, also with a line end
    unbuild(&b);
    CHECK_STR(read_file(&w, path), token);
    write_file(&w, path, str_fmt(w.a, "%.*s\n", STR_ARG(token)));
    CHECK(build(&b, &w, false));
    unbuild(&b);
    CHECK_STR(str_trim(read_file(&w, path)), token);

    write_file(&w, path, S("not a token"));
    CHECK(build(&b, &w, false));
    unbuild(&b);
    CHECK_INT(read_file(&w, path).len, 64);
    CHECK(!str_eq(read_file(&w, path), token));
    world_close(&w);
}

TEST(without_start_print_there_are_no_card_buttons) {
    World w;
    world_open(&w, "");
    Built b;
    if (build(&b, &w, false)) {
        CHECK_INT(get(&b, "/viewer/queue").status, 404);
        CHECK_INT(get(&b, "/viewer/app").status, 200);
        CHECK_INT(get(&b, "/health").status, 200);
    } else {
        CHECK(false);
    }
    unbuild(&b);
    CHECK(!file_exists(path_join(w.a, w.data, S("viewer-token"))));
    CHECK(file_exists(path_join(w.a, w.data, S("events.sqlite"))));
    world_close(&w);
}

TEST(an_app_that_cannot_start_says_why_and_leaves_nothing_running) {
    World w;
    world_open(&w, "");
    Err err = {};
    CHECK(make_dirs(w.a, w.data, 0700, &err));
    write_file(&w, path_join(w.a, w.data, S("events.sqlite")),
               S("this is not a database, it only looks like one, again and again and again and again and again"));
    Built b;
    CHECK(!build(&b, &w, false));
    unbuild(&b);
    world_close(&w);
}

TEST_MAIN
