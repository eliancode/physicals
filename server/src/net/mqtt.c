// The MQTT 3.1.1 client: what the Centauri Carbon 2 needs (clean sessions, QoS 0 and 1, no will, no reconnect).
//
// Locks, always taken in this order: `write` (the socket's sending side, and the order of packet ids on the wire), then
// `state` (everything marked below).
#include "net/net.h"

#define MAX_PACKET_DEFAULT (1u << 20)
#define ID_LAST 100 // packet ids go 1..100 and start again, as the Rust client's did
#define REASON_SIZE 200

enum { CONNECT = 0x10, CONNACK = 0x20, PUBLISH = 0x30, PUBACK = 0x40, SUBSCRIBE = 0x82, SUBACK = 0x90 };
enum { PINGREQ = 0xC0, PINGRESP = 0xD0, DISCONNECT = 0xE0 };

typedef enum SlotState { SLOT_FREE, SLOT_WAITING, SLOT_DONE } SlotState;
typedef struct Slot {
    SlotState state;
    uint8_t expects; // PUBACK or SUBACK
    uint8_t code;    // the SUBACK's return code
} Slot;

struct Mqtt {
    Conn *conn;
    Thread *thread;
    pthread_t reader; // under `state`, as is `has_reader`
    bool has_reader;
    void (*on_message)(void *, Str, Str);
    void (*on_lost)(void *, Str);
    void *ctx;
    size_t max_packet;
    int64_t keep_alive_ms, write_timeout_ms;
    Buf in; // bytes received and not yet handled; the reader's, after mqtt_connect

    Mutex write;
    Mutex state;
    Cond changed; // an ack came, an id or a caller left, or the connection is over
    // under `state`:
    Slot slots[ID_LAST + 1];
    int last_id;
    int callers; // threads inside mqtt_publish or mqtt_subscribe
    bool closing, lost, ping_waiting;
    char reason[REASON_SIZE]; // the first thing that went wrong
};

// ---- encoding -------------------------------------------------------------------------------------------------------

static void add_u16(Buf *b, size_t v) {
    buf_char(b, (char)(v >> 8));
    buf_char(b, (char)v);
}

static void add_string(Buf *b, Str s) {
    add_u16(b, s.len);
    buf_add(b, s.ptr, s.len);
}

static void add_packet(Buf *out, uint8_t first, const Buf *body) {
    size_t left = body->len;
    buf_char(out, (char)first);
    do {
        uint8_t byte = left % 128;
        left /= 128;
        buf_char(out, (char)(left ? byte | 0x80 : byte));
    } while (left);
    buf_add(out, body->ptr, body->len);
}

// 1: a whole packet of `used` bytes starts `in`; 0: more bytes are needed; -1: it can never be accepted.
static int next_packet(Str in, size_t max_packet, uint8_t *first, Str *body, size_t *used, const char **why) {
    size_t length = 0, at = 1;
    for (int shift = 0;; shift += 7) {
        if (at >= in.len) return 0;
        uint8_t byte = (uint8_t)in.ptr[at++];
        length |= (size_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80)) break;
        if (shift == 21) {
            *why = "the broker sent a malformed packet length";
            return -1;
        }
    }
    if (length > max_packet) {
        *why = "the broker sent a packet over the size limit";
        return -1;
    }
    if (in.len - at < length) return 0;
    *first = (uint8_t)in.ptr[0];
    *body = (Str){in.ptr + at, length};
    *used = at + length;
    return 1;
}

static unsigned read_u16(const char *p) { return (unsigned)(uint8_t)p[0] << 8 | (uint8_t)p[1]; }

static void consume(Buf *b, size_t n) {
    memmove(b->ptr, b->ptr + n, b->len - n);
    b->len -= n;
}

// ---- the connection's end -------------------------------------------------------------------------------------------

static void mark_lost_locked(Mqtt *m, const char *why) {
    if (!m->reason[0]) snprintf(m->reason, sizeof m->reason, "%s", why);
    m->lost = true;
    cond_wake(&m->changed);
}

