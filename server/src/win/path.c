// Paths, errors and opening by path. See win.h.
#include "win/win.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

// ---- errors ---------------------------------------------------------------------------------------------------------

int px_errno_of(DWORD error) {
    switch (error) {
    case ERROR_SUCCESS: return 0;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_NOT_READY:
    case ERROR_DELETE_PENDING: return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_CANNOT_MAKE:
    case ERROR_WRITE_PROTECT:
    case ERROR_NETWORK_ACCESS_DENIED: return EACCES;
    case ERROR_PRIVILEGE_NOT_HELD: return EPERM;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_BUSY:
    case ERROR_USER_MAPPED_FILE: return EBUSY;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return EEXIST;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_NO_SYSTEM_RESOURCES:
    case ERROR_COMMITMENT_LIMIT: return ENOMEM;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
    case ERROR_PIPE_NOT_CONNECTED: return EPIPE;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_CANT_RESOLVE_FILENAME:
    case ERROR_STOPPED_ON_SYMLINK: return ELOOP;
    case ERROR_NOT_A_REPARSE_POINT:
    case ERROR_INVALID_PARAMETER: return EINVAL;
    case ERROR_BAD_EXE_FORMAT:
    case ERROR_EXE_MACHINE_TYPE_MISMATCH: return ENOEXEC;
    case ERROR_FILE_TOO_LARGE: return EFBIG;
    case ERROR_INVALID_HANDLE:
    case WSAENOTSOCK:
    case WSAEBADF: return EBADF;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
    case ERROR_CALL_NOT_IMPLEMENTED: return ENOTSUP;
    case WSAEINTR: return EINTR;
    case WSAEACCES: return EACCES;
    case WSAEINVAL: return EINVAL;
    case WSAEMFILE: return EMFILE;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAEDESTADDRREQ: return EDESTADDRREQ;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAENOPROTOOPT: return ENOPROTOOPT;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAENETRESET: return ENETRESET;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEISCONN: return EISCONN;
    case WSAENOTCONN: return ENOTCONN;
    case WSAESHUTDOWN: return EPIPE;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAEHOSTDOWN: return EHOSTDOWN;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    default: return EIO;
    }
}

int px_fail(DWORD error) {
    errno = px_errno_of(error);
    return -1;
}

int px_fail_status(NTSTATUS status) {
    // These two become "access denied" on the way through Win32.
    if (status == (NTSTATUS)0xC00000BA) { // STATUS_FILE_IS_A_DIRECTORY
        errno = EISDIR;
        return -1;
    }
    if (status == (NTSTATUS)0xC0000056) { // STATUS_DELETE_PENDING
        errno = ENOENT;
        return -1;
    }
    return px_fail(RtlNtStatusToDosError(status));
}

// ---- text -----------------------------------------------------------------------------------------------------------

wchar_t *px_wide(const char *text) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    wchar_t *wide = n > 0 ? calloc((size_t)n, sizeof *wide) : nullptr;
    if (!wide) {
        errno = n > 0 ? ENOMEM : EILSEQ;
        return nullptr;
    }
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, n);
    return wide;
}

char *px_utf8(const wchar_t *text) {
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    char *out = n > 0 ? calloc((size_t)n, 1) : nullptr;
    if (!out) {
        errno = n > 0 ? ENOMEM : EILSEQ;
        return nullptr;
    }
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, n, nullptr, nullptr);
    return out;
}

// ---- paths ----------------------------------------------------------------------------------------------------------

