// Files and folders by name: opening, attributes, links, renaming, listing. See win.h.
#include "win/win.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

// NtCreateFile's dispositions and options that <winternl.h> may lack, and the reparse data of <ntifs.h>.
enum { NT_OPEN = 1, NT_CREATE = 2, NT_OPEN_IF = 3, NT_OVERWRITE = 4, NT_OVERWRITE_IF = 5 };
enum { NT_DIRECTORY = 0x1, NT_NOT_DIRECTORY = 0x40, NT_OPEN_REPARSE = 0x200000 };
typedef struct Reparse {
    ULONG tag;
    USHORT len, reserved;
    USHORT target_at, target_len, print_at, print_len;
    ULONG flags; // of a symbolic link only; a mount point's text starts here
} Reparse;

NTSTATUS NTAPI NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

// ---- what a handle is -----------------------------------------------------------------------------------------------

static bool is_link_tag(ULONG tag) { return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT; }

static bool is_link(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO info;
    return GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof info) &&
           (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && is_link_tag(info.ReparseTag);
}

static struct timespec from_filetime(FILETIME t) {
    int64_t ticks = (int64_t)((uint64_t)t.dwHighDateTime << 32U | t.dwLowDateTime) - 116444736000000000;
    int64_t seconds = ticks / 10000000, rest = ticks % 10000000;
    if (rest < 0) {
        rest += 10000000;
        seconds--;
    }
    return (struct timespec){.tv_sec = seconds, .tv_nsec = (long)rest * 100};
}

static bool is_program_name(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && (_stricmp(dot, ".exe") == 0 || _stricmp(dot, ".com") == 0);
}

static int stat_handle(HANDLE h, struct stat *st) {
    *st = (struct stat){.st_nlink = 1};
    DWORD type = GetFileType(h);
    if (type == FILE_TYPE_CHAR || type == FILE_TYPE_PIPE) {
        st->st_mode = (type == FILE_TYPE_CHAR ? S_IFCHR : S_IFIFO) | 0600;
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) return px_fail(GetLastError());
    mode_t mode = info.dwFileAttributes & FILE_ATTRIBUTE_READONLY ? 0400 : 0600;
    if (is_link(h)) {
        mode = S_IFLNK | 0777;
    } else if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        mode = S_IFDIR | 0700;
    } else {
        mode |= S_IFREG;
        char *path = px_path_of(h);
        if (path && is_program_name(path)) mode |= 0100;
        free(path);
    }
    st->st_mode = mode;
    st->st_dev = info.dwVolumeSerialNumber;
    st->st_ino = (uint64_t)info.nFileIndexHigh << 32U | info.nFileIndexLow;
    st->st_nlink = info.nNumberOfLinks;
    st->st_size = (off_t)((uint64_t)info.nFileSizeHigh << 32U | info.nFileSizeLow);
    st->st_mtim = from_filetime(info.ftLastWriteTime);
    st->st_atim = from_filetime(info.ftLastAccessTime);
    st->st_ctim = from_filetime(info.ftCreationTime);
    return 0;
}

// Opens to look at or change the thing itself. `nofollow` gives the link instead of what it points to. Placeholders of
// cloud folders are reparse points too, but not links: those are opened as the files they stand for.
static HANDLE open_thing(int dir, const char *path, ACCESS_MASK access, ULONG options, bool nofollow) {
    HANDLE h =
        px_open_at(dir, path, access | FILE_READ_ATTRIBUTES, NT_OPEN, options | (nofollow ? NT_OPEN_REPARSE : 0));
    if (h == INVALID_HANDLE_VALUE || !nofollow || is_link(h)) return h;
    FILE_ATTRIBUTE_TAG_INFO info;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof info) ||
        !(info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return h;
    CloseHandle(h);
    return px_open_at(dir, path, access | FILE_READ_ATTRIBUTES, NT_OPEN, options);
}

int fstatat(int dir, const char *path, struct stat *st, int flags) {
    HANDLE h = open_thing(dir, path, 0, 0, flags & AT_SYMLINK_NOFOLLOW);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int result = stat_handle(h, st);
    CloseHandle(h);
    return result;
}

int stat(const char *path, struct stat *st) { return fstatat(AT_FDCWD, path, st, 0); }
int lstat(const char *path, struct stat *st) { return fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW); }

int fstat(int fd, struct stat *st) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    int result = 0;
    if (f->kind == PX_SOCKET)
        *st = (struct stat){.st_mode = S_IFSOCK | 0600, .st_nlink = 1};
    else
        result = stat_handle(f->handle, st);
    px_file_put(f);
    return result;
}

