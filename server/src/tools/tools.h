// The agent tools, the permission check at each call, and the MCP endpoint (/mcp) that T3 Code connects to.
//
// tools_invoke is the one place where permissions are enforced: every call goes through it. No permission mode grants
// `start_print` or `camera`; only the config's `extra` list does, and T3 Code asks the person at each of those calls.
//
// Agents name files by absolute path. A path must resolve inside one of the `roots`; anything else is refused.
#pragma once
#include "net/net.h"
#include "printing/printing.h"
#include "simres/simres.h"
#include "sims/sims.h"
#include "workers/workers.h"

typedef enum ToolErr { TOOL_FAILED, TOOL_DENIED, TOOL_UNKNOWN, TOOL_INVALID } ToolErr;
// Why a scheduled start was dropped when the person called it off. Any other reason is news to them.
#define UNSCHEDULED_BY_PERSON "the person called it off"

typedef struct WorldLog WorldLog;
typedef struct PrintLog PrintLog;
typedef struct ToolDeps { // everything here outlives the registry
    BlobStore *blobs;
    PrintManager *printing;
    Devices *devices;
    Orca *slicer;
    Str cad_program; // physical-cad
    Str feedback_file;
    Str pictures_dir;
    WorldLog *world;
    const SimStore *sim_store;
    const Catalog *sim_catalog;
    SimRuns *sim_runs;
    SimInstalls *sim_installs;
    PrintLog *print_log; // null: off, nothing is written
    bool show_photos_to_agent;
    Str agent_summary_model; // STR_NONE: no summaries, no record_print_summary, and the briefing does not mention them
    int64_t cad_timeout_ms;  // 0: 180 s
} ToolDeps;
typedef struct ToolContext {
    Permissions permissions;
    StrList roots;
    const ToolDeps *deps;
    Cancel *cancel; // fires when the server stops
} ToolContext;
typedef struct Tool {
    const char *name;
    Capability capability;
    const char *description;
    const char *input_schema; // JSON Schema
    const char *annotations;  // JSON, or null
    const char *meta;         // JSON, or null
    bool (*call)(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err);
} Tool;
typedef struct ToolRegistry ToolRegistry; // read-only once built
ToolRegistry *tools_new(void);
void tools_free(ToolRegistry *r);
Arena *tools_arena(ToolRegistry *r);                      // for texts that are made when the registry is built
bool tools_add(ToolRegistry *r, const Tool *t, Err *err); // refuses a second tool of the same name
void tools_standard(ToolRegistry *r, const ToolDeps *deps);
const Tool *tools_get(const ToolRegistry *r, Str name);
void tools_names(const ToolRegistry *r, Arena *a, StrList *out); // sorted
Json tools_describe(const ToolRegistry *r, Arena *a);            // what tools/list shows
// Unknown tool, then input against the schema, then the permission, then the call.
bool tools_invoke(const ToolRegistry *r, const ToolContext *ctx, Arena *a, Str name, const Json *input, Json *out,
                  Err *err);

typedef struct McpResource {
    Str uri, name, mime_type, text;
    Json meta;
} McpResource; // meta: J_NULL when none
// /mcp and /viewer/data. Everything passed in must outlive the router.
void mcp_routes(Router *router, const ToolRegistry *r, const ToolContext *ctx, Str instructions,
                const McpResource *resources, size_t count);
// /viewer/queue...: the card's buttons. Only for a server that may start prints; the token must not be empty.
void card_routes(Router *router, PrintManager *m, Devices *d, Str token);
typedef struct ViewerApp {
    Str server_url, html, version;
} ViewerApp;
void viewer_app(Arena *a, Str server_url, ViewerApp *out);
void viewer_resource(Arena *a, const ViewerApp *v, Str card_token, McpResource *out);
void viewer_routes(Router *router, const ViewerApp *v); // /viewer/app

// ---- the memory of the physical world: <data>/observations.jsonl
// -----------------------------------------------------
typedef enum ObservationKind {
    OBS_PRINT,
    OBS_OBJECT,
    OBS_PRINTER,
    OBS_FILAMENT,
    OBS_WORKSHOP,
    OBS_OTHER
} ObservationKind;
typedef enum ObservedBy { BY_AGENT, BY_SERVER } ObservedBy;
typedef struct Observation {
    Str id;
    Ts at;
    ObservedBy by;
    ObservationKind kind;
    Str text;
    Str project, print_request_id, thread_id; // optional
} Observation;
typedef LIST(Observation) ObservationList;
WorldLog *world_new(Str path);
void world_free(WorldLog *w);
void observation_init(Arena *a, Observation *o, ObservedBy by, ObservationKind kind,
                      Str text); // id and time are made here
