// Shared by the files of this component only. The owner of each function is the file named above it.
#pragma once
#include "tools/tools.h"

// ---- registry.c -----------------------------------------------------------------------------------------------------
#define VIEWER_URI "ui://physical/viewer"
#define VIEWER_META "{\"ui\":{\"resourceUri\":\"" VIEWER_URI "\"}}"
#define READ_ONLY "{\"readOnlyHint\":true}"              // check each tool's own annotations in the Rust code
Json viewer_ref(Arena *a, const char *kind, Str sha256); // the `viewer` field of a result
Json blob_view(Arena *a, const BlobRef *b);
bool is_sha256(Str s);
// Reads the input into a struct, with the Rust server's message when it does not fit.
bool tool_input(Arena *a, const char *tool, const Type *t, const Json *input, void *out, Err *err);
// Settings come as an object of strings, numbers and booleans.
bool stringify_map(Arena *a, const char *what, const Json *map, StrMap *out, Err *err);
Str print_time_text(Arena *a, uint32_t seconds); // "1 h 5 min"
double round2(double v);
// The schema problems of an input (validate.c), empty when it is valid.
void schema_problems(Arena *a, const Json *schema, const Json *input, StrList *out);

// ---- workspace.c ----------------------------------------------------------------------------------------------------
#define MAX_FILE_BYTES (256 * 1024 * 1024)
bool resolve_existing(Arena *a, const StrList *roots, Str requested, Str *path, Err *err);
bool resolve_folder(Arena *a, const StrList *roots, Str requested, Str *path, Err *err);
bool read_workspace_file(Arena *a, Str path, Str *data, Err *err);
bool ensure_writable(Arena *a, Str dir, Err *err);
bool write_file_no_follow(Arena *a, Str target, Str data, Err *err);

// ---- queue.c --------------------------------------------------------------------------------------------------------
Str local_time_text(Arena *a, Ts ts); // "2026-12-11T07:00:00+01:00"
bool parse_time(Str text, Ts *out);
Json request_view(Arena *a, const PrintRequest *r);
void queue_places(Arena *a, const PrintRequestList *queue,
                  SizeList *out); // for each request, its place on its printer from 1
bool queue_snapshot(Arena *a, PrintManager *m, Devices *d, Json *out, Err *err);
bool print_now(Arena *a, PrintManager *m, Printer *p, Json *out, Err *err);
// A printer's status, or false when it does not answer within 3 s.
bool status_within(Arena *a, Printer *p, DeviceStatus *out);
bool print_tool_error(Arena *a, const char *what, const Err *cause, Err *err); // always returns false
bool request_or_explain(Arena *a, PrintManager *m, Str id, PrintRequest *out, Err *err);
bool place_of(Arena *a, PrintManager *m, Str id, OptU32 *place, Err *err);
Printer *pick_device(Arena *a, Devices *d, Str device_id, const char *purpose, Err *err); // a new reference, or null

// ---- previews.c: the pages of a stored file, kept for the last few files
// ---------------------------------------------
bool is_design(Str data);
bool preview_page(const ToolContext *ctx, Arena *a, Str kind, Str sha256, size_t page, Json *out, Err *err);

// ---- viewer.c: what the three HTTP doors (/mcp, the card, the viewer) share
// -------------------------------------------- A query string as the Rust server read it (axum's Query): each named
// field at most once, others ignored.
typedef struct QueryField {
    const char *name;
    bool required, number; // number: an unsigned integer
    Str value;             // out; STR_NONE when absent
    uint64_t parsed;       // out, for a number
} QueryField;
bool query_fields(const HttpReq *req, HttpRes *res, QueryField *fields, size_t count); // false: res holds the 400
bool is_json_request(const HttpReq *req);         // `Content-Type: application/json`, which a web page must ask to send
bool body_fits(const HttpReq *req, HttpRes *res); // false: res holds the 413

// ---- one function per file of tools: adds its tools to the registry -------------------------------------------------
void add_briefing_tools(ToolRegistry *r, const ToolDeps *d);
void add_device_tools(ToolRegistry *r, const ToolDeps *d); // list_devices printer_status printer_snapshot list_filament
void add_time_lapse_tools(ToolRegistry *r, const ToolDeps *d);
void add_print_tools(ToolRegistry *r, const ToolDeps *d); // queue_status file_print_request
void add_manage_tools(ToolRegistry *r,
                      const ToolDeps *d); // start_print unschedule_print cancel_print reorder_queue remove_from_queue
void add_show_tools(ToolRegistry *r, const ToolDeps *d);  // show_card
void add_slice_tools(ToolRegistry *r, const ToolDeps *d); // list_presets slice_model
void add_filament_tools(ToolRegistry *r, const ToolDeps *d);
void add_preview_tools(ToolRegistry *r, const ToolDeps *d); // preview_data
void add_feedback_tools(ToolRegistry *r, const ToolDeps *d);
void add_memory_tools(ToolRegistry *r, const ToolDeps *d);
void add_cad_tools(ToolRegistry *r, const ToolDeps *d);
void add_cad_guide_tool(ToolRegistry *r); // add_cad_tools does this
void add_sim_tools(ToolRegistry *r, const ToolDeps *d);
void add_simulation_card_tools(ToolRegistry *r, const ToolDeps *d);
void add_summary_tools(ToolRegistry *r, const ToolDeps *d); // only when agent_summary_model is set
