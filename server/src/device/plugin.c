// Plugin drivers: rare printers are added by running an external program that speaks the JSON-lines protocol of
// docs/device-plugin-protocol.md.
//
// Each device has a supervisor thread that restarts its process. A device's `mutex` guards `conn`, the live process;
// everything else in it is fixed after connecting. No lock is held during a call: a call takes its own reference.
#include "base/hash.h"
#include "device/internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <unistd.h>

#define COMPONENT "device::plugin"
#define STABLE_AFTER_MS 30000 // only a process that stayed up this long resets the restart backoff

PluginConfig plugin_config_default(void) {
    return (PluginConfig){.call_timeout_ms = 15000,
                          .upload_timeout_ms = 300000,
                          .restart_backoff_ms = 1000,
                          .restart_backoff_max_ms = 30000,
                          .inline_upload_max_bytes = 256 * 1024};
}

bool plugin_config_check(Arena *a, const PluginConfig *c, Err *err) {
    if (str_trim(c->id).len == 0) return fail(a, err, DEVICE_OTHER, "plugin id is empty");
    if (c->command.len == 0 || str_trim(c->command.items[0]).len == 0)
        return fail(a, err, DEVICE_OTHER, "plugin %.*s: command is empty", STR_ARG(c->id));
    return true;
}

// The driver's config, shared with its devices, which may outlive it. Never changes.
typedef struct Plugin {
    atomic_int refs;
    Arena *arena;
    PluginConfig config;
} Plugin;

static void plugin_unref(Plugin *p) {
    if (atomic_fetch_sub(&p->refs, 1) != 1) return;
    arena_free(p->arena);
    free(p);
}

typedef struct PluginDevice {
    Printer base;
    Plugin *plugin;
    Arena *arena;
    Json config; // the device's
    Mutex mutex;
    Conn *conn; // null while the supervisor waits to restart it
    Cancel *stop;
    Thread *supervisor;
} PluginDevice;

static void on_event(void *ctx, DeviceStatus *status) {
    PluginDevice *d = ctx;
    status->device_id = d->base.info.id;
    printer_send_update(&d->base, status);
}

static DeviceStatus offline(PluginDevice *d, Arena *a, Str why) {
    DeviceStatus s = status_offline(str_dup(a, d->base.info.id));
    s.message = str_dup(a, why);
    return s;
}

typedef struct WireInfo {
    Str model;
    OptU32 protocol;
} WireInfo;
static const Field wire_info_fields[] = {
    FIELD(WireInfo, model, T_STR),
    FIELD_F(WireInfo, protocol, T_OPT_U32, F_DEFAULT),
    FIELDS_END,
};
static const Type T_WIRE_INFO = TYPE_STRUCT(WireInfo, wire_info_fields);

// Starts a process and performs the `info` handshake, which hands the plugin its device's config.
static Conn *handshake(PluginDevice *d, Arena *a, Cancel *abort, Str *model, Err *err) {
    const PluginConfig *config = &d->plugin->config;
    Conn *c = conn_spawn(a, config, on_event, d, abort, err);
    if (!c) return nullptr;
    Json params = json_obj();
    json_set(a, &params, "protocol", json_from_u64(PLUGIN_PROTOCOL_VERSION));
    json_set(a, &params, "device_id", json_from_str(d->base.info.id));
    json_set(a, &params, "name", json_from_str(d->base.info.name));
    json_set(a, &params, "config", d->config);
    Json result;
    WireInfo info = {};
    Err bad = {};
    if (!conn_call(c, a, "info", params, config->call_timeout_ms, nullptr, &result, err)) goto failed;
    if (!type_read(a, &T_WIRE_INFO, &result, &info, &bad)) {
        fail(a, err, DEVICE_OTHER, "plugin sent a bad `info` result: %.*s", STR_ARG(bad.msg));
        goto failed;
    }
    if (info.protocol.has && info.protocol.v > PLUGIN_PROTOCOL_VERSION) {
        fail(a, err, DEVICE_REFUSED, "plugin speaks protocol %u but this server speaks %u", info.protocol.v,
             PLUGIN_PROTOCOL_VERSION);
        goto failed;
    }
    if (model) *model = info.model;
    return c;
failed:
    conn_unref(c);
    return nullptr;
}

