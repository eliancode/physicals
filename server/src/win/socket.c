// Sockets, pipes and poll(). See win.h. Everything that can be waited for is a socket: Windows has no call that waits
// for sockets and anything else together, short of a thread for each 64 of them.
//
// To Winsock every socket here is non-blocking. A call that is to block waits in poll() and tries again, so there is
// one place that waits, and it wakes when another thread shuts the socket down: a promise of POSIX that Windows does
// not make.
#define PX_WINSOCK
#include <winsock2.h>
// clang-format off: winsock2.h has to come before <windows.h>
#include "win/win.h"
// clang-format on
#include <stdio.h>
#include <ws2tcpip.h>

// They are declared in include/, with types this file cannot see beside Winsock's own.
#pragma GCC diagnostic ignored "-Wmissing-prototypes"

enum {
    O_NONBLOCK_FLAG = 0x800,
    DONTWAIT = 0x40,
    NOSIGNAL = 0x4000,
    SHUT_WR_ = 1
}; // as in include/fcntl.h and include/sys/socket.h

// include/poll.h's struct and numbers; Winsock has others under the same names.
struct pollfd_ {
    int fd;
    short events, revents;
};
enum { POLLIN_ = 1, POLLOUT_ = 4, POLLERR_ = 8, POLLHUP_ = 16, POLLNVAL_ = 32 };

