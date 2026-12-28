// The print manager's own types.
//
// Lock order (a thread may take a lock further down while holding one further up, never the other way):
//   1. a printer's upload slot (pm_slot_acquire), held while a file is sent; it blocks other uploads only
//   2. `cmd`: orders the commands (check, append, apply). It IS held while a printer is asked to start or stop, so
//      nothing can come between a check and what follows it. Readers never take it.
//   3. `view`: the projection and what is known about printers right now. A leaf, held briefly: never across a
//      printer call, a blob read or an append.
// `slot_lock`, `busy_lock` and the locks of jobs and uploads are leaves too. `watch_lock` may hold `busy_lock`.
#pragma once
#include "base/hash.h"
#include "printing/printing.h"

#define COMPONENT "physical_printing"

// ---- the projection (state.c)
// ----------------------------------------------------------------------------------------
typedef struct Rec {
    PrintRequest r;
    bool progressed; // `reach` is from a print_progressed row
    PrintReach reach;
    // Not from the log, gone after a restart.
    bool staged;     // its file was put on its printer
    bool retry_wait; // a failed upload is not retried before `retry_at` (mono_ms)
    int64_t retry_at;
} Rec;

typedef struct DeviceSeen {
    Str id;
    PrinterState state; // the last one logged
    Str ended;          // state_ended_job of that report
} DeviceSeen;

// The longest a printer may go unreached and still be known to show the same finished job: no job can be sent, heat up,
// print and finish in that time.
#define SHORT_GAP_MS (2 * 60 * 1000LL)

// A person's "the bed is clear", against what the printer has shown since. A job that ends on it spends the word,
// except the one it showed when the word was given, for as long as it has shown nothing else.
typedef struct Word {
    Str ended;       // that job; STR_NONE: any job seen ended is another one
    int64_t seen_at; // pm_reach_now of the last status received in this process; 0: none yet
    bool spent;
} Word;

typedef struct Bed {
    Str device_id;
    Word scheduled; // of the scheduled start; rebuilt from the log, print_schedule adds what the printer said just then
    Word sending;   // of the start being sent; not from the log
} Bed;

typedef struct State {
    Arena *a;
    LIST(Rec *) requests;           // sorted by id
    StrList order;                  // the queue: exactly the requests whose state is queued
    LIST(Spool *) spools;           // sorted by id
    LIST(ScheduledStart) scheduled; // sorted by device id, one per printer, only for queued requests
    LIST(DeviceSeen) devices;
    LIST(Bed) beds;
    int64_t applied_seq;
} State;

void state_init(State *st);
void state_free(State *st);
void state_apply(State *st, const StoredEvent *row); // the only place an event changes anything
Rec *state_request(const State *st, Str id);
Spool *state_spool(const State *st, Str id);
Rec *state_first_queued(const State *st, Str device_id, uint32_t *count); // count may be null
Rec *state_active_on(const State *st, Str device_id);                     // armed or running
Rec *state_running_on(const State *st, Str device_id);
Spool *state_spool_in(const State *st, Str device_id);
const ScheduledStart *state_scheduled(const State *st, Str device_id);
const DeviceSeen *state_device(const State *st, Str device_id);
// The finished or failed job a status shows, as far as statuses tell jobs apart (they have no job id and no start
// time): state, file, how it ended and how far it got. STR_NONE: it shows none.
Str state_ended_job(Arena *a, const DeviceStatus *status);
Bed *state_bed(State *st, Str device_id); // made on first use
// What the printer shows now, or null when it did not answer. `now` is pm_reach_now, or 0 for a row of the log.
void state_bed_sees(State *st, Str device_id, const DeviceStatus *status, int64_t now);

// ---- what is known about a printer right now ------------------------------------------------------------------------
typedef struct DevRun {
    Str id;
    bool offline;
    Ts offline_since;
    bool offline_warned;
    OptF32 last_progress;
    PrintReach reach; // the furthest the current print was seen
    bool saw_active;  // preparing, printing, paused or busy since the current job started
    bool in_job;      // the last report showed a job on the printer
    uint64_t bed_uses;
    uint64_t scheduled_uses; // bed_uses when the person confirmed the scheduled start
    char *start_blocked;     // why the due scheduled start did not happen at the last try; malloc
} DevRun;

typedef struct Slot {
    Str device_id;
    bool busy;
} Slot;

typedef struct Watch Watch;

struct PrintManager {
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    PrintConfig config;

    Mutex cmd;

    Mutex view; // guards state, runs, run_arena
    State state;
    LIST(DevRun *) runs;
    Arena *run_arena;

    Mutex slot_lock; // guards slots, slot_arena
    Cond slot_free;
    LIST(Slot *) slots;
    Arena *slot_arena;

    Mutex busy_lock; // guards busy, closing
    Cond idle;
    int busy; // threads of the manager that print_close waits for
    bool closing;

    Mutex watch_lock; // guards watch
    Watch *watch;
};

