// What the net tests share.
#pragma once
#include "base/base.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

// Ends an accept() that waits on this port of 127.0.0.1, by connecting to it. Shutting the listener down does it on
// Linux only.
static inline void wake_accept(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in at = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (fd < 0 || connect(fd, (const struct sockaddr *)&at, sizeof at) != 0) die("nobody listens on port %u", port);
    close(fd);
}
