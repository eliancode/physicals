// What only Linux does this way. See os.h.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

int event_new(void) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) die("cannot make an eventfd: %s", strerror(errno));
    return fd;
}

void event_set(int fd) {
    uint64_t one = 1;
    while (write(fd, &one, sizeof one) < 0 && errno == EINTR) {}
}

void event_clear(int fd) {
    uint64_t count;
    // Nonblocking, so it is safe under a mutex.
    while (read(fd, &count, sizeof count) < 0 && errno == EINTR) {}
}

int temp_fd(const char *name) { return memfd_create(name, MFD_CLOEXEC); }

// The kernel does the walk, in one step that nothing can come between.
int open_beneath(int root, const char *path, int flags) {
    struct open_how how = {.flags = (uint64_t)(flags | O_CLOEXEC), .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS};
    for (int attempt = 0;; attempt++) {
        long fd = syscall(SYS_openat2, root, *path ? path : ".", &how, sizeof how);
        // EAGAIN: something was renamed while the kernel walked the path.
        if (fd >= 0 || (errno != EAGAIN && errno != EINTR) || attempt == 100) return (int)fd;
    }
}

static Str read_link(Arena *a, const char *link) {
    char real[4096];
    ssize_t n = readlink(link, real, sizeof real);
    return n < 0 || n == sizeof real ? STR_NONE : str_dup(a, (Str){real, (size_t)n});
}

Str fd_path(Arena *a, int fd) {
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    return read_link(a, link);
}

// A program that an update has replaced meanwhile is named with " (deleted)" behind it. The new one is at the old name.
Str self_exe(Arena *a) {
    Str real = read_link(a, "/proc/self/exe");
    if (!str_is_some(real)) return S("/proc/self/exe");
    return str_ends(real, S(" (deleted)")) && !file_exists(real) ? str_sub(real, 0, real.len - 10) : real;
}

int cpu_count(void) {
    cpu_set_t set;
    return sched_getaffinity(0, sizeof set, &set) == 0 ? CPU_COUNT(&set) : 2;
}

void random_bytes(void *out, size_t len) {
    char *p = out;
    while (len) {
        ssize_t n = getrandom(p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) die("getrandom: %s", strerror(errno));
        p += n;
        len -= (size_t)n;
    }
}