static bool fetch_status(PluginDevice *d, Conn *c, Arena *a, DeviceStatus *out, Err *err) {
    Json result;
    if (!conn_call(c, a, "status", json_obj(), d->plugin->config.call_timeout_ms, nullptr, &result, err)) return false;
    Err bad = {};
    if (!plugin_read_status(a, &result, out, &bad))
        return fail(a, err, DEVICE_OTHER, "plugin sent a bad status: %.*s", STR_ARG(bad.msg));
    out->device_id = str_dup(a, d->base.info.id);
    return true;
}

static void set_conn(PluginDevice *d, Conn *c) {
    lock(&d->mutex);
    Conn *old = d->conn;
    d->conn = c;
    unlock(&d->mutex);
    conn_unref(old);
}

// The live process with a reference of its own, or null.
static Conn *live_conn(PluginDevice *d) {
    lock(&d->mutex);
    Conn *c = d->conn && !conn_is_closed(d->conn) ? conn_ref(d->conn) : nullptr;
    unlock(&d->mutex);
    return c;
}

// Keeps the plugin running: when it dies, report the device offline and restart it with backoff.
static void supervise(void *arg) {
    PluginDevice *d = arg;
    const PluginConfig *config = &d->plugin->config;
    uint64_t initial = MAX(config->restart_backoff_ms, 1);
    uint64_t max = MAX(config->restart_backoff_max_ms, initial);
    uint64_t backoff = initial;
    int64_t up_since = mono_ms();
    Arena *a = arena_new();
    for (;;) {
        arena_reset(a);
        lock(&d->mutex);
        Conn *current = d->conn;
        unlock(&d->mutex); // only this thread replaces it
        if (current) {
            while (!conn_is_closed(current) && !cancel_fired(d->stop)) {
                struct pollfd fds[2] = {{.fd = conn_closed_fd(current), .events = POLLIN},
                                        {.fd = cancel_fd(d->stop), .events = POLLIN}};
                poll(fds, 2, -1);
            }
            if (cancel_fired(d->stop)) break;
            set_conn(d, nullptr);
            if (mono_ms() - up_since >= STABLE_AFTER_MS) backoff = initial;
            log_warn("plugin died; restarting device=%.*s plugin=%.*s", STR_ARG(d->base.info.id), STR_ARG(config->id));
            DeviceStatus s = offline(d, a, S("plugin process exited"));
            printer_send_update(&d->base, &s);
        }
        if (cancel_wait(d->stop, (int64_t)MIN(backoff, (uint64_t)INT64_MAX / 4))) break;
        backoff = backoff > max / 2 ? max : backoff * 2;

        Err err = {};
        Conn *c = handshake(d, a, d->stop, nullptr, &err);
        if (!c) {
            Str why = device_error_text(a, &err);
            log_warn("plugin restart failed device=%.*s plugin=%.*s error=%.*s", STR_ARG(d->base.info.id),
                     STR_ARG(config->id), STR_ARG(why));
            continue;
        }
        up_since = mono_ms();
        set_conn(d, c);
        log_info("plugin restarted device=%.*s plugin=%.*s", STR_ARG(d->base.info.id), STR_ARG(config->id));
        // Tell listeners where the printer stands now (best effort). Still abortable: it may take a while.
        DeviceStatus s;
        if (fetch_status(d, c, a, &s, &err)) printer_send_update(&d->base, &s);
        conn_handshake_done(c);
    }
    arena_free(a);
}

static bool plugin_status(Printer *p, Arena *a, DeviceStatus *out, Err *err) {
    PluginDevice *d = (PluginDevice *)p;
    Conn *c = live_conn(d);
    if (!c) {
        *out = offline(d, a, S("plugin is not running"));
        return true;
    }
    Err failed = {};
    bool ok = fetch_status(d, c, a, out, &failed);
    conn_unref(c);
    if (ok) return true;
    if (failed.kind == DEVICE_UNREACHABLE) {
        *out = offline(d, a, failed.msg);
        return true;
    }
    if (err) *err = failed;
    return false;
}

static bool command(PluginDevice *d, Arena *a, const char *method, Json params, uint64_t timeout_ms, Cancel *cancel,
                    Err *err) {
    Conn *c = live_conn(d);
    if (!c) return fail(a, err, DEVICE_UNREACHABLE, "plugin is not running (restarting)");
    Json result;
    bool ok = conn_call(c, a, method, params, timeout_ms, cancel, &result, err);
    conn_unref(c);
    return ok;
}

