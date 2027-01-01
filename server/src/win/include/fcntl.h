// POSIX's <fcntl.h> for Windows (src/win/). Every descriptor is close-on-exec: children get only what proc_start names.
#pragma once
#include "win/px.h"
#include <sys/stat.h>
#include <sys/types.h>

enum {
    O_RDONLY = 0,
    O_WRONLY = 1,
    O_RDWR = 2,
    O_ACCMODE = 3,
    O_APPEND = 0x8,
    O_CREAT = 0x100,
    O_TRUNC = 0x200,
    O_EXCL = 0x400,
    O_NONBLOCK = 0x800, // only for sockets and pipes
    O_DIRECTORY = 0x10000,
    O_NOFOLLOW = 0x20000,
    O_CLOEXEC = 0x80000,
    O_PATH = 0x200000,
};
enum { AT_FDCWD = -100, AT_SYMLINK_NOFOLLOW = 0x100, AT_REMOVEDIR = 0x200, AT_SYMLINK_FOLLOW = 0x400 };
enum { F_DUPFD = 0, F_GETFD = 1, F_SETFD = 2, F_GETFL = 3, F_SETFL = 4, F_DUPFD_CLOEXEC = 1030 };
enum { FD_CLOEXEC = 1 };

int open(const char *path, int flags, ...) PX(open);
int openat(int dir, const char *path, int flags, ...) PX(openat);
int fcntl(int fd, int what, ...) PX(fcntl);
