// POSIX's <dirent.h> for Windows (src/win/).
#pragma once
#include "win/px.h"
struct dirent {
    unsigned char d_type;
    char d_name[1024]; // 255 UTF-16 units are at most 765 bytes of UTF-8
};
enum { DT_UNKNOWN = 0, DT_DIR = 4, DT_REG = 8, DT_LNK = 10 };
typedef struct DIR DIR;
DIR *opendir(const char *path) PX(opendir);
DIR *fdopendir(int fd) PX(fdopendir);
struct dirent *readdir(DIR *d) PX(readdir);
void rewinddir(DIR *d) PX(rewinddir);
int closedir(DIR *d) PX(closedir);
int dirfd(DIR *d) PX(dirfd);