// A string as Rust's {:?} shows it, as far as file names need it.
static Str quoted(Arena *a, Str s) {
    Buf b = {};
    buf_char(&b, '"');
    for (size_t pos = 0; pos < s.len;) {
        uint32_t c = utf8_next(s, &pos);
        bool hidden = c < 0x20 || (c >= 0x7f && c <= 0xa0) || c == 0xad || (c >= 0x200b && c <= 0x200f) ||
                      (c >= 0x2028 && c <= 0x202f) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff;
        if (c == '"' || c == '\\')
            buf_fmt(&b, "\\%c", (int)c);
        else if (c == 0)
            buf_str(&b, S("\\0"));
        else if (c == '\t')
            buf_str(&b, S("\\t"));
        else if (c == '\n')
            buf_str(&b, S("\\n"));
        else if (c == '\r')
            buf_str(&b, S("\\r"));
        else if (hidden)
            buf_fmt(&b, "\\u{%x}", c);
        else {
            char bytes[4];
            size_t n = utf8_encode(c, bytes);
            buf_add(&b, bytes, n);
        }
    }
    buf_char(&b, '"');
    return buf_take(&b, a);
}

static bool check_name(Arena *a, Str name, Err *err) {
    bool bad = name.len == 0 || str_eq(name, S(".."));
    for (size_t pos = 0; pos < name.len && !bad;) {
        uint32_t c = utf8_next(name, &pos);
        bad = c == '/' || c == '\\' || c < 0x20 || (c >= 0x7f && c < 0xa0);
    }
    if (!bad) return true;
    Str shown = quoted(a, name);
    return fail(a, err, DEVICE_REFUSED, "file name %.*s is not a plain file name", STR_ARG(shown));
}

// Writes the upload to a new file only we can read. Returns its path.
static bool temp_file(Arena *a, Str data, Str *path, Err *err) {
    Str dir = env_get("TMPDIR");
    if (!str_is_some(dir) || dir.len == 0) dir = S("/tmp");
    char *name = str_c(a, path_join(a, dir, S("physical-upload-XXXXXX")));
    int fd = mkostemp(name, O_CLOEXEC);
    if (fd < 0) {
        Str os = os_error(a, errno);
        return fail(a, err, DEVICE_OTHER, "cannot create temp file: %.*s", STR_ARG(os));
    }
    int errnum = 0;
    for (size_t done = 0; done < data.len && !errnum;) {
        ssize_t n = write(fd, data.ptr + done, data.len - done);
        if (n >= 0)
            done += (size_t)n;
        else if (errno != EINTR)
            errnum = errno;
    }
    if (close(fd) != 0 && !errnum) errnum = errno;
    *path = str_from(name);
    if (!errnum && utf8_valid(*path)) return true;
    unlink(name);
    if (!errnum) return fail(a, err, DEVICE_OTHER, "temp path is not UTF-8");
    Str os = os_error(a, errnum);
    return fail(a, err, DEVICE_OTHER, "cannot write temp file: %.*s", STR_ARG(os));
}

static bool plugin_upload(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) {
    PluginDevice *d = (PluginDevice *)p;
    const PluginConfig *config = &d->plugin->config;
    if (!check_name(a, file_name, err)) return false;
    Json params = json_obj();
    json_set(a, &params, "file_name", json_from_str(file_name));
    json_set(a, &params, "size", json_from_u64(data.len));
    Str path = STR_NONE;
    if (data.len <= config->inline_upload_max_bytes) {
        Str b64 = base64_encode(a, data);
        json_set(a, &params, "data_b64", json_from_str(b64));
    } else {
        if (!temp_file(a, data, &path, err)) return false;
        json_set(a, &params, "path", json_from_str(path));
    }
    bool ok = command(d, a, "upload", params, config->upload_timeout_ms, cancel, err);
    if (str_is_some(path)) unlink(path.ptr);
    return ok;
}

static bool plugin_start(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err) {
    PluginDevice *d = (PluginDevice *)p;
    if (!check_name(a, file_name, err)) return false;
    Json params = json_obj();
    json_set(a, &params, "file_name", json_from_str(file_name));
    json_set(a, &params, "level_bed", json_from_bool(opts.level_bed)); // time_lapse is not forwarded
    return command(d, a, "start", params, d->plugin->config.call_timeout_ms, nullptr, err);
}

