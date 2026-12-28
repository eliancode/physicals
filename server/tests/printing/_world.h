// The test doubles of the print manager's tests: fake printers that record what they are asked, a blob read that can be
// held or changed, a scripted G-code analysis, and a workshop (log, blobs, printers, manager) to put them in.
#pragma once
#include "printing/internal.h"
#include "test.h"

#include <stdatomic.h>

#define BASE_MS 1800000000000LL
#define MAX_PRINTERS 4
#define MAX_MANAGERS 16
#define MAX_TAMPERED 16

typedef struct World World;

typedef struct TestPrinter {
    Printer base; // must be first
    World *w;
    int index;
    // Guarded by w->lock.
    DeviceStatus current;
    Arena *status_arena;
    char upload[16], start[16], stop[16], status[16]; // how each call behaves; "" is ok
    int entered;                                      // uploads that began
    int permits;                                      // held uploads that may go on
    bool was_held;
} TestPrinter;

typedef struct Tampered {
    Str sha256, data;
    bool present;
} Tampered;

struct World {
    Arena *a; // the test's own
    Str dir;
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    TestPrinter *printers[MAX_PRINTERS];
    size_t printer_count;
    PrintConfig config;
    PrintManager *m;
    PrintManager *managers[MAX_MANAGERS];
    size_t manager_count;

    Mutex lock;
    Cond changed;
    bool drain; // the test is over: nothing is held any more
    int held;   // uploads and blob reads that wait right now
    // What the printers were asked, in order.
    Arena *calls_arena;
    Json calls;
    // The analysis.
    Json report;
    atomic_llong skipped_ms; // added to the clock gaps in reaching a printer are measured with
    int analyzer_calls;
    // Blob reads.
    bool hold_read;
    int reads_held_ever, read_permits;
    Tampered tampered[MAX_TAMPERED];
    size_t tampered_count;
};

Json world_default_report(Arena *a);
// `profiles` is an array of PrinterProfile; printer N has the id "dev_" + N+1 in 32 hex digits and starts idle.
World *world_new(Arena *a, const Json *profiles, const PrintConfig *config);
World *world_simple(Arena *a, size_t printers); // the defaults of the goldens
PrintConfig world_config(void);                 // the goldens' config, with the test's doubles
bool world_restart(World *w, Err *err);         // a new manager on the same log; the old one is kept until the end
void world_free(World *w);                      // releases what is held, then closes everything

Str world_device(const World *w, size_t printer);
BlobRef world_blob(World *w, Str text, Str name);
// Sets what the printer says it is doing, and sends it to whoever listens.
DeviceStatus world_status(World *w, size_t printer, PrinterState state, OptF32 progress, Str job_file);
void world_set_status(World *w, size_t printer, const DeviceStatus *status);
void world_how(World *w, size_t printer, const char *call, Str how); // call: upload, start, stop, status
void world_release_upload(World *w, size_t printer);
void world_hold_read(World *w);
void world_release_read(World *w);
void world_tamper(World *w, Str sha256, bool present, Str data);
bool world_wait_uploads(World *w, size_t printer, int count);
bool world_wait_reads(World *w, int count);
size_t world_call_count(World *w);
size_t world_count_calls(World *w, const char *call); // "upload", "start", "stop"
int world_held(World *w);

// Files a PLA request called `title` on the printer and returns its id.
Str world_file(World *w, size_t printer, const char *title);
PrintState world_state(World *w, Str id);
int64_t world_head(World *w); // the last seq in the log
