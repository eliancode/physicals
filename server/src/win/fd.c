// Descriptors: the table, and reading and writing through it. See win.h.
#define PX_WINSOCK
#include <winsock2.h>
// clang-format off: winsock2.h has to come before <windows.h>
#include "win/win.h"
// clang-format on
#include <fcntl.h>
#include <stdarg.h>
#include <sys/file.h>
#include <unistd.h>

// From <io.h>, which declares its own `read` and `close` next to them.
__declspec(dllimport) int _open_osfhandle(intptr_t handle, int flags);
__declspec(dllimport) intptr_t _get_osfhandle(int fd);
__declspec(dllimport) int _dup2(int fd, int to);
__declspec(dllimport) int _close(int fd);

// ---- the table ------------------------------------------------------------------------------------------------------

static struct {
    SRWLOCK lock;
    PxFile **files;
    int count;
    bool ready;
} table = {.lock = SRWLOCK_INIT};

static PxKind kind_of(HANDLE h) {
    switch (GetFileType(h)) {
    case FILE_TYPE_CHAR: return PX_CHAR;
    case FILE_TYPE_PIPE: return PX_PIPE;
    default: break;
    }
    FILE_ATTRIBUTE_TAG_INFO info;
    bool dir = GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof info) &&
               (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    return dir ? PX_DIR : PX_FILE;
}

static PxFile *file_new(PxFile f) {
    PxFile *copy = malloc(sizeof *copy);
    if (!copy) abort();
    *copy = f;
    atomic_init(&copy->refs, 1);
    InitializeSRWLock(&copy->position);
    return copy;
}

// Places `f` at the lowest free number from `from` on. The lock is held.
static int place(PxFile *f, int from) {
    int fd = from;
    while (fd < table.count && table.files[fd]) fd++;
    if (fd >= table.count) {
        int count = fd < 64 ? 128 : fd * 2;
        PxFile **files = realloc(table.files, (size_t)count * sizeof *files);
        if (!files) abort();
        memset(files + table.count, 0, (size_t)(count - table.count) * sizeof *files);
        table.files = files;
        table.count = count;
    }
    table.files[fd] = f;
    return fd;
}

