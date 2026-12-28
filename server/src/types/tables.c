// The tables of every type in types.h (base/json.h). Names are those of the Rust types: they appear in messages.
// F_DEFAULT marks what old rows and clients may leave out; optional values may be left out without it.
#include "types/types.h"

#define STRUCT_AS(rust_name, ctype, fields_)                                                                           \
    {.kind = K_STRUCT, .name = (rust_name), .size = sizeof(ctype), .fields = (fields_)}
#define ENUM_AS(rust_name, ctype, names_)                                                                              \
    {.kind = K_ENUM, .name = (rust_name), .size = sizeof(ctype), .names = (names_)}
#define LIST_OF(item_) {.kind = K_LIST, .size = sizeof(StrList), .item = &(item_)}
#define OPTIONAL(ctype, item_) {.kind = K_OPT, .size = sizeof(ctype), .item = &(item_)}
#define UNION_AS(rust_name, ctype, tag_, variants_, offset_)                                                           \
    {.kind = K_UNION,                                                                                                  \
     .name = (rust_name),                                                                                              \
     .size = sizeof(ctype),                                                                                            \
     .tag = (tag_),                                                                                                    \
     .variants = (variants_),                                                                                          \
     .union_offset = (offset_)}

// ---- ids, blobs, streams --------------------------------------------------------------------------------------------
static const Field blob_ref_fields[] = {
    FIELD(BlobRef, sha256, T_STR),
    FIELD(BlobRef, size, T_U64),
    FIELD(BlobRef, name, T_OPT_STR),
    FIELD(BlobRef, media_type, T_OPT_STR),
    FIELDS_END,
};
const Type T_BLOB_REF = STRUCT_AS("BlobRef", BlobRef, blob_ref_fields);

static const Variant stream_variants[] = {
    {STREAM_SERVER, "server", nullptr},
    {STREAM_PRINT_REQUEST, "print_request", &T_STR},
    {STREAM_DEVICE, "device", &T_STR},
    {STREAM_SPOOL, "spool", &T_STR},
    {0, nullptr, nullptr},
};
const Type T_STREAM_ID = {.kind = K_UNION,
                          .name = "StreamId",
                          .size = sizeof(StreamId),
                          .tag = "kind",
                          .content = "id",
                          .variants = stream_variants,
                          .union_offset = offsetof(StreamId, id)};

// ---- devices --------------------------------------------------------------------------------------------------------
static const EnumName device_kind_names[] = {{DEVICE_PRINTER, "printer", false}, {0, nullptr, false}};
static const Type device_kind = ENUM_AS("DeviceKind", DeviceKind, device_kind_names);

static const Field device_info_fields[] = {
    FIELD(DeviceInfo, id, T_STR),   FIELD(DeviceInfo, kind, device_kind), FIELD(DeviceInfo, driver, T_STR),
    FIELD(DeviceInfo, name, T_STR), FIELD(DeviceInfo, model, T_STR),      FIELDS_END,
};
const Type T_DEVICE_INFO = STRUCT_AS("DeviceInfo", DeviceInfo, device_info_fields);

static const EnumName printer_state_names[] = {
    {PRINTER_OFFLINE, "offline", false},   {PRINTER_IDLE, "idle", false},     {PRINTER_PREPARING, "preparing", false},
    {PRINTER_PRINTING, "printing", false}, {PRINTER_PAUSED, "paused", false}, {PRINTER_FINISHED, "finished", false},
    {PRINTER_ERROR, "error", false},       {PRINTER_BUSY, "busy", false},     {0, nullptr, false},
};
const Type T_PRINTER_STATE = ENUM_AS("PrinterState", PrinterState, printer_state_names);

static const Field device_status_fields[] = {
    FIELD(DeviceStatus, device_id, T_STR),
    FIELD(DeviceStatus, state, T_PRINTER_STATE),
    FIELD(DeviceStatus, ts, T_I64),
    FIELD(DeviceStatus, progress, T_OPT_F32),
    FIELD(DeviceStatus, layer, T_OPT_U32),
    FIELD(DeviceStatus, total_layers, T_OPT_U32),
    FIELD(DeviceStatus, remaining_s, T_OPT_U32),
    FIELD(DeviceStatus, nozzle_c, T_OPT_F32),
    FIELD(DeviceStatus, bed_c, T_OPT_F32),
    FIELD(DeviceStatus, job_file, T_OPT_STR),
    FIELD_F(DeviceStatus, job_cancelled, T_BOOL, F_DEFAULT | F_SKIP_NONE),
    FIELD(DeviceStatus, message, T_OPT_STR),
    FIELDS_END,
};
const Type T_DEVICE_STATUS = STRUCT_AS("DeviceStatus", DeviceStatus, device_status_fields);

