// The type tables of sims.h: how each struct is read from TOML or JSON and written as JSON.
#include "sims/sims.h"

// ---- the catalog ----------------------------------------------------------------------------------------------------

static const EnumName gpu_names[] = {{GPU_NONE, "none", false},
                                     {GPU_OPTIONAL, "optional", false},
                                     {GPU_REQUIRED, "required", false},
                                     {0, nullptr, false}};
static const Type t_gpu = TYPE_ENUM(Gpu, gpu_names);

static const Type t_commands = {.kind = K_LIST, .size = sizeof(CommandList), .item = &T_STR_LIST};

static const Field source_fields[] = {FIELD(SimSource, url, T_STR), FIELD(SimSource, sha256, T_STR),
                                      FIELD(SimSource, build, t_commands),
                                      FIELD(SimSource, approx_build_minutes, T_U32), FIELDS_END};
static const Type t_source = TYPE_STRICT(SimSource, source_fields);
static const Type t_source_ptr = TYPE_PTR(t_source);

typedef struct SimResults SimResults;
typedef struct SimCheck SimCheck;
typedef struct SimUsage SimUsage;

static const Field results_fields[] = {FIELD(SimResults, formats, T_STR_LIST), FIELD(SimResults, how, T_STR),
                                       FIELDS_END};
static const Type t_results = TYPE_STRICT(SimResults, results_fields);

static const Field check_fields[] = {FIELD(SimCheck, program, T_STR), FIELD(SimCheck, args, T_STR_LIST),
                                     FIELD(SimCheck, expect, T_STR), FIELDS_END};
static const Type t_check = TYPE_STRICT(SimCheck, check_fields);

static const Field usage_fields[] = {FIELD(SimUsage, notes, T_STR), FIELDS_END};
static const Type t_usage = TYPE_STRICT(SimUsage, usage_fields);

static const Field simulator_fields[] = {
    FIELD(Simulator, id, T_STR),
    FIELD(Simulator, name, T_STR),
    FIELD(Simulator, version, T_STR),
    FIELD(Simulator, summary, T_STR),
    FIELD(Simulator, domains, T_STR_LIST),
    FIELD(Simulator, homepage, T_STR),
    FIELD(Simulator, license, T_STR),
    FIELD(Simulator, gpu, t_gpu),
    FIELD(Simulator, approx_size_mb, T_U64),
    FIELD(Simulator, platforms, T_STR_LIST),
    FIELD(Simulator, channels, T_STR_LIST),
    FIELD(Simulator, specs, T_STR_LIST),
    FIELD(Simulator, programs, T_STR_LIST),
    FIELD_F(Simulator, system_programs, T_STR_LIST, F_DEFAULT),
    FIELD_F(Simulator, pypi, T_STR_LIST, F_DEFAULT),
    FIELD_F(Simulator, source, t_source_ptr, F_DEFAULT),
    FIELD(Simulator, results, t_results),
    FIELD(Simulator, check, t_check),
    FIELD(Simulator, usage, t_usage),
    FIELDS_END,
};
const Type T_SIMULATOR = TYPE_STRICT(Simulator, simulator_fields);

// ---- the store ------------------------------------------------------------------------------------------------------

static const EnumName phase_names[] = {{PHASE_RESOLVING, "resolving", false},
                                       {PHASE_DOWNLOADING, "downloading", false},
                                       {PHASE_LINKING, "linking", false},
                                       {PHASE_PYPI, "pypi", false},
                                       {PHASE_BUILDING, "building", false},
                                       {PHASE_CHECKING, "checking", false},
                                       {0, nullptr, false}};
static const Type t_phase = TYPE_ENUM(SimPhase, phase_names);

static const Field progress_fields[] = {FIELD(SimProgress, phase, t_phase),
                                        FIELD(SimProgress, packages_total, T_U64),
                                        FIELD(SimProgress, packages_done, T_U64),
                                        FIELD(SimProgress, bytes_total, T_U64),
                                        FIELD(SimProgress, bytes_done, T_U64),
                                        FIELD(SimProgress, started_at, T_STR),
                                        FIELD(SimProgress, updated_at, T_STR),
                                        FIELD(SimProgress, pid, T_U32),
                                        FIELDS_END};
