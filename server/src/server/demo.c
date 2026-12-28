// `physical-server run --demo`: the API with an event log in memory and a pretend printer, so that it can be tried
// (`curl /health`, the WebSocket, the queue) without hardware. Nothing is kept: files go to a temporary folder that is
// removed at the end. The MCP endpoint has no tools here.
#include "server.h"

#define PRINTER_ID "printer1"

static bool open_parts(Arena *a, Demo *d, Err *err) {
    d->events = events_open_memory();
    if (!d->events) return fail(a, err, 0, "cannot make an event log in memory");
    Event started = {.type = EVENT_SERVER_STARTED, .server_started = {.version = S(PHYSICAL_VERSION)}};
    if (!events_append(a, d->events, (StreamId){.kind = STREAM_SERVER}, &started, 1, nullptr, err)) return false;
    d->temp = temp_dir(a, "physical-demo-");
    d->blobs = blobs_open(a, path_join(a, d->temp, S("blobs")), err);
    if (!d->blobs) return false;

    d->devices = devices_new(0);
    FakePrinter *printer = fake_printer_new(S(PRINTER_ID), S("Demo printer"), nullptr);
    DeviceStatus status = status_offline(S(PRINTER_ID));
    status.state = PRINTER_IDLE;
    fake_set_status(printer, &status);
    devices_add(d->devices, (Printer *)printer);

    PrintConfig config = print_config_default();
    config.queue_automation = false; // nothing is scheduled or staged in a demo
    d->printing = print_open(a, d->events, d->blobs, d->devices, &config, err);
    return d->printing != nullptr;
}

bool demo_open(Arena *a, Demo *out, Err *err) {
    *out = (Demo){};
    if (open_parts(a, out, err)) return true;
    demo_close(out);
    return false;
}

void demo_close(Demo *d) {
    print_close(d->printing);
    if (d->devices) devices_free(d->devices);
    if (d->blobs) blobs_close(d->blobs);
    if (d->events) events_close(d->events);
    if (str_is_some(d->temp)) {
        Arena *a = arena_new();
        Err ignored = {};
        remove_tree(a, d->temp, &ignored);
        arena_free(a);
    }
    *d = (Demo){};
}
