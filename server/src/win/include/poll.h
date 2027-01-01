// POSIX's <poll.h> for Windows (src/win/). Sockets and pipes can be waited for; a file is always ready.
#pragma once
#include "win/px.h"
struct pollfd {
    int fd;
    short events, revents;
};
enum { POLLIN = 1, POLLPRI = 2, POLLOUT = 4, POLLERR = 8, POLLHUP = 16, POLLNVAL = 32 };
typedef unsigned long nfds_t;
int poll(struct pollfd *fds, nfds_t count, int timeout_ms) PX(poll);