static const Type float3 = TYPE_FIXED(T_F32, 3, sizeof(float));
static const Type float2 = TYPE_FIXED(T_F32, 2, sizeof(float));
static const Field printer_profile_fields[] = {
    FIELD(PrinterProfile, bed_mm, float3),
    FIELD_F(PrinterProfile, bed_origin, float2, F_DEFAULT | F_SKIP_NONE),
    FIELD(PrinterProfile, nozzle_mm, T_F32),
    FIELD(PrinterProfile, preset_family, T_STR),
    FIELD(PrinterProfile, materials, T_STR_LIST),
    FIELD_F(PrinterProfile, time_lapse, T_BOOL, F_DEFAULT),
    FIELDS_END,
};
const Type T_PRINTER_PROFILE = STRUCT_AS("PrinterProfile", PrinterProfile, printer_profile_fields);

// ---- print requests -------------------------------------------------------------------------------------------------
// The aliases stand before "queued" because serde lists them there when it names what it expected.
static const EnumName print_state_names[] = {
    {PRINT_DRAFTED, "drafted", false},     {PRINT_QUEUED, "approved", true},  {PRINT_QUEUED, "awaiting_review", true},
    {PRINT_QUEUED, "queued", false},       {PRINT_ARMED, "armed", false},     {PRINT_RUNNING, "running", false},
    {PRINT_DONE, "done", false},           {PRINT_FAILED, "failed", false},   {PRINT_DECLINED, "declined", false},
    {PRINT_CANCELLED, "cancelled", false}, {PRINT_EXPIRED, "expired", false}, {0, nullptr, false},
};
const Type T_PRINT_STATE = ENUM_AS("PrintRequestState", PrintState, print_state_names);

static const Type opt_size = OPTIONAL(OptSize, float3);
static const Field print_summary_fields[] = {
    FIELD(PrintSummary, weight_g, T_F32),
    FIELD(PrintSummary, time_s, T_U32),
    FIELD(PrintSummary, layers, T_U32),
    FIELD(PrintSummary, material, T_STR),
    FIELD(PrintSummary, nozzle_c, T_F32),
    FIELD(PrintSummary, bed_c, T_F32),
    FIELD(PrintSummary, preset_family, T_STR),
    FIELD_F(PrintSummary, settings, T_STRMAP, F_DEFAULT),
    FIELD_F(PrintSummary, size_mm, opt_size, F_DEFAULT),
    FIELDS_END,
};
const Type T_PRINT_SUMMARY = STRUCT_AS("PrintSummary", PrintSummary, print_summary_fields);

static const Type blob_ref_ptr = TYPE_PTR(T_BLOB_REF);
static const Field print_request_fields[] = {
    FIELD(PrintRequest, id, T_STR),
    FIELD(PrintRequest, device_id, T_STR),
    FIELD(PrintRequest, title, T_STR),
    FIELD_F(PrintRequest, file_name, T_OPT_STR, F_DEFAULT),
    FIELD(PrintRequest, note, T_STR),
    FIELD(PrintRequest, model, blob_ref_ptr),
    FIELD(PrintRequest, gcode, T_BLOB_REF),
    FIELD(PrintRequest, summary, T_PRINT_SUMMARY),
    FIELD(PrintRequest, spool_id, T_OPT_STR),
    FIELD_F(PrintRequest, time_lapse, T_BOOL, F_DEFAULT),
    FIELD(PrintRequest, state, T_PRINT_STATE),
    FIELD(PrintRequest, created, T_I64),
    FIELD(PrintRequest, updated, T_I64),
    FIELD(PrintRequest, reason, T_OPT_STR),
    FIELDS_END,
};
const Type T_PRINT_REQUEST = STRUCT_AS("PrintRequest", PrintRequest, print_request_fields);

