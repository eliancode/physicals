// The print manager: requests, the queue, filament, one job per printer.
//
// The rule this component exists for: a print starts only when a person said that the bed is clear and the filament
// is loaded. Every start goes through print_start_* below, and each refuses without both.
//
// The state is a projection of the event log. One lock orders all commands (check, append, apply); reads never wait for
// a printer.
#pragma once
#include "device/device.h"
#include "gcode/gcode.h"
#include "store/store.h"

typedef enum PrintErr { PRINT_OTHER, PRINT_NOT_FOUND, PRINT_REFUSED } PrintErr;
Str print_error_text(Arena *a, const Err *err); // "not found: ...", "refused: ...", or the message

typedef struct PrintConfig { // milliseconds
    int64_t offline_grace, start_grace, poll_interval, rescan_interval, queue_interval, schedule_window, stage_retry,
        send_timeout;
    float done_progress;
    bool queue_automation;
    // Replaces the G-code analysis in tests; null: gcode_analyze.
    void (*analyze)(void *ctx, Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out);
    void *analyze_ctx;
    // Replaces blob_get in tests, so a read can be held back or answer with changed bytes; null: blob_get.
    bool (*read_blob)(void *ctx, Arena *a, BlobStore *blobs, Str sha256, Str *out, Err *err);
    void *read_blob_ctx;
    // Replaces the clock that gaps in reaching a printer are measured with, in tests; null: ms since boot.
    int64_t (*reach_clock)(void *ctx);
    void *reach_clock_ctx;
} PrintConfig;
PrintConfig print_config_default(void);

typedef struct PrintManager PrintManager;
PrintManager *print_open(Arena *a, EventStore *events, BlobStore *blobs, Devices *devices, const PrintConfig *config,
                         Err *err);
void print_close(PrintManager *m);   // stops the watchers, waits for a start that is being sent
void print_watch(PrintManager *m);   // starts the threads that follow the printers and run the queue
void print_unwatch(PrintManager *m); // stops them; a start they began still runs to its end

typedef struct NewPrintRequest {
    DeviceId device_id;
    Str title, file_name, note;
    const BlobRef *model; // optional
    BlobRef gcode;
    Str material, preset_family;
    StrMap settings;
    SpoolId spool_id; // optional
    bool time_lapse;
} NewPrintRequest;

// What agents may do: file, read, withdraw a waiting request. Nothing here starts a print.
bool print_file_request(PrintManager *m, Arena *a, const NewPrintRequest *n, PrintRequest *out, Err *err);
bool print_get(PrintManager *m, Arena *a, Str id, PrintRequest *out, Err *err);
void print_queue(PrintManager *m, Arena *a, QueueView *out);
bool print_request_of_file(PrintManager *m, Arena *a, Str device_id, Str file, PrintRequest *out); // false: none
void print_list(PrintManager *m, Arena *a, PrintRequestList *out);
uint32_t print_waiting(PrintManager *m);
bool print_availability(PrintManager *m, Arena *a, Str device_id, DeviceAvailability *out, Err *err);
bool print_availability_at(PrintManager *m, Arena *a, Str device_id, Ts now, DeviceAvailability *out, Err *err);
bool print_remove_from_queue(PrintManager *m, Arena *a, Str id, Actor by, PrintRequest *out,
                             Err *err); // never stops a print
bool print_reorder(PrintManager *m, Arena *a, const StrList *order, Err *err);

// A person's decisions.
bool print_cancel(PrintManager *m, Arena *a, Str id, Actor by, PrintRequest *out, Err *err);
// Once confirmed, a start runs to its end in a thread of the manager, also when the caller goes away.
bool print_start_next(PrintManager *m, Arena *a, Str device_id, StartPrint said, PrintRequest *out, Err *err);
bool print_start_request(PrintManager *m, Arena *a, Str id, StartPrint said, PrintRequest *out, Err *err);
bool print_schedule(PrintManager *m, Arena *a, Str id, Ts at, StartPrint said, ScheduledStart *out, Err *err);
bool print_unschedule(PrintManager *m, Arena *a, Str device_id, Str reason, bool *had, ScheduledStart *out, Err *err);
#define MAX_SCHEDULE_AHEAD_MS (48 * 60 * 60 * 1000LL)
bool print_check_schedule_time(Arena *a, Ts at, Ts now, Err *err);
uint64_t print_bed_uses(PrintManager *m, Str device_id); // a "bed is clear" asked for at one count is void at another

// Filament.
void print_spools(PrintManager *m, Arena *a, SpoolList *out);
bool print_add_spool(PrintManager *m, Arena *a, const AddSpool *n, Spool *out, Err *err);
bool print_load_spool(PrintManager *m, Arena *a, Str spool_id, Str device_id, Err *err); // STR_NONE unloads
bool print_set_spool_weight(PrintManager *m, Arena *a, Str spool_id, float remaining_g, Str note, Actor by, Spool *out,
                            Err *err);
bool print_spool_history(PrintManager *m, Arena *a, Str spool_id, SpoolHistory *out, Err *err);
bool print_remove_spool(PrintManager *m, Arena *a, Str spool_id, Err *err);

// Called by the watchers; tests call them directly.
void print_observe_status(PrintManager *m, const DeviceStatus *s, Ts now);
void print_start_due(PrintManager *m, Ts now);
void print_stage_queue(PrintManager *m);
bool print_refresh_device(PrintManager *m, Str device_id);
void print_check_offline(PrintManager *m, Ts now);