static INIT_ONCE started = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK start(PINIT_ONCE once, PVOID unused, PVOID *none) {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
static void winsock(void) { InitOnceExecuteOnce(&started, start, nullptr, nullptr); }

static int fail_ws(void) { return px_fail((DWORD)WSAGetLastError()); }

static int fd_of(SOCKET s, int flags) {
    if (s == INVALID_SOCKET) return fail_ws();
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    u_long on = 1;
    ioctlsocket(s, (long)FIONBIO, &on);
    return px_fd_new((PxFile){.kind = PX_SOCKET, .socket = s, .flags = 2 | (flags & O_NONBLOCK_FLAG)}); // O_RDWR
}

// The socket of a descriptor, held until px_file_put. Null with errno.
static PxFile *socket_of(int fd) {
    PxFile *f = px_fd_get(fd);
    if (!f || f->kind == PX_SOCKET) return f;
    px_file_put(f);
    errno = ENOTSOCK;
    return nullptr;
}

#define WITH_SOCKET(fd, result, call)                                                                                  \
    do {                                                                                                               \
        PxFile *f = socket_of(fd);                                                                                     \
        if (!f) return -1;                                                                                             \
        result = (call);                                                                                               \
        if (result == SOCKET_ERROR) result = fail_ws();                                                                \
        px_file_put(f);                                                                                                \
    } while (0)

// ---- waiting --------------------------------------------------------------------------------------------------------

// A wait in progress. `bell` is a datagram socket that sends to itself, waited for with the others.
typedef struct Waiter {
    SOCKET bell;
    PxFile *const *files;
    unsigned long count;
    bool rung;
    struct Waiter *next;
} Waiter;
static SRWLOCK waiters_lock = SRWLOCK_INIT;
static Waiter *waiting, *spare;

static Waiter *waiter_new(void) {
    Waiter *w = calloc(1, sizeof *w);
    if (!w) abort();
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int len = sizeof at;
    u_long on = 1;
    w->bell = WSASocketW(AF_INET, SOCK_DGRAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    // Connected, so that nothing from anyone else arrives.
    if (w->bell == INVALID_SOCKET || bind(w->bell, (struct sockaddr *)&at, sizeof at) != 0 ||
        getsockname(w->bell, (struct sockaddr *)&at, &len) != 0 ||
        connect(w->bell, (struct sockaddr *)&at, sizeof at) != 0 || ioctlsocket(w->bell, (long)FIONBIO, &on) != 0) {
        fprintf(stderr, "cannot make a socket to wait with (Winsock error %d)\n", WSAGetLastError());
        abort();
    }
    return w;
}

static Waiter *wait_begin(PxFile *const *files, unsigned long count) {
    AcquireSRWLockExclusive(&waiters_lock);
    Waiter *w = spare;
    if (w) spare = w->next;
    ReleaseSRWLockExclusive(&waiters_lock);
    if (!w) w = waiter_new();
    w->files = files;
    w->count = count;
    AcquireSRWLockExclusive(&waiters_lock);
    w->next = waiting;
    waiting = w;
    ReleaseSRWLockExclusive(&waiters_lock);
    return w;
}

static void wait_end(Waiter *w) {
    AcquireSRWLockExclusive(&waiters_lock);
    Waiter **at = &waiting;
    while (*at != w) at = &(*at)->next;
    *at = w->next;
    char byte;
    while (w->rung && recv(w->bell, &byte, 1, 0) >= 0) {}
    w->rung = false;
    w->next = spare;
    spare = w;
    ReleaseSRWLockExclusive(&waiters_lock);
}

static void wake_waiters(const PxFile *f) {
    AcquireSRWLockExclusive(&waiters_lock);
    for (Waiter *w = waiting; w; w = w->next)
        for (unsigned long i = 0; i < w->count && !w->rung; i++)
            if (w->files[i] == f) w->rung = send(w->bell, "", 1, 0) == 1;
    ReleaseSRWLockExclusive(&waiters_lock);
}

// poll() for open files (null: none) with one place more in `all` than there are files. The number that are ready.
static int wait_files(PxFile *const *files, const short *events, short *revents, WSAPOLLFD *all, unsigned long count,
                      int timeout_ms) {
    Waiter *w = timeout_ms ? wait_begin(files, count) : nullptr;
    unsigned long used = 0;
    int ready = 0;
    for (unsigned long i = 0; i < count; i++) {
        revents[i] = 0;
        if (!files[i]) continue;
        if (files[i]->kind != PX_SOCKET) {
            revents[i] = events[i] & (POLLIN_ | POLLOUT_);
        } else {
            if (atomic_load(&files[i]->shut)) revents[i] = (short)((events[i] & POLLIN_) | POLLHUP_);
            short want = (short)((events[i] & POLLIN_ ? POLLRDNORM : 0) | (events[i] & POLLOUT_ ? POLLWRNORM : 0));
            all[used++] = (WSAPOLLFD){.fd = files[i]->socket, .events = want};
        }
        ready += revents[i] != 0;
    }
    if (ready) timeout_ms = 0;
    if (w) all[used] = (WSAPOLLFD){.fd = w->bell, .events = POLLRDNORM};
    int result = used || w ? WSAPoll(all, used + (w ? 1 : 0), timeout_ms) : 0;
    if (result == SOCKET_ERROR) result = fail_ws();
    if (w) wait_end(w);
    if (result < 0) return result;
    ready = 0;
    for (unsigned long i = 0, k = 0; i < count; i++) {
        if (!files[i]) continue;
        if (files[i]->kind == PX_SOCKET) {
            short got = all[k++].revents;
            revents[i] |= (short)((got & POLLRDNORM ? POLLIN_ : 0) | (got & POLLWRNORM ? POLLOUT_ : 0) |
                                  (got & POLLERR ? POLLERR_ : 0) | (got & POLLHUP ? POLLHUP_ : 0) |
                                  (got & POLLNVAL ? POLLNVAL_ : 0));
            if (atomic_load(&files[i]->shut)) revents[i] |= POLLHUP_;
            // The end of a stream can be read, which Linux reports together with the hang-up.
            if ((revents[i] & POLLHUP_) && (events[i] & POLLIN_)) revents[i] |= POLLIN_;
        }
        ready += revents[i] != 0;
    }
    return ready;
}

int px_poll(struct pollfd_ *fds, unsigned long count, int timeout_ms) {
    winsock();
    enum { FEW = 16 };
    WSAPOLLFD few_all[FEW + 1], *all = few_all;
    PxFile *few_files[FEW], **files = few_files;
    short few_events[2 * FEW] = {}, *events = few_events;
    if (count > FEW) {
        all = calloc(count + 1, sizeof *all);
        files = calloc(count, sizeof *files);
        events = calloc(count, 2 * sizeof *events);
        if (!all || !files || !events) abort();
    }
    int bad = 0;
    for (unsigned long i = 0; i < count; i++) {
        files[i] = fds[i].fd >= 0 ? px_fd_get(fds[i].fd) : nullptr;
        events[i] = fds[i].events;
        bad += fds[i].fd >= 0 && !files[i];
    }
    int result = wait_files(files, events, events + count, all, count, bad ? 0 : timeout_ms);
    for (unsigned long i = 0; i < count; i++) {
        fds[i].revents = files[i] ? events[count + i] : fds[i].fd >= 0 ? POLLNVAL_ : 0;
        if (files[i]) px_file_put(files[i]);
    }
    if (count > FEW) {
        free(all);
        free(files);
        free(events);
    }
    return result < 0 ? result : result + bad;
}

// Whether a call that found the socket not ready should try again: after a wait, unless it must not block or the time
// is over. False with errno.
static bool again(PxFile *f, int flags, short events, int timeout_ms) {
    int e = WSAGetLastError();
    if (e != WSAEWOULDBLOCK) {
        px_fail((DWORD)e);
        return false;
    }
    errno = EAGAIN;
    if ((flags & DONTWAIT) || (atomic_load(&f->flags) & O_NONBLOCK_FLAG)) return false;
    WSAPOLLFD all[2];
    short revents;
    int n = wait_files(&f, &events, &revents, all, 1, timeout_ms ? timeout_ms : -1);
    if (n == 0) errno = EAGAIN;
    return n > 0;
}

// ---- calls ----------------------------------------------------------------------------------------------------------

int px_socket(int family, int type, int protocol) {
    winsock();
    SOCKET s = WSASocketW(family, type & 0xf, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return fail_ws();
    if ((type & 0xf) == SOCK_DGRAM) {
        // Without this an ICMP "port unreachable" from one receiver makes the next receive fail.
        BOOL off = FALSE;
        DWORD n;
        WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, nullptr, 0, &n, nullptr, nullptr); // SIO_UDP_CONNRESET
    }
    return fd_of(s, type);
}

int px_bind(int fd, const struct sockaddr *at, int len) {
    int r;
    WITH_SOCKET(fd, r, bind(f->socket, at, len));
    return r;
}

int px_listen(int fd, int backlog) {
    int r;
    WITH_SOCKET(fd, r, listen(f->socket, backlog));
    return r;
}

int px_accept4(int fd, struct sockaddr *from, int *len, int flags) {
    PxFile *f = socket_of(fd);
    if (!f) return -1;
    SOCKET s;
    int result = -1;
    for (;;) {
        s = atomic_load(&f->shut) ? INVALID_SOCKET : accept(f->socket, from, len);
        if (atomic_load(&f->shut)) {
            if (s != INVALID_SOCKET) closesocket(s);
            errno = EINVAL;
            break;
        }
        if (s != INVALID_SOCKET) {
            result = fd_of(s, flags);
            break;
        }
        if (!again(f, 0, POLLIN_, 0)) break;
    }
    px_file_put(f);
    return result;
}
int px_accept(int fd, struct sockaddr *from, int *len) { return px_accept4(fd, from, len, 0); }

int px_connect(int fd, const struct sockaddr *to, int len) {
    PxFile *f = socket_of(fd);
    if (!f) return -1;
    bool here = (to->sa_family == AF_INET && *(const uint8_t *)&((const struct sockaddr_in *)to)->sin_addr == 127) ||
                (to->sa_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)to)->sin6_addr));
    if (here) { // Windows asks a port that refuses three times, for two seconds; on this computer once is enough
        TCP_INITIAL_RTO_PARAMETERS once = {TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
        DWORD n;
        WSAIoctl(f->socket, SIO_TCP_INITIAL_RTO, &once, sizeof once, nullptr, 0, &n, nullptr, nullptr);
    }
    int r = connect(f->socket, to, len);
    if (r == SOCKET_ERROR && again(f, 0, POLLOUT_, 0)) {
        DWORD e = 0;
        int size = sizeof e;
        getsockopt(f->socket, SOL_SOCKET, SO_ERROR, (char *)&e, &size);
        r = e ? px_fail(e) : 0;
    } else if (r == SOCKET_ERROR && errno == EAGAIN) {
        errno = EINPROGRESS;
    }
    px_file_put(f);
    return r;
}

