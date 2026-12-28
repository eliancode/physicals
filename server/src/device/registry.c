// The drivers and the connected devices, and the devices that are not reachable yet.
//
// `Devices.mutex` guards the lists of drivers, devices and jobs (and the arena they grow in). `Job.mutex` guards the
// connected printer behind an offline one, the last error, and the closing of its updates. Neither is held while a
// printer or a driver is asked anything. When both are needed they are not nested.
#include "device/internal.h"

#include <poll.h>
#include <stdatomic.h>

#define COMPONENT "device::registry"

_Thread_local Cancel *device_connect_abort;

// An unreachable device: what its offline printer and the thread that keeps trying share.
typedef struct Job {
    atomic_int refs;
    Mutex mutex;
    Printer *inner;   // the real printer, once connected
    Str last_error;   // heap
    Topic *updates;   // the offline printer's; null once that is gone
    Devices *devices; // only the thread uses it, and the registry joins it before ending
    Driver *driver;
    Arena *arena;
    DeviceId id;
    Str name;
    Json config;
    Cancel *stop;
    Thread *thread;
} Job;

typedef struct Offline {
    Printer base;
    Job *job;
} Offline;

typedef struct Entry {
    Printer *current; // what devices_get gives
    Printer *offline; // the stand-in it replaced or still is; whoever holds it keeps getting updates. Or null
    Job *job;         // of `offline`
} Entry;

struct Devices {
    Mutex mutex;
    int64_t retry_ms;
    Arena *arena;
    LIST(Driver *) drivers;
    LIST(Driver *) replaced; // still in use by jobs
    LIST(Entry) entries;     // in registration order
    LIST(Job *) jobs;
};

static void job_unref(Job *j) {
    if (atomic_fetch_sub(&j->refs, 1) != 1) return;
    printer_unref(j->inner);
    topic_free(j->updates);
    cancel_unref(j->stop);
    pthread_mutex_destroy(&j->mutex);
    free((char *)j->last_error.ptr);
    arena_free(j->arena);
    free(j);
}

static void set_last_error(Job *j, Str text) {
    char *copy = xmalloc(text.len + 1);
    if (text.len) memcpy(copy, text.ptr, text.len);
    lock(&j->mutex);
    free((char *)j->last_error.ptr);
    j->last_error = (Str){copy, text.len};
    unlock(&j->mutex);
}

// ---- the offline printer --------------------------------------------------------------------------------------------

// The real printer with a reference, or null and why not.
static Printer *inner_of(Printer *p, Arena *a, Str *why) {
    Job *j = ((Offline *)p)->job;
    lock(&j->mutex);
    Printer *inner = j->inner ? printer_ref(j->inner) : nullptr;
    if (!inner && why) *why = str_dup(a, j->last_error);
    unlock(&j->mutex);
    return inner;
}

static bool not_yet(Arena *a, Err *err, Str why) {
    return fail(a, err, DEVICE_UNREACHABLE, "device is offline, reconnecting (%.*s)", STR_ARG(why));
}

#define FORWARD(call)                                                                                                  \
    Str why;                                                                                                           \
    Printer *inner = inner_of(p, a, &why);                                                                             \
    if (!inner) return not_yet(a, err, why);                                                                           \
    bool ok = (call);                                                                                                  \
    printer_unref(inner);                                                                                              \
    return ok

static bool offline_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    Str why;
    Printer *inner = inner_of(p, a, &why);
    if (!inner) {
        *out = status_offline(str_dup(a, p->info.id));
        out->message = why;
        return true;
    }
    bool ok = printer_status(inner, a, out, err);
    printer_unref(inner);
    return ok;
}

static void offline_profile(Printer *p, Arena *a, PrinterProfile *out) {
    Printer *inner = inner_of(p, a, nullptr);
    if (inner)
        printer_profile(inner, a, out);
    else
        type_copy(a, &T_PRINTER_PROFILE, out, &p->profile);
    printer_unref(inner);
}

static bool offline_upload(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) {
    FORWARD(printer_upload(inner, a, file_name, data, cancel, err));
}
static bool offline_start(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err) {
    FORWARD(printer_start(inner, a, file_name, opts, err));
}
static bool offline_pause(Printer *p, Arena *a, Err *err) { FORWARD(printer_pause(inner, a, err)); }
static bool offline_resume(Printer *p, Arena *a, Err *err) { FORWARD(printer_resume(inner, a, err)); }
static bool offline_stop(Printer *p, Arena *a, Err *err) { FORWARD(printer_stop(inner, a, err)); }
static bool offline_snapshot(Printer *p, Arena *a, Str *jpeg, Err *err) {
    FORWARD(printer_snapshot(inner, a, jpeg, err));
}
static bool offline_time_lapse(Printer *p, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err) {
    FORWARD(printer_time_lapse(inner, a, file_name, state, video, err));
}

