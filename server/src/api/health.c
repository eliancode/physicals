// GET /health: 200 with `ok: true` when the server can do its job, 503 when the event log fails. A printer that does
// not answer is a warning, not a failure: the server itself is fine.
#include "api/internal.h"

#define COMPONENT "physical_api"
enum { DEVICE_TIMEOUT_MS = 2000 };
// Below this a client is told to look at the disk.
#define LOW_DISK_BYTES (2ULL << 30)

// Bytes free on the filesystem that holds `path`, or its nearest parent that exists.
static OptU64 free_bytes(Str path) {
    while (!dir_exists(path) && !file_exists(path)) {
        path = path_dir(path);
        if (!str_is_some(path)) return (OptU64){};
    }
    OptU64 out = {};
    out.has = disk_free(path, &out.v);
    return out;
}

void api_health(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    Arena *a = req->a;
    Health h = {.ok = true, .server_version = s->version};
    for (size_t i = 0; i < s->warnings.len; i++) list_push(a, &h.warnings, s->warnings.items[i]);

    Err err = {};
    if (!events_head(a, s->events, &h.event_seq, &err)) {
        log_error("health: event log unavailable: %.*s", STR_ARG(err.msg));
        h.ok = false;
        h.event_seq = 0;
        list_push(a, &h.warnings, S("the event log is unavailable"));
    }

    PrinterRefs printers = {};
    devices_list(s->devices, a, &printers);
    DeviceProbe *probes = NEW_N(a, DeviceProbe, printers.len);
    api_probe_devices(a, &printers, s->probe_timeout_ms ? s->probe_timeout_ms : DEVICE_TIMEOUT_MS, probes);
    for (size_t i = 0; i < printers.len; i++) {
        const DeviceInfo *info = &printers.items[i]->info;
        DeviceHealth d = {.device_id = str_dup(a, info->id),
                          .name = str_dup(a, info->name),
                          .reachable = probes[i].answered && probes[i].status.state != PRINTER_OFFLINE};
        list_push(a, &h.devices, d);
        if (!d.reachable) list_push(a, &h.warnings, str_fmt(a, "device %.*s is unreachable", STR_ARG(d.name)));
    }
    printer_refs_free(&printers);

    h.print_requests_waiting = print_waiting(s->printing);
    h.disk_free_bytes = free_bytes(s->data_dir);
    if (!h.disk_free_bytes.has)
        list_push(a, &h.warnings, S("free disk space could not be read"));
    else if (h.disk_free_bytes.v < LOW_DISK_BYTES)
        list_push(a, &h.warnings,
                  str_fmt(a, "low disk space: %llu MiB free", (unsigned long long)(h.disk_free_bytes.v >> 20)));
    h.uptime_s = (uint64_t)MAX(mono_ms() - s->started, 0) / 1000;
    api_send_type(res, h.ok ? 200 : 503, &T_HEALTH, &h);
}
