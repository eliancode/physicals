// The one place where the components meet. Everything the server runs is chosen here.
//
// Order matters: the stores first, then devices (which need no store), then the print manager (replays the log), the
// followers of the log, then the tool layer (which needs the print manager), and last the routes.
#include "cc2/cc2.h"
#include "server.h"

#define COMPONENT "server::wiring"

// The briefing agents get in the MCP `initialize` result.
const char INSTRUCTIONS[] = {
#embed "../../instructions.md"
    , 0};

enum { TOKEN_BYTES = 32, TOKEN_FILE_MAX = 4096, START_WAIT_MS = 5 * 60 * 1000 };

struct App {
    bool demo;
    Demo fakes; // with `demo`; the members below it that it replaces stay null
    Cancel *shutdown;
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    PrintManager *printing;
    PrintLog *log;
    PrintPhotos *photos;
    WorldLog *world;
    PrintLogger *logger;
    BedPrompts *prompts;
    SimStore sim_store;
    Catalog catalog;
    SimRuns *runs;
    SimInstalls *installs;
    Orca *orca;
    ToolDeps deps;
    ToolRegistry *tools;
    ToolContext context;
    ViewerApp viewer;
    McpResource card;
    ApiState api;
};

// The secret the queue card sends with a click. Kept in the data directory, so cards already in a thread still work
// after a restart.
static bool card_token(Arena *a, Str data_dir, Str *token, Err *err) {
    Str path = path_join(a, data_dir, S("viewer-token"));
    Str text;
    Err ignored = {};
    if (file_read(a, path, TOKEN_FILE_MAX, &text, &ignored)) {
        Str old = str_trim(text);
        size_t hex = 0;
        while (hex < old.len && old.ptr[hex] && strchr("0123456789abcdefABCDEF", old.ptr[hex])) hex++;
        if (old.len == 2 * TOKEN_BYTES && hex == old.len) {
            *token = old;
            return true;
        }
    }
    uint8_t bytes[TOKEN_BYTES];
    random_bytes(bytes, sizeof bytes);
    Buf b = {};
    for (size_t i = 0; i < sizeof bytes; i++) buf_fmt(&b, "%02x", bytes[i]);
    *token = buf_take(&b, a);
    return file_write_atomic(a, path, *token, 0600, err);
}

static ApiState api_state(const App *app, const Config *c) {
    return (ApiState){.events = app->demo ? app->fakes.events : app->events,
                      .blobs = app->demo ? app->fakes.blobs : app->blobs,
                      .devices = app->demo ? app->fakes.devices : app->devices,
                      .printing = app->demo ? app->fakes.printing : app->printing,
                      .data_dir = c->data_dir,
                      .version = S(PHYSICAL_VERSION),
                      .started = mono_ms(),
                      .shutdown = app->shutdown};
}

// What the tools may do and where they may reach.
static ToolContext tool_context(Arena *a, const App *app, const Config *c) {
    ToolContext context = {.permissions = c->permissions, .deps = &app->deps, .cancel = app->shutdown};
    config_roots(a, c, &context.roots);
    return context;
}

// The API, and the MCP endpoint without any tool.
static bool start_demo(Arena *a, const Config *c, App *app, Router *router, Err *err) {
    log_warn("demo mode: every service is an in-memory fake");
    if (!demo_open(a, &app->fakes, err)) return false;
    app->tools = tools_new();
    app->context = tool_context(a, app, c);
    app->api = api_state(app, c);
    list_push(a, &app->api.warnings, S("demo mode: everything is in memory and is gone when the server stops"));
    api_routes(router, &app->api);
    mcp_routes(router, app->tools, &app->context, str_from(INSTRUCTIONS), nullptr, 0);
    return true;
}

static bool start_stores(Arena *a, const Config *c, App *app, Err *err) {
    if (!make_dirs(a, c->data_dir, 0777, err)) return false;
    app->events = events_open(a, path_join(a, c->data_dir, S("events.sqlite")), err);
    if (!app->events) return false;
    app->blobs = blobs_open(a, path_join(a, c->data_dir, S("blobs")), err);
    if (!app->blobs) return false;
    Event started = {.type = EVENT_SERVER_STARTED, .server_started = {.version = S(PHYSICAL_VERSION)}};
    return events_append(a, app->events, (StreamId){.kind = STREAM_SERVER}, &started, 1, nullptr, err);
}

static bool start_devices(Arena *a, const Config *c, App *app, Err *err) {
    app->devices = devices_new(0);
    devices_add_driver(app->devices, cc2_driver_new());
    list_for(const PluginConfig, p, &c->plugins) if (!devices_add_plugin(app->devices, a, p, err)) return false;
    LoadReport report = {};
    devices_load(app->devices, a, &c->devices, &report);
    log_info("devices loaded online=%zu offline=%zu rejected=%zu", report.online.len, report.offline.len,
             report.rejected.len);
    return true;
}

