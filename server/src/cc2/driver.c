// The `elegoo-cc2` driver and the printer it connects: what the device standard asks, done with the session, the
// uploader and the camera.
//
// Two threads per printer: the session's (session.c) and a poller, which asks for the status every poll interval while
// the link is up and reports it offline whenever the link goes down. Both end in cc2_free.
//
// `mu` guards `uploading`: one upload at a time, because two interleaved sessions would corrupt each other's file.
// Everything else in the printer is written before the threads start and only read after.
#include "cc2/internal.h"

#define COMPONENT "physical_device_cc2"
#define UPDATES_KEPT 64

typedef struct Cc2Driver {
    Driver base;
    uint16_t mqtt_port, http_port, camera_port, discovery_port; // for tests; 0: the config's
    Cc2Timings timings;
} Cc2Driver;

typedef struct Cc2Printer {
    Printer base;
    Arena *a;
    Cc2Session *session;
    Thread *poller;
    Cc2Timings timings;
    uint64_t poll_ms;
    Cc2Http http;
    uint16_t camera_port;
    Mutex mu;
    Cond upload_done;
    bool uploading;
} Cc2Printer;

Cc2Timings cc2_default_timings(void) {
    return (Cc2Timings){.register_ms = 10000,
                        .discovery_ms = 2000,
                        .backoff_initial_ms = 1000,
                        .backoff_max_ms = 30000,
                        .first_wait_ms = 8000,
                        .suback_grace_ms = 1000,
                        .mqtt_connect_ms = 5000,
                        .puback_ms = 500,
                        .keep_alive_s = 30,
                        .camera_ms = 8000,
                        .camera_start_ms = 8000,
                        .camera_retry_ms = 250,
                        .http_connect_ms = 10000,
                        .chunk_ms = 60000,
                        .download_ms = 300000};
}

PrinterProfile cc2_profile(Arena *a) {
    static const char *const MATERIALS[] = {"PLA", "PETG", "ABS", "ASA", "TPU", "PLA-CF", "PETG-CF", "PA-CF"};
    PrinterProfile p = {
        .bed_mm = {256, 256, 256}, .nozzle_mm = 0.4F, .preset_family = S("elegoo-cc2"), .time_lapse = true};
    for (size_t i = 0; i < COUNT_OF(MATERIALS); i++) list_push(a, &p.materials, str_from(MATERIALS[i]));
    return p;
}

Str cc2_duration(Arena *a, uint64_t ms) {
    if (ms < 1000) return str_fmt(a, "%llums", (unsigned long long)ms);
    unsigned long long whole = ms / 1000, rest = ms % 1000;
    if (!rest) return str_fmt(a, "%llus", whole);
    int digits = 3;
    while (rest % 10 == 0) rest /= 10, digits--;
    return str_fmt(a, "%llu.%0*llus", whole, digits, rest);
}

// The name in Rust's debug form, as far as a name that failed the check can need it.
static void add_quoted(Buf *out, Str s) {
    buf_char(out, '"');
    for (size_t at = 0; at < s.len;) {
        size_t from = at;
        uint32_t c = utf8_next(s, &at);
        if (c == '"' || c == '\\')
            buf_char(out, '\\'), buf_char(out, (char)c);
        else if (c == '\n')
            buf_str(out, S("\\n"));
        else if (c == '\r')
            buf_str(out, S("\\r"));
        else if (c == '\t')
            buf_str(out, S("\\t"));
        else if (c == 0)
            buf_str(out, S("\\0"));
        else if (c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xA0 || c == 0x2028 || c == 0x2029 || c == 0xFEFF)
            buf_fmt(out, "\\u{%x}", (unsigned)c);
        else
            buf_add(out, s.ptr + from, at - from);
    }
    buf_char(out, '"');
}

// A name the printer's storage and an HTTP header can both take.
bool cc2_check_file_name(Arena *a, Str name, Err *err) {
    bool ok =
        name.len > 0 && name.len <= 128 && name.ptr[0] != '.' && name.ptr[0] != ' ' && name.ptr[name.len - 1] != ' ';
    for (size_t i = 0; ok && i < name.len; i++) {
        char c = name.ptr[i];
        ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             (c != '\0' && strchr("._-+() ", c));
    }
    if (ok) return true;
    Buf text = {};
    buf_str(&text, S("unusable file name "));
    add_quoted(&text, name);
    buf_str(&text, S(": use up to 128 ASCII letters, digits and ._-+() (no path, no leading dot)"));
    if (err)
        *err = (Err){DEVICE_REFUSED, buf_take(&text, a)};
    else
        buf_free(&text);
    return false;
}

