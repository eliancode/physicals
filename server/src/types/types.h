// The contract: ids, events, permissions, the print-request state machine, API bodies.
//
// Every struct has a table (T_...) that reads, writes, compares and copies it (base/json.h). Field order here is the
// order in JSON. What the event log holds never changes shape: see "append only, additive only" below.
#pragma once
#include "base/json.h"
#include "base/os.h"

typedef int64_t Ts; // Unix time in milliseconds
typedef Str DeviceId, PrintRequestId,
    SpoolId;                 // "dev_...", "preq_...", "spool_..."; any string is accepted when reading
#define DEVICE_PREFIX "dev_" // for id_new
#define PRINT_REQUEST_PREFIX "preq_"
#define SPOOL_PREFIX "spool_"

// A large file in the blob store. The SHA-256 (hex) is its identity; name and media type are hints.
typedef struct BlobRef {
    Str sha256;
    uint64_t size;
    Str name, media_type;
} BlobRef; // name, media_type optional

typedef enum StreamKind { STREAM_SERVER, STREAM_PRINT_REQUEST, STREAM_DEVICE, STREAM_SPOOL } StreamKind;
typedef struct StreamId {
    StreamKind kind;
    Str id;
} StreamId;                           // JSON: {"kind": "device", "id": "dev_..."}
Str stream_key(Arena *a, StreamId s); // "server", "preq:...", "dev:...", "spool:..."
bool stream_from_key(Str key, StreamId *out);

// ---- devices --------------------------------------------------------------------------------------------------------
typedef enum DeviceKind { DEVICE_PRINTER } DeviceKind;
typedef struct DeviceInfo {
    DeviceId id;
    DeviceKind kind;
    Str driver, name, model;
} DeviceInfo;

typedef enum PrinterState {
    PRINTER_OFFLINE,
    PRINTER_IDLE,
    PRINTER_PREPARING,
    PRINTER_PRINTING,
    PRINTER_PAUSED,
    PRINTER_FINISHED, // a job just ended; the bed may still need clearing
    PRINTER_ERROR,
    PRINTER_BUSY,
} PrinterState;

typedef struct DeviceStatus {
    DeviceId device_id;
    PrinterState state;
    Ts ts;
    OptF32 progress; // 0..1 while a job runs
    OptU32 layer, total_layers, remaining_s;
    OptF32 nozzle_c, bed_c;
    Str job_file;       // optional
    bool job_cancelled; // a finished job was stopped rather than completed; not written when false
    Str message;        // optional
} DeviceStatus;
DeviceStatus status_offline(DeviceId id);       // ts = now
bool status_accepts_job(const DeviceStatus *s); // idle or finished

typedef struct PrinterProfile {
    float bed_mm[3];
    float bed_origin[2]; // not written when both are zero
    float nozzle_mm;
    Str preset_family;
    StrList materials;
    bool time_lapse;
} PrinterProfile;

// ---- print requests -------------------------------------------------------------------------------------------------
typedef enum PrintState { // PrintRequestState
    PRINT_DRAFTED,
    PRINT_QUEUED, // also reads "awaiting_review" and "approved" from old logs
    PRINT_ARMED,  // a person said the bed is clear; the job is being sent
    PRINT_RUNNING,
    PRINT_DONE,
    PRINT_FAILED,
    PRINT_DECLINED, // only in old logs
    PRINT_CANCELLED,
    PRINT_EXPIRED, // only in old logs
} PrintState;
bool print_state_terminal(PrintState s);
bool print_state_can_become(PrintState from, PrintState to); // everything else is refused
const char *print_state_name(PrintState s);

typedef struct {
    bool has;
    float v[3];
} OptSize; // Option<[f32; 3]>
typedef struct PrintSummary {
    float weight_g;
    uint32_t time_s, layers;
    Str material;
    float nozzle_c, bed_c;
    Str preset_family;
    StrMap settings;
    OptSize size_mm;
} PrintSummary;

typedef struct PrintRequest {
    PrintRequestId id;
    DeviceId device_id;
    Str title;
    Str file_name; // optional: the name on the printer without ".gcode"
    Str note;
    const BlobRef *model; // optional
    BlobRef gcode;        // what prints is exactly what was filed: the queue checks its hash
    PrintSummary summary;
    SpoolId spool_id; // optional
    bool time_lapse;
    PrintState state;
    Ts created, updated;
    Str reason; // optional
} PrintRequest;
#define MAX_FILE_NAME 32
bool check_file_name(Arena *a, Str name, Str *problem); // *problem says what is wrong
Str printer_file(Arena *a, const PrintRequest *r);      // "a8-front.gcode"

typedef struct ScheduledStart {
    DeviceId device_id;
    PrintRequestId request_id;
    Ts at;
    bool level_bed;
} ScheduledStart;

// ---- filament -------------------------------------------------------------------------------------------------------
typedef struct Spool {
    SpoolId id;
    Str material, color, brand; // brand optional
    float diameter_mm, initial_g, remaining_g;
    DeviceId loaded_in; // optional
} Spool;
bool spool_has_enough(const Spool *s, float grams); // with a 10 g margin