// The print manager, what follows the log, and only then the watchers: nothing they write is missed.
static bool start_printing(Arena *a, const Config *c, App *app, bool may_start, Err *err) {
    PrintConfig config = print_config_default();
    config.queue_automation = may_start;
    app->printing = print_open(a, app->events, app->blobs, app->devices, &config, err);
    if (!app->printing) {
        if (err) err->msg = print_error_text(a, err);
        return false;
    }
    // The opt-in print log: each print's metadata, how it turned out and its photos, on this computer's disk. Off
    // unless `[print_log]` says so.
    if (c->print_log.enabled) app->log = print_log_new(config_print_log_file(a, c), config_print_log_folder(a, c));
    if (app->log && config_takes_photos(c))
        app->photos =
            print_photos_new(app->log, app->printing, app->devices, (int64_t)c->print_log.photo_every_s * 1000);
    // The memory of the physical world: every print that ends.
    app->world = world_new(path_join(a, c->data_dir, S("observations.jsonl")));
    app->logger = print_logger_start(app->events, app->world, app->printing, app->devices, app->log, app->photos);
    // Asking the person for a clear bed, only where this server may start prints at all.
    if (may_start && config_notifies(c)) {
        Desktop desktop = str_is_some(c->notify_send) ? desktop_notify_send(c->notify_send) : desktop_system();
        app->prompts = bed_prompts_start(app->events, app->printing, desktop);
    }
    print_watch(app->printing);
    return true;
}

static bool start_tools(Arena *a, const Config *c, App *app, Err *err) {
    app->sim_store = (SimStore){.root = config_sims_dir(a, c)};
    if (!sim_store_prepare(a, &app->sim_store, err)) return false;
    if (!catalog_builtin(a, &app->catalog, err)) return false;
    app->runs = sim_runs_new(&app->sim_store, &app->catalog, c->max_parallel_runs);
    app->installs = sim_installs_new();
    OrcaConfig orca = {.binary = c->orca_path, .work_root = path_join(a, c->data_dir, S("slicer-work"))};
    app->orca = orca_new(app->blobs, &orca);
    app->deps = (ToolDeps){.blobs = app->blobs,
                           .printing = app->printing,
                           .devices = app->devices,
                           .slicer = app->orca,
                           .cad_program = config_cad_program(a, c),
                           .feedback_file = path_join(a, c->data_dir, S("feedback.jsonl")),
                           .pictures_dir = path_join(a, c->data_dir, S("pictures")),
                           .world = app->world,
                           .sim_store = &app->sim_store,
                           .sim_catalog = &app->catalog,
                           .sim_runs = app->runs,
                           .sim_installs = app->installs,
                           .print_log = app->log,
                           .show_photos_to_agent = config_shows_photos(c),
                           .agent_summary_model = config_summary_model(c)};
    app->tools = tools_new();
    tools_standard(app->tools, &app->deps);
    return true;
}

static bool start_real(Arena *a, const Config *c, App *app, Router *router, Err *err) {
    bool may_start = permissions_allow(c->permissions, CAP_START_PRINT);
    if (!start_stores(a, c, app, err) || !start_devices(a, c, app, err) || !start_printing(a, c, app, may_start, err) ||
        !start_tools(a, c, app, err))
        return false;
    Str token = S("");
    if (may_start && !card_token(a, c->data_dir, &token, err)) return false;
    viewer_app(a, str_fmt(a, "http://%.*s", STR_ARG(c->listen)), &app->viewer);
    viewer_resource(a, &app->viewer, token, &app->card);
    app->context = tool_context(a, app, c);
    app->api = api_state(app, c);
    health_warnings(a, c, &app->api.warnings);
    api_routes(router, &app->api);
    mcp_routes(router, app->tools, &app->context, str_from(INSTRUCTIONS), &app->card, 1);
    viewer_routes(router, &app->viewer);
    if (may_start) card_routes(router, app->printing, app->devices, token);
    return true;
}

App *app_start(Arena *a, const Config *c, bool demo, Router *router, Cancel *shutdown, Err *err) {
    App *app = NEW(a, App);
    app->demo = demo;
    app->shutdown = cancel_ref(shutdown);
    if (demo ? start_demo(a, c, app, router, err) : start_real(a, c, app, router, err)) return app;
    app_stop(app);
    return nullptr;
}

void app_finish_starts(App *app) {
    PrintManager *m = app->demo ? app->fakes.printing : app->printing;
    if (!m) return;
    Arena *a = arena_new();
    int64_t deadline = mono_ms() + START_WAIT_MS;
    for (bool told = false;;) {
        arena_reset(a);
        QueueView view = {};
        print_queue(m, a, &view);
        bool sending = false; // `Armed`: a person said the bed is clear and the job is on its way
        list_for(const PrintRequest, r, &view.active) sending |= r->state == PRINT_ARMED;
        if (!sending || mono_ms() >= deadline) break;
        if (!told) log_info("waiting for a print start that is being sent");
        told = true;
        sleep_ms(50);
    }
    arena_free(a);
}

void app_stop(App *app) {
    if (!app) return;
    cancel_fire(app->shutdown);
    // What uses the print manager and the printers goes first.
    bed_prompts_stop(app->prompts);
    print_logger_stop(app->logger);
    print_photos_free(app->photos);
    print_close(app->printing); // waits for a start that is being sent
    if (app->installs) sim_installs_free(app->installs);
    if (app->runs) sim_runs_free(app->runs);
    if (app->tools) tools_free(app->tools);
    if (app->orca) orca_free(app->orca);
    if (app->devices) devices_free(app->devices);
    if (app->log) print_log_free(app->log);
    if (app->world) world_free(app->world);
    if (app->blobs) blobs_close(app->blobs);
    if (app->events) events_close(app->events);
    if (app->demo) demo_close(&app->fakes);
    cancel_unref(app->shutdown);
    *app = (App){};
}
