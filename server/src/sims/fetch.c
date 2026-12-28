// Downloads: hashed while they arrive, retried when the network breaks, never larger than the lock says, and several
// at a time. A download is written beside its place and moved there only when its hash is the wanted one.
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#define ATTEMPTS 3
#define BACKOFF_MS 500
#define IDLE_TIMEOUT_MS 60000
#define MAX_REDIRECTS 10
#define SLACK (64 * 1024) // an error page may be longer than a small file
#define MAX_THREADS 8

// ---- one file -------------------------------------------------------------------------------------------------------

typedef struct Sink {
    int fd;
    Sha256 hash;
    uint64_t received, limit; // limit 0: none
    int write_errno;
    bool too_long;
    Meter meter;
} Sink;

static bool sink(void *ctx, Str data) {
    Sink *s = ctx;
    if (s->limit && s->received + data.len > MAX(s->limit, (uint64_t)SLACK)) {
        s->too_long = true;
        return false;
    }
    if (!write_all(s->fd, data.ptr, data.len)) {
        s->write_errno = errno;
        return false;
    }
    sha256_add(&s->hash, data.ptr, data.len);
    s->received += data.len;
    if (s->meter.add) s->meter.add(s->meter.ctx, (int64_t)data.len);
    return true;
}

typedef enum Attempt { ATTEMPT_DONE, ATTEMPT_AGAIN, ATTEMPT_FAILED } Attempt;

static Attempt from_file(Arena *a, const Download *d, Sink *s, Err *err) {
    Str path = str_from_pos(d->url, 7);
    int fd = open(str_c(a, path), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail(a, err, SIM_DOWNLOAD, "cannot read `%.*s`: %.*s", STR_ARG(path), STR_ARG(os_error(a, errno)));
        return ATTEMPT_FAILED;
    }
    char chunk[1 << 15];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof chunk)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0 && !sink(s, (Str){chunk, (size_t)n})) break;
    int failed = n < 0 ? errno : 0;
    close(fd);
    if (!failed && !s->too_long && !s->write_errno) return ATTEMPT_DONE;
    fail(a, err, SIM_DOWNLOAD, "cannot copy `%.*s`: %.*s", STR_ARG(path),
         STR_ARG(failed ? os_error(a, failed) : S("it is larger than expected")));
    return ATTEMPT_FAILED;
}

static Attempt from_web(Arena *a, HttpClient *client, const Download *d, Sink *s, Cancel *cancel, Err *err) {
    HttpCall call = {.url = d->url,
                     .timeout_ms = -1,
                     .idle_timeout_ms = IDLE_TIMEOUT_MS,
                     .max_redirects = MAX_REDIRECTS,
                     .on_data = sink,
                     .data_ctx = s,
                     .cancel = cancel};
    HttpReply reply = {};
    Err why = {};
    bool ok = http_call(a, client, &call, &reply, &why);
    if (cancel_fired(cancel)) {
        fail(a, err, SIM_DOWNLOAD, "the download of %.*s was cancelled", STR_ARG(d->url));
        return ATTEMPT_FAILED;
    }
    if (s->write_errno) {
        fail(a, err, SIM_DOWNLOAD, "cannot write the download of %.*s: %.*s", STR_ARG(d->url),
             STR_ARG(os_error(a, s->write_errno)));
        return ATTEMPT_FAILED;
    }
    if (s->too_long) {
        fail(a, err, SIM_DOWNLOAD, "%.*s is larger than the %llu bytes expected", STR_ARG(d->url),
             (unsigned long long)s->limit);
        return ATTEMPT_FAILED;
    }
    if (!ok) {
        fail(a, err, SIM_DOWNLOAD, "downloading %.*s: %.*s", STR_ARG(d->url), STR_ARG(why.msg));
        return ATTEMPT_AGAIN;
    }
    if (reply.status != 200) {
        fail(a, err, SIM_DOWNLOAD, "%.*s answered HTTP %d", STR_ARG(d->url), reply.status);
        return reply.status >= 500 || reply.status == 429 || reply.status == 408 ? ATTEMPT_AGAIN : ATTEMPT_FAILED;
    }
    if (s->limit && s->received != s->limit) {
        fail(a, err, SIM_DOWNLOAD, "%.*s sent %llu bytes where %llu were expected", STR_ARG(d->url),
             (unsigned long long)s->received, (unsigned long long)s->limit);
        return s->received < s->limit ? ATTEMPT_AGAIN : ATTEMPT_FAILED;
    }
    return ATTEMPT_DONE;
}

static bool kept(Arena *a, const Download *d, Meter meter) {
    Str hex;
    uint64_t size = 0;
    if (!file_size(d->dest, &size) || !sha256_file(a, d->dest, &hex, nullptr) || !str_eq_nocase(hex, d->sha256))
        return false;
    if (meter.add) meter.add(meter.ctx, (int64_t)size);
    return true;
}

