// The operating system: time, files, processes, threads, cancellation, broadcast, logging, ids. Linux only.
#pragma once
#include "base/base.h"
#include <pthread.h>
#include <stdio.h>
#include <sys/types.h>

// ---- time -----------------------------------------------------------------------------------------------------------
int64_t now_ms(void);  // Unix time in milliseconds; tests can replace it
int64_t mono_ms(void); // monotonic, for timeouts
void sleep_ms(int64_t ms);
void clock_set_for_test(bool fixed,
                        int64_t unix_ms); // fixed: now_ms() returns unix_ms until changed; false: real time again
// "2026-12-08T10:00:00+00:00" (UTC). `ms` true adds ".123".
Str time_rfc3339(Arena *a, int64_t unix_ms, bool ms);
Str time_rfc3339_z(Arena *a, int64_t unix_ms, bool ms); // with "Z"
bool time_parse_rfc3339(Str s, int64_t *unix_ms);
Str time_local(Arena *a, int64_t unix_ms, const char *strftime_format); // in the local time zone

// ---- files ----------------------------------------------------------------------------------------------------------
// Messages say what was tried: "cannot read `/x/y`: No such file or directory (os error 2)". err->kind is errno.
bool file_read(Arena *a, Str path, size_t max_bytes, Str *out, Err *err); // the text is NUL-terminated past its end
bool file_write(Arena *a, Str path, Str data, mode_t mode, Err *err);
bool file_write_atomic(Arena *a, Str path, Str data, mode_t mode, Err *err); // temp file beside it, fsync, rename
bool file_append(Arena *a, Str path, Str data, Err *err);                    // creates it; one write call
bool file_exists(Str path);
bool dir_exists(Str path);
bool file_size(Str path, uint64_t *out);
bool make_dirs(Arena *a, Str path, mode_t mode, Err *err);   // like mkdir -p
bool remove_tree(Arena *a, Str path, Err *err);              // never follows symlinks; an absent path is fine
bool list_dir(Arena *a, Str path, StrList *names, Err *err); // sorted by bytes, without . and ..
Str path_join(Arena *a, Str dir, Str name);                  // an absolute name replaces dir, as in Rust
Str path_dir(Str path);                                      // STR_NONE when there is no parent
Str path_name(Str path);
Str path_stem(Str path);
Str path_ext(Str path);                     // without the dot; STR_NONE when there is none
Str path_real(Arena *a, Str path);          // realpath; STR_NONE when it does not exist
Str temp_dir(Arena *a, const char *prefix); // a new folder under $TMPDIR; ends the process on failure
Str home_dir(Arena *a);
Str expand_home(Arena *a, Str path);                // "~" and "~/..."
Str env_get(const char *name);                      // STR_NONE when unset
Str find_program(Arena *a, Str name, Str path_var); // looks in a PATH-like list; STR_NONE when absent
bool disk_free(Str path, uint64_t *bytes);
void random_bytes(void *out, size_t len);

// ---- threads --------------------------------------------------------------------------------------------------------
typedef pthread_mutex_t Mutex;
typedef pthread_cond_t Cond; // always initialise with cond_init: waits use the monotonic clock
#define MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
static inline void lock(Mutex *m) { pthread_mutex_lock(m); }
static inline void unlock(Mutex *m) { pthread_mutex_unlock(m); }
void mutex_init(Mutex *m);
void cond_init(Cond *c);
bool cond_wait_ms(Cond *c, Mutex *m, int64_t ms); // false when the time ran out; ms < 0 waits forever
#define cond_wake(c) pthread_cond_broadcast(c)
typedef struct Thread Thread;
Thread *thread_start(const char *name, void (*fn)(void *), void *arg); // blocks all signals in the new thread
void thread_join(Thread *t);
void thread_detach(Thread *t);

// ---- cancellation ---------------------------------------------------------------------------------------------------
typedef struct Cancel Cancel; // reference-counted, fires once. Every function accepts null (never fires)
Cancel *cancel_new(void);
Cancel *cancel_ref(Cancel *c);
void cancel_unref(Cancel *c);
void cancel_fire(Cancel *c);
bool cancel_fired(const Cancel *c);
bool cancel_wait(Cancel *c, int64_t ms); // sleeps; true when it fired (at once if it already has)
int cancel_fd(const Cancel *c);          // readable once fired, for poll(); -1 for null