const Type T_SIM_PROGRESS = TYPE_STRUCT(SimProgress, progress_fields);
static const Type t_progress_ptr = TYPE_PTR(T_SIM_PROGRESS);

static const Field package_fields[] = {FIELD(SimPackage, name, T_STR),       FIELD(SimPackage, version, T_STR),
                                       FIELD(SimPackage, build, T_STR),      FIELD(SimPackage, url, T_STR),
                                       FIELD(SimPackage, sha256, T_OPT_STR), FIELDS_END};
static const Type t_package = TYPE_STRUCT(SimPackage, package_fields);
static const Type t_packages = {.kind = K_LIST, .size = sizeof(SimPackageList), .item = &t_package};

static const Field receipt_fields[] = {
    FIELD(SimReceipt, id, T_STR),
    FIELD(SimReceipt, catalog_version, T_STR),
    FIELD(SimReceipt, specs, T_STR_LIST),
    FIELD(SimReceipt, packages, t_packages),
    FIELD(SimReceipt, installed_at, T_STR),
    FIELD(SimReceipt, check_output, T_STR),
    FIELD(SimReceipt, size_bytes, T_U64),
    FIELD_F(SimReceipt, exclusive_bytes, T_U64, F_DEFAULT),
    FIELDS_END,
};
const Type T_SIM_RECEIPT = TYPE_STRUCT(SimReceipt, receipt_fields);

static const EnumName outcome_names[] = {
    {INSTALL_INSTALLED, "installed", false}, {INSTALL_FAILED, "failed", false}, {0, nullptr, false}};
static const Type t_outcome = TYPE_ENUM(InstallOutcome, outcome_names);

static const Field last_install_fields[] = {
    FIELD(LastInstall, started_at, T_STR), FIELD(LastInstall, ended_at, T_STR), FIELD(LastInstall, outcome, t_outcome),
    FIELD(LastInstall, error, T_OPT_STR),  FIELD(LastInstall, pid, T_U32),      FIELDS_END};
const Type T_LAST_INSTALL = TYPE_STRUCT(LastInstall, last_install_fields);

// ---- status ---------------------------------------------------------------------------------------------------------

typedef struct SimInstalling SimInstalling;
typedef struct SimInstalled SimInstalled;
typedef struct SimOutdated SimOutdated;
typedef struct SimBroken SimBroken;

static const Field installing_fields[] = {FIELD(SimInstalling, progress, t_progress_ptr), FIELDS_END};
static const Type t_installing = TYPE_STRUCT(SimInstalling, installing_fields);
static const Field installed_fields[] = {FIELD(SimInstalled, version, T_STR), FIELD(SimInstalled, installed_at, T_STR),
                                         FIELD(SimInstalled, size_bytes, T_U64), FIELDS_END};
static const Type t_installed = TYPE_STRUCT(SimInstalled, installed_fields);
static const Field outdated_fields[] = {FIELD(SimOutdated, installed_version, T_STR),
                                        FIELD(SimOutdated, catalog_version, T_STR), FIELDS_END};
static const Type t_outdated = TYPE_STRUCT(SimOutdated, outdated_fields);
static const Field broken_fields[] = {FIELD(SimBroken, reason, T_STR), FIELDS_END};
static const Type t_broken = TYPE_STRUCT(SimBroken, broken_fields);

static const Variant state_variants[] = {{SIM_STATE_NOT_INSTALLED, "not_installed", nullptr},
                                         {SIM_STATE_INSTALLING, "installing", &t_installing},
                                         {SIM_STATE_INSTALLED, "installed", &t_installed},
                                         {SIM_STATE_OUTDATED, "outdated", &t_outdated},
                                         {SIM_STATE_BROKEN, "broken", &t_broken},
                                         {0, nullptr, nullptr}};
// The tag and the body at the start of SimStatus; `system_copy` follows.
static const Type t_state = {.kind = K_UNION,
                             .name = "Status",
                             .size = offsetof(SimStatus, system_copy),
                             .tag = "status",
                             .variants = state_variants,
                             .union_offset = offsetof(SimStatus, installing)};