static const Field scheduled_start_fields[] = {
    FIELD(ScheduledStart, device_id, T_STR),
    FIELD(ScheduledStart, request_id, T_STR),
    FIELD(ScheduledStart, at, T_I64),
    FIELD(ScheduledStart, level_bed, T_BOOL),
    FIELDS_END,
};
const Type T_SCHEDULED_START = STRUCT_AS("ScheduledStart", ScheduledStart, scheduled_start_fields);

// ---- filament -------------------------------------------------------------------------------------------------------
static const Field spool_fields[] = {
    FIELD(Spool, id, T_STR),          FIELD(Spool, material, T_STR),      FIELD(Spool, color, T_STR),
    FIELD(Spool, brand, T_OPT_STR),   FIELD(Spool, diameter_mm, T_F32),   FIELD(Spool, initial_g, T_F32),
    FIELD(Spool, remaining_g, T_F32), FIELD(Spool, loaded_in, T_OPT_STR), FIELDS_END,
};
const Type T_SPOOL = STRUCT_AS("Spool", Spool, spool_fields);

static const Field print_reach_fields[] = {
    FIELD(PrintReach, layer, T_OPT_U32),
    FIELD(PrintReach, total_layers, T_OPT_U32),
    FIELD(PrintReach, progress, T_OPT_F32),
    FIELDS_END,
};
const Type T_PRINT_REACH = STRUCT_AS("PrintReach", PrintReach, print_reach_fields);

static const EnumName use_basis_names[] = {
    {BASIS_WHOLE_PRINT, "whole_print", false}, {BASIS_LAYER, "layer", false}, {BASIS_PROGRESS, "progress", false},
    {BASIS_UNKNOWN, "unknown", false},         {0, nullptr, false},
};
const Type T_USE_BASIS = ENUM_AS("UseBasis", UseBasis, use_basis_names);

static const Field print_use_fields[] = {
    FIELD(PrintUse, request_id, T_STR),
    FIELD(PrintUse, device_id, T_STR),
    FIELD(PrintUse, spool_id, T_OPT_STR),
    FIELD(PrintUse, reach, T_PRINT_REACH),
    FIELD(PrintUse, basis, T_USE_BASIS),
    FIELD(PrintUse, grams, T_OPT_F32),
    FIELDS_END,
};
const Type T_PRINT_USE = STRUCT_AS("PrintUse", PrintUse, print_use_fields);

static const Variant actor_variants[] = {
    {ACTOR_PERSON, "person", nullptr},
    {ACTOR_AGENT, "agent", nullptr},
    {ACTOR_SYSTEM, "system", nullptr},
    {0, nullptr, nullptr},
};
const Type T_ACTOR = UNION_AS("Actor", Actor, "kind", actor_variants, 0);

static const Type opt_basis = OPTIONAL(OptBasis, T_USE_BASIS);
static const Type print_reach_ptr = TYPE_PTR(T_PRINT_REACH);
static const Field added_fields[] = {FIELD(struct SpoolChangeAdded, initial_g, T_F32), FIELDS_END};
static const Type added_body = STRUCT_AS("SpoolChange", struct SpoolChangeAdded, added_fields);
static const Field loaded_fields[] = {FIELD(struct SpoolChangeLoaded, device_id, T_STR), FIELDS_END};
static const Type loaded_body = STRUCT_AS("SpoolChange", struct SpoolChangeLoaded, loaded_fields);
static const Field print_fields[] = {
    FIELD(struct SpoolChangePrint, request_id, T_OPT_STR),
    FIELD(struct SpoolChangePrint, title, T_OPT_STR),
    FIELD(struct SpoolChangePrint, grams, T_OPT_F32),
    FIELD(struct SpoolChangePrint, recalculated_g, T_OPT_F32),
    FIELD(struct SpoolChangePrint, basis, opt_basis),
    FIELD(struct SpoolChangePrint, reach, print_reach_ptr),
    FIELDS_END,
};
static const Type print_body = STRUCT_AS("SpoolChange", struct SpoolChangePrint, print_fields);
static const Field weighed_fields[] = {
    FIELD(struct SpoolChangeWeighed, previous_g, T_F32),
    FIELD(struct SpoolChangeWeighed, note, T_OPT_STR),
    FIELD(struct SpoolChangeWeighed, by, T_ACTOR),
    FIELDS_END,
};
static const Type weighed_body = STRUCT_AS("SpoolChange", struct SpoolChangeWeighed, weighed_fields);
static const Variant spool_change_variants[] = {
    {SPOOL_ADDED, "added", &added_body},
    {SPOOL_LOADED, "loaded", &loaded_body},
    {SPOOL_UNLOADED, "unloaded", nullptr},
    {SPOOL_PRINT, "print", &print_body},
    {SPOOL_WEIGHED, "weighed", &weighed_body},
    {SPOOL_REMOVED, "removed", nullptr},
    {0, nullptr, nullptr},
};
const Type T_SPOOL_CHANGE =
    UNION_AS("SpoolChange", SpoolChange, "kind", spool_change_variants, offsetof(SpoolChange, added));

