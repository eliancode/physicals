// POSIX's <netinet/in.h> for Windows (src/win/).
#pragma once
#include <sys/socket.h>
typedef uint32_t in_addr_t;
struct in_addr {
    in_addr_t s_addr;
};
struct sockaddr_in {
    sa_family_t sin_family;
    uint16_t sin_port;
    struct in_addr sin_addr;
    char sin_zero[8];
};
struct in6_addr {
    uint8_t s6_addr[16];
};
struct sockaddr_in6 {
    sa_family_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};
enum { IPPROTO_IP = 0, IPPROTO_TCP = 6, IPPROTO_UDP = 17, IPPROTO_IPV6 = 41 };
enum { INET_ADDRSTRLEN = 22, INET6_ADDRSTRLEN = 65, IPV6_V6ONLY = 27 };
#define INADDR_ANY ((in_addr_t)0)
#define INADDR_LOOPBACK ((in_addr_t)0x7f000001)
#define INADDR_BROADCAST ((in_addr_t)0xffffffff)
// Windows runs on little-endian machines only.
static inline uint16_t htons(uint16_t v) { return __builtin_bswap16(v); }
static inline uint16_t ntohs(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
static inline uint32_t ntohl(uint32_t v) { return __builtin_bswap32(v); }
static inline bool in6_begins(const struct in6_addr *ip, const char *bytes, size_t len) {
    return __builtin_memcmp(ip->s6_addr, bytes, len) == 0;
}
#define IN6_IS_ADDR_UNSPECIFIED(ip) in6_begins(ip, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)
#define IN6_IS_ADDR_V4MAPPED(ip) in6_begins(ip, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12)
