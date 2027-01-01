// POSIX's <sys/socket.h> for Windows (src/win/). The address types have Winsock's layout.
#pragma once
#include "win/px.h"
#include <stdint.h>
#include <sys/types.h>
typedef int socklen_t;
typedef unsigned short sa_family_t;
struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};
struct sockaddr_storage {
    sa_family_t ss_family;
    alignas(8) char ss_data[120];
};
enum { AF_UNSPEC = 0, AF_UNIX = 1, AF_INET = 2, AF_INET6 = 23 };
enum { SOCK_STREAM = 1, SOCK_DGRAM = 2, SOCK_CLOEXEC = 0x80000, SOCK_NONBLOCK = 0x800 };
enum { SOL_SOCKET = 0xffff };
enum {
    SO_REUSEADDR = 0x4,
    SO_KEEPALIVE = 0x8,
    SO_BROADCAST = 0x20,
    SO_LINGER = 0x80,
    SO_SNDBUF = 0x1001,
    SO_RCVBUF = 0x1002,
    SO_SNDTIMEO = 0x1005,
    SO_RCVTIMEO = 0x1006,
    SO_ERROR = 0x1007,
    SO_TYPE = 0x1008
};
enum { SHUT_RD = 0, SHUT_WR = 1, SHUT_RDWR = 2 };
enum { MSG_PEEK = 2, MSG_WAITALL = 8, MSG_DONTWAIT = 0x40, MSG_NOSIGNAL = 0x4000 };
struct linger {
    unsigned short l_onoff, l_linger;
};
#define SOMAXCONN 128

int socket(int family, int type, int protocol) PX(socket);
int socketpair(int family, int type, int protocol, int ends[2]) PX(socketpair);
int bind(int fd, const struct sockaddr *at, socklen_t len) PX(bind);
int listen(int fd, int backlog) PX(listen);
int accept(int fd, struct sockaddr *from, socklen_t *len) PX(accept);
int accept4(int fd, struct sockaddr *from, socklen_t *len, int flags) PX(accept4);
int connect(int fd, const struct sockaddr *to, socklen_t len) PX(connect);
ssize_t send(int fd, const void *data, size_t len, int flags) PX(send);
ssize_t recv(int fd, void *buf, size_t len, int flags) PX(recv);
ssize_t sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *to, socklen_t to_len) PX(sendto);
ssize_t recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from, socklen_t *from_len) PX(recvfrom);
int shutdown(int fd, int how) PX(shutdown);
int getsockname(int fd, struct sockaddr *at, socklen_t *len) PX(getsockname);
int getpeername(int fd, struct sockaddr *at, socklen_t *len) PX(getpeername);
int getsockopt(int fd, int level, int name, void *value, socklen_t *len) PX(getsockopt);
int setsockopt(int fd, int level, int name, const void *value, socklen_t len) PX(setsockopt);