// `printer_check` is the printer's full auto bed levelling before the print (about 200 s). Every key is always sent,
// because the firmware remembers one that was left out. `delay_video` records a time-lapse.
Json cc2_start_params(Arena *a, Str file_name, StartOptions opts) {
    Json config = json_obj();
    json_set(a, &config, "delay_video", json_from_bool(opts.time_lapse));
    json_set(a, &config, "printer_check", json_from_bool(opts.level_bed));
    json_set(a, &config, "print_layout", json_lit("A"));
    json_set(a, &config, "bedlevel_force", json_from_bool(false));
    json_set(a, &config, "slot_map", json_arr());
    Json params = json_obj();
    json_set(a, &params, "storage_media", json_lit("local"));
    json_set(a, &params, "filename", json_from_str(file_name));
    json_set(a, &params, "config", config);
    return params;
}

// ---- status ---------------------------------------------------------------------------------------------------------

static DeviceStatus offline(Cc2Printer *p, Arena *a, Str why) {
    DeviceStatus s = status_offline(str_dup(a, p->base.info.id));
    s.message = why;
    return s;
}

// Asks the printer for its status and tells subscribers. An unreachable printer is offline, not an error.
static bool refresh(Cc2Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    Json result;
    Err why = {};
    if (cc2_session_call(p->session, a, M_STATUS, json_obj(), nullptr, &result, &why)) {
        *out = cc2_map_status(a, p->base.info.id, &result);
    } else if (why.kind == DEVICE_UNREACHABLE) {
        *out = offline(p, a, why.msg);
    } else {
        if (err) *err = why;
        return false;
    }
    // A printer being taken away has nothing more to say.
    if (!cc2_session_stopping(p->session)) printer_send_update(&p->base, out);
    return true;
}

static void poll_status(void *arg) {
    Cc2Printer *p = arg;
    Arena *a = arena_new();
    while (!cc2_session_stopping(p->session)) {
        arena_reset(a);
        Str why;
        uint64_t seq;
        Cc2Link link = cc2_session_link(p->session, a, &why, nullptr, &seq);
        int64_t wait = -1;
        if (link == LINK_UP) {
            DeviceStatus status;
            Err err = {};
            if (!refresh(p, a, &status, &err)) log_debug("status poll failed: %.*s", STR_ARG(err.msg));
            // The interval counts from the end of the poll.
            wait = p->poll_ms > (uint64_t)CC2_FOREVER_MS ? CC2_FOREVER_MS : (int64_t)p->poll_ms;
        } else if (link == LINK_DOWN) {
            DeviceStatus status = offline(p, a, why);
            if (!cc2_session_stopping(p->session)) printer_send_update(&p->base, &status);
        }
        cc2_session_wait(p->session, seq, wait);
    }
    arena_free(a);
}

static bool cc2_status(Printer *base, Arena *a, DeviceStatus *out, Err *err) {
    Cc2Printer *p = (Cc2Printer *)base;
    // Not connected yet: report what we know instead of racing the first attempt.
    if (cc2_session_link(p->session, a, nullptr, nullptr, nullptr) == LINK_STARTING) {
        *out = offline(p, a, S("still connecting to the printer"));
        return true;
    }
    return refresh(p, a, out, err);
}

// ---- commands -------------------------------------------------------------------------------------------------------

// Sends the command once, then asks for the status so that subscribers see the new state soon.
static bool command(Cc2Printer *p, Arena *a, int method, Json params, Err *err) {
    Json result;
    if (!cc2_session_call(p->session, a, method, params, nullptr, &result, err)) return false;
    DeviceStatus status;
    Err why = {};
    if (!refresh(p, a, &status, &why))
        log_debug("status refresh after method %d failed: %.*s", method, STR_ARG(why.msg));
    return true;
}

static bool cc2_start(Printer *base, Arena *a, Str file_name, StartOptions opts, Err *err) {
    if (!cc2_check_file_name(a, file_name, err)) return false;
    return command((Cc2Printer *)base, a, M_START, cc2_start_params(a, file_name, opts), err);
}

static bool cc2_pause(Printer *base, Arena *a, Err *err) {
    return command((Cc2Printer *)base, a, M_PAUSE, json_obj(), err);
}
static bool cc2_resume(Printer *base, Arena *a, Err *err) {
    return command((Cc2Printer *)base, a, M_RESUME, json_obj(), err);
}
static bool cc2_stop(Printer *base, Arena *a, Err *err) {
    return command((Cc2Printer *)base, a, M_STOP, json_obj(), err);
}

// ---- upload ---------------------------------------------------------------------------------------------------------

