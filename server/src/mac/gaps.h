// What macOS lacks of the POSIX the server is written against. The Makefile includes this before every C file there;
// src/mac/gaps.c has the functions.
#pragma once
#include <signal.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <xlocale.h>

#define st_atim st_atimespec
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec

// Only for opening relative to a folder. macOS has no such flag for files, and an ordinary open does the same.
#ifndef O_PATH
#define O_PATH 0
#endif

// macOS's monotonic clock goes on while the computer sleeps.
#define CLOCK_BOOTTIME CLOCK_MONOTONIC

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0x10000000
#define SOCK_NONBLOCK 0x20000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 // the sockets themselves are told not to raise SIGPIPE
#endif

int mac_socket(int family, int type, int protocol); // with SOCK_CLOEXEC and SOCK_NONBLOCK; never raises SIGPIPE
int mac_accept4(int fd, struct sockaddr *from, socklen_t *len, int flags);
int mac_pipe2(int ends[2], int flags);
void *mac_memrchr(const void *data, int c, size_t len);
#define socket(family, type, protocol) mac_socket(family, type, protocol)
#define accept4(fd, from, len, flags) mac_accept4(fd, from, len, flags)
#define pipe2(ends, flags) mac_pipe2(ends, flags)
#define memrchr(data, c, len) mac_memrchr(data, c, len)