int access(const char *path, int mode) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (((mode & X_OK) && !(st.st_mode & 0100)) || ((mode & W_OK) && !(st.st_mode & 0200))) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

// ---- opening --------------------------------------------------------------------------------------------------------

static int open_at(int dir, const char *path, int flags) {
    ACCESS_MASK access = FILE_READ_ATTRIBUTES;
    int how = flags & O_ACCMODE;
    if (!(flags & O_PATH)) {
        if (how != O_WRONLY) access |= FILE_GENERIC_READ;
        if (how != O_RDONLY) access |= FILE_GENERIC_WRITE;
        // Without FILE_WRITE_DATA every write goes to the end, also from another process that shares the handle.
        if (flags & O_APPEND) access &= ~(ACCESS_MASK)FILE_WRITE_DATA;
    }
    ULONG options = 0, disposition = NT_OPEN;
    if (flags & O_DIRECTORY)
        options |= NT_DIRECTORY;
    else if (how != O_RDONLY || (flags & O_CREAT))
        options |= NT_NOT_DIRECTORY;
    if (flags & O_CREAT) disposition = flags & O_EXCL ? NT_CREATE : NT_OPEN_IF;
    // A link in the last place is opened as itself, seen, and refused.
    if (flags & (O_NOFOLLOW | O_EXCL)) options |= NT_OPEN_REPARSE;

    HANDLE h = px_open_at(dir, path, access, disposition, options);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if ((flags & O_NOFOLLOW) && is_link(h)) {
        CloseHandle(h);
        errno = flags & O_DIRECTORY ? ENOTDIR : ELOOP;
        return -1;
    }
    if (flags & O_TRUNC) {
        FILE_END_OF_FILE_INFO end = {};
        if (GetFileType(h) == FILE_TYPE_DISK && !SetFileInformationByHandle(h, FileEndOfFileInfo, &end, sizeof end)) {
            px_fail(GetLastError());
            CloseHandle(h);
            return -1;
        }
    }
    return px_fd_of_handle(h, flags & (O_ACCMODE | O_APPEND));
}

int open(const char *path, int flags, ...) { return open_at(AT_FDCWD, path, flags); }
int openat(int dir, const char *path, int flags, ...) { return open_at(dir, path, flags); }

int mkdirat(int dir, const char *path, mode_t mode) {
    HANDLE h = px_open_at(dir, path, FILE_READ_ATTRIBUTES, NT_CREATE, NT_DIRECTORY);
    if (h == INVALID_HANDLE_VALUE) return -1;
    CloseHandle(h);
    return 0;
}
int mkdir(const char *path, mode_t mode) { return mkdirat(AT_FDCWD, path, mode); }

// ---- removing and renaming ------------------------------------------------------------------------------------------

static NTSTATUS set_info(HANDLE h, void *info, size_t len, int class) {
    IO_STATUS_BLOCK io = {};
    return NtSetInformationFile(h, &io, info, (ULONG)len, (FILE_INFORMATION_CLASS)class);
}

// Not every filesystem (and no old Windows) has the calls that treat an open file as POSIX does.
static bool unsupported(NTSTATUS s) {
    return s == (NTSTATUS)0xC0000003 || s == (NTSTATUS)0xC000000D || s == (NTSTATUS)0xC00000BB ||
           s == (NTSTATUS)0xC0000010 || s == (NTSTATUS)0xC0000002;
}

int unlinkat(int dir, const char *path, int flags) {
    HANDLE h = open_thing(dir, path, DELETE | FILE_WRITE_ATTRIBUTES, 0, true);
    if (h == INVALID_HANDLE_VALUE) return -1;
    BY_HANDLE_FILE_INFORMATION is;
    bool folder = GetFileInformationByHandle(h, &is) && (is.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !is_link(h);
    int result = 0;
    if (folder != !!(flags & AT_REMOVEDIR)) {
        errno = folder ? EISDIR : ENOTDIR;
        result = -1;
    } else {
        struct {
            ULONG flags;
        } posix = {0x1 | 0x2 | 0x10};                            // DELETE, POSIX_SEMANTICS, IGNORE_READONLY_ATTRIBUTE
        NTSTATUS status = set_info(h, &posix, sizeof posix, 64); // FileDispositionInformationEx
        if (unsupported(status)) {
            FILE_BASIC_INFO basic = {};
            if (is.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
                basic.FileAttributes = is.dwFileAttributes & ~(DWORD)FILE_ATTRIBUTE_READONLY;
                SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof basic);
            }
            BOOLEAN gone = TRUE;
            status = set_info(h, &gone, sizeof gone, 13); // FileDispositionInformation
        }
        if (!NT_SUCCESS(status)) result = px_fail_status(status);
    }
    CloseHandle(h);
    return result;
}
int unlink(const char *path) { return unlinkat(AT_FDCWD, path, 0); }
int rmdir(const char *path) { return unlinkat(AT_FDCWD, path, AT_REMOVEDIR); }