// The standard streams keep their numbers, also when the process has none: 0, 1 and 2 are never given to a file.
static void prepare(void) {
    if (table.ready) return;
    static const DWORD standard[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (int i = 0; i < 3; i++) {
        // A copy: the C runtime has the handle too, and closes it when the stream is sent elsewhere.
        HANDLE self = GetCurrentProcess(), h = GetStdHandle(standard[i]);
        if (!h || h == INVALID_HANDLE_VALUE || !DuplicateHandle(self, h, self, &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
            h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
        place(file_new((PxFile){.kind = kind_of(h), .handle = h, .flags = i ? O_WRONLY : O_RDONLY}), i);
    }
    table.ready = true;
}

int px_fd_new(PxFile f) {
    PxFile *file = file_new(f);
    AcquireSRWLockExclusive(&table.lock);
    prepare();
    int fd = place(file, 3);
    ReleaseSRWLockExclusive(&table.lock);
    return fd;
}

int px_fd_of_handle(HANDLE h, int flags) {
    return px_fd_new((PxFile){.kind = kind_of(h), .handle = h, .flags = flags});
}

PxFile *px_fd_get(int fd) {
    AcquireSRWLockExclusive(&table.lock);
    prepare();
    PxFile *f = fd >= 0 && fd < table.count ? table.files[fd] : nullptr;
    if (f) atomic_fetch_add(&f->refs, 1);
    ReleaseSRWLockExclusive(&table.lock);
    if (!f) errno = EBADF;
    return f;
}

void px_file_put(PxFile *f) {
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    if (f->kind == PX_SOCKET)
        closesocket(f->socket);
    else
        CloseHandle(f->handle);
    free(f);
}

int close(int fd) {
    AcquireSRWLockExclusive(&table.lock);
    prepare();
    PxFile *f = fd >= 0 && fd < table.count ? table.files[fd] : nullptr;
    if (f) table.files[fd] = nullptr;
    ReleaseSRWLockExclusive(&table.lock);
    if (!f) {
        errno = EBADF;
        return -1;
    }
    px_file_put(f);
    return 0;
}

static int dup_from(int fd, int from) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    AcquireSRWLockExclusive(&table.lock);
    int copy = place(f, from); // keeps the reference
    ReleaseSRWLockExclusive(&table.lock);
    return copy;
}

int dup(int fd) { return dup_from(fd, 3); }

int dup2(int fd, int to) {
    PxFile *f = px_fd_get(fd);
    if (!f || to < 0) return -1;
    if (fd == to) {
        px_file_put(f);
        return to;
    }
    AcquireSRWLockExclusive(&table.lock);
    PxFile *old = to < table.count ? table.files[to] : nullptr;
    if (to < table.count) table.files[to] = nullptr;
    place(f, to);
    ReleaseSRWLockExclusive(&table.lock);
    if (old) px_file_put(old);
    if (to > 2 || f->kind == PX_SOCKET) return to;
    // printf and what the process starts from now on go there too.
    static const DWORD standard[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    HANDLE copy;
    if (DuplicateHandle(GetCurrentProcess(), f->handle, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        int crt = _open_osfhandle((intptr_t)copy, 0x8000); // _O_BINARY
        FILE *stream = to == 0 ? stdin : to == 1 ? stdout : stderr;
        fflush(stream);
        // Without a console the stream leads nowhere, and has to be opened once before it can lead somewhere.
        if (_fileno(stream) < 0 && !freopen("NUL", to == 0 ? "rb" : "wb", stream)) {}
        if (crt >= 0) {
            _dup2(crt, to);
            if (_fileno(stream) != to && _fileno(stream) >= 0) _dup2(crt, _fileno(stream));
            _close(crt);
            SetStdHandle(standard[to], (HANDLE)_get_osfhandle(to));
        }
    }
    return to;
}

int fcntl(int fd, int what, ...) {
    va_list args;
    va_start(args, what);
    int value = what == F_GETFD || what == F_GETFL ? 0 : va_arg(args, int);
    va_end(args);
    if (what == F_DUPFD || what == F_DUPFD_CLOEXEC) return dup_from(fd, value > 3 ? value : 3);
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    int result = 0;
    if (what == F_GETFD) {
        result = FD_CLOEXEC;
    } else if (what == F_GETFL) {
        result = atomic_load(&f->flags);
    } else if (what == F_SETFL) {
        // Only O_NONBLOCK can be changed later.
        atomic_store(&f->flags, (atomic_load(&f->flags) & ~O_NONBLOCK) | (value & O_NONBLOCK));
    } else if (what != F_SETFD) {
        errno = EINVAL;
        result = -1;
    }
    px_file_put(f);
    return result;
}

// ---- reading and writing --------------------------------------------------------------------------------------------

static DWORD at_most(size_t len) { return len > (1U << 30) ? 1U << 30 : (DWORD)len; }

ssize_t read(int fd, void *buf, size_t len) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    ssize_t result = -1;
    DWORD n = 0;
    if (f->kind == PX_SOCKET) {
        result = px_socket_read(f, buf, len, 0, nullptr, nullptr);
    } else if (f->kind == PX_DIR) {
        errno = EISDIR;
    } else if (ReadFile(f->handle, buf, at_most(len), &n, nullptr)) {
        result = (ssize_t)n;
    } else {
        DWORD e = GetLastError();
        result = e == ERROR_HANDLE_EOF || e == ERROR_BROKEN_PIPE ? 0 : px_fail(e);
    }
    px_file_put(f);
    return result;
}

ssize_t write(int fd, const void *data, size_t len) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    ssize_t result = -1;
    DWORD n = 0;
    if (f->kind == PX_SOCKET) {
        result = px_socket_write(f, data, len, 0, nullptr, 0);
    } else if (WriteFile(f->handle, data, at_most(len), &n, nullptr)) {
        result = (ssize_t)n;
    } else {
        // A handle that was opened for reading only: POSIX calls that a bad descriptor.
        DWORD e = GetLastError();
        result = px_fail(e == ERROR_ACCESS_DENIED ? ERROR_INVALID_HANDLE : e);
    }
    px_file_put(f);
    return result;
}

static ssize_t transfer_at(int fd, void *in, const void *out, size_t len, off_t at) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    if (f->kind != PX_FILE || at < 0) {
        errno = f->kind == PX_DIR ? EISDIR : f->kind == PX_FILE ? EINVAL : ESPIPE;
        px_file_put(f);
        return -1;
    }
    OVERLAPPED where = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)((uint64_t)at >> 32U)};
    LARGE_INTEGER zero = {}, before;
    DWORD n = 0;
    AcquireSRWLockExclusive(&f->position);
    bool known = SetFilePointerEx(f->handle, zero, &before, FILE_CURRENT);
    bool ok =
        in ? ReadFile(f->handle, in, at_most(len), &n, &where) : WriteFile(f->handle, out, at_most(len), &n, &where);
    DWORD e = ok ? 0 : GetLastError();
    if (known) SetFilePointerEx(f->handle, before, nullptr, FILE_BEGIN);
    ReleaseSRWLockExclusive(&f->position);
    px_file_put(f);
    if (ok || (in && e == ERROR_HANDLE_EOF)) return (ssize_t)n;
    return px_fail(e);
}

