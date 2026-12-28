// GET /v1/devices and /v1/devices/{id}/status. One broken printer must not make the list fail or hang.
#include "api/internal.h"

#define COMPONENT "physical_api"
enum { STATUS_TIMEOUT_MS = 3000 };

// One status call on its own thread. The thread and the request each hold a reference, so a driver that answers late
// writes into memory that is still there.
typedef struct Job {
    Mutex mutex;
    Cond done_cond;
    int refs;
    bool done, ok;
    Printer *printer;
    Arena *a;
    DeviceStatus status;
} Job;

static void job_unref(Job *job) {
    lock(&job->mutex);
    bool last = --job->refs == 0;
    unlock(&job->mutex);
    if (!last) return;
    printer_unref(job->printer);
    arena_free(job->a);
    pthread_cond_destroy(&job->done_cond);
    pthread_mutex_destroy(&job->mutex);
    free(job);
}

static void job_run(void *arg) {
    Job *job = arg;
    Err err = {};
    bool ok = printer_status(job->printer, job->a, &job->status, &err);
    if (!ok) log_warn("device status failed for %.*s: %.*s", STR_ARG(job->printer->info.id), STR_ARG(err.msg));
    lock(&job->mutex);
    job->ok = ok;
    job->done = true;
    cond_wake(&job->done_cond);
    unlock(&job->mutex);
    job_unref(job);
}

void api_probe_devices(Arena *a, const PrinterRefs *printers, int64_t timeout_ms, DeviceProbe *out) {
    Job **jobs = NEW_N(a, Job *, printers->len);
    for (size_t i = 0; i < printers->len; i++) {
        Job *job = xmalloc(sizeof *job);
        mutex_init(&job->mutex);
        cond_init(&job->done_cond);
        job->refs = 2;
        job->printer = printer_ref(printers->items[i]);
        job->a = arena_new();
        jobs[i] = job;
        thread_detach(thread_start("status", job_run, job));
    }
    int64_t deadline = mono_ms() + timeout_ms;
    for (size_t i = 0; i < printers->len; i++) {
        Job *job = jobs[i];
        lock(&job->mutex);
        while (!job->done && mono_ms() < deadline)
            cond_wait_ms(&job->done_cond, &job->mutex, MAX(deadline - mono_ms(), 0));
        out[i].answered = job->done && job->ok;
        if (out[i].answered) type_copy(a, &T_DEVICE_STATUS, &out[i].status, &job->status);
        unlock(&job->mutex);
        if (!out[i].answered) out[i].status = status_offline(str_dup(a, printers->items[i]->info.id));
        job_unref(job);
    }
}

static int64_t status_timeout(const ApiState *s) {
    return s->probe_timeout_ms ? s->probe_timeout_ms : STATUS_TIMEOUT_MS;
}

void api_device_list(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    PrinterRefs printers = {};
    devices_list(s->devices, req->a, &printers);
    DeviceProbe *probes = NEW_N(req->a, DeviceProbe, printers.len);
    api_probe_devices(req->a, &printers, status_timeout(s), probes);
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("devices"));
    jw_arr(&w);
    for (size_t i = 0; i < printers.len; i++) {
        jw_obj(&w);
        jw_key(&w, S("info"));
        type_write(&w, &T_DEVICE_INFO, &printers.items[i]->info);
        jw_key(&w, S("status"));
        type_write(&w, &T_DEVICE_STATUS, &probes[i].status);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    printer_refs_free(&printers);
    api_send(res, 200, &b);
}

void api_device_status(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    Str id = req_param(req, "id");
    Printer *printer = devices_get(s->devices, id);
    if (!printer) {
        Buf b = {};
        buf_str(&b, S("device "));
        buf_str(&b, id);
        api_fail_not_found(res, buf_take(&b, req->a));
        return;
    }
    PrinterRefs one = {.items = &printer, .len = 1, .cap = 1};
    DeviceProbe probe;
    api_probe_devices(req->a, &one, status_timeout(s), &probe);
    api_send_type(res, 200, &T_DEVICE_STATUS, &probe.status);
    printer_unref(printer);
}
