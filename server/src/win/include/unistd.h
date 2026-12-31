// POSIX's <unistd.h> as far as the server uses it, for Windows (src/win/). These headers stand in for the ones Windows
// does not have; the functions carry a prefix in the object files, so that no library that expects the C runtime's own
// `read` or `close` gets ours.
#pragma once
#include "win/px.h"
#include <process.h> // getpid, _exit
#include <stdio.h>
#include <sys/types.h>

enum { F_OK = 0, X_OK = 1, W_OK = 2, R_OK = 4 };

int close(int fd) PX(close);
ssize_t read(int fd, void *buf, size_t len) PX(read);
ssize_t write(int fd, const void *data, size_t len) PX(write);
ssize_t pread(int fd, void *buf, size_t len, off_t at) PX(pread);
ssize_t pwrite(int fd, const void *data, size_t len, off_t at) PX(pwrite);
off_t lseek(int fd, off_t at, int whence) PX(lseek);
int ftruncate(int fd, off_t size) PX(ftruncate);
int fsync(int fd) PX(fsync);
int dup(int fd) PX(dup);
int dup2(int fd, int to) PX(dup2);
int pipe(int ends[2]) PX(pipe);              // both ends are sockets, so that poll() can wait for them
int pipe2(int ends[2], int flags) PX(pipe2); // O_CLOEXEC, which everything here is anyway, and O_NONBLOCK
int isatty(int fd) PX(isatty);
int access(const char *path, int mode) PX(access);
int unlink(const char *path) PX(unlink);
int unlinkat(int dir, const char *path, int flags) PX(unlinkat);
int rmdir(const char *path) PX(rmdir);
int link(const char *from, const char *to) PX(link);
int linkat(int from_dir, const char *from, int to_dir, const char *to, int flags) PX(linkat);
int symlink(const char *target, const char *path) PX(symlink);
int symlinkat(const char *target, int dir, const char *path) PX(symlinkat);
ssize_t readlink(const char *path, char *buf, size_t len) PX(readlink);
ssize_t readlinkat(int dir, const char *path, char *buf, size_t len) PX(readlinkat);
int chdir(const char *path) PX(chdir);
char *getcwd(char *buf, size_t len) PX(getcwd);
unsigned sleep(unsigned seconds) PX(sleep);
int usleep(unsigned micros) PX(usleep);
