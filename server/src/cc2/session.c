// The MQTT session: one thread owns the connection, registers, and reconnects with backoff; net's own thread reads it.
// Everything else talks to the printer through cc2_session_call, which matches replies to requests by id.
//
// The protocol: connect, subscribe to `elegoo/<sn>/<client_id>/api_response` and
// `elegoo/<sn>/<request_id>/register_response`, publish `{"client_id","request_id"}` on `elegoo/<sn>/api_register`,
// wait for `{"error":"ok"}`, then send `{"id","method","params"}` on `elegoo/<sn>/<client_id>/api_request`.
//
// One mutex, `mu`, guards every member marked below; `changed` is signalled whenever one of them changes. Nothing that
// blocks on the network is called while it is held. The strings in `options` and the three topics are written by the
// session thread only while no connection exists, so the reading thread needs no lock for them.
#include "cc2/internal.h"

#define COMPONENT "physical_device_cc2"

typedef struct Pending {
    int64_t id;
    // Filled by the reading thread, taken over by the caller.
    Arena *reply_arena;
    Json reply;
    bool done, lost;
    struct Pending *next;
} Pending;

typedef enum Registration { REG_WAITING, REG_OK, REG_REFUSED } Registration;

struct Cc2Session {
    Arena *a; // the options' strings; the session thread's after the start
    Cc2SessionOptions o;
    Cancel *stop;
    Thread *thread;
    Str response_topic, register_reply_topic, api_register_topic;
    Arena *topics; // where the three above and request_topic live

    Mutex mu;
    Cond changed;
    // under `mu`:
    bool stopping;
    Cc2Link link;
    bool refused; // the printer itself said no, rather than being out of reach
    Buf why;      // why the link is down
    uint64_t seq; // of the link
    Mqtt *mqtt;   // non-null while the link is up
    int users;    // callers publishing on `mqtt`: it is closed only when there are none
    Str request_topic;
    int64_t last_id;
    Pending *pending;
    bool lost; // the connection of the session in progress is over
    Buf lost_reason;
    Registration registration;
    Buf registration_error;
};

static int64_t capped_ms(uint64_t ms) { return ms > (uint64_t)CC2_FOREVER_MS ? CC2_FOREVER_MS : (int64_t)ms; }

static void set_buf(Buf *b, Str text) {
    b->len = 0;
    buf_str(b, text);
}

// `0cli` + 6 hex is the format ElegooSlicer's web page uses for its client id; the request id is 16 hex.
static Str random_hex(Arena *a, size_t digits) {
    uint8_t bytes[16];
    random_bytes(bytes, sizeof bytes);
    char *out = arena_alloc(a, digits + 1);
    for (size_t i = 0; i < digits; i++) out[i] = "0123456789abcdef"[bytes[i % sizeof bytes] & 15];
    return (Str){out, digits};
}

// ---- what the reading thread does -----------------------------------------------------------------------------------

static Pending *take_pending_locked(Cc2Session *s, int64_t id) {
    for (Pending **at = &s->pending; *at; at = &(*at)->next) {
        if ((*at)->id != id) continue;
        Pending *p = *at;
        *at = p->next;
        return p;
    }
    return nullptr;
}

static void remove_pending_locked(Cc2Session *s, const Pending *p) {
    for (Pending **at = &s->pending; *at; at = &(*at)->next) {
        if (*at != p) continue;
        *at = p->next;
        return;
    }
}

// A reply is JSON with a numeric `id` that somebody waits for, and a `result`. Anything else is ignored.
static void on_response(Cc2Session *s, Str payload) {
    Arena *a = arena_new();
    Json v;
    Err err = {};
    int64_t id;
    bool parsed = json_parse(a, str_dup(a, payload), &v, &err);
    const Json *result = parsed ? json_get(&v, "result") : nullptr;
    if (result && cc2_int(json_get(&v, "id"), &id)) {
        lock(&s->mu);
        Pending *p = take_pending_locked(s, id);
        if (p) {
            p->reply_arena = a;
            p->reply = *result;
            p->done = true;
            a = nullptr;
            cond_wake(&s->changed);
        }
        unlock(&s->mu);
    }
    arena_free(a);
}

