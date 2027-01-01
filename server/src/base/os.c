// Time, the environment, ids and logging.
#include "base/os.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// Borrowed from the process's environment, which the server does not change once threads run.
Str env_get(const char *name) { return str_from(getenv(name)); }

// ---- time -----------------------------------------------------------------------------------------------------------

// The clock for tests: a fixed time instead of the real one.
static atomic_bool clock_fixed;
static _Atomic int64_t clock_value;

static int64_t read_clock(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int64_t now_ms(void) { return atomic_load(&clock_fixed) ? atomic_load(&clock_value) : read_clock(CLOCK_REALTIME); }

int64_t mono_ms(void) { return read_clock(CLOCK_MONOTONIC); }
#ifdef CLOCK_BOOTTIME
int64_t boot_ms(void) { return read_clock(CLOCK_BOOTTIME); }
#endif

void clock_set_for_test(bool fixed, int64_t unix_ms) {
    atomic_store(&clock_value, unix_ms);
    atomic_store(&clock_fixed, fixed);
}

void sleep_ms(int64_t ms) {
    if (ms <= 0) return;
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

// Seconds and the milliseconds after them, also before 1970.
static time_t split_ms(int64_t unix_ms, int *ms) {
    int64_t seconds = unix_ms / 1000, rest = unix_ms % 1000;
    if (rest < 0) {
        rest += 1000;
        seconds--;
    }
    *ms = (int)rest;
    return (time_t)seconds;
}

static Str rfc3339(Arena *a, int64_t unix_ms, bool with_ms, const char *zone) {
    int ms;
    time_t seconds = split_ms(unix_ms, &ms);
    struct tm tm = {};
    gmtime_r(&seconds, &tm);
    char fraction[16] = "";
    if (with_ms) snprintf(fraction, sizeof fraction, ".%03d", ms);
    return str_fmt(a, "%04lld-%02d-%02dT%02d:%02d:%02d%s%s", (long long)tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                   tm.tm_hour, tm.tm_min, tm.tm_sec, fraction, zone);
}

Str time_rfc3339(Arena *a, int64_t unix_ms, bool ms) { return rfc3339(a, unix_ms, ms, "+00:00"); }

Str time_rfc3339_z(Arena *a, int64_t unix_ms, bool ms) { return rfc3339(a, unix_ms, ms, "Z"); }

static bool digits(Str s, size_t *pos, int count, int *out) {
    int v = 0;
    for (int i = 0; i < count; i++) {
        if (*pos >= s.len || s.ptr[*pos] < '0' || s.ptr[*pos] > '9') return false;
        v = v * 10 + (s.ptr[(*pos)++] - '0');
    }
    *out = v;
    return true;
}

static bool one_of(Str s, size_t *pos, const char *set) {
    if (*pos >= s.len || s.ptr[*pos] == '\0' || !strchr(set, s.ptr[*pos])) return false;
    (*pos)++;
    return true;
}

static int days_in_month(int year, int month) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return days[month - 1] + (month == 2 && leap);
}

bool time_parse_rfc3339(Str s, int64_t *unix_ms) {
    size_t p = 0;
    int year, month, day, hour, minute, second, ms = 0, offset = 0;
    if (!digits(s, &p, 4, &year) || !one_of(s, &p, "-") || !digits(s, &p, 2, &month) || !one_of(s, &p, "-") ||
        !digits(s, &p, 2, &day) || !one_of(s, &p, "Tt ") || !digits(s, &p, 2, &hour) || !one_of(s, &p, ":") ||
        !digits(s, &p, 2, &minute) || !one_of(s, &p, ":") || !digits(s, &p, 2, &second))
        return false;
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) || hour > 23 || minute > 59 ||
        second > 60)
        return false;
    if (one_of(s, &p, ".")) {
        int count = 0, digit;
        while (digits(s, &p, 1, &digit)) {
            if (count < 3) ms = ms * 10 + digit;
            count++;
        }
        if (!count) return false;
        for (; count < 3; count++) ms *= 10;
    }
    if (!one_of(s, &p, "Zz")) {
        if (p >= s.len || (s.ptr[p] != '+' && s.ptr[p] != '-')) return false;
        int sign = s.ptr[p++] == '-' ? -1 : 1, hours, minutes;
        if (!digits(s, &p, 2, &hours) || !one_of(s, &p, ":") || !digits(s, &p, 2, &minutes) || hours > 23 ||
            minutes > 59)
            return false;
        offset = sign * (hours * 3600 + minutes * 60);
    }
    if (p != s.len) return false;
    // A leap second counts as the end of the second before it.
    if (second == 60) {
        second = 59;
        ms = 999;
    }
    struct tm tm = {.tm_year = year - 1900,
                    .tm_mon = month - 1,
                    .tm_mday = day,
                    .tm_hour = hour,
                    .tm_min = minute,
                    .tm_sec = second};
    *unix_ms = ((int64_t)timegm(&tm) - offset) * 1000 + ms;
    return true;
}