typedef struct PrintReach {
    OptU32 layer, total_layers;
    OptF32 progress;
} PrintReach;
PrintReach reach_further(PrintReach a, PrintReach b);
OptF32 reach_share(PrintReach r);

typedef enum UseBasis { BASIS_WHOLE_PRINT, BASIS_LAYER, BASIS_PROGRESS, BASIS_UNKNOWN } UseBasis;
typedef struct {
    bool has;
    UseBasis v;
} OptBasis;
typedef struct PrintUse {
    PrintRequestId request_id;
    DeviceId device_id;
    SpoolId spool_id; // optional
    PrintReach reach;
    UseBasis basis;
    OptF32 grams;
} PrintUse;

typedef enum Actor { ACTOR_PERSON, ACTOR_AGENT, ACTOR_SYSTEM } Actor; // JSON: {"kind": "person"}

typedef enum SpoolChangeKind {
    SPOOL_ADDED,
    SPOOL_LOADED,
    SPOOL_UNLOADED,
    SPOOL_PRINT,
    SPOOL_WEIGHED,
    SPOOL_REMOVED
} SpoolChangeKind;
typedef struct SpoolChange {
    SpoolChangeKind kind;
    union {
        struct SpoolChangeAdded {
            float initial_g;
        } added;
        struct SpoolChangeLoaded {
            DeviceId device_id;
        } loaded;
        struct SpoolChangePrint {
            PrintRequestId request_id; // optional
            Str title;                 // optional
            OptF32 grams, recalculated_g;
            OptBasis basis;
            const PrintReach *reach; // optional
        } print;
        struct SpoolChangeWeighed {
            float previous_g;
            Str note;
            Actor by;
        } weighed; // note optional
    };
} SpoolChange;
typedef struct SpoolEntry {
    Ts ts;
    SpoolChange change;
    float remaining_g;
} SpoolEntry; // change is flattened
typedef LIST(SpoolEntry) SpoolEntryList;
typedef struct SpoolHistory {
    Spool spool;
    SpoolEntryList entries;
    float recalculated_g;
    uint32_t unknown_prints;
} SpoolHistory;

// ---- events ---------------------------------------------------------------------------------------------------------
// Append only, additive only. A variant's fields are never removed, renamed or retyped; new ones are optional. A
// breaking change is a new variant. Old rows are read as they were written, and a row of an unknown type is kept as
// EVENT_UNKNOWN, so an older server can read a newer log.
typedef enum EventType {
    EVENT_SERVER_STARTED,
    EVENT_DEVICE_REGISTERED,
    EVENT_DEVICE_REMOVED,
    EVENT_DEVICE_STATE_CHANGED,
    EVENT_PRINT_REQUEST_FILED,
    EVENT_PRINT_REQUEST_MOVED,
    EVENT_PRINT_QUEUE_REORDERED,
    EVENT_PRINT_START_SCHEDULED,
    EVENT_PRINT_START_UNSCHEDULED,
    EVENT_PRINT_PROGRESSED,
    EVENT_SPOOL_ADDED,
    EVENT_SPOOL_LOADED,
    EVENT_FILAMENT_USED, // only in logs from before 2026-12-24
    EVENT_PRINT_FILAMENT_USED,
    EVENT_SPOOL_WEIGHED,
    EVENT_SPOOL_REMOVED,
    EVENT_UNKNOWN, // never written, only read
} EventType;
typedef struct Event {
    EventType type;
    union {
        struct EventServerStarted {
            Str version;
        } server_started;
        struct EventDeviceRegistered {
            DeviceInfo device;
        } device_registered;
        struct EventDeviceRemoved {
            DeviceId device_id;
        } device_removed;
        struct EventDeviceStateChanged {
            DeviceStatus status;
        } device_state_changed;
        struct EventPrintRequestFiled {
            PrintRequest request;
        } print_request_filed;
        struct EventPrintRequestMoved {
            PrintRequestId request_id;
            PrintState to;
            Str reason;
            Actor by;
        } print_request_moved; // reason optional
        struct EventPrintQueueReordered {
            StrList order, previous;
        } print_queue_reordered;
        struct EventPrintStartScheduled {
            ScheduledStart start;
        } print_start_scheduled;
        struct EventPrintStartUnscheduled {
            DeviceId device_id;
            PrintRequestId request_id;
            Str reason;
        } print_start_unscheduled;
        struct EventPrintProgressed {
            PrintRequestId request_id;
            PrintReach reach;
        } print_progressed;
        struct EventSpoolAdded {
            Spool spool;
        } spool_added;
        struct EventSpoolLoaded {
            SpoolId spool_id;
            DeviceId device_id;
        } spool_loaded; // device_id optional
        struct EventFilamentUsed {
            SpoolId spool_id;
            float grams;
            PrintRequestId request_id;
        } filament_used; // request_id optional
        struct EventPrintFilamentUsed {
            PrintUse usage;
        } print_filament_used;
        struct EventSpoolWeighed {
            SpoolId spool_id;
            float remaining_g, previous_g;
            Str note;
            Actor by;
        } spool_weighed; // note optional
        struct EventSpoolRemoved {
            SpoolId spool_id;
        } spool_removed;
        struct EventUnknown {
            Str type_name;
            uint32_t v;
            Json data;
        } unknown;
    };
} Event;
Str event_type_name(const Event *e);
Str event_stored_text(Arena *a, const Event *e); // the `data` column: floats widened (see tests/golden/types)
void event_decode(Arena *a, Str type_name, uint32_t v, Json data, Event *out); // never fails: EVENT_UNKNOWN
void event_copy(Arena *a, Event *out, const Event *e);