// FILE_RENAME_INFORMATION and FILE_LINK_INFORMATION have the same shape.
typedef struct NewName {
    ULONG flags; // the old calls read its first byte: replace
    HANDLE root;
    ULONG len;
    WCHAR name[];
} NewName;

// Gives the open file `h` the name `to` below `dir`: a new name (`class` 65, 10) or a second one (72, 11).
static int name_it(HANDLE h, int dir, const char *to, bool replace, int posix_class, int old_class) {
    // The folder it goes to, opened once, so that nothing swaps it in between.
    const char *leaf = to;
    for (const char *p = to; *p; p++)
        if ((*p == '/' || *p == '\\') && p[1]) leaf = p + 1;
    size_t lead = (size_t)(leaf - to), leaf_len = strcspn(leaf, "/\\");
    char *parent = calloc(lead + 2, 1);
    char *name = calloc(leaf_len + 1, 1);
    if (!parent || !name) abort();
    memcpy(parent, lead ? to : ".", lead ? lead : 1);
    memcpy(name, leaf, leaf_len);
    int result = -1;
    HANDLE root = INVALID_HANDLE_VALUE;
    wchar_t *wide = nullptr;
    if (!leaf_len || strchr(name, ':') || name[leaf_len - 1] == '.' || name[leaf_len - 1] == ' ')
        errno = EINVAL;
    else if ((wide = px_wide(name)))
        root = px_open_at(dir, parent, FILE_LIST_DIRECTORY | FILE_TRAVERSE, NT_OPEN, NT_DIRECTORY);
    if (root != INVALID_HANDLE_VALUE) {
        size_t bytes = wcslen(wide) * sizeof *wide, len = sizeof(NewName) + bytes + sizeof *wide;
        NewName *info = calloc(1, len);
        if (!info) abort();
        *info = (NewName){.flags = replace ? 0x1 | 0x2 | 0x40 : 0, .root = root, .len = (ULONG)bytes};
        memcpy(info->name, wide, bytes); // NOLINT(bugprone-not-null-terminated-result): calloc ended it
        for (int attempt = 0;; attempt++) {
            info->flags = replace ? 0x1 | 0x2 | 0x40 : 0; // REPLACE_IF_EXISTS, POSIX_SEMANTICS, IGNORE_READONLY
            NTSTATUS status = set_info(h, info, len, posix_class);
            if (unsupported(status)) {
                info->flags = replace;
                status = set_info(h, info, len, old_class);
            }
            if (NT_SUCCESS(status)) {
                result = 0;
                break;
            }
            // Someone looks at the file, or at one inside the folder: a scanner is done in a moment.
            bool busy = status == (NTSTATUS)0xC0000043 || status == (NTSTATUS)0xC0000022;
            if (!busy || attempt == 20) {
                px_fail_status(status);
                break;
            }
            Sleep(attempt < 10 ? 5 : 50);
        }
        free(info);
        CloseHandle(root);
    }
    free(wide);
    free(parent);
    free(name);
    return result;
}

int px_renameat(int from_dir, const char *from, int to_dir, const char *to) {
    HANDLE h = open_thing(from_dir, from, DELETE, 0, true);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int result = name_it(h, to_dir, to, true, 65, 10);
    CloseHandle(h);
    return result;
}
int px_rename(const char *from, const char *to) { return px_renameat(AT_FDCWD, from, AT_FDCWD, to); }

int linkat(int from_dir, const char *from, int to_dir, const char *to, int flags) {
    HANDLE h = open_thing(from_dir, from, FILE_WRITE_ATTRIBUTES, 0, !(flags & AT_SYMLINK_FOLLOW));
    if (h == INVALID_HANDLE_VALUE) return -1;
    int result = name_it(h, to_dir, to, false, 72, 11);
    CloseHandle(h);
    return result;
}
int link(const char *from, const char *to) { return linkat(AT_FDCWD, from, AT_FDCWD, to, 0); }

// ---- symbolic links -------------------------------------------------------------------------------------------------

