// The opt-in photos of each print (`[print_log] photos`): one every `photo_every_s` seconds while the print runs, and
// one when it is over, saved in the print's own folder (see the print log in tools).
//
// The camera sees the person's room, so this is built to stop by itself: it only ever photographs a print this server
// started, and before each photo it asks the print manager whether that print still runs. The photos go to the local
// disk and nowhere else.
//
// Every photo is taken on a thread of its print's own, so a camera that does not answer delays nothing else.
#include "server.h"

#define COMPONENT "server::photos"

// The photo after a print is the one worth most, so a camera that does not answer is asked again.
enum { AFTER_PRINT_TRIES = 3, AFTER_PRINT_RETRY_MS = 5000, FREE_GRACE_MS = 3000 };

typedef struct Running { // a print that is being photographed
    struct Running *next;
    Cancel *stop;
    size_t len;
    char id[];
} Running;

struct PrintPhotos {
    PrintLog *log;
    PrintManager *printing;
    Devices *devices;
    int64_t every_ms; // 0: only the photo after the print
    Cancel *closed;   // fires in print_photos_free
    Mutex mutex;      // guards what follows
    Cond changed;
    Running *running;
    bool closing;
    int threads, saving;
};

typedef struct Shoot { // what one thread works on
    PrintPhotos *p;
    Arena *a; // holds this
    PrintRequest request;
    Cancel *stop; // of a running print; null for the photo after it
} Shoot;

static bool shoot(PrintPhotos *p, Arena *a, const PrintRequest *r, Str *jpeg, Str *problem) {
    Printer *printer = devices_get(p->devices, r->device_id);
    if (!printer) {
        *problem = S("the printer is not configured");
        return false;
    }
    Err err = {};
    bool ok = printer_snapshot(printer, a, jpeg, &err);
    if (!ok) *problem = device_error_text(a, &err);
    printer_unref(printer);
    return ok;
}

// Between a photo and its file. False: the server is stopping and nothing may be written any more.
static bool may_save(PrintPhotos *p) {
    lock(&p->mutex);
    bool may = !p->closing;
    if (may) p->saving++;
    unlock(&p->mutex);
    return may;
}

static void saved(PrintPhotos *p) {
    lock(&p->mutex);
    p->saving--;
    cond_wake(&p->changed);
    unlock(&p->mutex);
}

static void thread_over(Shoot *s) {
    PrintPhotos *p = s->p;
    cancel_unref(s->stop);
    arena_free(s->a);
    lock(&p->mutex);
    p->threads--;
    cond_wake(&p->changed);
    unlock(&p->mutex); // the last use of `p`
}

static void photograph_running(void *arg) {
    Shoot *s = arg;
    PrintPhotos *p = s->p;
    const PrintRequest *r = &s->request;
    Arena *a = arena_new();
    // A camera that stays off is reported once, not every few seconds.
    bool failing = false;
    while (!cancel_fired(s->stop)) {
        int64_t began = mono_ms();
        arena_reset(a);
        // The news that it ended can be missed; the camera must not go on then. `Armed` is here because the event of
        // a start is heard a moment before the print manager shows it.
        PrintRequest now;
        Err err = {};
        if (!print_get(p->printing, a, r->id, &now, &err) || (now.state != PRINT_ARMED && now.state != PRINT_RUNNING))
            break;
        Str jpeg, problem = STR_NONE;
        bool ok = shoot(p, a, r, &jpeg, &problem);
        if (ok) {
            if (!may_save(p)) break;
            Err why = {};
            ok = print_log_save_photo(p->log, a, r, now_ms(), jpeg, &why);
            if (!ok) problem = why.msg;
            saved(p);
        }
        if (!ok && !failing && !cancel_fired(p->closed))
            log_warn("no photo of the running print, will keep trying: %.*s request=%.*s", STR_ARG(problem),
                     STR_ARG(r->id));
        failing = !ok;
        if (cancel_wait(s->stop, MAX(began + p->every_ms - mono_ms(), 0))) break;
    }
    arena_free(a);
    thread_over(s);
}

