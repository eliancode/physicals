// The inside of the Windows layer: what its files share. Outside src/win/ only *_win.c files include this.
//
// The rest of the server is written against POSIX. On Windows the headers in src/win/include stand in for the system's,
// and the files here implement them on Win32 and NT calls: descriptors are numbers in a table of ours, paths are UTF-8
// with either slash, and errors are errno values.
#pragma once
#define WIN32_LEAN_AND_MEAN
// clang-format off: windows.h has to come first. Winsock's names are POSIX's, so only the files that need it include it
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#undef FILE_CREATED // a name of ours
// clang-format on
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum PxKind { PX_FILE, PX_DIR, PX_CHAR, PX_PIPE, PX_SOCKET } PxKind;

// An open file, folder or socket. Several descriptors may share it (dup), and a call in progress holds it too, so a
// close on another thread never pulls a handle away from under a read.
typedef struct PxFile {
    PxKind kind;
    HANDLE handle;    // all but PX_SOCKET
    uintptr_t socket; // Winsock's SOCKET
    atomic_int refs;
    atomic_int flags;            // O_* as opened, with O_NONBLOCK as set since
    SRWLOCK position;            // held by pread and pwrite, which move the position and put it back
    atomic_int locked;           // flock: 0, LOCK_SH or LOCK_EX
    atomic_bool shut;            // a socket nothing more will be read from: shutdown() was called
    atomic_int recv_ms, send_ms; // SO_RCVTIMEO and SO_SNDTIMEO; 0: none
} PxFile;

// ---- descriptors (fd.c) ---------------------------------------------------------------------------------------------
int px_fd_new(PxFile f);                  // -1 with EMFILE closes it
PxFile *px_fd_get(int fd);                // null with EBADF. Give it back with px_file_put
void px_file_put(PxFile *f);              // the last one closes it
int px_fd_of_handle(HANDLE h, int flags); // takes the handle over

// ---- sockets (socket.c) ---------------------------------------------------------------------------------------------
ptrdiff_t px_socket_read(PxFile *f, void *buf, size_t len, int flags, void *from, int *from_len);
ptrdiff_t px_socket_write(PxFile *f, const void *data, size_t len, int flags, const void *to, int to_len);

// ---- paths (path.c) -------------------------------------------------------------------------------------------------
int px_errno_of(DWORD error);            // of a Win32 or Winsock error
int px_fail(DWORD error);                // sets errno, returns -1
int px_fail_status(NTSTATUS status);     // the same for NT calls
wchar_t *px_wide(const char *text);      // UTF-8 to UTF-16, to free(). Null with EILSEQ
char *px_utf8(const wchar_t *text);      // the other way, to free()
wchar_t *px_wide_path(const char *path); // absolute, "\\?\C:\...", to free(). Null with errno
char *px_path_of(HANDLE h);              // where an open file or folder is, "C:/...", to free(). Null with errno

// Opens `path` below the folder `dir` (AT_FDCWD: the current one). The other arguments are NtCreateFile's.
// INVALID_HANDLE_VALUE with errno.
HANDLE px_open_at(int dir, const char *path, ACCESS_MASK access, ULONG disposition, ULONG options);