static void offline_free(Printer *p) {
    Job *j = ((Offline *)p)->job;
    cancel_fire(j->stop);
    lock(&j->mutex);
    Printer *inner = j->inner;
    j->inner = nullptr;
    topic_free(j->updates);
    j->updates = nullptr;
    unlock(&j->mutex);
    printer_unref(inner);
    job_unref(j);
    free(p);
}

static const PrinterOps offline_ops = {.status = offline_status,
                                       .upload = offline_upload,
                                       .start = offline_start,
                                       .pause = offline_pause,
                                       .resume = offline_resume,
                                       .stop = offline_stop,
                                       .snapshot = offline_snapshot,
                                       .time_lapse = offline_time_lapse,
                                       .profile = offline_profile,
                                       .free = offline_free};

// ---- the reconnect thread -------------------------------------------------------------------------------------------

static void relay(Job *j, Msg *m) {
    lock(&j->mutex);
    if (j->updates)
        topic_send(j->updates, m);
    else
        msg_unref(m);
    unlock(&j->mutex);
}

// Retries until connected, puts the printer in the registry's place of the offline one, then passes its updates on.
static void reconnect(void *arg) {
    Job *j = arg;
    Devices *d = j->devices;
    Arena *a = arena_new();
    Printer *device = nullptr;
    while (!device && !cancel_wait(j->stop, d->retry_ms)) {
        arena_reset(a);
        Err err = {};
        device_connect_abort = j->stop;
        device = j->driver->connect(j->driver, a, j->id, j->name, &j->config, &err);
        device_connect_abort = nullptr;
        if (!device) {
            Str text = device_error_text(a, &err);
            log_debug("device still unreachable device=%.*s error=%.*s", STR_ARG(j->id), STR_ARG(text));
            set_last_error(j, text);
        }
    }
    if (!device) goto done;

    // Subscribed before it is published, so that no update between the two is lost.
    Sub *sub = device->updates ? topic_subscribe(device->updates) : nullptr;
    lock(&j->mutex);
    bool wanted = !cancel_fired(j->stop);
    if (wanted) j->inner = printer_ref(device);
    unlock(&j->mutex);
    if (!wanted) goto unwanted;

    Printer *replaced = nullptr;
    lock(&d->mutex);
    list_for(Entry, e, &d->entries) if (e->job == j) {
        replaced = e->current;
        e->current = printer_ref(device);
    }
    unlock(&d->mutex);
    printer_unref(replaced);
    log_info("device connected after being offline device=%.*s", STR_ARG(j->id));

    DeviceStatus status;
    Err err = {};
    if (printer_status(device, a, &status, &err)) relay(j, device_status_msg(&status));
    while (sub && !cancel_fired(j->stop)) {
        struct pollfd fds[2] = {{.fd = sub_fd(sub), .events = POLLIN}, {.fd = cancel_fd(j->stop), .events = POLLIN}};
        if (poll(fds, 2, -1) < 0 || cancel_fired(j->stop)) continue;
        Msg *m = nullptr;
        SubResult r = sub_recv(sub, 0, &m, nullptr);
        if (r == SUB_CLOSED) break;
        if (r == SUB_OK) relay(j, m);
    }
unwanted:
    sub_free(sub);
    printer_unref(device);
done:
    arena_free(a);
    job_unref(j);
}

// ---- the registry ---------------------------------------------------------------------------------------------------

Devices *devices_new(int64_t retry_ms) {
    Devices *d = xmalloc(sizeof *d);
    mutex_init(&d->mutex);
    d->retry_ms = retry_ms ? retry_ms : DEFAULT_RETRY_MS;
    d->arena = arena_new();
    return d;
}

void devices_free(Devices *d) {
    if (!d) return;
    lock(&d->mutex);
    list_for(Job *, j, &d->jobs) cancel_fire((*j)->stop);
    unlock(&d->mutex);
    // The threads first: nothing may connect or swap a printer while the rest goes away.
    list_for(Job *, j, &d->jobs) thread_join((*j)->thread);
    list_for(Entry, e, &d->entries) {
        printer_unref(e->current);
        printer_unref(e->offline);
    }
    list_for(Job *, j, &d->jobs) job_unref(*j);
    list_for(Driver *, it, &d->drivers) if ((*it)->free)(*it)->free(*it);
    list_for(Driver *, it, &d->replaced) if ((*it)->free)(*it)->free(*it);
    pthread_mutex_destroy(&d->mutex);
    arena_free(d->arena);
    free(d);
}