typedef struct StoredEvent {
    int64_t seq;
    Ts ts;
    StreamId stream;
    Event event;
} StoredEvent;
typedef LIST(StoredEvent) StoredEventList;
void stored_event_copy(Arena *a, StoredEvent *out, const StoredEvent *e);
// False for an event of an unknown type, which cannot be written.
bool stored_event_write(JsonWriter *w, const StoredEvent *e);

// ---- permissions ----------------------------------------------------------------------------------------------------
typedef enum Capability {
    CAP_READ_WORKSPACE,
    CAP_WRITE_WORKSPACE,
    CAP_RUN_CAD,
    CAP_SLICE,
    CAP_SIMULATE,
    CAP_READ_DEVICES,
    CAP_REQUEST_PRINT,
    CAP_MANAGE_FILAMENT,
    CAP_START_PRINT, // starts or cancels a real print. No mode grants it
    CAP_CAMERA,      // sees the person's room. No mode grants it
    CAP_FEEDBACK,
    CAP_MEMORY,
    CAP_COUNT,
} Capability;
typedef enum PermissionMode { MODE_ASK, MODE_DESIGN, MODE_PLAN } PermissionMode;
typedef struct Permissions {
    PermissionMode mode;
    uint32_t extra;
} Permissions; // extra: 1 << Capability
uint32_t mode_capabilities(PermissionMode m);
uint32_t permissions_granted(Permissions p);
bool permissions_allow(Permissions p, Capability c); // Decision::Allow; otherwise the call is refused
const char *capability_name(Capability c);
bool capability_from_name(Str name, Capability *out);
const char *mode_name(PermissionMode m);

// Permissions as they are written ({"mode": "plan", "extra": ["camera"]}), for config and messages. Read with
// T_PERMISSIONS; `extra` is a list here because no table kind makes a bit set.
typedef struct PermissionsBody {
    PermissionMode mode;
    LIST(Capability) extra;
} PermissionsBody;
Permissions permissions_from_body(const PermissionsBody *body);
PermissionsBody permissions_to_body(Arena *a, Permissions p); // `extra` in the enum's order, without repeats

// ---- API bodies -----------------------------------------------------------------------------------------------------
typedef LIST(PrintRequest) PrintRequestList;
typedef LIST(ScheduledStart) ScheduledStartList;
typedef LIST(Spool) SpoolList;
typedef struct StartPrint {
    bool bed_clear, filament_loaded, level_bed;
} StartPrint; // level_bed may be absent
typedef struct AddSpool {
    Str material, color, brand;
    OptF32 diameter_mm;
    float initial_g;
} AddSpool;
typedef struct SetSpoolWeight {
    float remaining_g;
    Str note;
} SetSpoolWeight;
typedef struct QueueView {
    PrintRequestList queue, active;
    ScheduledStartList scheduled;
    StrList on_printer; // queued requests whose file is on their printer
} QueueView;
typedef struct DeviceAvailability {
    DeviceId device_id;
    PrinterState state;
    bool available;
    const PrintRequest *current, *next; // optional
    uint32_t queued;
    const Spool *loaded_spool; // optional
    Str attention;             // optional
} DeviceAvailability;
typedef struct DeviceHealth {
    DeviceId device_id;
    Str name;
    bool reachable;
} DeviceHealth;
typedef LIST(DeviceHealth) DeviceHealthList;
typedef struct Health {
    bool ok;
    Str server_version;
    uint64_t uptime_s;
    int64_t event_seq;
    DeviceHealthList devices;
    uint32_t print_requests_waiting;
    OptU64 disk_free_bytes;
    StrList warnings;
} Health;

extern const Type T_BLOB_REF, T_STREAM_ID, T_DEVICE_INFO, T_PRINTER_STATE, T_DEVICE_STATUS, T_PRINTER_PROFILE,
    T_PRINT_STATE, T_PRINT_SUMMARY, T_PRINT_REQUEST, T_SCHEDULED_START, T_SPOOL, T_PRINT_REACH, T_USE_BASIS,
    T_PRINT_USE, T_ACTOR, T_SPOOL_CHANGE, T_SPOOL_ENTRY, T_SPOOL_HISTORY, T_EVENT, T_STORED_EVENT, T_CAPABILITY,
    T_PERMISSION_MODE, T_PERMISSIONS, T_START_PRINT, T_ADD_SPOOL, T_SET_SPOOL_WEIGHT, T_QUEUE_VIEW,
    T_DEVICE_AVAILABILITY, T_HEALTH;
// `physical-server print-schema`: the JSON Schema of the API and the events (src/types/print-schema.json, embedded).
Str print_schema(void);
