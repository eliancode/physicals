#include "tools/_work_printer.h"

static bool work_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    WorkPrinter *w = (WorkPrinter *)p;
    if (str_is_some(w->status_fails)) return fail(a, err, DEVICE_OTHER, "%.*s", STR_ARG(w->status_fails));
    *out = (DeviceStatus){.device_id = str_dup(a, p->info.id),
                          .state = w->state,
                          .ts = now_ms(),
                          .progress = w->progress,
                          .nozzle_c = SOME(OptF32, 25),
                          .bed_c = SOME(OptF32, 25),
                          .job_file = w->job_file,
                          .message = S("pid=1")};
    return true;
}

static bool work_upload(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) { return true; }

static bool work_start(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err) {
    WorkPrinter *w = (WorkPrinter *)p;
    list_push(w->a, &w->started, str_dup(w->a, file_name));
    w->state = PRINTER_PRINTING;
    w->job_file = str_dup(w->a, file_name);
    return true;
}

static bool work_stop(Printer *p, Arena *a, Err *err) {
    ((WorkPrinter *)p)->state = PRINTER_IDLE;
    return true;
}

static bool work_snapshot(Printer *p, Arena *a, Str *jpeg, Err *err) {
    WorkPrinter *w = (WorkPrinter *)p;
    if (!str_is_some(w->snapshot))
        return fail(a, err, DEVICE_UNSUPPORTED, "this printer has no camera the server can read");
    *jpeg = str_dup(a, w->snapshot);
    return true;
}

static bool work_time_lapse(Printer *p, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err) {
    WorkPrinter *w = (WorkPrinter *)p;
    if (!w->has_time_lapse_support)
        return fail(a, err, DEVICE_UNSUPPORTED, "the server cannot get time-lapses from this printer");
    list_push(w->a, &w->asked, str_dup(w->a, file_name));
    *state = w->time_lapse;
    if (w->time_lapse == TIME_LAPSE_READY) *video = str_dup(a, w->video);
    return true;
}

static void work_free(Printer *p) {
    topic_free(p->updates);
    arena_free(((WorkPrinter *)p)->a);
}

static const PrinterOps WORK_OPS = {.status = work_status,
                                    .upload = work_upload,
                                    .start = work_start,
                                    .stop = work_stop,
                                    .snapshot = work_snapshot,
                                    .time_lapse = work_time_lapse,
                                    .free = work_free};

WorkPrinter *work_printer_add(Devices *devices, Str id, Str name) {
    Arena *a = arena_new();
    WorkPrinter *w = NEW(a, WorkPrinter);
    w->a = a;
    w->state = PRINTER_IDLE;
    w->base.ops = &WORK_OPS;
    w->base.refs = 1;
    w->base.updates = topic_new(16);
    w->base.info =
        (DeviceInfo){.id = str_dup(a, id), .driver = S("mock"), .name = str_dup(a, name), .model = S("Mock Printer")};
    w->base.profile = (PrinterProfile){.bed_mm = {180, 180, 150}, .nozzle_mm = 0.4F, .preset_family = S("mock")};
    list_push(a, &w->base.profile.materials, S("PLA"));
    devices_add(devices, &w->base);
    return w;
}