// ---- manager.c ------------------------------------------------------------------------------------------------------
bool pm_store_error(Arena *a, Err *err, const Err *store);
// The printer's answer as a print error: a refusal stays one.
bool pm_device_error(Arena *a, Err *err, const Err *device);
Printer *pm_printer(PrintManager *m, Arena *a, Str device_id, Err *err); // a new reference
// Appends to one stream and applies the rows. Callers hold `cmd`. On failure nothing changed.
bool pm_commit(PrintManager *m, Arena *a, StreamId stream, const Event *events, size_t count, Err *err);
// Checks the move against print_state_can_become. `out` (optional) is the request as it is before.
bool pm_check_move(PrintManager *m, Arena *a, Str id, PrintState to, PrintRequest *out, Err *err);
bool pm_move(PrintManager *m, Arena *a, Str id, PrintState to, Str reason, Actor by, Err *err); // callers hold `cmd`
bool pm_read_blob(PrintManager *m, Arena *a, Str sha256, Str *out, Err *err);
bool pm_fetch_verified(PrintManager *m, Arena *a, const BlobRef *blob, Str *out, Err *err);
DevRun *pm_run(PrintManager *m, Str device_id);      // made on first use; callers hold `view`
DevRun *pm_run_find(PrintManager *m, Str device_id); // or null; callers hold `view`
void pm_set_blocked(DevRun *run, const char *why);   // null clears; callers hold `view`
void pm_use_bed(PrintManager *m, Str device_id);
void pm_reset_run(PrintManager *m, Str device_id);
const char *pm_state_word(PrintState s); // "Queued", as Rust's Debug prints it
const char *pm_printer_word(PrinterState s);
bool pm_has_job(PrinterState s); // preparing, printing or paused
bool pm_closing(PrintManager *m);
void pm_busy_add(PrintManager *m);
void pm_busy_done(PrintManager *m); // the last thing a thread does with the manager

// Takes a status, or null for a printer that did not answer, into both of its Beds' words.
void pm_saw(PrintManager *m, Str device_id, const DeviceStatus *status);
bool pm_scheduled_spent(PrintManager *m, Str device_id); // the scheduled start's word

#define SPENT_SCHEDULED "the printer was used since this start was scheduled; check the bed again"
#define SPENT_PREPARING "the printer was used while preparing the print; check the bed again"

int64_t pm_reach_now(const PrintManager *m); // ms since boot, time asleep included

// ---- requests.c -----------------------------------------------------------------------------------------------------
Str pm_offline_note(PrintManager *m, Arena *a, Str device_id, Ts now); // STR_NONE: nothing to say

// ---- start.c: the only file that starts a print ---------------------------------------------------------------------
bool pm_confirmed(Arena *a, StartPrint said, Err *err); // bed clear and filament loaded, or refused
// A confirmed start that started nothing: the request waits for a person again, first in the queue, with `why`. The
// confirmation is used up. Callers hold `cmd`.
bool pm_back_to_queue(PrintManager *m, Arena *a, Str id, Str why, Err *err);
// `seen` (optional) is what the printer answered.
bool pm_check_ready(PrintManager *m, Arena *a, Printer *printer, Str device_id, DeviceStatus *seen, Err *err);
bool pm_check_filament(const State *st, Arena *a, const PrintRequest *next, Err *err); // callers hold `view`
bool pm_check_balance(Arena *a, const Spool *spool, float grams, Err *err);
bool pm_slot_acquire(PrintManager *m, Str device_id, Cancel *cancel); // false: cancelled while waiting
void pm_slot_release(PrintManager *m, Str device_id);
// Starts a print that the person scheduled, when it is due. `stop` ends the waiting, not the start.
bool pm_start_scheduled(PrintManager *m, Arena *a, const ScheduledStart *schedule, Cancel *stop, PrintRequest *out,
                        Err *err);

// ---- schedule.c -----------------------------------------------------------------------------------------------------
// Drops a printer's scheduled start, if it has one. Callers hold `cmd`. `had` and `out` are optional.
bool pm_drop_schedule(PrintManager *m, Arena *a, Str device_id, Str reason, bool *had, ScheduledStart *out, Err *err);
void pm_start_due(PrintManager *m, Ts now, Cancel *stop);
void pm_stage_queue(PrintManager *m, Cancel *stop);

// ---- filament.c -----------------------------------------------------------------------------------------------------
void pm_note_reach(PrintManager *m, Arena *a, const PrintRequest *request, const DeviceStatus *status);
bool pm_checkpoint(PrintManager *m, Arena *a, const PrintRequest *request, Err *err); // callers hold `cmd`
// Ends a running print and takes what it used off the spool, in one append. Callers hold `cmd`.
bool pm_end_run(PrintManager *m, Arena *a, const PrintRequest *request, PrintState to, Str reason, Actor by, Err *err);

// ---- watch.c --------------------------------------------------------------------------------------------------------
bool pm_observe(PrintManager *m, Arena *a, const DeviceStatus *status, Ts now, Err *err);
bool pm_refresh_device(PrintManager *m, Arena *a, Str device_id, Err *err); // print_refresh_device with the reason
void pm_stop_watching(PrintManager *m);