// The full path of `path` below `dir`, UTF-8, to free().
static char *full_path(int dir, const char *path) {
    bool absolute = path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':');
    if (dir == AT_FDCWD || absolute) return _strdup(path);
    PxFile *f = px_fd_get(dir);
    char *base = f ? px_path_of(f->handle) : nullptr;
    if (f) px_file_put(f);
    size_t len = base ? strlen(base) + strlen(path) + 2 : 0;
    char *full = base ? calloc(len, 1) : nullptr;
    if (full) snprintf(full, len, "%s/%s", base, path);
    free(base);
    return full;
}

int symlinkat(const char *target, int dir, const char *path) {
    char *at = full_path(dir, path);
    wchar_t *wide = at ? px_wide_path(at) : nullptr, *to = wide ? px_wide(target) : nullptr;
    int result = -1;
    if (to) {
        for (wchar_t *p = to; *p; p++)
            if (*p == L'/') *p = L'\\';
        // Windows wants to know whether the link stands for a folder.
        size_t len = strlen(at) + strlen(target) + 5;
        char *there = calloc(len, 1);
        if (!there) abort();
        bool absolute = target[0] == '/' || target[0] == '\\' || (target[0] && target[1] == ':');
        snprintf(there, len, absolute ? "%.0s%s" : "%s/../%s", at, target);
        struct stat st;
        bool folder = stat(there, &st) == 0 && S_ISDIR(st.st_mode);
        free(there);
        // Allowed without being an administrator only when the developer mode is on.
        DWORD flags = 0x2 | (folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
        result = CreateSymbolicLinkW(wide, to, flags) ? 0 : px_fail(GetLastError());
    }
    free(to);
    free(wide);
    free(at);
    return result;
}
int symlink(const char *target, const char *path) { return symlinkat(target, AT_FDCWD, path); }

ssize_t readlinkat(int dir, const char *path, char *buf, size_t len) {
    HANDLE h = open_thing(dir, path, 0, 0, true);
    if (h == INVALID_HANDLE_VALUE) return -1;
    alignas(8) char data[16384 + 16];
    DWORD got = 0;
    if (!is_link(h) || !DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, data, sizeof data - 2, &got, nullptr)) {
        CloseHandle(h);
        errno = EINVAL;
        return -1;
    }
    CloseHandle(h);
    const Reparse *r = (const Reparse *)data;
    const char *text = data + (r->tag == IO_REPARSE_TAG_SYMLINK ? sizeof(Reparse) : offsetof(Reparse, flags));
    bool print = r->print_len > 0;
    size_t units = (print ? r->print_len : r->target_len) / sizeof(wchar_t);
    wchar_t *wide = calloc(units + 1, sizeof *wide);
    if (!wide) abort();
    memcpy(wide, text + (print ? r->print_at : r->target_at), units * sizeof *wide);
    char *target = px_utf8(wide);
    free(wide);
    if (!target) return -1;
    size_t n = strlen(target) < len ? strlen(target) : len;
    for (size_t i = 0; i < n; i++) buf[i] = target[i] == '\\' ? '/' : target[i];
    free(target);
    return (ssize_t)n;
}
ssize_t readlink(const char *path, char *buf, size_t len) { return readlinkat(AT_FDCWD, path, buf, len); }

// realpath(path, nullptr)
char *px_realpath(const char *path, char *unused) {
    HANDLE h = open_thing(AT_FDCWD, path, 0, 0, false);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    char *real = px_path_of(h);
    CloseHandle(h);
    return real;
}

// ---- modes and times ------------------------------------------------------------------------------------------------

static int set_basic(HANDLE h, const FILE_BASIC_INFO *info) {
    return SetFileInformationByHandle(h, FileBasicInfo, (void *)info, sizeof *info) ? 0 : px_fail(GetLastError());
}

// Windows has no modes. Its read-only mark is no stand-in: it would keep a file from being replaced or removed.
int chmod(const char *path, mode_t mode) { return access(path, F_OK); }

int fchmod(int fd, mode_t mode) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    px_file_put(f);
    return 0;
}

static int64_t ticks_of(const struct timespec *t) {
    if (t->tv_nsec == UTIME_OMIT) return 0; // 0 leaves it as it is
    if (t->tv_nsec == UTIME_NOW) {
        FILETIME now;
        GetSystemTimePreciseAsFileTime(&now);
        return (int64_t)((uint64_t)now.dwHighDateTime << 32U | now.dwLowDateTime);
    }
    return (int64_t)t->tv_sec * 10000000 + t->tv_nsec / 100 + 116444736000000000;
}

static int set_times(HANDLE h, const struct timespec times[2]) {
    static const struct timespec now[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_NOW}};
    if (!times) times = now;
    FILE_BASIC_INFO info = {.LastAccessTime.QuadPart = ticks_of(&times[0]),
                            .LastWriteTime.QuadPart = ticks_of(&times[1])};
    return set_basic(h, &info);
}