static int at_most(size_t len) { return len > (1U << 30) ? 1 << 30 : (int)len; }

enum { SEND_PIECE = 65536 }; // no datagram is larger

ptrdiff_t px_socket_write(PxFile *f, const void *data, size_t len, int flags, const void *to, int to_len) {
    // A call that blocks returns when everything is sent.
    size_t sent = 0;
    for (;;) {
        // In pieces: Windows takes a single one whole, however large, and then nobody notices that the other side has
        // stopped reading.
        int piece = (int)(len - sent < SEND_PIECE ? len - sent : SEND_PIECE);
        int n = sendto(f->socket, (const char *)data + sent, piece, flags & ~(DONTWAIT | NOSIGNAL), to, to_len);
        if (n != SOCKET_ERROR) sent += (size_t)n;
        if (n != SOCKET_ERROR && (sent == len || (flags & DONTWAIT) || (atomic_load(&f->flags) & O_NONBLOCK_FLAG)))
            return (ptrdiff_t)sent;
        if (n == SOCKET_ERROR && !again(f, flags, POLLOUT_, atomic_load(&f->send_ms)))
            return sent ? (ptrdiff_t)sent : -1;
    }
}

ptrdiff_t px_socket_read(PxFile *f, void *buf, size_t len, int flags, void *from, int *from_len) {
    for (;;) {
        int n = recvfrom(f->socket, buf, at_most(len), flags & ~(DONTWAIT | NOSIGNAL), from, from_len);
        if (n != SOCKET_ERROR) return n;
        int e = WSAGetLastError();
        // Reading after shutdown() is the end of the stream, not a failure.
        if (e == WSAESHUTDOWN || (e == WSAEWOULDBLOCK && atomic_load(&f->shut))) return 0;
        if (e == WSAEMSGSIZE) return at_most(len);
        if (!again(f, flags, POLLIN_, atomic_load(&f->recv_ms))) return -1;
    }
}

