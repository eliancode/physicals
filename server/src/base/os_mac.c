// What only macOS does this way. See os.h.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <unistd.h>

// ---- events ---------------------------------------------------------------------------------------------------------
// A kqueue with one event that is triggered by hand. The queue itself can be polled.

enum { EVENT_ID = 1 };

int event_new(void) {
    int fd = kqueue();
    if (fd < 0) die("cannot make a kqueue: %s", strerror(errno));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    struct kevent e;
    EV_SET(&e, EVENT_ID, EVFILT_USER, EV_ADD, NOTE_FFNOP, 0, nullptr);
    if (kevent(fd, &e, 1, nullptr, 0, nullptr) != 0) die("cannot make an event: %s", strerror(errno));
    return fd;
}

// Without EV_CLEAR a triggered event stays readable.
void event_set(int fd) {
    struct kevent e;
    EV_SET(&e, EVENT_ID, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    while (kevent(fd, &e, 1, nullptr, 0, nullptr) != 0 && errno == EINTR) {}
}

void event_clear(int fd) {
    struct kevent e[2];
    EV_SET(&e[0], EVENT_ID, EVFILT_USER, EV_DELETE, 0, 0, nullptr);
    EV_SET(&e[1], EVENT_ID, EVFILT_USER, EV_ADD, NOTE_FFNOP, 0, nullptr);
    while (kevent(fd, e, 2, nullptr, 0, nullptr) != 0 && errno == EINTR) {}
}

int temp_fd(const char *name) {
    Arena *a = arena_new();
    char *path = str_c(a, path_join(a, temp_root(a), str_fmt(a, ".%s-XXXXXX", name)));
    int fd = mkostemp(path, O_CLOEXEC);
    int e = errno;
    if (fd >= 0) unlink(path);
    arena_free(a);
    errno = e;
    return fd;
}

Str fd_path(Arena *a, int fd) {
    char real[MAXPATHLEN];
    return fcntl(fd, F_GETPATH, real) == 0 ? str_dup(a, str_from(real)) : STR_NONE;
}

Str self_exe(Arena *a) {
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) != 0) die("this program's path is too long");
    Str real = path_real(a, str_from(path));
    return str_is_some(real) ? real : str_dup(a, str_from(path));
}

int cpu_count(void) {
    int count = 0;
    size_t size = sizeof count;
    return sysctlbyname("hw.logicalcpu", &count, &size, nullptr, 0) == 0 && count > 0 ? count : 2;
}

void random_bytes(void *out, size_t len) { arc4random_buf(out, len); }