static void on_registration(Cc2Session *s, Str payload) {
    Arena *a = arena_new();
    Json v = json_null();
    Err err = {};
    if (!json_parse(a, str_dup(a, payload), &v, &err)) v = json_null();
    Str answer = json_str(json_get(&v, "error"));
    lock(&s->mu);
    if (s->registration == REG_WAITING) {
        s->registration = str_eq(answer, S("ok")) ? REG_OK : REG_REFUSED;
        set_buf(&s->registration_error, str_is_some(answer) ? answer : S("no error field"));
        cond_wake(&s->changed);
    }
    unlock(&s->mu);
    arena_free(a);
}

static void on_message(void *ctx, Str topic, Str payload) {
    Cc2Session *s = ctx;
    if (str_eq(topic, s->response_topic))
        on_response(s, payload);
    else if (str_eq(topic, s->register_reply_topic))
        on_registration(s, payload);
}

static void on_lost(void *ctx, Str reason) {
    Cc2Session *s = ctx;
    lock(&s->mu);
    s->lost = true;
    set_buf(&s->lost_reason, reason);
    cond_wake(&s->changed);
    unlock(&s->mu);
}

// ---- one connection, from dialing to its end ------------------------------------------------------------------------

typedef struct Ended {
    Str why;
    bool refused;
    bool was_up;
    Mqtt *mqtt; // to be closed
} Ended;

// The names rumqttc gave the CONNACK codes, which people have seen in the messages.
static const char *refusal_name(Str message) {
    static const struct {
        const char *ours, *name;
    } NAMES[] = {
        {"unacceptable protocol version", "RefusedProtocolVersion"},
        {"client identifier rejected", "BadClientId"},
        {"server unavailable", "ServiceUnavailable"},
        {"bad user name or password", "BadUserNamePassword"},
        {"not authorized", "NotAuthorized"},
    };
    for (size_t i = 0; i < COUNT_OF(NAMES); i++)
        if (str_eq(message, str_from(NAMES[i].ours))) return NAMES[i].name;
    return "NotAuthorized";
}

static Mqtt *dial(Cc2Session *s, Arena *a, Str client_id, Ended *ended) {
    MqttOptions o = {.host = s->o.host,
                     .port = s->o.mqtt_port,
                     .client_id = client_id,
                     .username = S("elegoo"),
                     .password = s->o.code,
                     .keep_alive_s = s->o.timings.keep_alive_s,
                     .timeout_ms = s->o.timings.mqtt_connect_ms,
                     .max_packet = 1 << 20,
                     .on_message = on_message,
                     .on_lost = on_lost,
                     .ctx = s};
    Err err = {};
    Mqtt *m = mqtt_connect(a, &o, s->stop, &err);
    if (m) return m;
    if (err.kind == NET_REFUSED) {
        ended->refused = true;
        ended->why =
            str_fmt(a, "the printer refused the MQTT login (%s): check the access code", refusal_name(err.msg));
    } else if (err.kind == NET_TIMEOUT) {
        ended->why = S("Network timeout");
    } else if (err.kind == NET_CLOSED) {
        ended->why = S("I/O: connection closed by peer");
    } else {
        Str reason = cc2_dial_reason(a, err.msg, s->o.host, s->o.mqtt_port);
        ended->why = str_fmt(a, "I/O: %.*s", STR_ARG(reason));
    }
    return nullptr;
}

static Str lost_text_locked(Cc2Session *s, Arena *a) {
    return str_fmt(a, "connection to the printer lost: %.*s", STR_ARG(buf_view(&s->lost_reason)));
}