Str time_local(Arena *a, int64_t unix_ms, const char *strftime_format) {
    int ms;
    time_t seconds = split_ms(unix_ms, &ms);
    struct tm tm = {};
    tzset(); // localtime_r need not notice a changed TZ by itself
    localtime_r(&seconds, &tm);
    struct tm local = tm; // timegm may change it
    // "%:z" (the offset with a colon, as chrono has it) is not in strftime. The leading space tells an empty result
    // from one that did not fit.
    Buf format = {};
    buf_char(&format, ' ');
    for (const char *f = strftime_format; *f; f++) {
        if (f[0] == '%' && f[1] == ':' && f[2] == 'z') {
            long off = (long)(timegm(&local) - seconds), abs_off = off < 0 ? -off : off;
            buf_fmt(&format, "%c%02ld:%02ld", off < 0 ? '-' : '+', abs_off / 3600, abs_off / 60 % 60);
            f += 2;
        } else if (f[0] == '%' && f[1]) {
            buf_add(&format, f, 2);
            f++;
        } else {
            buf_char(&format, *f);
        }
    }
    buf_char(&format, '\0');
    size_t cap = 256, n = 0;
    char *text = nullptr;
    for (; cap <= (1U << 20U) && n == 0; cap *= 4) {
        text = arena_alloc(a, cap);
        n = strftime(text, cap, format.ptr, &tm);
    }
    buf_free(&format);
    return n ? (Str){text + 1, n - 1} : S("");
}

// ---- logging --------------------------------------------------------------------------------------------------------

// Set once by log_init, before other threads exist; atomic so that tests may change it at any time.
static atomic_int log_level = LOG_INFO;
static atomic_bool log_json;
static Mutex log_mutex = MUTEX_INIT; // keeps long lines of different threads apart
// The file of log_to_file, guarded by log_mutex.
enum { LOG_FILE_MAX = 10 << 20 };
static char *log_file;
static size_t log_file_size;

static bool open_log_file(void) {
    int fd = open(log_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    struct stat st;
    log_file_size = fstat(fd, &st) == 0 ? (size_t)st.st_size : 0;
    bool ok = dup2(fd, STDOUT_FILENO) >= 0 && dup2(fd, STDERR_FILENO) >= 0;
    if (fd > STDERR_FILENO) close(fd);
    return ok;
}

// The full file becomes `<file>.old` in place of the one before it, so the two never take more than twice the limit.
static void turn_log_file(void) {
    Arena *a = arena_new();
    rename(log_file, str_c(a, str_fmt(a, "%s.old", log_file)));
    arena_free(a);
    open_log_file();
}

bool log_to_file(Arena *a, Str path, Err *err) {
    if (!make_dirs(a, path_dir(path), 0777, err)) return false;
    lock(&log_mutex);
    free(log_file);
    log_file = strdup(str_c(a, path));
    bool ok = log_file && open_log_file();
    int errnum = errno;
    if (ok && log_file_size > LOG_FILE_MAX) turn_log_file();
    unlock(&log_mutex);
    if (ok) return true;
    Str why = os_error(a, errnum);
    return fail(a, err, errnum, "cannot write the log %.*s: %.*s", STR_ARG(path), STR_ARG(why));
}

void log_init(void) {
    static const char *const names[] = {"error", "warn", "info", "debug", "trace"};
    int level = LOG_INFO;
    Str rest = env_get("RUST_LOG"), part;
    // Only levels are understood; directives for single targets are passed over.
    while (str_is_some(rest) && str_next_split(&rest, ',', &part)) {
        part = str_trim_ascii(part);
        if (str_eq_nocase(part, S("off"))) level = -1;
        for (int i = 0; i < (int)COUNT_OF(names); i++)
            if (str_eq_nocase(part, str_from(names[i]))) level = i;
    }
    atomic_store(&log_level, level);
    atomic_store(&log_json, str_eq(env_get("PHYSICAL_LOG_JSON"), S("1")));
}

static void json_text(Buf *b, Str s) {
    buf_char(b, '"');
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        switch (c) {
        case '"': buf_str(b, S("\\\"")); break;
        case '\\': buf_str(b, S("\\\\")); break;
        case '\n': buf_str(b, S("\\n")); break;
        case '\r': buf_str(b, S("\\r")); break;
        case '\t': buf_str(b, S("\\t")); break;
        case '\b': buf_str(b, S("\\b")); break;
        case '\f': buf_str(b, S("\\f")); break;
        default:
            if (c < 0x20)
                buf_fmt(b, "\\u%04x", c);
            else
                buf_char(b, (char)c);
        }
    }
    buf_char(b, '"');
}

