// One question over UDP and the answers to it: how the printers on a network are found.
#include "net/net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_DATAGRAM 65536 // more than UDP can carry: no reply is cut off

static bool fail_os(Arena *a, Err *err, const char *what, int errnum) {
    int kind = errnum == ENETUNREACH || errnum == EHOSTUNREACH || errnum == ENETDOWN ? NET_UNREACHABLE : NET_OTHER;
    Str why = os_error(a, errnum);
    return fail(a, err, kind, "%s: %.*s", what, STR_ARG(why));
}

static bool receive(Arena *a, int fd, int64_t deadline, char *buf, bool (*on_reply)(void *ctx, Str from_ip, Str data),
                    void *ctx, Err *err) {
    for (;;) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) return true;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int ready = poll(&p, 1, (int)MIN(left, 60000));
        if (ready < 0 && errno != EINTR) return fail_os(a, err, "cannot wait for UDP replies", errno);
        if (ready <= 0) continue;

        struct sockaddr_storage from = {};
        socklen_t from_len = sizeof from;
        ssize_t n = recvfrom(fd, buf, MAX_DATAGRAM, MSG_DONTWAIT, (struct sockaddr *)&from, &from_len);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return fail_os(a, err, "cannot receive a UDP reply", errno);
        }
        char ip[INET6_ADDRSTRLEN] = "";
        if (getnameinfo((struct sockaddr *)&from, from_len, ip, sizeof ip, nullptr, 0, NI_NUMERICHOST) != 0) continue;
        if (!on_reply(ctx, str_from(ip), (Str){buf, (size_t)n})) return true;
    }
}

bool udp_ask(Arena *a, Str host, uint16_t port, Str data, bool broadcast, int64_t timeout_ms,
             bool (*on_reply)(void *ctx, Str from_ip, Str data), void *ctx, Err *err) {
    // A NUL would silently shorten the name that is resolved.
    if (str_find_char(host, '\0') >= 0) return fail(a, err, NET_NAME, "the host name contains a NUL byte");
    char service[8];
    snprintf(service, sizeof service, "%u", (unsigned)port);
    struct addrinfo hints = {.ai_socktype = SOCK_DGRAM}, *found = nullptr;
    int rc = getaddrinfo(str_c(a, host), service, &hints, &found);
    if (rc != 0) return fail(a, err, NET_NAME, "cannot resolve %.*s: %s", STR_ARG(host), gai_strerror(rc));

    bool ok = false;
    int fd = socket(found->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int on = 1;
    if (fd < 0) {
        fail_os(a, err, "cannot open a UDP socket", errno);
    } else if (broadcast && setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on) != 0) {
        fail_os(a, err, "cannot allow UDP broadcast", errno);
    } else if (sendto(fd, data.ptr, data.len, 0, found->ai_addr, found->ai_addrlen) < 0) {
        // Not connect()ed: the answers to a broadcast come from other addresses than the one asked.
        fail_os(a, err, "cannot send over UDP", errno);
    } else {
        char *buf = xmalloc(MAX_DATAGRAM);
        ok = receive(a, fd, mono_ms() + timeout_ms, buf, on_reply, ctx, err);
        free(buf);
    }
    if (fd >= 0) close(fd);
    freeaddrinfo(found);
    return ok;
}