bool fetch_file(Arena *a, HttpClient *client, const Download *d, Meter meter, Cancel *cancel, Str *got, Err *err) {
    if (got) *got = STR_NONE;
    if (kept(a, d, meter)) return true;
    uint8_t random[6];
    random_bytes(random, sizeof random);
    Str part = str_fmt(a, "%.*s.part-%.*s", STR_ARG(d->dest), STR_ARG(hex_encode(a, random, sizeof random)));
    for (int attempt = 1;; attempt++) {
        if (cancel_fired(cancel))
            return fail(a, err, SIM_DOWNLOAD, "the download of %.*s was cancelled", STR_ARG(d->url));
        int fd = open(str_c(a, part), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0) return err_io_at(a, err, part, errno);
        Sink s = {.fd = fd, .limit = d->size, .meter = meter};
        sha256_init(&s.hash);
        Attempt end =
            str_starts(d->url, S("file://")) ? from_file(a, d, &s, err) : from_web(a, client, d, &s, cancel, err);
        if (close(fd) != 0 && end == ATTEMPT_DONE) {
            err_io_at(a, err, part, errno);
            end = ATTEMPT_FAILED;
        }
        if (end == ATTEMPT_DONE) {
            uint8_t digest[32];
            sha256_end(&s.hash, digest);
            Str hex = hex_encode(a, digest, sizeof digest);
            if (!str_eq_nocase(hex, d->sha256)) {
                if (got) *got = hex;
                fail(a, err, SIM_DOWNLOAD, "%.*s has SHA-256 %.*s, but %.*s was expected", STR_ARG(d->url),
                     STR_ARG(hex), STR_ARG(d->sha256));
            } else if (rename(str_c(a, part), str_c(a, d->dest)) != 0) {
                err_io_at(a, err, d->dest, errno);
            } else {
                return true;
            }
            end = ATTEMPT_FAILED;
        }
        unlink(str_c(a, part));
        if (meter.add && s.received) meter.add(meter.ctx, -(int64_t)s.received);
        if (end == ATTEMPT_FAILED || attempt == ATTEMPTS) return false;
        cancel_wait(cancel, BACKOFF_MS * attempt);
    }
}

// ---- several at a time ----------------------------------------------------------------------------------------------

typedef struct Jobs {
    JobFn fn;
    void *ctx;
    size_t count;
    Cancel *stop;
    Mutex mutex;
    Cond done;
    size_t next, active; // mutex
    bool failed;         // mutex, as the two below
    int kind;
    Buf message;
} Jobs;

static void worker(void *arg) {
    Jobs *j = arg;
    Arena *a = arena_new();
    HttpClient *client = http_client_new();
    for (;;) {
        lock(&j->mutex);
        size_t index = j->next;
        bool more = index < j->count && !cancel_fired(j->stop);
        if (more) j->next++;
        unlock(&j->mutex);
        if (!more) break;
        Err why = {};
        if (j->fn(j->ctx, index, a, client, j->stop, &why)) continue;
        lock(&j->mutex);
        if (!j->failed) {
            j->failed = true;
            j->kind = why.kind;
            buf_str(&j->message, why.msg);
        }
        unlock(&j->mutex);
        cancel_fire(j->stop);
    }
    http_client_free(client);
    arena_free(a);
    lock(&j->mutex);
    j->active--;
    cond_wake(&j->done);
    unlock(&j->mutex);
}

bool jobs_run(Arena *a, size_t count, size_t threads, JobFn fn, void *ctx, Cancel *cancel, Err *err) {
    Jobs j = {.fn = fn, .ctx = ctx, .count = count, .stop = cancel_new()};
    mutex_init(&j.mutex);
    cond_init(&j.done);
    size_t n = MIN(MIN(threads, (size_t)MAX_THREADS), count);
    Thread *started[MAX_THREADS];
    lock(&j.mutex);
    for (size_t i = 0; i < n; i++) {
        j.active++;
        started[i] = thread_start("sim-fetch", worker, &j);
    }
    while (j.active) {
        cond_wait_ms(&j.done, &j.mutex, 100);
        if (cancel_fired(cancel)) cancel_fire(j.stop);
    }
    unlock(&j.mutex);
    for (size_t i = 0; i < n; i++) thread_join(started[i]);
    bool ok = !j.failed && !cancel_fired(cancel);
    if (!ok)
        fail(a, err, j.failed ? j.kind : SIM_DOWNLOAD, "%.*s",
             STR_ARG(j.failed ? buf_view(&j.message) : S("cancelled")));
    buf_free(&j.message);
    cancel_unref(j.stop);
    pthread_cond_destroy(&j.done);
    pthread_mutex_destroy(&j.mutex);
    return ok;
}