// Subscribes, asks to be registered and waits for the answer. False with ended->why set when that did not work.
static bool enroll(Cc2Session *s, Arena *a, Mqtt *m, Str request, Ended *ended) {
    const Cc2Timings *t = &s->o.timings;
    int64_t start = mono_ms(), deadline = start + t->register_ms, grace = start + t->suback_grace_ms;
    // Register only once both subscriptions are acknowledged (or after the grace), so that the reply is not lost.
    // A lost connection shows below; a broker that does not acknowledge is registered with all the same.
    Err ignored = {};
    mqtt_subscribe(m, a, s->response_topic, 1, MAX(t->suback_grace_ms / 2, 1), &ignored);
    mqtt_subscribe(m, a, s->register_reply_topic, 1, MAX(grace - mono_ms(), 1), &ignored);
    mqtt_publish(m, a, s->api_register_topic, request, 1, t->puback_ms, &ignored);

    lock(&s->mu);
    while (s->registration == REG_WAITING && !s->lost && !s->stopping) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        cond_wait_ms(&s->changed, &s->mu, left);
    }
    bool ok = s->registration == REG_OK && !s->stopping;
    if (s->registration == REG_REFUSED) {
        Str error = buf_view(&s->registration_error);
        Buf why = {};
        buf_str(&why, S("the printer refused registration: "));
        buf_str(&why, error);
        if (str_has(error, S("many"))) buf_str(&why, S(" (close other apps connected to the printer)"));
        ended->why = buf_take(&why, a);
    } else if (!ok && s->lost) {
        ended->why = lost_text_locked(s, a);
    } else if (!ok) {
        Str limit = cc2_duration(a, (uint64_t)t->register_ms);
        ended->why = str_fmt(a, "the printer did not answer registration within %.*s", STR_ARG(limit));
    }
    unlock(&s->mu);
    return ok;
}

static void run_session(Cc2Session *s, Arena *a, Ended *ended) {
    if (!str_is_some(s->o.serial)) {
        Str found;
        Err err = {};
        if (!cc2_probe_serial(a, s->o.host, s->o.discovery_port, s->o.timings.discovery_ms, &found, &err)) {
            ended->why = err.msg;
            return;
        }
        s->o.serial = str_dup(s->a, found); // kept for later sessions
    }
    if (cc2_session_stopping(s)) return;

    Str client_id = str_fmt(a, "0cli%.*s", STR_ARG(random_hex(a, 6)));
    Str request_id = random_hex(a, 16);
    Str sn = s->o.serial;
    arena_reset(s->topics);
    s->response_topic = str_fmt(s->topics, "elegoo/%.*s/%.*s/api_response", STR_ARG(sn), STR_ARG(client_id));
    s->register_reply_topic =
        str_fmt(s->topics, "elegoo/%.*s/%.*s/register_response", STR_ARG(sn), STR_ARG(request_id));
    s->api_register_topic = str_fmt(s->topics, "elegoo/%.*s/api_register", STR_ARG(sn));
    Str request_topic = str_fmt(s->topics, "elegoo/%.*s/%.*s/api_request", STR_ARG(sn), STR_ARG(client_id));

    lock(&s->mu);
    s->lost = false;
    s->registration = REG_WAITING;
    unlock(&s->mu);

    ended->mqtt = dial(s, a, client_id, ended);
    if (!ended->mqtt) return;
    Str request =
        str_fmt(a, "{\"client_id\":\"%.*s\",\"request_id\":\"%.*s\"}", STR_ARG(client_id), STR_ARG(request_id));
    if (!enroll(s, a, ended->mqtt, request, ended)) return;

    uint32_t seed;
    random_bytes(&seed, sizeof seed);
    ended->was_up = true;
    lock(&s->mu);
    s->request_topic = request_topic;
    s->last_id = (int64_t)(seed & 0xFFFFF) + 1;
    s->mqtt = ended->mqtt;
    s->link = LINK_UP;
    s->seq++;
    cond_wake(&s->changed);
    log_info("printer link up host=%.*s", STR_ARG(s->o.host));
    while (!s->lost && !s->stopping) cond_wait_ms(&s->changed, &s->mu, -1);
    if (s->lost) ended->why = lost_text_locked(s, a);
    unlock(&s->mu);
}