static void photograph_after(void *arg) {
    Shoot *s = arg;
    PrintPhotos *p = s->p;
    const PrintRequest *r = &s->request;
    Arena *a = arena_new();
    for (int attempt = 1; attempt <= AFTER_PRINT_TRIES && !cancel_fired(p->closed); attempt++) {
        arena_reset(a);
        Str jpeg, problem = STR_NONE;
        bool ok = shoot(p, a, r, &jpeg, &problem);
        if (ok) {
            if (!may_save(p)) break;
            Err why = {};
            ok = print_log_save_after_photo(p->log, a, r, jpeg, &why);
            if (!ok) problem = why.msg;
            saved(p);
        }
        if (ok) break;
        if (attempt == AFTER_PRINT_TRIES)
            log_warn("no photo after the print: %.*s request=%.*s", STR_ARG(problem), STR_ARG(r->id));
        else if (cancel_wait(p->closed, AFTER_PRINT_RETRY_MS))
            break;
    }
    arena_free(a);
    thread_over(s);
}

// Takes over the reference to `stop`. The mutex is held.
static void start_thread_locked(PrintPhotos *p, const PrintRequest *r, Cancel *stop, const char *name,
                                void (*run)(void *)) {
    Arena *a = arena_new();
    Shoot *s = NEW(a, Shoot);
    s->p = p;
    s->a = a;
    s->stop = stop;
    type_copy(a, &T_PRINT_REQUEST, &s->request, r);
    p->threads++;
    thread_detach(thread_start(name, run, s));
}

// Takes the print out of the list and tells its thread to stop. The mutex is held.
static void stop_locked(PrintPhotos *p, Str id) {
    for (Running **at = &p->running; *at; at = &(*at)->next) {
        Running *r = *at;
        if (!str_eq((Str){r->id, r->len}, id)) continue;
        *at = r->next;
        cancel_fire(r->stop);
        cancel_unref(r->stop);
        free(r);
        return;
    }
}

PrintPhotos *print_photos_new(PrintLog *log, PrintManager *printing, Devices *devices, int64_t every_ms) {
    PrintPhotos *p = xmalloc(sizeof *p);
    p->log = log;
    p->printing = printing;
    p->devices = devices;
    p->every_ms = every_ms;
    p->closed = cancel_new();
    mutex_init(&p->mutex);
    cond_init(&p->changed);
    return p;
}

void print_photos_start(PrintPhotos *p, const PrintRequest *r) {
    Arena *a = arena_new();
    Str folder;
    Err err = {};
    if (!print_log_make_photos_dir(p->log, a, r, &folder, &err))
        log_warn("the folder for the print's photos could not be made: %.*s request=%.*s", STR_ARG(err.msg),
                 STR_ARG(r->id));
    arena_free(a);
    if (p->every_ms <= 0) return;
    Running *entry = xmalloc(sizeof *entry + r->id.len + 1);
    entry->len = r->id.len;
    if (r->id.len) memcpy(entry->id, r->id.ptr, r->id.len);
    entry->stop = cancel_new();
    lock(&p->mutex);
    stop_locked(p, r->id); // one thread per print
    entry->next = p->running;
    p->running = entry;
    start_thread_locked(p, r, cancel_ref(entry->stop), "print-photos", photograph_running);
    unlock(&p->mutex);
}

void print_photos_resume(PrintPhotos *p) {
    Arena *a = arena_new();
    QueueView view = {};
    print_queue(p->printing, a, &view);
    list_for(const PrintRequest, r, &view.active) if (r->state == PRINT_RUNNING) print_photos_start(p, r);
    arena_free(a);
}

void print_photos_stop(PrintPhotos *p, Str request_id) {
    lock(&p->mutex);
    stop_locked(p, request_id);
    unlock(&p->mutex);
}

void print_photos_after(PrintPhotos *p, const PrintRequest *r) {
    lock(&p->mutex);
    if (!p->closing) start_thread_locked(p, r, nullptr, "photo-after", photograph_after);
    unlock(&p->mutex);
}

void print_photos_free(PrintPhotos *p) {
    if (!p) return;
    lock(&p->mutex);
    p->closing = true;
    while (p->running) stop_locked(p, (Str){p->running->id, p->running->len});
    cancel_fire(p->closed);
    // A photo that is being written is finished. A camera that does not answer is not waited for.
    while (p->saving) cond_wait_ms(&p->changed, &p->mutex, -1);
    int64_t deadline = mono_ms() + FREE_GRACE_MS;
    while (p->threads && mono_ms() < deadline) cond_wait_ms(&p->changed, &p->mutex, deadline - mono_ms());
    bool all_gone = p->threads == 0;
    unlock(&p->mutex);
    if (!all_gone) return; // the thread that still waits for its camera only touches `p`, which is left to it
    cancel_unref(p->closed);
    pthread_cond_destroy(&p->changed);
    pthread_mutex_destroy(&p->mutex);
    free(p);
}