static const Field status_fields[] = {
    {"state", 0, &t_state, F_FLATTEN}, FIELD(SimStatus, system_copy, T_OPT_STR), FIELDS_END};
const Type T_SIM_STATUS = TYPE_STRUCT(SimStatus, status_fields);

// ---- runs -----------------------------------------------------------------------------------------------------------

static const EnumName state_names[] = {{RUN_RUNNING, "running", false},
                                       {RUN_SUCCEEDED, "succeeded", false},
                                       {RUN_FAILED, "failed", false},
                                       {RUN_TIMED_OUT, "timed_out", false},
                                       {RUN_CANCELLED, "cancelled", false},
                                       {RUN_LOST, "lost", false},
                                       {0, nullptr, false}};
const Type T_RUN_STATE = TYPE_ENUM(RunState, state_names);

static const Field purpose_fields[] = {FIELD(SimPurpose, question, T_STR), FIELD(SimPurpose, decision, T_STR),
                                       FIELD(SimPurpose, assumptions, T_STR), FIELDS_END};
const Type T_SIM_PURPOSE = TYPE_STRUCT(SimPurpose, purpose_fields);
static const Type t_purpose_ptr = TYPE_PTR(T_SIM_PURPOSE);

static const EnumName kind_names[] = {
    {FILE_CREATED, "created", false}, {FILE_MODIFIED, "modified", false}, {0, nullptr, false}};
static const Type t_kind = TYPE_ENUM(FileKind, kind_names);
static const Field change_fields[] = {FIELD(FileChange, path, T_STR), FIELD(FileChange, kind, t_kind),
                                      FIELD(FileChange, size_bytes, T_U64), FIELDS_END};
static const Type t_change = TYPE_STRUCT(FileChange, change_fields);
static const Type t_changes = {.kind = K_LIST, .size = sizeof(FileChangeList), .item = &t_change};

static const Field record_fields[] = {
    FIELD(RunRecord, id, T_STR),
    FIELD(RunRecord, simulator, T_STR),
    FIELD(RunRecord, simulator_version, T_STR),
    FIELD(RunRecord, program, T_STR),
    FIELD(RunRecord, args, T_STR_LIST),
    FIELD(RunRecord, cwd, T_STR),
    FIELD(RunRecord, state, T_RUN_STATE),
    FIELD(RunRecord, pid, T_OPT_U32),
    FIELD(RunRecord, pid_start_time, T_OPT_U64),
    FIELD(RunRecord, started_at, T_STR),
    FIELD(RunRecord, ended_at, T_OPT_STR),
    FIELD(RunRecord, duration_s, T_OPT_F64),
    FIELD(RunRecord, exit_code, T_OPT_I32),
    FIELD(RunRecord, signal, T_OPT_I32),
    FIELD(RunRecord, timeout_s, T_F64),
    FIELD(RunRecord, warning, T_OPT_STR),
    FIELD_F(RunRecord, purpose, t_purpose_ptr, F_DEFAULT),
    FIELD(RunRecord, files_changed, t_changes),
    FIELD(RunRecord, files_changed_truncated, T_BOOL),
    FIELDS_END,
};
const Type T_RUN_RECORD = TYPE_STRUCT(RunRecord, record_fields);

typedef struct RunLogs RunLogs;
static const Field logs_fields[] = {FIELD_AS(RunLogs, "stdout", stdout_path, T_STR, 0),
                                    FIELD_AS(RunLogs, "stderr", stderr_path, T_STR, 0), FIELDS_END};
static const Type t_logs = TYPE_STRUCT(RunLogs, logs_fields);

static const Field view_fields[] = {{"record", offsetof(RunView, record), &T_RUN_RECORD, F_FLATTEN},
                                    FIELD(RunView, stdout_tail, T_STR_LIST),
                                    FIELD(RunView, stderr_tail, T_STR_LIST),
                                    FIELD(RunView, log_paths, t_logs),
                                    FIELDS_END};
const Type T_RUN_VIEW = TYPE_STRUCT(RunView, view_fields);