static const Field spool_entry_fields[] = {
    FIELD(SpoolEntry, ts, T_I64),
    FIELD_F(SpoolEntry, change, T_SPOOL_CHANGE, F_FLATTEN),
    FIELD(SpoolEntry, remaining_g, T_F32),
    FIELDS_END,
};
const Type T_SPOOL_ENTRY = STRUCT_AS("SpoolEntry", SpoolEntry, spool_entry_fields);

static const Type spool_entries = LIST_OF(T_SPOOL_ENTRY);
static const Field spool_history_fields[] = {
    FIELD(SpoolHistory, spool, T_SPOOL),
    FIELD(SpoolHistory, entries, spool_entries),
    FIELD(SpoolHistory, recalculated_g, T_F32),
    FIELD(SpoolHistory, unknown_prints, T_U32),
    FIELDS_END,
};
const Type T_SPOOL_HISTORY = STRUCT_AS("SpoolHistory", SpoolHistory, spool_history_fields);

// ---- events ---------------------------------------------------------------------------------------------------------
#define BODY(variant, ...)                                                                                             \
    static const Field variant##_fields[] = {__VA_ARGS__, FIELDS_END};                                                 \
    static const Type variant##_body = STRUCT_AS("Event", struct Event##variant, variant##_fields)

BODY(ServerStarted, FIELD(struct EventServerStarted, version, T_STR));
BODY(DeviceRegistered, FIELD(struct EventDeviceRegistered, device, T_DEVICE_INFO));
BODY(DeviceRemoved, FIELD(struct EventDeviceRemoved, device_id, T_STR));
BODY(DeviceStateChanged, FIELD(struct EventDeviceStateChanged, status, T_DEVICE_STATUS));
BODY(PrintRequestFiled, FIELD(struct EventPrintRequestFiled, request, T_PRINT_REQUEST));
BODY(PrintRequestMoved, FIELD(struct EventPrintRequestMoved, request_id, T_STR),
     FIELD(struct EventPrintRequestMoved, to, T_PRINT_STATE), FIELD(struct EventPrintRequestMoved, reason, T_OPT_STR),
     FIELD(struct EventPrintRequestMoved, by, T_ACTOR));
BODY(PrintQueueReordered, FIELD(struct EventPrintQueueReordered, order, T_STR_LIST),
     FIELD_F(struct EventPrintQueueReordered, previous, T_STR_LIST, F_DEFAULT));
BODY(PrintStartScheduled, FIELD(struct EventPrintStartScheduled, start, T_SCHEDULED_START));
BODY(PrintStartUnscheduled, FIELD(struct EventPrintStartUnscheduled, device_id, T_STR),
     FIELD(struct EventPrintStartUnscheduled, request_id, T_STR),
     FIELD(struct EventPrintStartUnscheduled, reason, T_STR));
BODY(PrintProgressed, FIELD(struct EventPrintProgressed, request_id, T_STR),
     FIELD(struct EventPrintProgressed, reach, T_PRINT_REACH));
BODY(SpoolAdded, FIELD(struct EventSpoolAdded, spool, T_SPOOL));
BODY(SpoolLoaded, FIELD(struct EventSpoolLoaded, spool_id, T_STR),
     FIELD(struct EventSpoolLoaded, device_id, T_OPT_STR));
BODY(FilamentUsed, FIELD(struct EventFilamentUsed, spool_id, T_STR), FIELD(struct EventFilamentUsed, grams, T_F32),
     FIELD(struct EventFilamentUsed, request_id, T_OPT_STR));
