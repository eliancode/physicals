// UDP discovery: `{"id":0,"method":7000}` to port 52700. The reply carries the serial number the MQTT topics need.
//
// A host firewall may drop the replies to a broadcast (they come from another address than the one asked), so the
// driver asks the configured host by unicast.
#include "cc2/internal.h"

#include <netdb.h>
#include <sys/socket.h>

bool cc2_parse_reply(Arena *a, Str raw, Str from_ip, Cc2Found *out) {
    Json v;
    Err err = {};
    if (!json_parse(a, str_dup(a, raw), &v, &err)) return false;
    const Json *r = json_get(&v, "result");
    if (!r) return false;
    *out = (Cc2Found){.ip = json_str(json_get(r, "ip")),
                      .serial = json_str(json_get(r, "sn")),
                      .name = json_str(json_get(r, "host_name")),
                      .machine = json_str(json_get(r, "machine_model")),
                      .protocol = json_str(json_get(r, "protocol_version"))};
    if (!str_is_some(out->ip)) out->ip = str_dup(a, from_ip);
    const Json *protocol = json_get(r, "protocol_version");
    if (!str_is_some(out->protocol) && protocol && !json_is(protocol, J_NULL)) out->protocol = json_text(a, protocol);
    int64_t n;
    out->needs_access_code = json_i64(json_get(r, "token_status"), &n) && n == 1;
    out->lan_only = json_i64(json_get(r, "lan_status"), &n) && n == 1;
    return true;
}

typedef struct Probe {
    Arena *a;
    bool answered;
    Cc2Found found;
} Probe;

// The first datagram that is JSON with a `result` ends the wait, even if it has no serial.
static bool on_reply(void *ctx, Str from_ip, Str data) {
    Probe *p = ctx;
    p->answered = cc2_parse_reply(p->a, data, from_ip, &p->found);
    return !p->answered;
}

static bool resolves(Arena *a, Str host, uint16_t port, Err *err) {
    struct addrinfo hints = {.ai_socktype = SOCK_DGRAM}, *found = nullptr;
    char service[8];
    snprintf(service, sizeof service, "%u", (unsigned)port);
    int rc = getaddrinfo(str_c(a, host), service, &hints, &found);
    if (rc != 0)
        return fail(a, err, DEVICE_UNREACHABLE, "cannot resolve %.*s: failed to lookup address information: %s",
                    STR_ARG(host), gai_strerror(rc));
    freeaddrinfo(found);
    return true;
}

bool cc2_probe_serial(Arena *a, Str host, uint16_t port, int64_t wait_ms, Str *serial, Err *err) {
    if (!resolves(a, host, port, err)) return false;
    Probe probe = {.a = a};
    Err why = {};
    if (!udp_ask(a, host, port, S("{\"id\":0,\"method\":7000}"), true, wait_ms, on_reply, &probe, &why))
        return fail(a, err, DEVICE_UNREACHABLE, "discovery on UDP %u failed: %.*s", (unsigned)port, STR_ARG(why.msg));
    if (!probe.answered || !str_is_some(probe.found.serial))
        return fail(
            a, err, DEVICE_UNREACHABLE,
            "the printer at %.*s did not answer discovery on UDP %u: is it on, on the same network (not the guest Wi-Fi) and in LAN-only mode? Or set `serial` in the config",
            STR_ARG(host), (unsigned)port);
    if (!cc2_serial_valid(probe.found.serial))
        return fail(a, err, DEVICE_UNREACHABLE, "the printer at %.*s reported an unusable serial number",
                    STR_ARG(host));
    *serial = str_dup(a, probe.found.serial);
    return true;
}