static bool simple(Printer *p, Arena *a, const char *method, Err *err) {
    PluginDevice *d = (PluginDevice *)p;
    return command(d, a, method, json_obj(), d->plugin->config.call_timeout_ms, nullptr, err);
}
static bool plugin_pause(Printer *p, Arena *a, Err *err) { return simple(p, a, "pause", err); }
static bool plugin_resume(Printer *p, Arena *a, Err *err) { return simple(p, a, "resume", err); }
static bool plugin_stop(Printer *p, Arena *a, Err *err) { return simple(p, a, "stop", err); }

static void device_free(PluginDevice *d) {
    cancel_fire(d->stop);
    thread_join(d->supervisor);
    conn_unref(d->conn); // joins the reading thread, the last one that sends updates
    topic_free(d->base.updates);
    cancel_unref(d->stop);
    pthread_mutex_destroy(&d->mutex);
    plugin_unref(d->plugin);
    arena_free(d->arena);
    free(d);
}

static void plugin_free(Printer *p) { device_free((PluginDevice *)p); }

static const PrinterOps plugin_ops = {.status = plugin_status,
                                      .upload = plugin_upload,
                                      .start = plugin_start,
                                      .pause = plugin_pause,
                                      .resume = plugin_resume,
                                      .stop = plugin_stop,
                                      .free = plugin_free};

typedef struct PluginDriver {
    Driver base;
    Plugin *plugin;
} PluginDriver;

static Printer *plugin_connect(Driver *driver, Arena *a, DeviceId id, Str name, const Json *config, Err *err) {
    Plugin *plugin = ((PluginDriver *)driver)->plugin;
    PluginDevice *d = xmalloc(sizeof *d);
    d->base.ops = &plugin_ops;
    atomic_init(&d->base.refs, 1);
    d->base.updates = topic_new(64);
    d->plugin = plugin;
    atomic_fetch_add(&plugin->refs, 1);
    d->arena = arena_new();
    d->config = json_copy(d->arena, config);
    d->base.info = (DeviceInfo){.id = str_dup(d->arena, id),
                                .kind = DEVICE_PRINTER,
                                .driver = str_dup(d->arena, plugin->config.id),
                                .name = str_dup(d->arena, name),
                                .model = S("")};
    mutex_init(&d->mutex);
    d->stop = cancel_new();

    Str model;
    Conn *c = handshake(d, a, device_connect_abort, &model, err);
    if (!c) goto failed;
    d->conn = c;
    Json result;
    if (!conn_call(c, a, "profile", json_obj(), plugin->config.call_timeout_ms, nullptr, &result, err)) goto failed;
    PrinterProfile profile = {};
    Err bad = {};
    if (!type_read(a, &T_PRINTER_PROFILE, &result, &profile, &bad)) {
        fail(a, err, DEVICE_OTHER, "plugin sent a bad profile: %.*s", STR_ARG(bad.msg));
        goto failed;
    }
    profile.time_lapse = false; // the protocol has no call to fetch one
    type_copy(d->arena, &T_PRINTER_PROFILE, &d->base.profile, &profile);
    d->base.info.model = str_dup(d->arena, model);
    conn_handshake_done(c);
    d->supervisor = thread_start("supervisor", supervise, d);
    return &d->base;
failed:
    device_free(d);
    return nullptr;
}

static void driver_free(Driver *driver) {
    PluginDriver *d = (PluginDriver *)driver;
    plugin_unref(d->plugin);
    free(d);
}

Driver *plugin_driver_new(Arena *a, const PluginConfig *config, Err *err) {
    if (!plugin_config_check(a, config, err)) return nullptr;
    Plugin *p = xmalloc(sizeof *p);
    atomic_init(&p->refs, 1);
    p->arena = arena_new();
    Arena *own = p->arena;
    p->config = *config;
    p->config.id = str_dup(own, config->id);
    p->config.working_dir = str_dup(own, config->working_dir);
    p->config.command = (StrList){};
    list_for(Str, arg, &config->command) list_push(own, &p->config.command, str_dup(own, *arg));
    p->config.env = (StrMap){};
    list_for(StrPair, pair, &config->env)
        strmap_set(own, &p->config.env, str_dup(own, pair->key), str_dup(own, pair->value));

    PluginDriver *d = xmalloc(sizeof *d);
    d->plugin = p;
    d->base = (Driver){.id = p->config.id, .connect = plugin_connect, .free = driver_free};
    return &d->base;
}
