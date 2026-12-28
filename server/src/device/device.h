// The device standard: one interface over every printer. Compiled-in drivers and plugins implement it.
//
// Devices are reference-counted and used from many threads at once. Calls block; a driver keeps its own time limits.
#pragma once
#include "types/types.h"

typedef enum DeviceErr { DEVICE_OTHER, DEVICE_UNREACHABLE, DEVICE_REFUSED, DEVICE_UNSUPPORTED } DeviceErr;
// err->msg is the detail only ("no answer"). This adds the prefix people see: "device unreachable: no answer".
Str device_error_text(Arena *a, const Err *err);

typedef struct StartOptions {
    bool level_bed, time_lapse;
} StartOptions;
typedef enum TimeLapseState { TIME_LAPSE_NOT_RECORDED, TIME_LAPSE_RENDERING, TIME_LAPSE_READY } TimeLapseState;

typedef struct Printer Printer;
typedef struct PrinterOps { // a null function answers DEVICE_UNSUPPORTED with the standard text
    bool (*status)(Printer *p, Arena *a, DeviceStatus *out, Err *err); // unreachable: success with PRINTER_OFFLINE
    bool (*upload)(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err);
    bool (*start)(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err);
    bool (*pause)(Printer *p, Arena *a, Err *err);
    bool (*resume)(Printer *p, Arena *a, Err *err);
    bool (*stop)(Printer *p, Arena *a, Err *err);
    bool (*snapshot)(Printer *p, Arena *a, Str *jpeg, Err *err);
    bool (*time_lapse)(Printer *p, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err);
    void (*profile)(Printer *p, Arena *a, PrinterProfile *out); // null: the `profile` member. May change on connecting
    void (*free)(Printer *p); // the last reference went away: stop threads, free everything
} PrinterOps;
struct Printer { // drivers put this first in their own struct
    const PrinterOps *ops;
    _Atomic int refs;
    DeviceInfo info; // never changes
    PrinterProfile profile;
    Topic *updates; // messages hold a DeviceStatus, progress ticks included
};
Printer *printer_ref(Printer *p);
void printer_unref(Printer *p); // null is fine
bool printer_status(Printer *p, Arena *a, DeviceStatus *out, Err *err);
void printer_profile(Printer *p, Arena *a, PrinterProfile *out); // a copy
bool printer_upload(Printer *p, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err);
bool printer_start(Printer *p, Arena *a, Str file_name, StartOptions opts, Err *err);
bool printer_pause(Printer *p, Arena *a, Err *err);
bool printer_resume(Printer *p, Arena *a, Err *err);
bool printer_stop(Printer *p, Arena *a, Err *err);
bool printer_snapshot(Printer *p, Arena *a, Str *jpeg, Err *err);
bool printer_time_lapse(Printer *p, Arena *a, Str file_name, TimeLapseState *state, Str *video, Err *err);
void printer_send_update(Printer *p, const DeviceStatus *s); // for drivers: copies and sends to `updates`

typedef struct Driver Driver;
struct Driver { // drivers put this first in their own struct; it lives as long as the registry
    Str id;     // "elegoo-cc2", or a plugin's id
    Printer *(*connect)(Driver *d, Arena *a, DeviceId id, Str name, const Json *config, Err *err);
    bool (*static_profile)(Driver *d, Arena *a, PrinterProfile *out); // may be null: known without connecting
    void (*free)(Driver *d);                                          // may be null
};

// ---- the registry ---------------------------------------------------------------------------------------------------
typedef struct DeviceConfig {
    DeviceId id;
    Str name;
    Str driver;
    Json config;
} DeviceConfig; // name optional: the id
typedef LIST(DeviceConfig) DeviceConfigList;
typedef struct PluginConfig {
    Str id;
    StrList command;
    StrMap env;
    Str working_dir; // optional
    uint64_t call_timeout_ms, upload_timeout_ms, restart_backoff_ms, restart_backoff_max_ms;
    size_t inline_upload_max_bytes;
} PluginConfig;
PluginConfig plugin_config_default(void); // 15 s, 300 s, 1 s, 30 s, 256 KiB
bool plugin_config_check(Arena *a, const PluginConfig *c, Err *err);

