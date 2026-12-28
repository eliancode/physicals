// A workshop for the tests of the followers and of serving: the real print manager over a log in memory, with the fake
// printer. Included by the tests that use it; everything is static, so the object the Makefile builds of it is empty.
#include "server/server.h"
#include "test.h"

typedef struct Shop {
    Arena *a;
    Str dir; // a temporary folder
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    FakePrinter *printer; // `cc2`, named "Centauri Carbon 2"
    PrintManager *printing;
} Shop;

// Waits up to five seconds for `condition`.
#define UNTIL(condition)                                                                                               \
    do {                                                                                                               \
        int64_t until_ = mono_ms() + 5000;                                                                             \
        while (!(condition) && mono_ms() < until_) sleep_ms(5);                                                        \
        CHECK(condition);                                                                                              \
    } while (0)

// The G-code is not what is tested here.
static void shop_analyze(void *ctx, Arena *a, Str gcode, const PrinterProfile *profile, Str material,
                         GcodeReport *out) {
    *out = (GcodeReport){.layers = 120,
                         .time_s = 1800,
                         .filament_g = 12.5F,
                         .max_nozzle_c = 210,
                         .max_bed_c = 60,
                         .bounds_mm = {0, 0, 0, 20, 20, 10}};
}

[[maybe_unused]] static void shop_open(Shop *s) {
    *s = (Shop){.a = arena_new()};
    s->dir = temp_dir(s->a, "physical-serve-");
    s->events = events_open_memory();
    Err err = {};
    s->blobs = blobs_open(s->a, path_join(s->a, s->dir, S("blobs")), &err);
    s->devices = devices_new(0);
    s->printer = fake_printer_new(S("cc2"), S("Centauri Carbon 2"), nullptr);
    devices_add(s->devices, (Printer *)s->printer);
    PrintConfig config = print_config_default();
    config.analyze = shop_analyze;
    s->printing = print_open(s->a, s->events, s->blobs, s->devices, &config, &err);
    if (!s->blobs || !s->printing) die("shop: %.*s", STR_ARG(err.msg));
}

[[maybe_unused]] static void shop_close(Shop *s) {
    print_close(s->printing);
    devices_free(s->devices);
    blobs_close(s->blobs);
    events_close(s->events);
    Err err = {};
    remove_tree(s->a, s->dir, &err);
    arena_free(s->a);
}

// Files a print request and gives its id. `spool` is optional.
[[maybe_unused]] static Str shop_file_with(Shop *s, const char *title, Str spool) {
    static int files;
    BlobRef gcode;
    PrintRequest filed;
    Err err = {};
    Str data = str_fmt(s->a, "G28 ; %d\n", ++files);
    NewPrintRequest n = {.device_id = S("cc2"),
                         .title = str_from(title),
                         .file_name = str_fmt(s->a, "part-%d", files),
                         .note = S("a test"),
                         .material = S("PLA"),
                         .preset_family = S("fake"),
                         .spool_id = spool};
    if (!blob_put(s->a, s->blobs, data, STR_NONE, STR_NONE, &gcode, &err)) die("blob: %.*s", STR_ARG(err.msg));
    n.gcode = gcode;
    if (!print_file_request(s->printing, s->a, &n, &filed, &err)) die("file: %.*s", STR_ARG(err.msg));
    return filed.id;
}

[[maybe_unused]] static Str shop_file(Shop *s, const char *title) { return shop_file_with(s, title, STR_NONE); }

[[maybe_unused]] static bool shop_start(Shop *s, Str id) {
    PrintRequest started;
    Err err = {};
    StartPrint said = {.bed_clear = true, .filament_loaded = true};
    return print_start_request(s->printing, s->a, id, said, &started, &err);
}

[[maybe_unused]] static PrintState shop_state(Shop *s, Str id) {
    PrintRequest r = {};
    Err err = {};
    Arena *a = arena_new();
    PrintState state = print_get(s->printing, a, id, &r, &err) ? r.state : PRINT_EXPIRED;
    arena_free(a);
    return state;
}

// What the watchers would report.
[[maybe_unused]] static void shop_observe(Shop *s) {
    Arena *a = arena_new();
    DeviceStatus status;
    fake_status(s->printer, a, &status);
    print_observe_status(s->printing, &status, now_ms());
    arena_free(a);
}

[[maybe_unused]] static void shop_finish(Shop *s) {
    fake_advance(s->printer, 3);
    shop_observe(s);
    fake_run_to_end(s->printer, 100);
    shop_observe(s);
}

[[maybe_unused]] static void shop_fail(Shop *s, const char *why) {
    fake_advance(s->printer, 3);
    shop_observe(s);
    fake_fail(s->printer, str_from(why));
    shop_observe(s);
}
