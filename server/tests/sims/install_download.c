// Downloads against a local server that breaks, lies about sizes and sends the wrong bytes; and the job threads.
#include "_install_support.h"

#include <stdatomic.h>

typedef struct Fixture {
    Arena *a;
    ItServer *server;
    HttpClient *client;
    Str dir, content, sha256;
    int64_t metered;
} Fixture;

static void add(void *ctx, int64_t delta) { *(int64_t *)ctx += delta; }

static Fixture start(const char *name) {
    Fixture f = {.a = arena_new(), .client = http_client_new()};
    f.dir = it_scratch(f.a, name);
    Str served = path_join(f.a, f.dir, S("served"));
    Buf body = {};
    for (int i = 0; i < 40000; i++) buf_fmt(&body, "%d;", i);
    f.content = buf_take(&body, f.a);
    it_write(f.a, path_join(f.a, served, S("file")), f.content);
    f.sha256 = sha256_hex(f.a, f.content);
    f.server = it_serve(f.a, served);
    return f;
}

static void finish(Fixture *f) {
    it_stop(f->server);
    http_client_free(f->client);
    arena_free(f->a);
}

typedef struct Outcome {
    bool ok;
    int requests;
    int64_t metered;
    Str got, dest;
    Err err;
} Outcome;

// Nothing but finished downloads may stay: no temporary files.
static void no_parts(Fixture *f, Str dir) {
    StrList names = {};
    Err err = {};
    CHECK(list_dir(f->a, dir, &names, &err));
    list_for(Str, n, &names) CHECK(!str_has(*n, S(".part-")));
}

static Outcome fetch(Fixture *f, const char *how, uint64_t size, Str sha256, Cancel *cancel) {
    Outcome o = {.dest = path_join(f->a, f->dir, str_fmt(f->a, "got-%s", how))};
    int before = it_requests(f->server);
    Download d = {
        .url = str_fmt(f->a, "%s/file", it_url(f->a, f->server, how)), .sha256 = sha256, .size = size, .dest = o.dest};
    o.ok = fetch_file(f->a, f->client, &d, (Meter){add, &o.metered}, cancel, &o.got, &o.err);
    o.requests = it_requests(f->server) - before;
    no_parts(f, f->dir);
    return o;
}

static void check_fetched(Fixture *f, const Outcome *o, int requests) {
    if (!o->ok) CHECK_FAILED("%.*s", STR_ARG(o->err.msg));
    Str text = S("");
    Err err = {};
    CHECK(file_read(f->a, o->dest, SIZE_MAX, &text, &err));
    CHECK(str_eq(text, f->content));
    CHECK_INT(o->requests, requests);
    CHECK_INT(o->metered, f->content.len);
}

static void check_refused(const Outcome *o, int requests, const char *message) {
    CHECK(!o->ok);
    CHECK_INT(o->err.kind, SIM_DOWNLOAD);
    if (!str_has(o->err.msg, str_from(message))) CHECK_FAILED("`%s` not in: %.*s", message, STR_ARG(o->err.msg));
    CHECK_INT(o->requests, requests);
    CHECK_INT(o->metered, 0);
    CHECK(!file_exists(o->dest));
}

TEST(a_download_that_works_is_kept) {
    Fixture f = start("download-ok");
    Outcome o = fetch(&f, "ok", f.content.len, f.sha256, nullptr);
    check_fetched(&f, &o, 1);
    o = fetch(&f, "ok", f.content.len, f.sha256, nullptr);
    check_fetched(&f, &o, 0);
    // A file with other content is fetched again.
    it_write(f.a, o.dest, S("half"));
    o = fetch(&f, "ok", f.content.len, f.sha256, nullptr);
    check_fetched(&f, &o, 1);
    finish(&f);
}

TEST(a_download_that_breaks_is_retried) {
    Fixture f = start("download-break");
    Outcome o = fetch(&f, "break", f.content.len, f.sha256, nullptr);
    check_fetched(&f, &o, 2);
    o = fetch(&f, "busy", f.content.len, f.sha256, nullptr);
    check_fetched(&f, &o, 2);
    o = fetch(&f, "always-break", f.content.len, f.sha256, nullptr);
    check_refused(&o, 3, "downloading http://");
    o = fetch(&f, "short", f.content.len, f.sha256, nullptr);
    check_refused(&o, 3, "bytes where");
    finish(&f);
}

TEST(a_download_that_lies_is_refused) {
    Fixture f = start("download-lies");
    Outcome o = fetch(&f, "long", f.content.len, f.sha256, nullptr);
    check_refused(&o, 1, "is larger than the");
    o = fetch(&f, "wrong", f.content.len, f.sha256, nullptr);
    check_refused(&o, 1, "has SHA-256");
    CHECK_INT(o.got.len, 64);
    CHECK(!str_eq(o.got, f.sha256));
    o = fetch(&f, "missing", f.content.len, f.sha256, nullptr);
    check_refused(&o, 1, "answered HTTP 404");
    // Without a size in the lock, the hash alone tells.
    o = fetch(&f, "short", 0, f.sha256, nullptr);
    check_refused(&o, 1, "has SHA-256");
    finish(&f);
}