ssize_t px_sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *to, int to_len) {
    PxFile *f = socket_of(fd);
    if (!f) return -1;
    ssize_t r = px_socket_write(f, data, len, flags, to, to_len);
    px_file_put(f);
    return r;
}
ssize_t px_send(int fd, const void *data, size_t len, int flags) { return px_sendto(fd, data, len, flags, nullptr, 0); }

ssize_t px_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from, int *from_len) {
    PxFile *f = socket_of(fd);
    if (!f) return -1;
    ssize_t r = px_socket_read(f, buf, len, flags, from, from_len);
    px_file_put(f);
    return r;
}
ssize_t px_recv(int fd, void *buf, size_t len, int flags) { return px_recvfrom(fd, buf, len, flags, nullptr, nullptr); }

int px_shutdown(int fd, int how) {
    PxFile *f = socket_of(fd);
    if (!f) return -1;
    int r = shutdown(f->socket, how);
    if (r == SOCKET_ERROR) r = fail_ws();
    if (how != SHUT_WR_) { // also when it failed: that is how a thread that waits for connections is woken
        atomic_store(&f->shut, true);
        wake_waiters(f);
    }
    px_file_put(f);
    return r;
}

int px_getsockname(int fd, struct sockaddr *at, int *len) {
    int r;
    WITH_SOCKET(fd, r, getsockname(f->socket, at, len));
    return r;
}

int px_getpeername(int fd, struct sockaddr *at, int *len) {
    int r;
    WITH_SOCKET(fd, r, getpeername(f->socket, at, len));
    return r;
}

int px_getsockopt(int fd, int level, int name, void *value, int *len) {
    int r;
    WITH_SOCKET(fd, r, getsockopt(f->socket, level, name, value, len));
    if (r == 0 && level == SOL_SOCKET && name == SO_ERROR && *(int *)value)
        *(int *)value = px_errno_of(*(DWORD *)value);
    return r;
}