void devices_add_driver(Devices *d, Driver *driver) {
    lock(&d->mutex);
    bool twice = false;
    list_for(Driver *, it, &d->drivers) if (str_eq((*it)->id, driver->id)) {
        list_push(d->arena, &d->replaced, *it);
        *it = driver;
        twice = true;
        break;
    }
    if (!twice) list_push(d->arena, &d->drivers, driver);
    unlock(&d->mutex);
    if (twice) log_warn("driver registered twice; the later one wins driver=%.*s", STR_ARG(driver->id));
}

bool devices_add_plugin(Devices *d, Arena *a, const PluginConfig *c, Err *err) {
    Driver *driver = plugin_driver_new(a, c, err);
    if (driver) devices_add_driver(d, driver);
    return driver != nullptr;
}

static int by_bytes(const void *a, const void *b) { return str_cmp(*(const Str *)a, *(const Str *)b); }

void devices_driver_ids(Devices *d, Arena *a, StrList *out) {
    *out = (StrList){};
    lock(&d->mutex);
    list_for(Driver *, it, &d->drivers) list_push(a, out, str_dup(a, (*it)->id));
    unlock(&d->mutex);
    if (out->len) qsort(out->items, out->len, sizeof *out->items, by_bytes);
}

static Driver *find_driver(Devices *d, Arena *a, Str id, Err *err) {
    Driver *found = nullptr;
    lock(&d->mutex);
    list_for(Driver *, it, &d->drivers) if (str_eq((*it)->id, id)) found = *it;
    unlock(&d->mutex);
    if (!found) fail(a, err, DEVICE_UNSUPPORTED, "no driver named `%.*s` is registered", STR_ARG(id));
    return found;
}

// With the registry's mutex held.
static Entry *find_entry(Devices *d, Str id) {
    list_for(Entry, e, &d->entries) if (str_eq(e->current->info.id, id)) return e;
    return nullptr;
}

static bool contains(Devices *d, Str id) {
    lock(&d->mutex);
    bool found = find_entry(d, id) != nullptr;
    unlock(&d->mutex);
    return found;
}

// Takes the printer's reference; on failure releases it. `job`: it is an offline printer, whose thread starts here.
static bool insert(Devices *d, Arena *a, Printer *p, Job *job, Err *err) {
    lock(&d->mutex);
    bool taken = find_entry(d, p->info.id) != nullptr;
    if (!taken) {
        list_push(d->arena, &d->entries, (Entry){.current = p, .offline = job ? printer_ref(p) : nullptr, .job = job});
        if (job) {
            atomic_fetch_add(&job->refs, 2); // the list's and the thread's
            list_push(d->arena, &d->jobs, job);
            job->thread = thread_start("reconnect", reconnect, job);
        }
    }
    unlock(&d->mutex);
    if (!taken) return true;
    fail(a, err, DEVICE_REFUSED, "device %.*s already exists", STR_ARG(p->info.id));
    printer_unref(p);
    return false;
}

// The printer that stands in for one that could not be connected.
static Printer *offline_printer(Devices *d, Arena *a, Driver *driver, DeviceId id, Str name, const Json *config,
                                Str first_error, Job **job_out) {
    Job *j = xmalloc(sizeof *j);
    atomic_init(&j->refs, 1);
    mutex_init(&j->mutex);
    j->devices = d;
    j->driver = driver;
    j->arena = arena_new();
    j->id = str_dup(j->arena, id);
    j->name = str_dup(j->arena, name);
    j->config = json_copy(j->arena, config);
    j->stop = cancel_new();
    j->updates = topic_new(64);
    set_last_error(j, first_error);

    Offline *o = xmalloc(sizeof *o);
    o->job = j;
    o->base.ops = &offline_ops;
    atomic_init(&o->base.refs, 1);
    o->base.updates = j->updates;
    Str driver_id = str_dup(j->arena, driver->id);
    o->base.info =
        (DeviceInfo){.id = j->id, .kind = DEVICE_PRINTER, .driver = driver_id, .name = j->name, .model = driver_id};
    PrinterProfile profile = {};
    if (driver->static_profile && driver->static_profile(driver, a, &profile))
        type_copy(j->arena, &T_PRINTER_PROFILE, &o->base.profile, &profile);
    else
        o->base.profile = (PrinterProfile){.preset_family = driver_id};
    *job_out = j;
    return &o->base;
}