// The printer must report the same size for the file it stored. It may use floating point numbers: a partial byte
// count is never rounded to a match.
static bool verify(Cc2Printer *p, Arena *a, Str file_name, size_t bytes, Cancel *cancel, Err *err) {
    Json params = json_obj(), detail;
    json_set(a, &params, "storage_media", json_lit("local"));
    json_set(a, &params, "filename", json_from_str(file_name));
    Err why = {};
    if (!cc2_session_call(p->session, a, M_FILE_DETAIL, params, cancel, &detail, &why)) {
        if (why.kind == DEVICE_UNREACHABLE)
            return fail(a, err, DEVICE_OTHER, "the upload finished but could not be verified: %.*s", STR_ARG(why.msg));
        if (err) *err = why;
        return false;
    }
    double size;
    if (!json_f64(json_get(&detail, "size"), &size))
        return fail(a, err, DEVICE_OTHER,
                    "the printer did not report a size for %.*s; the upload could not be verified", STR_ARG(file_name));
    if (size == (double)bytes) return true;
    Buf text = {};
    buf_str(&text, S("the printer stored "));
    buf_f64(&text, size);
    Str stored = buf_take(&text, a);
    return fail(a, err, DEVICE_OTHER, "%.*s bytes of %.*s, we sent %zu", STR_ARG(stored), STR_ARG(file_name), bytes);
}

static bool begin_upload(Cc2Printer *p, Cancel *cancel) {
    lock(&p->mu);
    while (p->uploading && !cancel_fired(cancel)) cond_wait_ms(&p->upload_done, &p->mu, 100);
    bool mine = !p->uploading && !cancel_fired(cancel);
    if (mine) p->uploading = true;
    unlock(&p->mu);
    return mine;
}

static void end_upload(Cc2Printer *p) {
    lock(&p->mu);
    p->uploading = false;
    cond_wake(&p->upload_done);
    unlock(&p->mu);
}

static bool cc2_upload_file(Printer *base, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) {
    Cc2Printer *p = (Cc2Printer *)base;
    if (!cc2_check_file_name(a, file_name, err)) return false;
    if (!data.len) return fail(a, err, DEVICE_REFUSED, "refusing to upload an empty file");
    if (!begin_upload(p, cancel)) return fail(a, err, DEVICE_OTHER, "the upload was cancelled before it began");
    Str why;
    bool ok;
    // The upload is verified over MQTT afterwards, so none is started that could not be checked.
    if (cc2_session_link(p->session, a, &why, nullptr, nullptr) == LINK_DOWN) {
        if (err) *err = (Err){DEVICE_UNREACHABLE, why};
        ok = false;
    } else {
        ok = cc2_upload(a, &p->http, file_name, data, cancel, err) && verify(p, a, file_name, data.len, cancel, err);
    }
    end_upload(p);
    return ok;
}

// ---- camera and time-lapse ------------------------------------------------------------------------------------------

// The camera is its own HTTP service: it works whether or not the MQTT session is up.
static bool cc2_snapshot(Printer *base, Arena *a, Str *jpeg, Err *err) {
    Cc2Printer *p = (Cc2Printer *)base;
    const Cc2Timings *t = &p->timings;
    Err why = {};
    if (cc2_grab_jpeg(a, p->http.host, p->camera_port, t->camera_ms, jpeg, &why)) return true;
    if (why.kind != DEVICE_UNREACHABLE) {
        if (err) *err = why;
        return false;
    }
    // The printer closes the port while its stream is off, as it can be after a restart: turn it on, try again.
    Json params = json_obj(), result;
    json_set(a, &params, "enable", json_from_bool(true));
    Err refused = {};
    if (!cc2_session_call(p->session, a, M_CAMERA_STREAM, params, nullptr, &result, &refused)) {
        Str text = device_error_text(a, &refused);
        return fail(a, err, DEVICE_UNREACHABLE, "%.*s; turning the camera on failed: %.*s", STR_ARG(why.msg),
                    STR_ARG(text));
    }
    int64_t deadline = mono_ms() + t->camera_start_ms;
    for (;;) {
        int64_t left = MAX(deadline - mono_ms(), 0);
        Err again = {};
        if (cc2_grab_jpeg(a, p->http.host, p->camera_port, left, jpeg, &again)) return true;
        if (again.kind != DEVICE_UNREACHABLE) {
            if (err) *err = again;
            return false;
        }
        if (left <= t->camera_retry_ms)
            return fail(a, err, DEVICE_UNREACHABLE, "%.*s, also after turning the camera on", STR_ARG(again.msg));
        sleep_ms(t->camera_retry_ms);
    }
}

static bool cc2_time_lapse_op(Printer *base, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err) {
    Cc2Printer *p = (Cc2Printer *)base;
    if (!cc2_check_file_name(a, file_name, err)) return false;
    return cc2_time_lapse(p->session, &p->http, p->base.info.id, a, file_name, state, video, err);
}

// ---- the printer's life ---------------------------------------------------------------------------------------------