void log_at(LogLevel level, const char *component, const char *fmt, ...) {
    if ((int)level > atomic_load(&log_level)) return;
    static const char *const names[] = {"ERROR", "WARN", "INFO", "DEBUG", "TRACE"};
    int saved_errno = errno;

    Arena *a = arena_new();
    va_list args;
    va_start(args, fmt);
    Str message = str_vfmt(a, fmt, args);
    va_end(args);

    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    int64_t seconds = t.tv_sec;
    long micros = t.tv_nsec / 1000;
    if (atomic_load(&clock_fixed)) {
        int ms;
        seconds = split_ms(atomic_load(&clock_value), &ms);
        micros = ms * 1000L;
    }
    Str whole = rfc3339(a, seconds * 1000, false, "");

    Buf line = {};
    if (atomic_load(&log_json)) {
        buf_fmt(&line, "{\"timestamp\":\"%.*s.%06ldZ\",\"level\":\"%s\",\"fields\":{\"message\":", STR_ARG(whole),
                micros, names[level]);
        json_text(&line, utf8_lossy(a, message));
        buf_str(&line, S("},\"target\":"));
        json_text(&line, str_from(component));
        buf_str(&line, S("}\n"));
    } else {
        buf_fmt(&line, "%.*s.%06ldZ %5s %s: ", STR_ARG(whole), micros, names[level], component);
        buf_str(&line, message);
        buf_char(&line, '\n');
    }

    lock(&log_mutex);
    size_t done = 0;
    while (done < line.len) {
        ssize_t n = write(STDOUT_FILENO, line.ptr + done, line.len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break; // there is nowhere left to report this
        done += (size_t)n;
    }
    if (log_file && (log_file_size += done) > LOG_FILE_MAX) turn_log_file();
    unlock(&log_mutex);
    buf_free(&line);
    arena_free(a);
    errno = saved_errno;
}

// ---- ids ------------------------------------------------------------------------------------------------------------

typedef struct PrefixCount {
    char *prefix;
    uint64_t count;
    struct PrefixCount *next;
} PrefixCount;

// All guarded by id_mutex.
static Mutex id_mutex = MUTEX_INIT;
static bool id_counting;
static PrefixCount *id_counts;
static uint64_t id_time;    // the millisecond of the last id
static uint64_t id_counter; // 42 bits: 12 in rand_a, 30 in the start of rand_b

void ids_set_for_test(bool counting) {
    lock(&id_mutex);
    id_counting = counting;
    while (id_counts) {
        PrefixCount *next = id_counts->next;
        free(id_counts->prefix);
        free(id_counts);
        id_counts = next;
    }
    unlock(&id_mutex);
}

static uint64_t next_count(const char *prefix) {
    PrefixCount *c = id_counts;
    while (c && strcmp(c->prefix, prefix) != 0) c = c->next;
    if (!c) {
        c = xmalloc(sizeof *c);
        size_t n = strlen(prefix) + 1;
        c->prefix = xmalloc(n);
        memcpy(c->prefix, prefix, n);
        c->next = id_counts;
        id_counts = c;
    }
    return ++c->count;
}

Str id_new(Arena *a, const char *prefix) {
    uint8_t random[10];
    random_bytes(random, sizeof random);
    uint64_t seed = 0;
    for (int i = 4; i < 10; i++) seed = seed << 8U | random[i];

    lock(&id_mutex);
    if (id_counting) {
        uint64_t count = next_count(prefix);
        unlock(&id_mutex);
        return str_fmt(a, "%s%032llx", prefix, (unsigned long long)count);
    }
    uint64_t now = (uint64_t)MAX(now_ms(), 0);
    // A new millisecond starts the counter at random, with room above. Within one, or when the clock went back, count.
    if (now > id_time) {
        id_time = now;
        id_counter = seed & ((1ULL << 41U) - 1);
    } else if (++id_counter >= (1ULL << 42U)) {
        id_time++;
        id_counter = 0;
    }
    uint64_t ms = id_time, counter = id_counter;
    unlock(&id_mutex);

    uint32_t tail =
        (uint32_t)random[0] << 24U | (uint32_t)random[1] << 16U | (uint32_t)random[2] << 8U | (uint32_t)random[3];
    uint64_t high = ms << 16U | 0x7000U | counter >> 30U;
    uint64_t low = 0x8000000000000000ULL | (counter & 0x3fffffffU) << 32U | tail;
    return str_fmt(a, "%s%016llx%016llx", prefix, (unsigned long long)high, (unsigned long long)low);
}

Str uuid4(Arena *a) {
    uint8_t b[16];
    random_bytes(b, sizeof b);
    b[6] = (uint8_t)((b[6] & 0x0fU) | 0x40U);
    b[8] = (uint8_t)((b[8] & 0x3fU) | 0x80U);
    return str_fmt(a, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3],
                   b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
