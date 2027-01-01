// POSIX's <arpa/inet.h> for Windows (src/win/).
#pragma once
#include <netinet/in.h>
int inet_pton(int family, const char *text, void *addr) PX(inet_pton);
const char *inet_ntop(int family, const void *addr, char *buf, socklen_t len) PX(inet_ntop);
