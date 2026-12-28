// One running plugin process and its JSON-lines conversation.
//
// One thread per process reads stdout and stderr and reaps it; calls write their request themselves. `mutex` guards
// `calls`, `refusing`, `writing` and `next_id`; the write end of stdin belongs to whoever set `writing`; the other
// pipes and the process belong to the reading thread until it is joined.
#include "device/internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define COMPONENT "device::plugin"

extern char **environ;

// ---- what a line means ----------------------------------------------------------------------------------------------

typedef struct WireStatus {
    PrinterState state;
    OptF32 progress;
    OptU32 layer, total_layers, remaining_s;
    OptF32 nozzle_c, bed_c;
    Str job_file;
    OptBool job_cancelled;
    Str message;
} WireStatus;

static const Field wire_status_fields[] = {
    FIELD(WireStatus, state, T_PRINTER_STATE),
    FIELD_F(WireStatus, progress, T_OPT_F32, F_DEFAULT),
    FIELD_F(WireStatus, layer, T_OPT_U32, F_DEFAULT),
    FIELD_F(WireStatus, total_layers, T_OPT_U32, F_DEFAULT),
    FIELD_F(WireStatus, remaining_s, T_OPT_U32, F_DEFAULT),
    FIELD_F(WireStatus, nozzle_c, T_OPT_F32, F_DEFAULT),
    FIELD_F(WireStatus, bed_c, T_OPT_F32, F_DEFAULT),
    FIELD_F(WireStatus, job_file, T_OPT_STR, F_DEFAULT),
    FIELD_F(WireStatus, job_cancelled, T_OPT_BOOL, F_DEFAULT),
    FIELD_F(WireStatus, message, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_WIRE_STATUS = TYPE_STRUCT(WireStatus, wire_status_fields);

typedef struct WireError {
    Str kind, message;
} WireError;
static const Field wire_error_fields[] = {
    FIELD_F(WireError, kind, T_STR, F_DEFAULT),
    FIELD_F(WireError, message, T_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_WIRE_ERROR = TYPE_STRUCT(WireError, wire_error_fields);

bool plugin_read_status(Arena *a, const Json *v, DeviceStatus *out, Err *err) {
    WireStatus w = {};
    if (!type_read(a, &T_WIRE_STATUS, v, &w, err)) return false;
    if (w.progress.has) w.progress.v = w.progress.v < 0 ? 0 : w.progress.v > 1 ? 1 : w.progress.v;
    *out = (DeviceStatus){.state = w.state,
                          .ts = now_ms(),
                          .progress = w.progress,
                          .layer = w.layer,
                          .total_layers = w.total_layers,
                          .remaining_s = w.remaining_s,
                          .nozzle_c = w.nozzle_c,
                          .bed_c = w.bed_c,
                          .job_file = w.job_file,
                          .job_cancelled = w.job_cancelled.has && w.job_cancelled.v,
                          .message = w.message};
    return true;
}

static void bad_line(PluginLine *out, Str why) {
    out->kind = LINE_BAD;
    out->why = why;
}

void plugin_parse_line(Arena *a, Str line, PluginLine *out) {
    *out = (PluginLine){};
    Json v;
    Err err = {};
    if (!json_parse(a, line, &v, &err)) {
        bad_line(out, str_fmt(a, "not JSON: %.*s", STR_ARG(err.msg)));
        return;
    }
    if (v.type != J_OBJ) {
        bad_line(out, S("not a JSON object"));
        return;
    }
    const Json *event = json_get(&v, "event");
    if (event) {
        if (!str_eq(json_str(event), S("status"))) {
            out->kind = LINE_IGNORED;
            return;
        }
        const Json *status = json_get(&v, "status");
        if (!status)
            bad_line(out, S("status event without `status`"));
        else if (!plugin_read_status(a, status, &out->status, &err))
            bad_line(out, str_fmt(a, "bad status event: %.*s", STR_ARG(err.msg)));
        else
            out->kind = LINE_STATUS;
        return;
    }
    // `1.0` and `"1"` are not ids.
    const Json *id = json_get(&v, "id");
    if (json_is(id, J_INT) && id->i >= 0)
        out->id = (uint64_t)id->i;
    else if (json_is(id, J_UINT))
        out->id = id->u;
    else {
        bad_line(out, S("neither an event nor a response with a numeric `id`"));
        return;
    }
    out->kind = LINE_RESPONSE;
    out->ok = json_bool(json_get(&v, "ok"), false);
    if (out->ok) {
        const Json *result = json_get(&v, "result");
        out->result = result ? *result : json_null();
        return;
    }
    const Json *error = json_get(&v, "error");
    WireError w = {S(""), S("")};
    if (!error || !type_read(a, &T_WIRE_ERROR, error, &w, &err)) w = (WireError){S("other"), S("")};
    out->error_kind = str_eq(w.kind, S("unreachable"))   ? DEVICE_UNREACHABLE
                      : str_eq(w.kind, S("refused"))     ? DEVICE_REFUSED
                      : str_eq(w.kind, S("unsupported")) ? DEVICE_UNSUPPORTED
                                                         : DEVICE_OTHER;
    out->error_message = w.message.len ? w.message : S("plugin reported an error");
}

// ---- the process ----------------------------------------------------------------------------------------------------

typedef struct Call {
    uint64_t id;
    struct Call *next;
    bool done;
    const char *closed_why; // set when the process is gone instead of an answer
    Arena *arena;           // holds `line`; the caller frees it
    PluginLine line;
} Call;

struct Conn {
    atomic_int refs;
    Mutex mutex;
    Cond changed;
    Call *calls;
    bool refusing; // the process is going: nothing may wait for an answer that can never come
    bool writing;
    uint64_t next_id;
    Proc proc;
    Cancel *kill, *closed;
    Cancel *abort;
    atomic_bool handshaking;
    Arena *arena;
    Str name;
    ConnEvent on_event;
    void *ctx;
    Thread *reader;
};

static void close_calls(Conn *c, const char *why) {
    lock(&c->mutex);
    c->refusing = true;
    for (Call *call = c->calls; call; call = call->next) {
        call->done = true;
        call->closed_why = why;
    }
    c->calls = nullptr;
    cond_wake(&c->changed);
    unlock(&c->mutex);
}

static void unlink_call(Conn *c, const Call *call) {
    for (Call **at = &c->calls; *at; at = &(*at)->next)
        if (*at == call) {
            *at = call->next;
            return;
        }
}

static void take_line(Conn *c, Str line) {
    if (str_trim(line).len == 0) return;
    Arena *a = arena_new();
    PluginLine parsed;
    plugin_parse_line(a, line, &parsed);
    if (parsed.kind == LINE_STATUS) {
        c->on_event(c->ctx, &parsed.status);
    } else if (parsed.kind == LINE_BAD) {
        log_warn("ignoring plugin stdout line plugin=%.*s why=%.*s line=%.*s", STR_ARG(c->name), STR_ARG(parsed.why),
                 (int)MIN(line.len, 2000), line.ptr);
    } else if (parsed.kind == LINE_RESPONSE) {
        lock(&c->mutex);
        for (Call *call = c->calls; call; call = call->next)
            if (call->id == parsed.id) {
                unlink_call(c, call);
                call->line = parsed;
                call->arena = a;
                call->done = true;
                a = nullptr;
                cond_wake(&c->changed);
                break;
            }
        unlock(&c->mutex);
    }
    arena_free(a);
}

// What a pipe has given so far. `scanned` bytes of it hold no line end, so a long line is searched only once.
typedef struct Lines {
    Buf buf;
    size_t scanned;
} Lines;

typedef enum ReadResult { READ_MORE, READ_EMPTY, READ_END } ReadResult;

// Reads one chunk and hands out the complete lines. READ_END: the pipe is finished, or (stdout) not UTF-8.
static ReadResult read_lines(Conn *c, int fd, Lines *l, bool is_stdout) {
    buf_reserve(&l->buf, 65536);
    ssize_t n = read(fd, l->buf.ptr + l->buf.len, l->buf.cap - l->buf.len);
    if (n < 0) return errno == EAGAIN || errno == EINTR ? READ_EMPTY : READ_END;
    l->buf.len += (size_t)n;
    size_t start = 0;
    for (;;) {
        const char *nl =
            l->buf.len > l->scanned ? memchr(l->buf.ptr + l->scanned, '\n', l->buf.len - l->scanned) : nullptr;
        size_t end = nl ? (size_t)(nl - l->buf.ptr) : l->buf.len;
        // A last line without a line end counts when the pipe ends.
        if (!nl && (n != 0 || end == start)) break;
        Str line = {l->buf.ptr + start, end - start};
        if (nl && line.len && line.ptr[line.len - 1] == '\r') line.len--;
        if (!is_stdout) {
            log_debug("plugin=%.*s %.*s", STR_ARG(c->name), (int)MIN(line.len, 4000), line.ptr);
        } else if (!utf8_valid(line)) {
            log_warn("plugin stdout failed plugin=%.*s error=stream did not contain valid UTF-8", STR_ARG(c->name));
            return READ_END;
        } else {
            take_line(c, line);
        }
        start = l->scanned = nl ? end + 1 : end;
        if (!nl) break;
    }
    if (start) {
        memmove(l->buf.ptr, l->buf.ptr + start, l->buf.len - start);
        l->buf.len -= start;
    }
    l->scanned = l->buf.len;
    return n ? READ_MORE : READ_END;
}

static void read_process(void *arg) {
    Conn *c = arg;
    Lines out = {}, errs = {};
    int out_fd = c->proc.out, err_fd = c->proc.err;
    int pidfd = (int)syscall(SYS_pidfd_open, c->proc.pid, 0);
    int kill_fd = cancel_fd(c->kill), abort_fd = cancel_fd(c->abort);
    const char *why = "plugin closed its output";
    for (;;) {
        struct pollfd fds[5] = {{.fd = out_fd, .events = POLLIN},
                                {.fd = err_fd, .events = POLLIN},
                                {.fd = pidfd, .events = POLLIN},
                                {.fd = kill_fd, .events = POLLIN},
                                {.fd = abort_fd, .events = POLLIN}};
        // Without a pidfd (no descriptors left) look again every few milliseconds.
        if (poll(fds, 5, pidfd < 0 ? 10 : -1) < 0) continue;
        if (fds[1].revents && read_lines(c, err_fd, &errs, false) == READ_END) err_fd = -1;
        if (fds[0].revents && read_lines(c, out_fd, &out, true) == READ_END) break;
        bool kill_it = fds[3].revents != 0;
        if (fds[4].revents) {
            kill_it |= atomic_load(&c->handshaking);
            abort_fd = -1; // it stays readable
        }
        if (kill_it) {
            proc_signal(&c->proc, SIGKILL);
            kill_fd = -1;
        }
        if (fds[2].revents || (pidfd < 0 && proc_wait(&c->proc, 0, nullptr))) {
            // It has ended. What it wrote is still in the pipe; something it started may hold the pipe open.
            ReadResult r = READ_MORE;
            for (int i = 0; i < 4096 && r == READ_MORE; i++) r = read_lines(c, out_fd, &out, true);
            if (r != READ_END) why = "plugin process exited";
            break;
        }
    }
    close_calls(c, why);
    // Signalled before it is reaped: the group's number cannot be given to anything else until then.
    proc_signal(&c->proc, SIGKILL);
    proc_wait(&c->proc, -1, nullptr);
    for (int i = 0; i < 64 && err_fd >= 0; i++)
        if (read_lines(c, err_fd, &errs, false) != READ_MORE) break;
    if (pidfd >= 0) close(pidfd);
    buf_free(&out.buf);
    buf_free(&errs.buf);
    cancel_fire(c->closed);
}

// The server's environment with the plugin's variables added.
static StrMap *environment(Arena *a, const StrMap *add) {
    StrMap *env = NEW(a, StrMap);
    for (char **e = environ; *e; e++) {
        Str key, value;
        if (str_cut(str_from(*e), S("="), &key, &value)) strmap_set(a, env, key, value);
    }
    list_for(StrPair, pair, add) strmap_set(a, env, pair->key, pair->value);
    return env;
}

Conn *conn_spawn(Arena *a, const PluginConfig *config, ConnEvent on_event, void *ctx, Cancel *abort, Err *err) {
    ProcSpec spec = {.argv = config->command,
                     .cwd = config->working_dir,
                     .env = config->env.len ? environment(a, &config->env) : nullptr,
                     .in = FD_PIPE,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true,
                     .die_with_parent = true};
    Proc proc;
    Err started = {};
    if (!proc_start(a, &spec, &proc, &started)) {
        Str program = config->command.items[0], os = os_error(a, started.kind);
        fail(a, err, DEVICE_UNREACHABLE, "cannot start plugin %.*s: %.*s", STR_ARG(program), STR_ARG(os));
        return nullptr;
    }
    fcntl(proc.in, F_SETFL, O_NONBLOCK);
    fcntl(proc.out, F_SETFL, O_NONBLOCK);
    fcntl(proc.err, F_SETFL, O_NONBLOCK);

    Conn *c = xmalloc(sizeof *c);
    atomic_init(&c->refs, 1);
    mutex_init(&c->mutex);
    cond_init(&c->changed);
    c->proc = proc;
    c->kill = cancel_new();
    c->closed = cancel_new();
    c->abort = cancel_ref(abort);
    atomic_init(&c->handshaking, true);
    c->arena = arena_new();
    c->name = str_dup(c->arena, config->command.items[0]);
    c->on_event = on_event;
    c->ctx = ctx;
    c->reader = thread_start("plugin", read_process, c);
    return c;
}

void conn_handshake_done(Conn *c) { atomic_store(&c->handshaking, false); }

Conn *conn_ref(Conn *c) {
    atomic_fetch_add(&c->refs, 1);
    return c;
}

void conn_unref(Conn *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    cancel_fire(c->kill);
    thread_join(c->reader);
    proc_close(&c->proc);
    cancel_unref(c->kill);
    cancel_unref(c->closed);
    cancel_unref(c->abort);
    pthread_cond_destroy(&c->changed);
    pthread_mutex_destroy(&c->mutex);
    arena_free(c->arena);
    free(c);
}

bool conn_is_closed(const Conn *c) { return cancel_fired(c->closed); }

int conn_closed_fd(const Conn *c) { return cancel_fd(c->closed); }

// ---- calls ----------------------------------------------------------------------------------------------------------

typedef enum Sent { SENT, SEND_TIMEOUT, SEND_CANCELLED, SEND_FAILED } Sent;

// Writes without letting a plugin that stopped reading end the server with SIGPIPE.
static ssize_t write_pipe(int fd, const char *data, size_t len) {
    sigset_t pipe_only, old, pending;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_only, &old);
    sigpending(&pending);
    bool was_pending = sigismember(&pending, SIGPIPE);
    ssize_t n = write(fd, data, len);
    int e = errno;
    if (n < 0 && e == EPIPE && !was_pending) {
        struct timespec none = {};
        while (sigtimedwait(&pipe_only, nullptr, &none) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    errno = e;
    return n;
}

// Takes the turn to write, then writes all of `line`. *errnum is set for SEND_FAILED, *partly when some of the line
// went out before giving up.
static Sent send_line(Conn *c, Str line, int64_t deadline, Cancel *cancel, int *errnum, bool *partly) {
    lock(&c->mutex);
    while (c->writing) {
        int64_t left = deadline - mono_ms();
        if (left <= 0 || cancel_fired(cancel)) {
            unlock(&c->mutex);
            return left <= 0 ? SEND_TIMEOUT : SEND_CANCELLED;
        }
        cond_wait_ms(&c->changed, &c->mutex, cancel ? MIN(left, 20) : left);
    }
    c->writing = true;
    unlock(&c->mutex);

    Sent sent = SENT;
    size_t done = 0;
    while (done < line.len) {
        int64_t left = deadline - mono_ms();
        if (cancel_fired(cancel)) {
            sent = SEND_CANCELLED;
            break;
        }
        if (left <= 0) {
            sent = SEND_TIMEOUT;
            break;
        }
        ssize_t n = write_pipe(c->proc.in, line.ptr + done, line.len - done);
        if (n >= 0) {
            done += (size_t)n;
        } else if (errno == EAGAIN) {
            struct pollfd fds[2] = {{.fd = c->proc.in, .events = POLLOUT}, {.fd = cancel_fd(cancel), .events = POLLIN}};
            poll(fds, 2, (int)MIN(left, INT32_MAX));
        } else if (errno != EINTR) {
            *errnum = errno;
            sent = SEND_FAILED;
            break;
        }
    }
    *partly = done > 0 && done < line.len;

    lock(&c->mutex);
    c->writing = false;
    cond_wake(&c->changed);
    unlock(&c->mutex);
    return sent;
}

// As Rust prints a Duration: "700ms", "15s", "1.5s".
static Str duration_text(Arena *a, uint64_t ms) {
    if (ms == 0) return S("0ns");
    if (ms < 1000) return str_fmt(a, "%llums", (unsigned long long)ms);
    char fraction[8] = "";
    if (ms % 1000) {
        snprintf(fraction, sizeof fraction, ".%03u", (unsigned)(ms % 1000));
        for (size_t n = strlen(fraction); fraction[n - 1] == '0'; n--) fraction[n - 1] = '\0';
    }
    return str_fmt(a, "%llu%ss", (unsigned long long)(ms / 1000), fraction);
}

bool conn_call(Conn *c, Arena *a, const char *method, Json params, uint64_t timeout_ms, Cancel *cancel, Json *result,
               Err *err) {
    int64_t deadline = mono_ms() + (int64_t)MIN(timeout_ms, (uint64_t)INT64_MAX / 4);
    Call call = {};
    lock(&c->mutex);
    if (c->refusing) {
        unlock(&c->mutex);
        return fail(a, err, DEVICE_UNREACHABLE, "plugin is not running");
    }
    call.id = ++c->next_id;
    call.next = c->calls;
    c->calls = &call;
    unlock(&c->mutex);

    Json request = json_obj();
    json_set(a, &request, "id", json_from_u64(call.id));
    json_set(a, &request, "method", json_lit(method));
    json_set(a, &request, "params", params);
    Str text = json_text(a, &request);
    Buf line = {};
    buf_str(&line, text);
    buf_char(&line, '\n');

    int errnum = 0;
    bool partly = false;
    Sent sent = send_line(c, buf_view(&line), deadline, cancel, &errnum, &partly);
    buf_free(&line);

    lock(&c->mutex);
    while (sent == SENT && !call.done) {
        int64_t left = deadline - mono_ms();
        if (cancel_fired(cancel))
            sent = SEND_CANCELLED;
        else if (left <= 0)
            sent = SEND_TIMEOUT;
        else
            cond_wait_ms(&c->changed, &c->mutex, cancel ? MIN(left, 20) : left);
    }
    if (!call.done) unlink_call(c, &call);
    unlock(&c->mutex);

    bool ok = false;
    switch (sent) {
    case SEND_FAILED: {
        cancel_fire(c->kill);
        Str os = os_error(a, errnum);
        fail(a, err, DEVICE_UNREACHABLE, "cannot write to plugin: %.*s", STR_ARG(os));
        break;
    }
    case SEND_TIMEOUT: {
        cancel_fire(c->kill);
        Str limit = duration_text(a, timeout_ms);
        fail(a, err, DEVICE_UNREACHABLE, "plugin did not answer `%s` within %.*s; restarting it", method,
             STR_ARG(limit));
        break;
    }
    case SEND_CANCELLED:
        // Half a request leaves a stream the plugin cannot read on from.
        if (partly) cancel_fire(c->kill);
        fail(a, err, DEVICE_OTHER, "`%s` was cancelled", method);
        break;
    case SENT:
        if (call.closed_why) {
            fail(a, err, DEVICE_UNREACHABLE, "%s", call.closed_why);
        } else if (!call.line.ok) {
            fail(a, err, (int)call.line.error_kind, "%.*s", STR_ARG(call.line.error_message));
        } else {
            *result = json_copy(a, &call.line.result);
            ok = true;
        }
        break;
    }
    arena_free(call.arena);
    return ok;
}
