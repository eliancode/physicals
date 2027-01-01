// The rest of POSIX the server uses: UTC, random bytes, searching memory, temporary names, the environment, libraries.
// See win.h.
#include "win/win.h"
#include <bcrypt.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int _dowildcard = 0; // or the runtime would replace an argument with a * by the names of files

// What is printed and read is the same on every system: no \r before a \n, and Ctrl-Z does not end the input.
__declspec(dllimport) int _setmode(int fd, int mode);
[[gnu::constructor]] static void plain_streams(void) {
    for (int fd = 0; fd < 3; fd++) _setmode(fd, 0x8000); // _O_BINARY
}

// ---- time -----------------------------------------------------------------------------------------------------------

// Days since 1970 of a date in the Gregorian calendar, and back (Howard Hinnant's algorithms).
static int64_t days_of(int64_t year, int month, int day) {
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t of_era = year - era * 400;
    int64_t of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    return era * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719468;
}

time_t px_timegm(struct tm *tm) {
    int64_t months = (int64_t)tm->tm_year * 12 + tm->tm_mon;
    int64_t year = months >= 0 ? months / 12 : (months - 11) / 12;
    int64_t days = days_of(year + 1900, (int)(months - year * 12) + 1, 1) + tm->tm_mday - 1;
    return days * 86400 + (int64_t)tm->tm_hour * 3600 + (int64_t)tm->tm_min * 60 + tm->tm_sec;
}

struct tm *px_gmtime_r(const time_t *at, struct tm *out) {
    int64_t days = *at / 86400, rest = *at % 86400;
    if (rest < 0) {
        rest += 86400;
        days--;
    }
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t of_era = z - era * 146097;
    int64_t year = (of_era - of_era / 1460 + of_era / 36524 - of_era / 146096) / 365;
    int64_t of_year = of_era - (365 * year + year / 4 - year / 100);
    int64_t month = (5 * of_year + 2) / 153;
    *out = (struct tm){.tm_sec = (int)(rest % 60),
                       .tm_min = (int)(rest / 60 % 60),
                       .tm_hour = (int)(rest / 3600),
                       .tm_mday = (int)(of_year - (153 * month + 2) / 5) + 1,
                       .tm_mon = (int)(month < 10 ? month + 2 : month - 10),
                       .tm_wday = (int)(((days + 4) % 7 + 7) % 7)};
    year += era * 400 + (out->tm_mon < 2);
    out->tm_year = (int)(year - 1900);
    out->tm_yday = (int)(days - days_of(year, 1, 1));
    return out;
}

unsigned sleep(unsigned seconds) {
    Sleep(seconds * 1000);
    return 0;
}

int usleep(unsigned micros) {
    Sleep((micros + 999) / 1000);
    return 0;
}

// ---- random bytes and temporary names -------------------------------------------------------------------------------

ssize_t getrandom(void *out, size_t len, unsigned flags) {
    if (BCryptGenRandom(nullptr, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) return (ssize_t)len;
    errno = EIO;
    return -1;
}

// Fills the six X at the end of a template.
static bool random_name(char *template) {
    static const char letters[] = "abcdefghijklmnopqrstuvwxyz0123456789"; // names here ignore case
    size_t len = strlen(template);
    unsigned char bytes[6];
    if (len < 6 || strspn(template + len - 6, "X") != 6) {
        errno = EINVAL;
        return false;
    }
    if (getrandom(bytes, sizeof bytes, 0) < 0) return false;
    for (int i = 0; i < 6; i++) template[len - 6 + (size_t)i] = letters[bytes[i] % 36];
    return true;
}

static void unfill(char *template) {
    memcpy(template + strlen(template) - 6, "XXXXXX", 6); // NOLINT(bugprone-not-null-terminated-result): inside it
}

char *mkdtemp(char *template) {
    for (int i = 0; i < 100; i++) {
        if (!random_name(template)) return nullptr;
        if (mkdir(template, 0700) == 0) return template;
        if (errno != EEXIST) return nullptr;
        unfill(template);
    }
    return nullptr;
}

int mkostemp(char *template, int flags) {
    for (int i = 0; i < 100; i++) {
        if (!random_name(template)) return -1;
        int fd = open(template, O_RDWR | O_CREAT | O_EXCL | flags, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
        unfill(template);
    }
    return -1;
}

// ---- searching memory -----------------------------------------------------------------------------------------------

void *memmem(const void *data, size_t len, const void *what, size_t what_len) {
    const char *p = data, *end = p + len;
    if (!what_len) return (void *)data;
    while ((size_t)(end - p) >= what_len) {
        p = memchr(p, *(const unsigned char *)what, (size_t)(end - p) - what_len + 1);
        if (!p) return nullptr;
        if (memcmp(p, what, what_len) == 0) return (void *)p;
        p++;
    }
    return nullptr;
}

void *memrchr(const void *data, int c, size_t len) {
    const unsigned char *p = data;
    while (len--)
        if (p[len] == (unsigned char)c) return (void *)(p + len);
    return nullptr;
}

// ---- the environment ------------------------------------------------------------------------------------------------

int setenv(const char *name, const char *value, int replace) {
    if (!*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (!replace && getenv(name)) return 0;
    // An empty value removes a variable here. Nothing in the server tells the two apart.
    return _putenv_s(name, value) == 0 ? 0 : -1;
}

int unsetenv(const char *name) { return _putenv_s(name, "") == 0 ? 0 : -1; }

// ---- libraries ------------------------------------------------------------------------------------------------------

static _Thread_local char library_error[512];

static void remember_error(const char *what) {
    DWORD e = GetLastError();
    char why[256] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, why, sizeof why, nullptr);
    why[strcspn(why, "\r\n")] = '\0';
    snprintf(library_error, sizeof library_error, "%s: %s (error %lu)", what, why, e);
}

void *dlopen(const char *path, int flags) {
    wchar_t *wide = px_wide_path(path);
    // What the library needs is looked for beside it and beside the program, never in the current folder.
    HMODULE m = wide
                    ? LoadLibraryExW(wide, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)
                    : nullptr;
    if (!m) remember_error(path);
    free(wide);
    return m;
}

void *dlsym(void *library, const char *name) {
    void *at = (void *)GetProcAddress(library, name);
    if (!at) remember_error(name);
    return at;
}

int dlclose(void *library) { return FreeLibrary(library) ? 0 : -1; }

char *dlerror(void) {
    static _Thread_local char given[sizeof library_error];
    if (!library_error[0]) return nullptr;
    memcpy(given, library_error, sizeof given);
    library_error[0] = '\0';
    return given;
}