static bool is_slash(char c) { return c == '/' || c == '\\'; }
static bool has_drive(const char *p) { return ((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z') && p[1] == ':'; }
static bool is_absolute(const char *p) { return is_slash(p[0]) || has_drive(p); }

wchar_t *px_wide_path(const char *path) {
    if (!*path) {
        errno = ENOENT;
        return nullptr;
    }
    if (strcmp(path, "/dev/null") == 0) return px_wide("\\\\.\\NUL");
    // A colon after the drive names a stream inside a file: never meant here, and a way around checks of a name.
    if (strchr(has_drive(path) ? path + 2 : path, ':')) {
        errno = EINVAL;
        return nullptr;
    }
    wchar_t *wide = px_wide(path);
    if (!wide) return nullptr;
    DWORD cap = GetFullPathNameW(wide, 0, nullptr, nullptr);
    // Room for the longest prefix, "\\?\UNC\".
    wchar_t *full = cap ? calloc((size_t)cap + 8, sizeof *full) : nullptr;
    DWORD n = full ? GetFullPathNameW(wide, cap, full + 8, nullptr) : 0;
    free(wide);
    if (!n || n >= cap) {
        px_fail(cap ? ERROR_NOT_ENOUGH_MEMORY : GetLastError());
        free(full);
        return nullptr;
    }
    const wchar_t *from = full + 8;
    while (n > 3 && from[n - 1] == L'\\') full[8 + --n] = 0;
    const wchar_t *prefix = L"\\\\?\\";
    if (wcsncmp(from, L"\\\\.\\", 4) == 0 || wcsncmp(from, L"\\\\?\\", 4) == 0) {
        prefix = L"";
    } else if (wcsncmp(from, L"\\\\", 2) == 0) {
        prefix = L"\\\\?\\UNC\\";
        from += 2;
        n -= 2;
    }
    size_t lead = wcslen(prefix);
    memmove(full + lead, from, (n + 1) * sizeof *full);
    memcpy(full, prefix, lead * sizeof *full);
    return full;
}

char *px_path_of(HANDLE h) {
    DWORD cap = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED);
    wchar_t *wide = cap ? calloc((size_t)cap + 1, sizeof *wide) : nullptr;
    if (!wide || !GetFinalPathNameByHandleW(h, wide, cap + 1, FILE_NAME_NORMALIZED)) {
        px_fail(GetLastError());
        free(wide);
        return nullptr;
    }
    char *path = px_utf8(wide);
    free(wide);
    if (!path) return nullptr;
    size_t cut = 0;
    if (strncmp(path, "\\\\?\\UNC\\", 8) == 0) {
        path[6] = '\\'; // "\\?\UNC\server" to "\\server"
        cut = 6;
    } else if (strncmp(path, "\\\\?\\", 4) == 0) {
        cut = 4;
    }
    memmove(path, path + cut, strlen(path + cut) + 1);
    for (char *p = path; *p; p++)
        if (*p == '\\') *p = '/';
    return path;
}

// A path below an open folder, as NT takes it: backslashes, no "." parts. Null with errno; *climbs when it has "..".
static wchar_t *relative_name(const char *path, bool *climbs) {
    char *clean = calloc(strlen(path) + 1, 1);
    if (!clean) return nullptr;
    size_t n = 0;
    *climbs = false;
    bool bad = false;
    for (const char *p = path; *p;) {
        size_t len = strcspn(p, "/\\");
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            *climbs = true;
        } else if (len && !(len == 1 && p[0] == '.')) {
            // Win32 drops dots and spaces at the end of a name, NT does not: such a file could not be opened again.
            bad = bad || p[len - 1] == '.' || p[len - 1] == ' ' || memchr(p, ':', len);
            if (n) clean[n++] = '\\';
            memcpy(clean + n, p, len);
            n += len;
        }
        p += len;
        while (is_slash(*p)) p++;
    }
    wchar_t *wide = nullptr;
    if (bad)
        errno = EINVAL;
    else
        wide = px_wide(clean);
    free(clean);
    return wide;
}

// The full path of `path` below the folder `root`.
static wchar_t *joined(HANDLE root, const char *path) {
    char *base = px_path_of(root);
    if (!base) return nullptr;
    size_t len = strlen(base) + strlen(path) + 2;
    char *full = calloc(len, 1);
    if (full) snprintf(full, len, "%s/%s", base, path);
    wchar_t *wide = full ? px_wide_path(full) : nullptr;
    free(full);
    free(base);
    return wide;
}

static HANDLE open_nt(HANDLE root, wchar_t *name, ACCESS_MASK access, ULONG disposition, ULONG options) {
    size_t bytes = wcslen(name) * sizeof *name;
    if (bytes > 0xfffe - sizeof *name) {
        errno = ENAMETOOLONG;
        return INVALID_HANDLE_VALUE;
    }
    UNICODE_STRING text = {.Length = (USHORT)bytes, .MaximumLength = (USHORT)(bytes + sizeof *name), .Buffer = name};
    OBJECT_ATTRIBUTES what;
    InitializeObjectAttributes(&what, &text, OBJ_CASE_INSENSITIVE, root, nullptr);
    // Virus scanners and the search index open new files for a moment without sharing them. Waiting a little is the
    // only answer to that.
    for (int attempt = 0;; attempt++) {
        HANDLE h = INVALID_HANDLE_VALUE;
        IO_STATUS_BLOCK io = {};
        NTSTATUS status =
            NtCreateFile(&h, access | SYNCHRONIZE, &what, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition,
                         options | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT, nullptr, 0);
        if (NT_SUCCESS(status)) return h;
        if (status != (NTSTATUS)0xC0000043 || attempt == 20) { // STATUS_SHARING_VIOLATION
            px_fail_status(status);
            return INVALID_HANDLE_VALUE;
        }
        Sleep(attempt < 10 ? 5 : 50);
    }
}

HANDLE px_open_at(int dir, const char *path, ACCESS_MASK access, ULONG disposition, ULONG options) {
    PxFile *root = nullptr;
    wchar_t *name = nullptr;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!*path) {
        errno = ENOENT;
        return h;
    }
    if (dir != AT_FDCWD && !is_absolute(path)) {
        root = px_fd_get(dir);
        if (!root) return h;
        bool climbs = false;
        if (root->kind != PX_DIR)
            errno = ENOTDIR;
        else
            name = relative_name(path, &climbs);
        if (name && climbs) {
            free(name);
            name = joined(root->handle, path);
            px_file_put(root);
            root = nullptr;
        }
    } else {
        name = px_wide_path(path);
    }
    if (name) {
        if (!root) name[1] = L'?'; // "\\?\C:\x" and "\\.\NUL" are "\??\C:\x" and "\??\NUL" for NT
        if (!root) name[2] = L'?';
        h = open_nt(root ? root->handle : nullptr, name, access, disposition, options);
    }
    if (root) px_file_put(root);
    free(name);
    return h;
}