// ---- broadcast ------------------------------------------------------------------------------------------------------
// Every subscriber sees every message sent after it subscribed. One that falls `capacity` behind loses the oldest and
// is told how many.
typedef struct Msg Msg; // immutable, reference-counted; owns an arena
Msg *msg_new(Arena *owned, const void *data);
const void *msg_data(const Msg *m);
Msg *msg_ref(Msg *m);
void msg_unref(Msg *m);
typedef struct Topic Topic;
typedef struct Sub Sub;
Topic *topic_new(size_t capacity);
void topic_send(Topic *t, Msg *m); // takes over the caller's reference
void topic_free(Topic *t);         // subscribers get SUB_CLOSED after what is pending
Sub *topic_subscribe(Topic *t);
void sub_free(Sub *s);
typedef enum SubResult { SUB_OK, SUB_TIMEOUT, SUB_LAGGED, SUB_CLOSED } SubResult;
SubResult sub_recv(Sub *s, int64_t timeout_ms, Msg **out, uint64_t *missed); // SUB_OK: unref *out when done
int sub_fd(Sub *s);                                                          // readable while something is pending

// ---- processes ------------------------------------------------------------------------------------------------------
enum { FD_NULL = -1, FD_PIPE = -2, FD_INHERIT = -3 };
typedef struct ProcSpec {
    StrList argv;         // argv[0] is looked up in the PATH of `env` (or ours) when it has no slash
    Str cwd;              // STR_NONE: ours
    const StrMap *env;    // the whole environment; null: ours
    int in, out, err;     // a file descriptor, FD_NULL (/dev/null), FD_PIPE or FD_INHERIT
    bool own_group;       // a process group of its own, so everything it starts can be killed with it
    bool die_with_parent; // SIGKILL when this server dies
} ProcSpec;
typedef struct Proc {
    pid_t pid;
    int in, out, err; // our ends of the pipes, or -1. Close-on-exec
    bool own_group;
    bool reaped;
    int status; // from waitpid, once reaped
} Proc;
// err->kind is errno of the failed exec (ENOENT: the program does not exist), also when the exec fails in the child.
bool proc_start(Arena *a, const ProcSpec *spec, Proc *out, Err *err);
bool proc_wait(Proc *p, int64_t timeout_ms, Cancel *cancel); // true when it has ended and is reaped
void proc_signal(Proc *p, int sig);                          // the whole group when it has its own
void proc_close(Proc *p);                                    // closes the pipes, SIGKILLs and reaps what still runs
typedef struct ProcResult {
    bool timed_out, cancelled;
    int exit_code; // -1 when a signal ended it
    int signal;    // 0 when it exited
    Str out, err;  // what it printed, at most the limits below
    bool out_cut, err_cut;
} ProcResult;
typedef struct ProcLimits {
    int64_t timeout_ms;      // 0: none
    size_t max_out, max_err; // 0: 16 MiB. With keep_tail the last bytes are kept, otherwise the first
    bool keep_tail;
    Str input; // written to stdin
    Cancel *cancel;
} ProcLimits;
// Runs to the end, reading both pipes. Kills the group on timeout or cancel. False only when it could not start.
bool proc_run(Arena *a, ProcSpec spec, ProcLimits limits, ProcResult *out, Err *err);

// ---- logging --------------------------------------------------------------------------------------------------------
typedef enum LogLevel { LOG_ERROR, LOG_WARN, LOG_INFO, LOG_DEBUG, LOG_TRACE } LogLevel;
void log_init(
    void); // reads RUST_LOG (a level, default info) and PHYSICAL_LOG_JSON=1; writes to stdout as the Rust server
[[gnu::format(printf, 3, 4)]] void log_at(LogLevel level, const char *component, const char *fmt, ...);
#define log_error(...) log_at(LOG_ERROR, COMPONENT, __VA_ARGS__) // define COMPONENT in each .c file
#define log_warn(...) log_at(LOG_WARN, COMPONENT, __VA_ARGS__)
#define log_info(...) log_at(LOG_INFO, COMPONENT, __VA_ARGS__)
#define log_debug(...) log_at(LOG_DEBUG, COMPONENT, __VA_ARGS__)

// ---- ids ------------------------------------------------------------------------------------------------------------
Str id_new(Arena *a, const char *prefix); // "preq_" + UUIDv7 as 32 hex digits; increasing within this process
Str uuid4(Arena *a);                      // with hyphens
void ids_set_for_test(bool counting);     // counting: 32 hex digits counting from 1 per prefix, for the goldens
