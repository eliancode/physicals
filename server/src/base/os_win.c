// What only Windows does this way. See os.h.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "base/os.h"
// clang-format on
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

// A datagram socket that sends to itself: poll() waits for sockets only.
static int own_socket(void) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof at;
    // Connected, so that nothing from anyone else arrives.
    if (fd >= 0 && bind(fd, (struct sockaddr *)&at, sizeof at) == 0 &&
        getsockname(fd, (struct sockaddr *)&at, &len) == 0 && connect(fd, (struct sockaddr *)&at, sizeof at) == 0)
        return fd;
    int failed = errno;
    if (fd >= 0) close(fd);
    errno = failed;
    return -1;
}

int event_new(void) {
    // Ports can run out for a moment, on a computer where something opens and closes very many (seen in CI).
    for (int64_t began = mono_ms();; sleep_ms(10)) {
        int fd = own_socket();
        if (fd >= 0) return fd;
        if (mono_ms() - began > 5000) die("cannot make an event: %s", strerror(errno));
    }
}

void event_set(int fd) { (void)send(fd, "", 1, 0); }

void event_clear(int fd) {
    char bytes[16];
    while (recv(fd, bytes, sizeof bytes, 0) > 0) {}
}

int temp_fd(const char *name) {
    Arena *a = arena_new();
    int fd = -1;
    for (int i = 0; i < 16 && fd < 0; i++) {
        uint64_t r;
        random_bytes(&r, sizeof r);
        Str path = path_join(a, temp_root(a), str_fmt(a, ".%s-%016llx", name, (unsigned long long)r));
        wchar_t *wide = px_wide_path(str_c(a, path));
        HANDLE h = wide ? CreateFileW(wide, GENERIC_READ | GENERIC_WRITE | DELETE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)
                        : INVALID_HANDLE_VALUE;
        free(wide);
        if (h != INVALID_HANDLE_VALUE)
            fd = px_fd_of_handle(h, O_RDWR);
        else if (px_fail(GetLastError()), errno != EEXIST)
            break;
    }
    arena_free(a);
    return fd;
}

Str fd_path(Arena *a, int fd) {
    PxFile *f = px_fd_get(fd);
    char *path = f && f->kind != PX_SOCKET ? px_path_of(f->handle) : nullptr;
    if (f) px_file_put(f);
    Str out = path ? str_dup(a, str_from(path)) : STR_NONE;
    free(path);
    return out;
}

Str self_exe(Arena *a) {
    wchar_t wide[4096];
    DWORD n = GetModuleFileNameW(nullptr, wide, 4096);
    char *path = n && n < 4096 ? px_utf8(wide) : nullptr;
    if (!path) die("this program's path cannot be read");
    Str out = path_from_outside(a, str_from(path));
    free(path);
    return out;
}

int cpu_count(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (int)n : 2;
}

void random_bytes(void *out, size_t len) {
    if (getrandom(out, len, 0) != (ssize_t)len) die("Windows gave no random bytes");
}

int64_t boot_ms(void) { return (int64_t)GetTickCount64(); }

StrMap *env_all(Arena *a) {
    StrMap *env = NEW(a, StrMap);
    wchar_t *all = GetEnvironmentStringsW();
    for (const wchar_t *e = all; e && *e; e += wcslen(e) + 1) {
        char *text = px_utf8(e);
        Str key, value;
        // Names that start with "=" are the shell's own notes of current folders.
        if (text && *text != '=' && str_cut(str_from(text), S("="), &key, &value)) {
            // Names ignore case here; the one that is looked up later gets the case it has everywhere else.
            if (str_eq_nocase(key, S("PATH"))) key = S("PATH");
            strmap_set(a, env, str_dup(a, key), str_dup(a, value));
        }
        free(text);
    }
    if (all) FreeEnvironmentStringsW(all);
    return env;
}

// Not $HOME: the shells people build with set it to a folder of their own, and the server must find the same home
// whoever starts it.
Str home_dir(Arena *a) {
    Str home = env_get("USERPROFILE");
    return str_is_some(home) && home.len ? path_from_outside(a, home) : S("C:/");
}

Str temp_root(Arena *a) {
    static const char *const names[] = {"TMPDIR", "TEMP", "TMP"};
    for (size_t i = 0; i < COUNT_OF(names); i++) {
        Str at = env_get(names[i]);
        if (str_is_some(at) && at.len) return path_from_outside(a, at);
    }
    return S("C:/Windows/Temp");
}

static bool has_drive(Str p) {
    return p.len >= 2 && p.ptr[1] == ':' && ((p.ptr[0] | 32) >= 'a' && (p.ptr[0] | 32) <= 'z');
}

// "/x" counts too: it means the current drive, and it never means a folder below another one.
bool path_is_absolute(Str p) { return (p.len && p.ptr[0] == '/') || (has_drive(p) && p.len >= 3 && p.ptr[2] == '/'); }

Str path_from_outside(Arena *a, Str path) {
    if (!path.len) return path;
    Str out = str_replace(a, path, S("\\"), S("/"));
    if (!has_drive(out)) return out;
    char *text = str_c(a, out);
    if (text[0] >= 'a') text[0] = (char)(text[0] - 32); // as the system writes it when it is asked where a file is
    return (Str){text, out.len};
}

// Windows locks files only.
int lock_folder(Arena *a, Str dir, bool exclusive) {
    int fd = open(str_c(a, path_join(a, dir, S(".lock"))), O_RDWR | O_CREAT, 0600);
    if (fd < 0 || flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) return fd;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

// Windows's tables hold what fits one UTF-16 unit, which is all living alphabets.
static WORD letter_type(uint32_t c) {
    WCHAR unit = (WCHAR)c;
    WORD type = 0;
    return c <= 0xffff && GetStringTypeW(CT_CTYPE1, &unit, 1, &type) ? type : 0;
}
bool char_is_alpha(uint32_t c) { return letter_type(c) & C1_ALPHA; }
bool char_is_alnum(uint32_t c) { return letter_type(c) & (C1_ALPHA | C1_DIGIT); }

uint32_t char_to_lower(uint32_t c) {
    WCHAR unit = (WCHAR)c, low;
    if (c > 0xffff ||
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, &unit, 1, &low, 1, nullptr, nullptr, 0) != 1)
        return c;
    return low;
}