// Every thread may call this: it records why, and makes the others' reads and writes return.
static void lose(Mqtt *m, const char *why) {
    lock(&m->state);
    mark_lost_locked(m, why);
    unlock(&m->state);
    conn_shutdown(m->conn);
}

// With `write` held. A packet that was not written whole leaves the stream unusable.
static bool send_locked(Mqtt *m, const Buf *packet, int64_t timeout_ms) {
    Err err = {};
    bool ok = conn_write(m->conn, packet->ptr, packet->len, timeout_ms, nullptr, &err);
    if (!ok) {
        char why[REASON_SIZE];
        snprintf(why, sizeof why, "could not send to the broker: %.*s", STR_ARG(err.msg));
        lose(m, why);
    }
    return ok;
}

static bool send_control(Mqtt *m, const uint8_t *bytes, size_t len) {
    Buf packet = {};
    buf_add(&packet, bytes, len);
    lock(&m->write);
    bool ok = send_locked(m, &packet, m->write_timeout_ms);
    unlock(&m->write);
    buf_free(&packet);
    return ok;
}

// ---- the background thread ------------------------------------------------------------------------------------------

static void complete(Mqtt *m, unsigned id, uint8_t kind, uint8_t code) {
    if (id > ID_LAST) return;
    lock(&m->state);
    Slot *s = &m->slots[id];
    // An ack nobody waits for is the late answer to a request that timed out.
    if (s->state == SLOT_WAITING && s->expects == kind) {
        s->state = SLOT_DONE;
        s->code = code;
        cond_wake(&m->changed);
    }
    unlock(&m->state);
}

static bool delivery(Mqtt *m, uint8_t first, Str body, const char **why) {
    int qos = (first >> 1) & 3;
    *why = "the broker sent a malformed message";
    if (qos > 1 || body.len < 2) return false;
    size_t topic_len = read_u16(body.ptr), at = 2;
    if (topic_len > body.len - at) return false;
    Str topic = {body.ptr + at, topic_len};
    at += topic_len;
    if (qos == 1) {
        if (body.len - at < 2) return false;
        uint8_t ack[4] = {PUBACK, 2, (uint8_t)body.ptr[at], (uint8_t)body.ptr[at + 1]};
        if (!ack[2] && !ack[3]) return false;
        at += 2;
        if (!send_control(m, ack, sizeof ack)) return false;
    }
    if (m->on_message) m->on_message(m->ctx, topic, (Str){body.ptr + at, body.len - at});
    return true;
}

static bool handle(Mqtt *m, uint8_t first, Str body, const char **why) {
    if ((first & 0xF0) == PUBLISH) return delivery(m, first, body, why);
    if (first == PUBACK && body.len == 2) {
        complete(m, read_u16(body.ptr), PUBACK, 0);
    } else if (first == SUBACK && body.len == 3) { // we subscribe to one topic at a time
        complete(m, read_u16(body.ptr), SUBACK, (uint8_t)body.ptr[2]);
    } else if (first == PINGRESP && body.len == 0) {
        lock(&m->state);
        m->ping_waiting = false;
        unlock(&m->state);
    } else {
        *why = "the broker sent an unexpected packet";
        return false;
    }
    return true;
}

// Handles every whole packet received so far.
static bool drain(Mqtt *m, const char **why) {
    size_t done = 0;
    for (;;) {
        uint8_t first;
        Str body;
        size_t used;
        int got = next_packet((Str){m->in.ptr + done, m->in.len - done}, m->max_packet, &first, &body, &used, why);
        if (got < 0) return false;
        if (got == 0) break;
        if (!handle(m, first, body, why)) return false;
        done += used;
    }
    if (done) consume(&m->in, done);
    return true;
}

