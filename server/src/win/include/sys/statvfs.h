// POSIX's <sys/statvfs.h> for Windows (src/win/): only the free space.
#pragma once
#include "win/px.h"
#include <stdint.h>
struct statvfs {
    uint64_t f_bavail, f_blocks;
    uint64_t f_frsize;
};
int statvfs(const char *path, struct statvfs *out) PX(statvfs);