static void cc2_free(Printer *base) {
    Cc2Printer *p = (Cc2Printer *)base;
    cc2_session_stop(p->session);
    thread_join(p->poller);
    cc2_session_free(p->session);
    topic_free(p->base.updates);
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->upload_done);
    arena_free(p->a);
    free(p);
}

static const PrinterOps CC2_OPS = {
    .status = cc2_status,
    .upload = cc2_upload_file,
    .start = cc2_start,
    .pause = cc2_pause,
    .resume = cc2_resume,
    .stop = cc2_stop,
    .snapshot = cc2_snapshot,
    .time_lapse = cc2_time_lapse_op,
    .free = cc2_free,
};

static Cc2Printer *assemble(const Cc2Driver *d, DeviceId id, Str name, const Cc2Config *c, Str code) {
    Cc2Printer *p = xmalloc(sizeof *p);
    p->a = arena_new();
    p->timings = d->timings;
    p->poll_ms = c->poll_interval_ms;
    p->base.ops = &CC2_OPS;
    p->base.refs = 1;
    p->base.info = (DeviceInfo){.id = str_dup(p->a, id),
                                .kind = DEVICE_PRINTER,
                                .driver = S("elegoo-cc2"),
                                .name = str_dup(p->a, name),
                                .model = S("Elegoo Centauri Carbon 2")};
    p->base.profile = cc2_profile(p->a);
    p->base.updates = topic_new(UPDATES_KEPT);
    p->http = (Cc2Http){.host = str_dup(p->a, c->host),
                        .code = str_dup(p->a, code),
                        .port = d->http_port ? d->http_port : (uint16_t)c->http_port,
                        .connect_ms = d->timings.http_connect_ms,
                        .chunk_ms = d->timings.chunk_ms,
                        .download_ms = d->timings.download_ms};
    p->camera_port = d->camera_port ? d->camera_port : (uint16_t)c->camera_port;
    mutex_init(&p->mu);
    cond_init(&p->upload_done);
    Cc2SessionOptions session = {.host = c->host,
                                 .serial = c->serial,
                                 .code = code,
                                 .mqtt_port = d->mqtt_port ? d->mqtt_port : (uint16_t)c->mqtt_port,
                                 .discovery_port = d->discovery_port ? d->discovery_port : (uint16_t)c->discovery_port,
                                 .request_timeout_ms = c->request_timeout_ms,
                                 .timings = d->timings};
    p->session = cc2_session_new(&session);
    p->poller = thread_start("cc2-poll", poll_status, p);
    return p;
}

static Printer *cc2_connect(Driver *driver, Arena *a, DeviceId id, Str name, const Json *config, Err *err) {
    const Cc2Driver *d = (const Cc2Driver *)driver;
    Cc2Config c;
    Str code;
    if (!cc2_config_read(a, config, &c, err) || !cc2_access_code(a, &c, &code, err)) return nullptr;
    Cc2Printer *p = assemble(d, id, name, &c, code);

    // Discovery (when no serial is configured) plus login and registration.
    cc2_session_wait(p->session, 0, d->timings.first_wait_ms);
    Str why;
    bool refused;
    Cc2Link link = cc2_session_link(p->session, a, &why, &refused, nullptr);
    if (link == LINK_UP) return &p->base;
    if (link == LINK_STARTING) {
        Str limit = cc2_duration(a, (uint64_t)d->timings.first_wait_ms);
        fail(a, err, DEVICE_UNREACHABLE, "the printer at %.*s did not connect within %.*s", STR_ARG(c.host),
             STR_ARG(limit));
    } else if (err) {
        *err = (Err){refused ? DEVICE_REFUSED : DEVICE_UNREACHABLE, why};
    }
    cc2_free(&p->base);
    return nullptr;
}

static bool cc2_static_profile(Driver *d, Arena *a, PrinterProfile *out) {
    *out = cc2_profile(a);
    return true;
}

static void cc2_driver_free(Driver *d) { free(d); }

Driver *cc2_driver_new_for_test(uint16_t mqtt_port, uint16_t http_port, uint16_t camera_port, uint16_t discovery_port) {
    Cc2Driver *d = xmalloc(sizeof *d);
    d->base = (Driver){
        .id = S("elegoo-cc2"), .connect = cc2_connect, .static_profile = cc2_static_profile, .free = cc2_driver_free};
    d->mqtt_port = mqtt_port;
    d->http_port = http_port;
    d->camera_port = camera_port;
    d->discovery_port = discovery_port;
    d->timings = cc2_default_timings();
    return &d->base;
}

Driver *cc2_driver_new(void) { return cc2_driver_new_for_test(0, 0, 0, 0); }

Cc2Timings *cc2_driver_timings(Driver *d) { return &((Cc2Driver *)d)->timings; }