static void run(void *arg) {
    Mqtt *m = arg;
    lock(&m->state);
    m->reader = pthread_self();
    m->has_reader = true;
    unlock(&m->state);

    char chunk[16 * 1024];
    const char *why = nullptr;
    char failure[REASON_SIZE];
    // A ping at every interval, whatever else is sent: the only proof that the broker still listens.
    int64_t ping_at = m->keep_alive_ms ? mono_ms() + m->keep_alive_ms : INT64_MAX;
    for (;;) {
        if (!drain(m, &why)) break;
        int64_t now = mono_ms();
        if (now >= ping_at) {
            lock(&m->state);
            bool unanswered = m->ping_waiting;
            m->ping_waiting = true;
            unlock(&m->state);
            if (unanswered) {
                why = "the broker did not answer a ping";
                break;
            }
            static const uint8_t ping[2] = {PINGREQ, 0};
            if (!send_control(m, ping, sizeof ping)) {
                why = "could not send a ping";
                break;
            }
            ping_at += m->keep_alive_ms;
            continue;
        }
        Err err = {};
        int64_t wait = ping_at == INT64_MAX ? 60000 : ping_at - now;
        ptrdiff_t n = conn_read(m->conn, chunk, sizeof chunk, wait, nullptr, &err);
        if (n > 0) {
            buf_add(&m->in, chunk, (size_t)n);
        } else if (n == 0) {
            why = "the broker closed the connection";
            break;
        } else if (err.kind != NET_TIMEOUT) {
            snprintf(failure, sizeof failure, "could not read from the broker: %.*s", STR_ARG(err.msg));
            why = failure;
            break;
        }
    }

    lock(&m->state);
    mark_lost_locked(m, why);
    bool tell = !m->closing;
    char reason[REASON_SIZE];
    memcpy(reason, m->reason, sizeof reason);
    unlock(&m->state);
    conn_shutdown(m->conn);
    if (tell && m->on_lost) m->on_lost(m->ctx, str_from(reason));
}

// ---- connecting -----------------------------------------------------------------------------------------------------

static const char *const REFUSALS[] = {
    "unacceptable protocol version",
    "client identifier rejected",
    "server unavailable",
    "bad user name or password",
    "not authorized",
};

static bool read_connack(Mqtt *m, Arena *a, int64_t deadline, Cancel *cancel, Err *err) {
    char chunk[256];
    // Four bytes, checked as they come so that another protocol's greeting fails at once.
    for (;;) {
        const uint8_t *p = (const uint8_t *)m->in.ptr;
        if ((m->in.len >= 1 && p[0] != CONNACK) || (m->in.len >= 2 && p[1] != 2))
            return fail(a, err, NET_PROTOCOL, "the broker did not answer the login with a CONNACK");
        if (m->in.len >= 4) break;
        int64_t left = deadline - mono_ms();
        if (left <= 0) return fail(a, err, NET_TIMEOUT, "the broker did not answer the login in time");
        ptrdiff_t n = conn_read(m->conn, chunk, sizeof chunk, left, cancel, err);
        if (n < 0) return false;
        if (n == 0) return fail(a, err, NET_CLOSED, "the broker closed the connection without answering the login");
        buf_add(&m->in, chunk, (size_t)n);
    }
    unsigned code = (uint8_t)m->in.ptr[3];
    if (code >= 1 && code <= COUNT_OF(REFUSALS)) return fail(a, err, NET_REFUSED, "%s", REFUSALS[code - 1]);
    if (code) return fail(a, err, NET_PROTOCOL, "invalid CONNACK return code: %u", code);
    consume(&m->in, 4);
    return true;
}

static void destroy(Mqtt *m) {
    if (m->conn) conn_close(m->conn);
    buf_free(&m->in);
    pthread_mutex_destroy(&m->write);
    pthread_mutex_destroy(&m->state);
    pthread_cond_destroy(&m->changed);
    free(m);
}