// The link goes down and every request still waiting fails, in one step: nobody sees one without the other.
static void end_session(Cc2Session *s, Ended *ended) {
    lock(&s->mu);
    s->mqtt = nullptr;
    if (!s->stopping) {
        s->link = LINK_DOWN;
        s->refused = ended->refused;
        set_buf(&s->why, ended->why);
        s->seq++;
    }
    while (s->pending) {
        s->pending->lost = true;
        s->pending = s->pending->next;
    }
    cond_wake(&s->changed);
    while (s->users) cond_wait_ms(&s->changed, &s->mu, -1);
    unlock(&s->mu);
    mqtt_close(ended->mqtt);
}

static void run(void *arg) {
    Cc2Session *s = arg;
    const Cc2Timings *t = &s->o.timings;
    int64_t delay = t->backoff_initial_ms;
    Arena *a = arena_new();
    while (!cc2_session_stopping(s)) {
        arena_reset(a);
        Ended ended = {.why = S("the driver has stopped")};
        run_session(s, a, &ended);
        bool stopping = cc2_session_stopping(s);
        if (!stopping) {
            // Loud when a working link drops; quiet while a printer that is off keeps not answering.
            if (ended.was_up)
                log_warn("printer link down: %.*s host=%.*s", STR_ARG(ended.why), STR_ARG(s->o.host));
            else
                log_debug("printer not reachable: %.*s host=%.*s", STR_ARG(ended.why), STR_ARG(s->o.host));
        }
        end_session(s, &ended);
        if (ended.was_up) delay = t->backoff_initial_ms;
        int64_t until = mono_ms() + delay;
        lock(&s->mu);
        for (int64_t left = delay; !s->stopping && left > 0; left = until - mono_ms())
            cond_wait_ms(&s->changed, &s->mu, left);
        unlock(&s->mu);
        delay = MIN(delay * 2, t->backoff_max_ms);
    }
    arena_free(a);
}

// ---- the callers' side ----------------------------------------------------------------------------------------------

Cc2Session *cc2_session_new(const Cc2SessionOptions *o) {
    Cc2Session *s = xmalloc(sizeof *s);
    s->a = arena_new();
    s->topics = arena_new();
    s->o = *o;
    s->o.host = str_dup(s->a, o->host);
    s->o.serial = str_dup(s->a, o->serial);
    s->o.code = str_dup(s->a, o->code);
    s->stop = cancel_new();
    s->link = LINK_STARTING;
    mutex_init(&s->mu);
    cond_init(&s->changed);
    s->thread = thread_start("cc2-session", run, s);
    return s;
}

void cc2_session_stop(Cc2Session *s) {
    lock(&s->mu);
    s->stopping = true;
    cond_wake(&s->changed);
    unlock(&s->mu);
    cancel_fire(s->stop);
}

bool cc2_session_stopping(Cc2Session *s) {
    lock(&s->mu);
    bool stopping = s->stopping;
    unlock(&s->mu);
    return stopping;
}

void cc2_session_free(Cc2Session *s) {
    if (!s) return;
    cc2_session_stop(s);
    thread_join(s->thread);
    cancel_unref(s->stop);
    buf_free(&s->why);
    buf_free(&s->lost_reason);
    buf_free(&s->registration_error);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->changed);
    arena_free(s->topics);
    arena_free(s->a);
    free(s);
}

Cc2Link cc2_session_link(Cc2Session *s, Arena *a, Str *why, bool *refused, uint64_t *seq) {
    lock(&s->mu);
    Cc2Link link = s->link;
    if (why) *why = link == LINK_DOWN ? str_dup(a, buf_view(&s->why)) : STR_NONE;
    if (refused) *refused = link == LINK_DOWN && s->refused;
    if (seq) *seq = s->seq;
    unlock(&s->mu);
    return link;
}

