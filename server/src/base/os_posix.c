// What Linux and macOS have in common. See os.h.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <pwd.h>
#include <sys/file.h>
#include <unistd.h>
#include <wctype.h>

extern char **environ;

StrMap *env_all(Arena *a) {
    StrMap *env = NEW(a, StrMap);
    for (char **e = environ; *e; e++) {
        Str key, value;
        if (str_cut(str_from(*e), S("="), &key, &value)) strmap_set(a, env, key, value);
    }
    return env;
}

Str home_dir(Arena *a) {
    Str home = env_get("HOME");
    if (str_is_some(home) && home.len) return str_dup(a, home);
    struct passwd entry, *found = nullptr;
    char buf[4096];
    if (getpwuid_r(getuid(), &entry, buf, sizeof buf, &found) == 0 && found) return str_dup(a, str_from(found->pw_dir));
    return S("/");
}

Str temp_root(Arena *a) {
    Str base = env_get("TMPDIR");
    return str_is_some(base) && base.len ? str_dup(a, base) : S("/tmp");
}

bool path_is_absolute(Str path) { return path.len && path.ptr[0] == '/'; }

Str path_from_outside(Arena *a, Str path) { return path; }

int lock_folder(Arena *a, Str dir, bool exclusive) {
    int fd = open(str_c(a, dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) return fd;
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

// The process's own locale stays "C"; this one only knows the letters. Kept for as long as the process runs.
static locale_t letters;
static pthread_once_t letters_once = PTHREAD_ONCE_INIT;
static void letters_make(void) {
    static const char *const names[] = {"C.UTF-8", "en_US.UTF-8", "UTF-8"};
    for (size_t i = 0; i < COUNT_OF(names) && !letters; i++) letters = newlocale(LC_CTYPE_MASK, names[i], (locale_t)0);
}

bool char_is_alpha(uint32_t c) {
    pthread_once(&letters_once, letters_make);
    return letters ? iswalpha_l((wint_t)c, letters) : c < 128 && iswalpha((wint_t)c);
}

bool char_is_alnum(uint32_t c) {
    pthread_once(&letters_once, letters_make);
    return letters ? iswalnum_l((wint_t)c, letters) : c < 128 && iswalnum((wint_t)c);
}

uint32_t char_to_lower(uint32_t c) {
    pthread_once(&letters_once, letters_make);
    return (uint32_t)(letters ? towlower_l((wint_t)c, letters) : c < 128 ? towlower((wint_t)c) : (wint_t)c);
}