ssize_t pread(int fd, void *buf, size_t len, off_t at) { return transfer_at(fd, buf, nullptr, len, at); }
ssize_t pwrite(int fd, const void *data, size_t len, off_t at) { return transfer_at(fd, nullptr, data, len, at); }

off_t lseek(int fd, off_t at, int whence) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    LARGE_INTEGER by = {.QuadPart = at}, now = {};
    off_t result = -1;
    if (f->kind != PX_FILE)
        errno = ESPIPE;
    else if (SetFilePointerEx(f->handle, by, &now, (DWORD)whence)) // SEEK_* are Windows's numbers
        result = now.QuadPart;
    else
        errno = EINVAL;
    px_file_put(f);
    return result;
}

int ftruncate(int fd, off_t size) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = size};
    int result =
        SetFileInformationByHandle(f->handle, FileEndOfFileInfo, &end, sizeof end) ? 0 : px_fail(GetLastError());
    px_file_put(f);
    return result;
}

int fsync(int fd) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    // NTFS journals names itself; a folder has nothing to flush.
    int result = f->kind == PX_DIR || FlushFileBuffers(f->handle) ? 0 : px_fail(GetLastError());
    px_file_put(f);
    return result;
}

int isatty(int fd) {
    PxFile *f = px_fd_get(fd);
    if (!f) return 0;
    DWORD mode;
    bool console = f->kind == PX_CHAR && GetConsoleMode(f->handle, &mode);
    px_file_put(f);
    if (!console) errno = ENOTTY;
    return console;
}

// ---- locks ----------------------------------------------------------------------------------------------------------

// Windows locks ranges of bytes, and others cannot read or write those. One byte far behind the end of any file is a
// lock nobody trips over.
int flock(int fd, int how) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    if (f->kind != PX_FILE) {
        px_file_put(f);
        errno = EINVAL;
        return -1;
    }
    OVERLAPPED where = {.Offset = 0, .OffsetHigh = 0x40000000};
    int want = how & (LOCK_SH | LOCK_EX), result = 0;
    int had = atomic_load(&f->locked);
    if (had && had != want) {
        UnlockFileEx(f->handle, 0, 1, 0, &where);
        atomic_store(&f->locked, 0);
        had = 0;
    }
    if (want && !had) {
        DWORD flags = (want == LOCK_EX ? LOCKFILE_EXCLUSIVE_LOCK : 0) | (how & LOCK_NB ? LOCKFILE_FAIL_IMMEDIATELY : 0);
        if (LockFileEx(f->handle, flags, 0, 1, 0, &where)) {
            atomic_store(&f->locked, want);
        } else {
            DWORD e = GetLastError();
            if (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING)
                errno = EWOULDBLOCK;
            else
                px_fail(e);
            result = -1;
        }
    }
    px_file_put(f);
    return result;
}