void cc2_session_wait(Cc2Session *s, uint64_t seq, int64_t ms) {
    int64_t until = mono_ms() + MIN(ms, CC2_FOREVER_MS);
    lock(&s->mu);
    while (s->seq == seq && !s->stopping) {
        int64_t left = ms < 0 ? -1 : until - mono_ms();
        if (ms >= 0 && left <= 0) break;
        cond_wait_ms(&s->changed, &s->mu, left);
    }
    unlock(&s->mu);
}

static bool down_locked(Cc2Session *s, Arena *a, Err *err) {
    if (s->stopping) return fail(a, err, DEVICE_UNREACHABLE, "the driver has stopped");
    if (s->link == LINK_STARTING) return fail(a, err, DEVICE_UNREACHABLE, "still connecting to the printer");
    if (err) *err = (Err){s->refused ? DEVICE_REFUSED : DEVICE_UNREACHABLE, str_dup(a, buf_view(&s->why))};
    return false;
}

bool cc2_session_call(Cc2Session *s, Arena *a, int method, Json params, Cancel *cancel, Json *result, Err *err) {
    int64_t timeout = capped_ms(s->o.request_timeout_ms);
    Pending p = {};
    lock(&s->mu);
    if (s->stopping || s->link != LINK_UP || !s->mqtt) {
        down_locked(s, a, err);
        unlock(&s->mu);
        return false;
    }
    p.id = ++s->last_id;
    p.next = s->pending;
    s->pending = &p;
    Mqtt *m = s->mqtt;
    s->users++;
    Str topic = str_dup(a, s->request_topic);
    unlock(&s->mu);

    int64_t deadline = mono_ms() + timeout;
    Json body = json_obj();
    json_set(a, &body, "id", json_from_i64(p.id));
    json_set(a, &body, "method", json_from_i64(method));
    json_set(a, &body, "params", params);
    // The PUBACK is not what the caller waits for, so its absence means nothing: the request went out, once.
    Err sent = {};
    bool published = mqtt_publish(m, a, topic, json_text(a, &body), 1, MIN(s->o.timings.puback_ms, timeout), &sent);

    lock(&s->mu);
    s->users--;
    cond_wake(&s->changed);
    bool too_big = !published && sent.kind == NET_TOO_BIG;
    bool cancelled = false;
    while (!too_big && !p.done && !p.lost && !s->stopping) {
        cancelled = cancel_fired(cancel);
        int64_t left = deadline - mono_ms();
        if (cancelled || left <= 0) break;
        cond_wait_ms(&s->changed, &s->mu, cancel ? MIN(left, 100) : left);
    }
    remove_pending_locked(s, &p);
    bool stopping = s->stopping;
    unlock(&s->mu);

    if (!p.done) {
        if (too_big) return fail(a, err, DEVICE_UNREACHABLE, "could not send to the printer: %.*s", STR_ARG(sent.msg));
        if (p.lost || stopping)
            return fail(a, err, DEVICE_UNREACHABLE, "the connection to the printer was lost before it answered");
        if (cancelled) return fail(a, err, DEVICE_UNREACHABLE, "cancelled while waiting for the printer");
        Str limit = cc2_duration(a, s->o.request_timeout_ms);
        return fail(a, err, DEVICE_UNREACHABLE, "the printer did not answer method %d within %.*s", method,
                    STR_ARG(limit));
    }
    Json reply = json_copy(a, &p.reply);
    arena_free(p.reply_arena);
    if (!json_is(&reply, J_OBJ)) {
        Json wrapped = json_obj();
        json_set(a, &wrapped, "value", reply);
        reply = wrapped;
    }
    int64_t code = 0;
    cc2_int(json_get(&reply, "error_code"), &code);
    if (code != 0)
        return fail(a, err, DEVICE_REFUSED, "the printer answered method %d with error %lld (%s)", method,
                    (long long)code, cc2_error_text(code));
    *result = reply;
    return true;
}