typedef struct PrinterRefs {
    Printer **items;
    size_t len, cap;
} PrinterRefs;
typedef struct Devices Devices; // DeviceRegistry
#define DEFAULT_RETRY_MS 15000
Devices *devices_new(int64_t retry_ms); // 0: DEFAULT_RETRY_MS
void devices_free(Devices *d);
void devices_add_driver(Devices *d, Driver *driver); // takes it over
bool devices_add_plugin(Devices *d, Arena *a, const PluginConfig *c, Err *err);
void devices_driver_ids(Devices *d, Arena *a, StrList *out);
typedef struct LoadReport {
    LIST(DeviceInfo) online;
    StrMap offline;  // id -> why. Registered, and tried again in the background until it answers
    StrMap rejected; // id -> why
} LoadReport;
void devices_load(Devices *d, Arena *a, const DeviceConfigList *configs, LoadReport *out);
void devices_add(Devices *d, Printer *p); // takes the reference; for tests and the demo
// Connects a new device now, under `id` (STR_NONE: a fresh one). Fails, registering nothing, when the driver cannot.
bool devices_add_device(Devices *d, Arena *a, DeviceId id, Str driver, Str name, const Json *config, DeviceInfo *out,
                        Err *err);
bool devices_remove(Devices *d, Str id);
Printer *devices_get(Devices *d, Str id);                  // a new reference, or null
void devices_list(Devices *d, Arena *a, PrinterRefs *out); // new references; free with printer_refs_free
void printer_refs_free(PrinterRefs *r);

// ---- the fake printer, for tests and the demo -----------------------------------------------------------------------
typedef struct FakeConfig {
    Str model;
    float bed_mm[3];
    float nozzle_mm;
    Str preset_family;
    StrList materials;
    uint32_t prepare_ticks, print_ticks, total_layers, seconds_per_tick;
    float nozzle_target_c, bed_target_c;
    uint64_t auto_tick_ms; // 0: only fake_advance moves it
} FakeConfig;
FakeConfig fake_config_default(void);
typedef enum FakeOp { FAKE_STATUS, FAKE_UPLOAD, FAKE_START, FAKE_PAUSE, FAKE_RESUME, FAKE_STOP, FAKE_SNAPSHOT } FakeOp;
typedef struct FakePrinter FakePrinter;                                    // cast to Printer*
FakePrinter *fake_printer_new(Str id, Str name, const FakeConfig *config); // null config: the default
void fake_advance(FakePrinter *p, uint32_t ticks);
uint32_t fake_run_to_end(FakePrinter *p, uint32_t max_ticks);
void fake_fail(FakePrinter *p, Str message);
void fake_set_state(FakePrinter *p, PrinterState s);
void fake_set_status(FakePrinter *p, const DeviceStatus *s); // exactly this, as the printing goldens need
void fake_inject_error(FakePrinter *p, FakeOp op, DeviceErr kind, Str detail); // for the next call of that kind
void fake_hold_uploads(FakePrinter *p, bool hold);                             // uploads wait until this is false again
int fake_uploads_entered(FakePrinter *p);
void fake_uploaded(FakePrinter *p, Arena *a, StrList *names);
Str fake_file(FakePrinter *p, Arena *a, Str name); // STR_NONE when absent
void fake_commands(FakePrinter *p, Arena *a, StrList *out);
void fake_status(FakePrinter *p, Arena *a, DeviceStatus *out);
typedef struct FakeStart {
    Str file;
    bool level_bed;
} FakeStart;
typedef LIST(FakeStart) FakeStartList;
void fake_starts(FakePrinter *p, Arena *a, FakeStartList *out);
Driver *fake_driver_new(void); // id "fake"