static void fire_soon(void *cancel) {
    sleep_ms(300);
    cancel_fire(cancel);
}

TEST(cancel_stops_a_stalled_download) {
    Fixture f = start("download-cancel");
    Cancel *cancel = cancel_new();
    Thread *t = thread_start("fire", fire_soon, cancel);
    int64_t before = mono_ms();
    Outcome o = fetch(&f, "stall", f.content.len, f.sha256, cancel);
    CHECK(mono_ms() - before < 3000);
    check_refused(&o, 1, "was cancelled");
    thread_join(t);
    o = fetch(&f, "ok", f.content.len, f.sha256, cancel);
    check_refused(&o, 0, "was cancelled");
    cancel_unref(cancel);
    finish(&f);
}

TEST(files_and_unreachable_servers) {
    Fixture f = start("download-file");
    Outcome o = {.dest = path_join(f.a, f.dir, S("copy"))};
    Download d = {.url = str_fmt(f.a, "file://%.*s/served/file", STR_ARG(f.dir)),
                  .sha256 = f.sha256,
                  .size = f.content.len,
                  .dest = o.dest};
    o.ok = fetch_file(f.a, f.client, &d, (Meter){add, &o.metered}, nullptr, &o.got, &o.err);
    check_fetched(&f, &o, 0);
    d.url = str_fmt(f.a, "file://%.*s/nothing", STR_ARG(f.dir));
    d.dest = path_join(f.a, f.dir, S("none"));
    CHECK(!fetch_file(f.a, f.client, &d, (Meter){}, nullptr, nullptr, &o.err));
    CHECK(str_has(o.err.msg, S("cannot read")));
    d.url = S("http://127.0.0.1:1/file");
    o.err = (Err){};
    CHECK(!fetch_file(f.a, f.client, &d, (Meter){}, nullptr, nullptr, &o.err));
    CHECK_INT(o.err.kind, SIM_DOWNLOAD);
    CHECK(str_has(o.err.msg, S("downloading http://127.0.0.1:1/file")));
    CHECK(!file_exists(d.dest));
    no_parts(&f, f.dir);
    finish(&f);
}

// ---- jobs -----------------------------------------------------------------------------------------------------------

typedef struct Count {
    _Atomic int ran[40], active, most, stopped;
    size_t failing; // 40: none
} Count;

static bool job(void *ctx, size_t index, Arena *a, HttpClient *client, Cancel *stop, Err *err) {
    Count *c = ctx;
    c->ran[index]++;
    int now = ++c->active;
    int most = c->most;
    while (now > most && !atomic_compare_exchange_weak(&c->most, &most, now)) {}
    bool stopped = false;
    if (index == c->failing)
        sleep_ms(30);
    else
        stopped = cancel_wait(stop, c->failing < 40 ? 5000 : 10);
    c->active--;
    if (index == c->failing) return fail(a, err, SIM_PYPI, "job %zu failed", index);
    if (stopped) {
        c->stopped++;
        return fail(a, err, SIM_DOWNLOAD, "stopped");
    }
    return true;
}

TEST(jobs_run_side_by_side_and_stop_together) {
    Arena *a = arena_new();
    Err err = {};
    Count all = {.failing = 40};
    CHECK(jobs_run(a, 40, 100, job, &all, nullptr, &err));
    for (size_t i = 0; i < 40; i++) CHECK_INT(all.ran[i], 1);
    CHECK(all.most <= 8);
    CHECK(all.most > 1);
    CHECK(jobs_run(a, 0, 8, job, &all, nullptr, &err));

    // The first failure is the one reported; the others are stopped and no more start.
    Count one = {.failing = 2};
    int64_t before = mono_ms();
    CHECK(!jobs_run(a, 40, 8, job, &one, nullptr, &err));
    CHECK(mono_ms() - before < 3000);
    CHECK_INT(err.kind, SIM_PYPI);
    CHECK_STR(err.msg, S("job 2 failed"));
    CHECK_INT(one.ran[39], 0);
    CHECK(one.stopped > 0);

    Count cancelled = {.failing = 39}; // the others wait for the stop
    Cancel *cancel = cancel_new();
    Thread *t = thread_start("fire", fire_soon, cancel);
    before = mono_ms();
    err = (Err){};
    CHECK(!jobs_run(a, 39, 8, job, &cancelled, cancel, &err));
    CHECK(mono_ms() - before < 3000);
    CHECK_INT(err.kind, SIM_DOWNLOAD);
    thread_join(t);
    cancel_unref(cancel);
    arena_free(a);
}

TEST_MAIN