// A config without a [devices.config] table reaches the driver as an empty object, so that fields can always be read.
static Json normalized(const Json *config) { return config && config->type != J_NULL ? *config : json_obj(); }

void devices_load(Devices *d, Arena *a, const DeviceConfigList *configs, LoadReport *out) {
    *out = (LoadReport){};
    list_for(const DeviceConfig, cfg, configs) {
        Str name = str_is_some(cfg->name) ? cfg->name : cfg->id;
        Err err = {};
        Driver *driver = find_driver(d, a, cfg->driver, &err);
        if (driver && contains(d, cfg->id)) {
            fail(a, &err, DEVICE_REFUSED, "device %.*s is listed twice", STR_ARG(cfg->id));
            driver = nullptr;
        }
        if (driver) {
            Json config = normalized(&cfg->config);
            Printer *p = driver->connect(driver, a, cfg->id, name, &config, &err);
            if (p) {
                DeviceInfo info = {};
                type_copy(a, &T_DEVICE_INFO, &info, &p->info);
                if (insert(d, a, p, nullptr, &err)) {
                    list_push(a, &out->online, info);
                    continue;
                }
            } else {
                Str why = device_error_text(a, &err);
                log_warn("device unreachable at startup; will keep retrying device=%.*s error=%.*s", STR_ARG(cfg->id),
                         STR_ARG(why));
                Job *job;
                p = offline_printer(d, a, driver, cfg->id, name, &config, why, &job);
                bool added = insert(d, a, p, job, &err);
                if (added) {
                    strmap_set(a, &out->offline, str_dup(a, cfg->id), why);
                    continue;
                }
            }
        }
        Str why = device_error_text(a, &err);
        log_error("device config rejected device=%.*s error=%.*s", STR_ARG(cfg->id), STR_ARG(why));
        strmap_set(a, &out->rejected, str_dup(a, cfg->id), why);
    }
}

bool devices_add_device(Devices *d, Arena *a, DeviceId id, Str driver_id, Str name, const Json *config, DeviceInfo *out,
                        Err *err) {
    if (!str_is_some(id)) id = id_new(a, DEVICE_PREFIX);
    Driver *driver = find_driver(d, a, driver_id, err);
    if (!driver) return false;
    if (contains(d, id)) return fail(a, err, DEVICE_REFUSED, "device %.*s already exists", STR_ARG(id));
    Json given = normalized(config);
    Printer *p = driver->connect(driver, a, id, name, &given, err);
    if (!p) return false;
    DeviceInfo info = {};
    type_copy(a, &T_DEVICE_INFO, &info, &p->info);
    if (!insert(d, a, p, nullptr, err)) return false;
    if (out) *out = info;
    return true;
}

void devices_add(Devices *d, Printer *p) {
    Arena *a = arena_new();
    Err err = {};
    if (!insert(d, a, p, nullptr, &err)) log_error("device not added: %.*s", STR_ARG(err.msg));
    arena_free(a);
}

bool devices_remove(Devices *d, Str id) {
    lock(&d->mutex);
    Entry *found = find_entry(d, id);
    Entry entry = {};
    if (found) {
        entry = *found;
        list_remove(&d->entries, (size_t)(found - d->entries.items));
    }
    unlock(&d->mutex);
    if (!entry.current) return false;
    if (entry.job) {
        // A device that never answered is not tried again, even while someone still holds its offline printer. A
        // connected one keeps passing its updates to whoever holds it.
        lock(&entry.job->mutex);
        if (!entry.job->inner) cancel_fire(entry.job->stop);
        unlock(&entry.job->mutex);
    }
    printer_unref(entry.current);
    printer_unref(entry.offline);
    return true;
}

Printer *devices_get(Devices *d, Str id) {
    lock(&d->mutex);
    Entry *e = find_entry(d, id);
    Printer *p = e ? printer_ref(e->current) : nullptr;
    unlock(&d->mutex);
    return p;
}

void devices_list(Devices *d, Arena *a, PrinterRefs *out) {
    *out = (PrinterRefs){};
    lock(&d->mutex);
    list_for(Entry, e, &d->entries) list_push(a, out, printer_ref(e->current));
    unlock(&d->mutex);
}

void printer_refs_free(PrinterRefs *r) {
    list_for(Printer *, p, r) printer_unref(*p);
    r->len = 0;
}