int futimens(int fd, const struct timespec times[2]) {
    PxFile *f = px_fd_get(fd);
    if (!f) return -1;
    int result = set_times(f->handle, times);
    px_file_put(f);
    return result;
}

int utimensat(int dir, const char *path, const struct timespec times[2], int flags) {
    HANDLE h = open_thing(dir, path, FILE_WRITE_ATTRIBUTES, 0, flags & AT_SYMLINK_NOFOLLOW);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int result = set_times(h, times);
    CloseHandle(h);
    return result;
}

int statvfs(const char *path, struct statvfs *out) {
    wchar_t *wide = px_wide_path(path);
    ULARGE_INTEGER mine, all;
    int result = wide ? (GetDiskFreeSpaceExW(wide, &mine, &all, nullptr) ? 0 : px_fail(GetLastError())) : -1;
    if (result == 0) *out = (struct statvfs){.f_bavail = mine.QuadPart, .f_blocks = all.QuadPart, .f_frsize = 1};
    free(wide);
    return result;
}

int chdir(const char *path) {
    wchar_t *wide = px_wide_path(path);
    // The current folder cannot carry the long-path prefix.
    wchar_t *plain = wide && wcsncmp(wide, L"\\\\?\\UNC\\", 8) != 0 && wcslen(wide) > 4 ? wide + 4 : wide;
    int result = wide ? (SetCurrentDirectoryW(plain) ? 0 : px_fail(GetLastError())) : -1;
    free(wide);
    return result;
}

char *getcwd(char *buf, size_t len) {
    wchar_t wide[4096];
    DWORD n = GetCurrentDirectoryW(4096, wide);
    char *path = n && n < 4096 ? px_utf8(wide) : nullptr;
    if (!path || strlen(path) >= len) {
        errno = ERANGE;
        free(path);
        return nullptr;
    }
    for (size_t i = 0; i <= strlen(path); i++) buf[i] = path[i] == '\\' ? '/' : path[i];
    free(path);
    return buf;
}

// ---- listing --------------------------------------------------------------------------------------------------------

struct DIR {
    int fd;
    bool restart;
    alignas(8) char block[65536];
    size_t at; // of the next entry in the block; SIZE_MAX: read another one
    struct dirent entry;
};

DIR *fdopendir(int fd) {
    PxFile *f = px_fd_get(fd);
    if (!f) return nullptr;
    bool folder = f->kind == PX_DIR;
    px_file_put(f);
    if (!folder) {
        errno = ENOTDIR;
        return nullptr;
    }
    DIR *d = calloc(1, sizeof *d);
    if (!d) return nullptr;
    d->fd = fd;
    d->restart = true;
    d->at = SIZE_MAX;
    return d;
}

DIR *opendir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    DIR *d = fd >= 0 ? fdopendir(fd) : nullptr;
    if (!d && fd >= 0) close(fd);
    return d;
}

struct dirent *readdir(DIR *d) {
    if (d->at == SIZE_MAX) {
        PxFile *f = px_fd_get(d->fd);
        if (!f) return nullptr;
        FILE_INFO_BY_HANDLE_CLASS what = d->restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo;
        bool ok = GetFileInformationByHandleEx(f->handle, what, d->block, sizeof d->block);
        DWORD e = ok ? 0 : GetLastError();
        px_file_put(f);
        if (!ok) {
            // The end leaves errno alone, as POSIX has it.
            if (e != ERROR_NO_MORE_FILES && e != ERROR_FILE_NOT_FOUND) px_fail(e);
            return nullptr;
        }
        d->restart = false;
        d->at = 0;
    }
    const FILE_ID_BOTH_DIR_INFO *info = (const FILE_ID_BOTH_DIR_INFO *)(d->block + d->at);
    d->at = info->NextEntryOffset ? d->at + info->NextEntryOffset : SIZE_MAX;
    int n = WideCharToMultiByte(CP_UTF8, 0, info->FileName, (int)(info->FileNameLength / sizeof(WCHAR)),
                                d->entry.d_name, sizeof d->entry.d_name - 1, nullptr, nullptr);
    d->entry.d_name[n > 0 ? n : 0] = '\0';
    bool link = (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && is_link_tag(info->EaSize);
    d->entry.d_type = link ? DT_LNK : info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? DT_DIR : DT_REG;
    return &d->entry;
}

void rewinddir(DIR *d) {
    d->restart = true;
    d->at = SIZE_MAX;
}

int closedir(DIR *d) {
    int result = close(d->fd);
    free(d);
    return result;
}

int dirfd(DIR *d) { return d->fd; }
