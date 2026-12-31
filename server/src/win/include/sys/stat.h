// POSIX's <sys/stat.h> for Windows (src/win/). Windows guards files with access lists, not modes: what is written below
// the user's own folder is private to them. The modes reported here are the owner's: 0600, and 0700 for folders and
// programs.
#pragma once
#include "win/px.h"
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

struct stat {
    uint64_t st_dev, st_ino;
    mode_t st_mode;
    unsigned st_nlink;
    unsigned st_uid;
    off_t st_size;
    struct timespec st_atim, st_mtim, st_ctim;
};
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec

#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFIFO 0010000
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
enum { S_IRUSR = 0400, S_IWUSR = 0200, S_IXUSR = 0100, S_IRWXU = 0700 };
#define UTIME_NOW ((1L << 30) - 1L)
#define UTIME_OMIT ((1L << 30) - 2L)

int stat(const char *path, struct stat *st) PX(stat);
int lstat(const char *path, struct stat *st) PX(lstat);
int fstat(int fd, struct stat *st) PX(fstat);
int fstatat(int dir, const char *path, struct stat *st, int flags) PX(fstatat);
int mkdir(const char *path, mode_t mode) PX(mkdir);
int mkdirat(int dir, const char *path, mode_t mode) PX(mkdirat);
int chmod(const char *path, mode_t mode) PX(chmod); // checks that it is there; there are no modes
int fchmod(int fd, mode_t mode) PX(fchmod);
static inline mode_t umask(mode_t mask) { return mask; }
int futimens(int fd, const struct timespec times[2]) PX(futimens);
int utimensat(int dir, const char *path, const struct timespec times[2], int flags) PX(utimensat);
