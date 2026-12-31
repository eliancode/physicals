// POSIX's <netdb.h> for Windows (src/win/). The struct has Winsock's layout.
#pragma once
#include <netinet/in.h>
struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    char *ai_canonname;
    struct sockaddr *ai_addr;
    struct addrinfo *ai_next;
};
enum { AI_PASSIVE = 1, AI_CANONNAME = 2, AI_NUMERICHOST = 4, AI_NUMERICSERV = 8, AI_ADDRCONFIG = 0x400 };
enum { NI_NUMERICHOST = 2, NI_NUMERICSERV = 8 };
enum { EAI_AGAIN = 11002, EAI_FAIL = 11003, EAI_NONAME = 11001 };
int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **out)
    PX(getaddrinfo);
void freeaddrinfo(struct addrinfo *list) PX(freeaddrinfo);
const char *gai_strerror(int code) PX(gai_strerror);
int getnameinfo(const struct sockaddr *at, socklen_t len, char *host, size_t host_len, char *service,
                size_t service_len, int flags) PX(getnameinfo);