bool world_append(WorldLog *w, Arena *a, const Observation *o, Err *err);
bool world_read(WorldLog *w, Arena *a, ObservationList *out, Err *err); // unreadable lines are skipped

// ---- the opt-in print log. Nothing here leaves this computer (docs/print-log.md promises it)
// --------------------------
typedef enum PrintOutcome { OUTCOME_DONE, OUTCOME_FAILED, OUTCOME_CANCELLED } PrintOutcome;
bool print_outcome_of(PrintState to, PrintOutcome *out);
typedef struct PrintRecord {
    Str at, request_id, title;
    PrintOutcome outcome;
    Str reason; // optional, as everything below that can be unknown: null in JSON, nothing is guessed
    struct PrinterRecord {
        Str device_id, name, model;
    } printer;
    struct FilamentRecord {
        Str material, color, brand;
        OptF32 diameter_mm;
        Str spool_id;
    } filament;
    struct PresetRecord {
        Str family, printer, process, filament;
    } preset;
    StrMap settings_changed;
    float weight_g;
    OptF32 used_g;
    struct PrintTimeRecord {
        uint32_t estimated;
        OptU32 actual;
    } print_time_s;
    OptSize size_mm;
    OptU32 layers;
    OptF32 nozzle_c, bed_c;
} PrintRecord;
typedef struct OutcomeRecord {
    Str at, request_id, text;
    ObservedBy by;
} OutcomeRecord;
typedef enum CameOut { CAME_OUT_GOOD, CAME_OUT_FLAWED, CAME_OUT_UNUSABLE, CAME_OUT_NOT_SAID } CameOut;
typedef struct Measurement {
    Str what;
    OptF64 designed_mm;
    double measured_mm;
    OptF64 difference_mm;
    Str with;
} Measurement;
typedef LIST(Measurement) MeasurementList;
typedef struct SummaryRecord {
    Str at, request_id, model_asked;
    CameOut came_out;
    Str person_said; // optional
    MeasurementList measurements;
    Str text;
} SummaryRecord;
typedef enum PrintLogKind { LOG_PRINT, LOG_OUTCOME, LOG_SUMMARY } PrintLogKind;
typedef struct PrintLogEntry {
    PrintLogKind kind;
    union {
        PrintRecord print;
        OutcomeRecord outcome;
        SummaryRecord summary;
    };
} PrintLogEntry;
typedef LIST(PrintLogEntry) PrintLogEntryList;
typedef struct JoinedPrint {
    Str request_id;
    const PrintRecord *print;
    LIST(OutcomeRecord) outcomes;
    LIST(SummaryRecord) summaries;
} JoinedPrint;
typedef LIST(JoinedPrint) JoinedPrintList;
#define AFTER_PRINT_PHOTO "after-print.jpg"
PrintLog *print_log_new(Str path, Str folder); // folder STR_NONE: no folders for people
void print_log_free(PrintLog *l);
Str print_log_folder(const PrintLog *l);
bool print_log_append(PrintLog *l, Arena *a, const PrintLogEntry *e, Err *err);
bool print_log_read(PrintLog *l, Arena *a, PrintLogEntryList *out, Err *err);
void print_log_join(Arena *a, const PrintLogEntryList *entries, JoinedPrintList *out);
bool print_log_joined(PrintLog *l, Arena *a, JoinedPrintList *out, Err *err);
// STR_NONE in *dir when there is no folder.
bool print_log_make_photos_dir(PrintLog *l, Arena *a, const PrintRequest *r, Str *dir, Err *err);
Str print_log_photos_dir(PrintLog *l, Arena *a, Str request_id);
bool print_log_save_photo(PrintLog *l, Arena *a, const PrintRequest *r, Ts at, Str jpeg, Err *err);
bool print_log_save_after_photo(PrintLog *l, Arena *a, const PrintRequest *r, Str jpeg, Err *err);
void print_record_init(Arena *a, PrintRecord *out, const PrintRequest *r, PrintOutcome outcome, Str reason,
                       const DeviceInfo *device, const Spool *spool, Ts at); // device, spool may be null
void outcome_record_init(Arena *a, OutcomeRecord *out, Str request_id, Str text, Ts at);
const char *came_out_label(CameOut c); // "not said"

extern const Type T_OBSERVATION, T_PRINT_LOG_ENTRY, T_JOINED_PRINT;