int px_setsockopt(int fd, int level, int name, const void *value, int len) {
    int r;
    // On Windows SO_REUSEADDR lets a second program take a port that is in use. What POSIX means by it (a port whose
    // old connections are still winding down) is always allowed, so the option asks for the opposite: to be alone.
    if (level == SOL_SOCKET && name == SO_REUSEADDR) {
        BOOL on = TRUE;
        WITH_SOCKET(fd, r, setsockopt(f->socket, level, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on));
        return r;
    }
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {
        PxFile *f = socket_of(fd);
        if (!f) return -1;
        const struct timeval *t = value;
        int ms = (int)(t->tv_sec * 1000 + (t->tv_usec + 999) / 1000);
        atomic_store(name == SO_RCVTIMEO ? &f->recv_ms : &f->send_ms, ms);
        px_file_put(f);
        return 0;
    }
    WITH_SOCKET(fd, r, setsockopt(f->socket, level, name, value, len));
    return r;
}

// ---- names ----------------------------------------------------------------------------------------------------------

int px_getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
    winsock();
    return getaddrinfo(host, service, hints, out);
}
void px_freeaddrinfo(struct addrinfo *list) {
    if (list) freeaddrinfo(list);
}

const char *px_gai_strerror(int code) {
    switch (code) {
    case WSAHOST_NOT_FOUND: return "Name or service not known";
    case WSATRY_AGAIN: return "Temporary failure in name resolution";
    case WSANO_RECOVERY: return "Non-recoverable failure in name resolution";
    case WSATYPE_NOT_FOUND: return "Servname not supported for ai_socktype";
    default: return "the name could not be looked up";
    }
}

int px_getnameinfo(const struct sockaddr *at, int len, char *host, size_t host_len, char *service, size_t service_len,
                   int flags) {
    winsock();
    return getnameinfo(at, len, host, (DWORD)host_len, service, (DWORD)service_len, flags);
}

int px_inet_pton(int family, const char *text, void *addr) {
    winsock();
    return inet_pton(family, text, addr);
}
const char *px_inet_ntop(int family, const void *addr, char *buf, int len) {
    winsock();
    return inet_ntop(family, addr, buf, (size_t)len);
}

// ---- pipes ----------------------------------------------------------------------------------------------------------

// A pair of connected sockets over the loopback address, and proof that the other end is ours.
static bool pair(SOCKET ends[2]) {
    winsock();
    ends[0] = ends[1] = INVALID_SOCKET;
    SOCKET door = WSASocketW(AF_INET, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, mine, theirs;
    int len = sizeof at, mine_len = sizeof mine, theirs_len = sizeof theirs;
    bool ok = door != INVALID_SOCKET && bind(door, (struct sockaddr *)&at, sizeof at) == 0 &&
              getsockname(door, (struct sockaddr *)&at, &len) == 0 && listen(door, 1) == 0;
    if (ok) {
        ends[0] = WSASocketW(AF_INET, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        ok = ends[0] != INVALID_SOCKET && connect(ends[0], (struct sockaddr *)&at, sizeof at) == 0 &&
             getsockname(ends[0], (struct sockaddr *)&mine, &mine_len) == 0;
    }
    // Another program could have connected first: such a stranger is turned away.
    while (ok) {
        ends[1] = accept(door, (struct sockaddr *)&theirs, &theirs_len);
        ok = ends[1] != INVALID_SOCKET;
        if (!ok || (theirs.sin_port == mine.sin_port && theirs.sin_addr.s_addr == mine.sin_addr.s_addr)) break;
        closesocket(ends[1]);
    }
    int e = ok ? 0 : WSAGetLastError();
    if (door != INVALID_SOCKET) closesocket(door);
    if (!ok) {
        for (int i = 0; i < 2; i++)
            if (ends[i] != INVALID_SOCKET) closesocket(ends[i]);
        px_fail((DWORD)e);
        return false;
    }
    BOOL on = TRUE;
    for (int i = 0; i < 2; i++) setsockopt(ends[i], IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on);
    return true;
}

int px_socketpair(int family, int type, int protocol, int fds[2]) {
    SOCKET ends[2];
    if (!pair(ends)) return -1;
    for (int i = 0; i < 2; i++) fds[i] = fd_of(ends[i], type);
    return 0;
}

int px_pipe2(int fds[2], int flags) {
    SOCKET ends[2];
    if (!pair(ends)) return -1;
    // One direction only. The writer's end stays readable, which is how it notices that the reader is gone.
    for (int i = 0; i < 2; i++) fds[i] = fd_of(ends[i], flags);
    return 0;
}
int px_pipe(int fds[2]) { return px_pipe2(fds, 0); }
