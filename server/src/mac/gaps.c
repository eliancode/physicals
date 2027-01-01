// See gaps.h.
#include "mac/gaps.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#undef socket

static void set_flags(int fd, int flags) {
    if (flags & SOCK_CLOEXEC) fcntl(fd, F_SETFD, FD_CLOEXEC);
    int now = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags & SOCK_NONBLOCK ? now | O_NONBLOCK : now & ~O_NONBLOCK);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
}

int mac_socket(int family, int type, int protocol) {
    int fd = socket(family, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK), protocol);
    if (fd >= 0) set_flags(fd, type);
    return fd;
}

int mac_accept4(int fd, struct sockaddr *from, socklen_t *len, int flags) {
    int got = accept(fd, from, len);
    if (got >= 0) set_flags(got, flags);
    return got;
}

int mac_pipe2(int ends[2], int flags) {
    if (pipe(ends) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        if (flags & O_CLOEXEC) fcntl(ends[i], F_SETFD, FD_CLOEXEC);
        if (flags & O_NONBLOCK) fcntl(ends[i], F_SETFL, fcntl(ends[i], F_GETFL) | O_NONBLOCK);
    }
    return 0;
}

void *mac_memrchr(const void *data, int c, size_t len) {
    const unsigned char *p = data;
    while (len--)
        if (p[len] == (unsigned char)c) return (void *)(p + len);
    return nullptr;
}
