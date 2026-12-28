// References, dispatch to a driver's functions, and the error texts. No state of its own and no lock: `refs` is
// atomic, and everything else belongs to the driver.
#include "device/internal.h"

#include <stdatomic.h>

Str device_error_text(Arena *a, const Err *err) {
    const char *prefix = err->kind == DEVICE_UNREACHABLE   ? "device unreachable"
                         : err->kind == DEVICE_REFUSED     ? "device refused"
                         : err->kind == DEVICE_UNSUPPORTED ? "not supported"
                                                           : "device error";
    return str_fmt(a, "%s: %.*s", prefix, STR_ARG(err->msg));
}

Printer *printer_ref(Printer *p) {
    atomic_fetch_add(&p->refs, 1);
    return p;
}

void printer_unref(Printer *p) {
    if (p && atomic_fetch_sub(&p->refs, 1) == 1) p->ops->free(p);
}

static bool unsupported(Arena *a, Err *err) { return fail(a, err, DEVICE_UNSUPPORTED, "this printer cannot do that"); }

bool printer_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    return p->ops->status ? p->ops->status(p, a, out, err) : unsupported(a, err);
}

void printer_profile(Printer *p, Arena *a, PrinterProfile *out) {
    *out = (PrinterProfile){};
    if (p->ops->profile)
        p->ops->profile(p, a, out);
    else
        type_copy(a, &T_PRINTER_PROFILE, out, &p->profile);
}

bool printer_upload(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) {
    return p->ops->upload ? p->ops->upload(p, a, file_name, data, cancel, err) : unsupported(a, err);
}

bool printer_start(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err) {
    return p->ops->start ? p->ops->start(p, a, file_name, opts, err) : unsupported(a, err);
}

bool printer_pause(Printer *p, Arena *a, Err *err) {
    return p->ops->pause ? p->ops->pause(p, a, err) : unsupported(a, err);
}

bool printer_resume(Printer *p, Arena *a, Err *err) {
    return p->ops->resume ? p->ops->resume(p, a, err) : unsupported(a, err);
}

bool printer_stop(Printer *p, Arena *a, Err *err) {
    return p->ops->stop ? p->ops->stop(p, a, err) : unsupported(a, err);
}

bool printer_snapshot(Printer *p, Arena *a, Str *jpeg, Err *err) {
    if (p->ops->snapshot) return p->ops->snapshot(p, a, jpeg, err);
    return fail(a, err, DEVICE_UNSUPPORTED, "this printer has no camera the server can read");
}

bool printer_time_lapse(Printer *p, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err) {
    if (p->ops->time_lapse) return p->ops->time_lapse(p, a, file_name, state, video, err);
    return fail(a, err, DEVICE_UNSUPPORTED, "the server cannot get time-lapses from this printer");
}

Msg *device_status_msg(const DeviceStatus *s) {
    Arena *owned = arena_new();
    DeviceStatus *copy = NEW(owned, DeviceStatus);
    type_copy(owned, &T_DEVICE_STATUS, copy, s);
    return msg_new(owned, copy);
}

void printer_send_update(Printer *p, const DeviceStatus *s) {
    if (p->updates) topic_send(p->updates, device_status_msg(s));
}