BODY(PrintFilamentUsed, FIELD(struct EventPrintFilamentUsed, usage, T_PRINT_USE));
BODY(SpoolWeighed, FIELD(struct EventSpoolWeighed, spool_id, T_STR),
     FIELD(struct EventSpoolWeighed, remaining_g, T_F32), FIELD(struct EventSpoolWeighed, previous_g, T_F32),
     FIELD(struct EventSpoolWeighed, note, T_OPT_STR), FIELD(struct EventSpoolWeighed, by, T_ACTOR));
BODY(SpoolRemoved, FIELD(struct EventSpoolRemoved, spool_id, T_STR));

static const Variant event_variants[] = {
    {EVENT_SERVER_STARTED, "server_started", &ServerStarted_body},
    {EVENT_DEVICE_REGISTERED, "device_registered", &DeviceRegistered_body},
    {EVENT_DEVICE_REMOVED, "device_removed", &DeviceRemoved_body},
    {EVENT_DEVICE_STATE_CHANGED, "device_state_changed", &DeviceStateChanged_body},
    {EVENT_PRINT_REQUEST_FILED, "print_request_filed", &PrintRequestFiled_body},
    {EVENT_PRINT_REQUEST_MOVED, "print_request_moved", &PrintRequestMoved_body},
    {EVENT_PRINT_QUEUE_REORDERED, "print_queue_reordered", &PrintQueueReordered_body},
    {EVENT_PRINT_START_SCHEDULED, "print_start_scheduled", &PrintStartScheduled_body},
    {EVENT_PRINT_START_UNSCHEDULED, "print_start_unscheduled", &PrintStartUnscheduled_body},
    {EVENT_PRINT_PROGRESSED, "print_progressed", &PrintProgressed_body},
    {EVENT_SPOOL_ADDED, "spool_added", &SpoolAdded_body},
    {EVENT_SPOOL_LOADED, "spool_loaded", &SpoolLoaded_body},
    {EVENT_FILAMENT_USED, "filament_used", &FilamentUsed_body},
    {EVENT_PRINT_FILAMENT_USED, "print_filament_used", &PrintFilamentUsed_body},
    {EVENT_SPOOL_WEIGHED, "spool_weighed", &SpoolWeighed_body},
    {EVENT_SPOOL_REMOVED, "spool_removed", &SpoolRemoved_body},
    {0, nullptr, nullptr},
};
const Type T_EVENT = UNION_AS("Event", Event, "type", event_variants, offsetof(Event, server_started));

static const Field stored_event_fields[] = {
    FIELD(StoredEvent, seq, T_I64),
    FIELD(StoredEvent, ts, T_I64),
    FIELD(StoredEvent, stream, T_STREAM_ID),
    FIELD(StoredEvent, event, T_EVENT),
    FIELDS_END,
};
const Type T_STORED_EVENT = STRUCT_AS("StoredEvent", StoredEvent, stored_event_fields);

// ---- permissions ----------------------------------------------------------------------------------------------------
static const EnumName capability_names[] = {
    {CAP_READ_WORKSPACE, "read_workspace", false},
    {CAP_WRITE_WORKSPACE, "write_workspace", false},
    {CAP_RUN_CAD, "run_cad", false},
    {CAP_SLICE, "slice", false},
    {CAP_SIMULATE, "simulate", false},
    {CAP_READ_DEVICES, "read_devices", false},
    {CAP_REQUEST_PRINT, "request_print", false},
    {CAP_MANAGE_FILAMENT, "manage_filament", false},
    {CAP_START_PRINT, "start_print", false},
    {CAP_CAMERA, "camera", false},
    {CAP_FEEDBACK, "feedback", false},
    {CAP_MEMORY, "memory", false},
    {0, nullptr, false},
};
const Type T_CAPABILITY = ENUM_AS("Capability", Capability, capability_names);

static const EnumName permission_mode_names[] = {
    {MODE_ASK, "ask", false},
    {MODE_DESIGN, "design", false},
    {MODE_PLAN, "plan", false},
    {0, nullptr, false},
};
const Type T_PERMISSION_MODE = ENUM_AS("PermissionMode", PermissionMode, permission_mode_names);