Mqtt *mqtt_connect(Arena *a, const MqttOptions *o, Cancel *cancel, Err *err) {
    if (o->client_id.len > UINT16_MAX || o->username.len > UINT16_MAX || o->password.len > UINT16_MAX) {
        fail(a, err, NET_TOO_BIG, "the MQTT client id, user name or password is too long");
        return nullptr;
    }
    int64_t timeout = o->timeout_ms > 0 ? o->timeout_ms : 30000;
    int64_t deadline = mono_ms() + timeout;
    Err dial = {};
    Conn *conn = conn_dial(a, o->host, o->port, false, timeout, cancel, &dial);
    if (!conn) {
        // NET_REFUSED from here means that the broker turned the login down, nothing else.
        if (dial.kind == NET_REFUSED) dial.kind = NET_UNREACHABLE;
        if (err) *err = dial;
        return nullptr;
    }
    Mqtt *m = xmalloc(sizeof *m);
    m->conn = conn;
    m->on_message = o->on_message;
    m->on_lost = o->on_lost;
    m->ctx = o->ctx;
    m->max_packet = o->max_packet ? o->max_packet : MAX_PACKET_DEFAULT;
    m->keep_alive_ms = (int64_t)o->keep_alive_s * 1000;
    m->write_timeout_ms = timeout;
    mutex_init(&m->write);
    mutex_init(&m->state);
    cond_init(&m->changed);

    Buf body = {}, packet = {};
    uint8_t flags = 0x02; // clean session
    if (str_is_some(o->username)) flags |= 0x80;
    if (str_is_some(o->password)) flags |= 0x40;
    add_string(&body, S("MQTT"));
    buf_char(&body, 4);
    buf_char(&body, (char)flags);
    add_u16(&body, o->keep_alive_s);
    add_string(&body, o->client_id);
    if (str_is_some(o->username)) add_string(&body, o->username);
    if (str_is_some(o->password)) add_string(&body, o->password);
    add_packet(&packet, CONNECT, &body);
    int64_t left = deadline - mono_ms();
    Err why = {};
    bool ok = conn_write(conn, packet.ptr, packet.len, MAX(left, 1), cancel, &why) &&
              read_connack(m, a, deadline, cancel, &why);
    buf_free(&body);
    buf_free(&packet);
    if (!ok) {
        // The connection's own messages do not outlive it.
        if (err) *err = (Err){why.kind, str_dup(a, why.msg)};
        destroy(m);
        return nullptr;
    }
    m->thread = thread_start("mqtt", run, m);
    return m;
}

// ---- requests -------------------------------------------------------------------------------------------------------

// The next id that no request is waiting on, or 0.
static int free_id_locked(Mqtt *m) {
    for (int tries = 0; tries < ID_LAST; tries++) {
        m->last_id = m->last_id % ID_LAST + 1;
        if (m->slots[m->last_id].state == SLOT_FREE) return m->last_id;
    }
    return 0;
}

// Sends one packet. With `expects`, puts a packet id between `head` and `tail` and waits for that answer.
static bool request(Mqtt *m, Arena *a, uint8_t first, const Buf *head, Str tail, uint8_t expects, int64_t timeout_ms,
                    uint8_t *code, Err *err) {
    int64_t deadline = mono_ms() + timeout_ms;
    lock(&m->state);
    if (expects && m->has_reader && pthread_equal(pthread_self(), m->reader)) {
        unlock(&m->state);
        return fail(a, err, NET_OTHER, "an MQTT callback cannot wait for the broker's answer");
    }
    m->callers++;
    unlock(&m->state);

    bool ok = false, timed_out = false;
    int id = 0;
    for (;;) {
        lock(&m->write);
        lock(&m->state);
        if (m->lost || m->closing) {
            unlock(&m->write);
            break;
        }
        id = expects ? free_id_locked(m) : 0;
        if (!expects || id) break; // both locks stay held
        unlock(&m->write);
        timed_out = !cond_wait_ms(&m->changed, &m->state, MAX(deadline - mono_ms(), 0));
        if (timed_out) break;
        unlock(&m->state);
    }
    // `state` is held here.
    if (!m->lost && !m->closing && !timed_out) {
        if (id) m->slots[id] = (Slot){SLOT_WAITING, expects, 0};
        unlock(&m->state);

        Buf body = {}, packet = {};
        buf_add(&body, head->ptr, head->len);
        if (id) add_u16(&body, (size_t)id);
        buf_add(&body, tail.ptr, tail.len);
        if (first == SUBSCRIBE) buf_char(&body, 1); // the QoS asked for; see mqtt_subscribe
        add_packet(&packet, first, &body);
        bool sent = send_locked(m, &packet, MAX(deadline - mono_ms(), 1));
        unlock(&m->write);
        buf_free(&body);
        buf_free(&packet);

        lock(&m->state);
        if (sent && !id) ok = true;
        while (sent && id && !timed_out) {
            if (m->slots[id].state == SLOT_DONE) {
                *code = m->slots[id].code;
                ok = true;
                break;
            }
            if (m->lost || m->closing) break;
            int64_t left = deadline - mono_ms();
            timed_out = left <= 0 || (!cond_wait_ms(&m->changed, &m->state, left) && m->slots[id].state != SLOT_DONE);
        }
        if (id) m->slots[id].state = SLOT_FREE;
    }
    if (!ok) {
        if (m->closing)
            fail(a, err, NET_CLOSED, "the MQTT connection is closed");
        else if (m->lost)
            fail(a, err, NET_CLOSED, "the MQTT connection was lost: %s", m->reason);
        else
            fail(a, err, NET_TIMEOUT, "the broker did not answer in time");
    }
    m->callers--;
    cond_wake(&m->changed);
    unlock(&m->state);
    return ok;
}