static const Type capability_list = LIST_OF(T_CAPABILITY);
static const Field permissions_fields[] = {
    FIELD(PermissionsBody, mode, T_PERMISSION_MODE),
    FIELD_F(PermissionsBody, extra, capability_list, F_DEFAULT),
    FIELDS_END,
};
const Type T_PERMISSIONS = STRUCT_AS("AutoPermissions", PermissionsBody, permissions_fields);

// ---- API bodies -----------------------------------------------------------------------------------------------------
static const Field start_print_fields[] = {
    FIELD(StartPrint, bed_clear, T_BOOL),
    FIELD(StartPrint, filament_loaded, T_BOOL),
    FIELD_F(StartPrint, level_bed, T_BOOL, F_DEFAULT),
    FIELDS_END,
};
const Type T_START_PRINT = STRUCT_AS("StartPrint", StartPrint, start_print_fields);

static const Field add_spool_fields[] = {
    FIELD(AddSpool, material, T_STR),        FIELD(AddSpool, color, T_STR),     FIELD(AddSpool, brand, T_OPT_STR),
    FIELD(AddSpool, diameter_mm, T_OPT_F32), FIELD(AddSpool, initial_g, T_F32), FIELDS_END,
};
const Type T_ADD_SPOOL = STRUCT_AS("AddSpool", AddSpool, add_spool_fields);

static const Field set_spool_weight_fields[] = {
    FIELD(SetSpoolWeight, remaining_g, T_F32),
    FIELD_F(SetSpoolWeight, note, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
const Type T_SET_SPOOL_WEIGHT = STRUCT_AS("SetSpoolWeight", SetSpoolWeight, set_spool_weight_fields);

static const Type print_requests = LIST_OF(T_PRINT_REQUEST);
static const Type scheduled_starts = LIST_OF(T_SCHEDULED_START);
static const Field queue_view_fields[] = {
    FIELD(QueueView, queue, print_requests),
    FIELD_F(QueueView, active, print_requests, F_DEFAULT),
    FIELD_F(QueueView, scheduled, scheduled_starts, F_DEFAULT),
    FIELD_F(QueueView, on_printer, T_STR_LIST, F_DEFAULT),
    FIELDS_END,
};
const Type T_QUEUE_VIEW = STRUCT_AS("QueueView", QueueView, queue_view_fields);

static const Type print_request_ptr = TYPE_PTR(T_PRINT_REQUEST);
static const Type spool_ptr = TYPE_PTR(T_SPOOL);
static const Field device_availability_fields[] = {
    FIELD(DeviceAvailability, device_id, T_STR),
    FIELD(DeviceAvailability, state, T_PRINTER_STATE),
    FIELD(DeviceAvailability, available, T_BOOL),
    FIELD(DeviceAvailability, current, print_request_ptr),
    FIELD(DeviceAvailability, next, print_request_ptr),
    FIELD(DeviceAvailability, queued, T_U32),
    FIELD(DeviceAvailability, loaded_spool, spool_ptr),
    FIELD(DeviceAvailability, attention, T_OPT_STR),
    FIELDS_END,
};
const Type T_DEVICE_AVAILABILITY = STRUCT_AS("DeviceAvailability", DeviceAvailability, device_availability_fields);

static const Field device_health_fields[] = {
    FIELD(DeviceHealth, device_id, T_STR),
    FIELD(DeviceHealth, name, T_STR),
    FIELD(DeviceHealth, reachable, T_BOOL),
    FIELDS_END,
};
static const Type device_health = STRUCT_AS("DeviceHealth", DeviceHealth, device_health_fields);
static const Type device_healths = LIST_OF(device_health);
static const Field health_fields[] = {
    FIELD(Health, ok, T_BOOL),
    FIELD(Health, server_version, T_STR),
    FIELD(Health, uptime_s, T_U64),
    FIELD(Health, event_seq, T_I64),
    FIELD(Health, devices, device_healths),
    FIELD(Health, print_requests_waiting, T_U32),
    FIELD(Health, disk_free_bytes, T_OPT_U64),
    FIELD(Health, warnings, T_STR_LIST),
    FIELDS_END,
};
const Type T_HEALTH = STRUCT_AS("Health", Health, health_fields);