static bool fits(const Mqtt *m, Str topic, size_t payload_len) {
    return topic.len <= UINT16_MAX && payload_len <= m->max_packet && topic.len + 5 <= m->max_packet - payload_len;
}

bool mqtt_subscribe(Mqtt *m, Arena *a, Str topic, int qos, int64_t timeout_ms, Err *err) {
    // The driver only ever asks for QoS 1, and QoS 2 deliveries are not implemented.
    if (qos != 1) return fail(a, err, NET_OTHER, "only QoS 1 subscriptions are supported");
    if (!fits(m, topic, 0)) return fail(a, err, NET_TOO_BIG, "the MQTT topic is too long");
    Buf tail = {}, head = {};
    add_string(&tail, topic);
    uint8_t code = 0;
    bool ok = request(m, a, SUBSCRIBE, &head, buf_view(&tail), SUBACK, timeout_ms, &code, err);
    buf_free(&tail);
    if (ok && code > 2) return fail(a, err, NET_REFUSED, "the broker refused the subscription");
    return ok;
}

bool mqtt_publish(Mqtt *m, Arena *a, Str topic, Str payload, int qos, int64_t timeout_ms, Err *err) {
    if (qos < 0 || qos > 1) return fail(a, err, NET_OTHER, "only QoS 0 and 1 are supported");
    if (!fits(m, topic, payload.len)) return fail(a, err, NET_TOO_BIG, "the MQTT message is over the size limit");
    Buf head = {};
    add_string(&head, topic);
    uint8_t code = 0;
    bool ok = request(m, a, qos ? PUBLISH | 0x02 : PUBLISH, &head, payload, qos ? PUBACK : 0, timeout_ms, &code, err);
    buf_free(&head);
    return ok;
}

void mqtt_close(Mqtt *m) {
    if (!m) return;
    lock(&m->state);
    m->closing = true;
    bool alive = !m->lost;
    cond_wake(&m->changed);
    unlock(&m->state);
    // The goodbye is a courtesy: not worth waiting for a sender that is stuck.
    if (alive && pthread_mutex_trylock(&m->write) == 0) {
        Buf goodbye = {};
        buf_char(&goodbye, (char)DISCONNECT);
        buf_char(&goodbye, 0);
        send_locked(m, &goodbye, 1000);
        unlock(&m->write);
        buf_free(&goodbye);
    }
    conn_shutdown(m->conn);
    thread_join(m->thread);
    lock(&m->state);
    while (m->callers) cond_wait_ms(&m->changed, &m->state, -1);
    unlock(&m->state);
    destroy(m);
}
