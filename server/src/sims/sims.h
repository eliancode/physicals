// The simulation manager: the catalog of engines, their environments on disk, installs from lockfiles, and runs.
//
// An engine is installed only when its smoke check passed and the receipt was written, and only install does that; a
// run never installs. Status is derived from files and locks every time. The files on disk are described in
// tests/golden/sims/README.md and are the Rust server's: installed engines keep working.
#pragma once
#include "base/json.h"
#include "base/os.h"

typedef enum SimErr { // err->msg is the whole text, written for an agent: what happened and the next call to make
    SIM_OTHER,
    SIM_UNKNOWN,
    SIM_NOT_INSTALLED,
    SIM_BROKEN,
    SIM_BUSY,
    SIM_NO_DISK,
    SIM_PLATFORM,
    SIM_ALREADY_INSTALLED,
    SIM_CHECK_FAILED,
    SIM_RESOLVE,
    SIM_DOWNLOAD,
    SIM_PYPI,
    SIM_BUILD,
    SIM_INVALID_REQUEST,
    SIM_PROGRAM_NOT_ALLOWED,
    SIM_PROGRAM_NOT_FOUND,
    SIM_TOO_MANY_RUNS,
    SIM_RUN_NOT_FOUND,
    SIM_RUN_NOT_RUNNING,
    SIM_CATALOG,
    SIM_DATA,
    SIM_IO,
} SimErr;
// A failure of the machine or the network, not a mistake the caller can fix.
bool sim_err_is_failure(int kind);

// ---- the catalog (sims/*.toml, embedded) ----------------------------------------------------------------------------
typedef enum Gpu { GPU_NONE, GPU_OPTIONAL, GPU_REQUIRED } Gpu;
typedef LIST(StrList) CommandList;
typedef struct SimSource {
    Str url, sha256;
    CommandList build;
    uint32_t approx_build_minutes;
} SimSource;
typedef struct Simulator {
    Str id, name, version, summary;
    StrList domains;
    Str homepage, license;
    Gpu gpu;
    uint64_t approx_size_mb;
    StrList platforms, channels, specs, programs, system_programs, pypi;
    const SimSource *source; // optional
    struct SimResults {
        StrList formats;
        Str how;
    } results;
    struct SimCheck {
        Str program;
        StrList args;
        Str expect;
    } check;
    struct SimUsage {
        Str notes;
    } usage;
} Simulator;
typedef LIST(Simulator) SimulatorList;
typedef struct Catalog {
    SimulatorList entries;
} Catalog;                                     // sorted by id
extern const char *const SIM_DOMAINS[];        // ends with null
extern const char *const SIM_RESULT_FORMATS[]; // ends with null
bool catalog_builtin(Arena *a, Catalog *out, Err *err);
bool catalog_from(Arena *a, const StrPair *files, size_t count, Catalog *out, Err *err); // name -> contents
const Simulator *catalog_get(const Catalog *c, Str id);                                  // null when unknown
const Simulator *catalog_require(Arena *a, const Catalog *c, Str id, Err *err);
void simulator_problems(Arena *a, Str file, const Simulator *s, StrList *out); // empty when valid
bool simulator_allows(const Simulator *s, Str program);
const char *host_platform(void);                // "linux-64", or null
bool sim_available(const Simulator *s);         // for this computer
Str sims_elsewhere(Arena *a, const Catalog *c); // a sentence naming the ones that are not; empty when all are

// ---- the store ------------------------------------------------------------------------------------------------------
typedef struct SimStore {
    Str root;
} SimStore;
bool sim_store_prepare(Arena *a, const SimStore *s, Err *err);
Str sim_env_dir(Arena *a, const SimStore *s, Str id);
Str sim_receipt_path(Arena *a, const SimStore *s, Str id);
Str sim_runs_dir(Arena *a, const SimStore *s);
Str sim_build_log_path(Arena *a, const SimStore *s, Str id);
typedef enum SimPhase {
    PHASE_RESOLVING,
    PHASE_DOWNLOADING,
    PHASE_LINKING,
    PHASE_PYPI,
    PHASE_BUILDING,
    PHASE_CHECKING
} SimPhase;
typedef struct SimProgress {
    SimPhase phase;
    uint64_t packages_total, packages_done, bytes_total, bytes_done;
    Str started_at, updated_at;
    uint32_t pid;
} SimProgress;
typedef struct SimPackage {
    Str name, version, build, url, sha256;
} SimPackage; // sha256 optional
typedef LIST(SimPackage) SimPackageList;
typedef struct SimReceipt {
    Str id, catalog_version;
    StrList specs;
    SimPackageList packages;
    Str installed_at, check_output;
    uint64_t size_bytes, exclusive_bytes;
} SimReceipt;
bool sim_receipt_read(Arena *a, Str path, bool *found, SimReceipt *out, Err *err);
typedef enum InstallOutcome { INSTALL_INSTALLED, INSTALL_FAILED } InstallOutcome;
typedef struct LastInstall {
    Str started_at, ended_at;
    InstallOutcome outcome;
    Str error;
    uint32_t pid;
} LastInstall;                                                                // error optional
bool sim_last_install(Arena *a, const SimStore *s, Str id, LastInstall *out); // false: none
typedef struct SimDiskUsage {
    uint64_t envs_bytes, cache_bytes, total_unique_bytes;
} SimDiskUsage;
void sim_disk_usage(Arena *a, const SimStore *s, SimDiskUsage *out);

typedef enum SimState {
    SIM_STATE_NOT_INSTALLED,
    SIM_STATE_INSTALLING,
    SIM_STATE_INSTALLED,
    SIM_STATE_OUTDATED,
    SIM_STATE_BROKEN
} SimState;
typedef struct SimStatus { // JSON: {"status": "installed", ..., "system_copy": null}
    SimState status;
    union {
        struct SimInstalling {
            const SimProgress *progress;
        } installing; // optional
        struct SimInstalled {
            Str version, installed_at;
            uint64_t size_bytes;
        } installed;
        struct SimOutdated {
            Str installed_version, catalog_version;
        } outdated;
        struct SimBroken {
            Str reason;
        } broken;
    };
    Str system_copy; // optional: a copy that is not ours. Never used
} SimStatus;
void sim_status(Arena *a, const SimStore *s, const Simulator *e, SimStatus *out);
const char *sim_state_name(SimState s);

// ---- installing -----------------------------------------------------------------------------------------------------
typedef void (*SimProgressFn)(void *ctx, const SimProgress *p); // about twice a second
// Installs exactly the packages of the entry's lockfile (src/sims/locks/<id>.json, embedded). Nothing is solved.
bool sim_install(Arena *a, const SimStore *s, const Simulator *e, bool force, SimProgressFn fn, void *ctx,
                 Cancel *cancel, SimReceipt *out, Err *err);
bool sim_uninstall(Arena *a, const SimStore *s, const Simulator *e, uint64_t *freed, Err *err);
uint64_t sim_uninstall_frees(Arena *a, const SimStore *s, Str id);
bool sim_verify(Arena *a, const SimStore *s, const Simulator *e, Str *check_output, Err *err);
bool sim_gc(Arena *a, const SimStore *s, uint64_t *freed, Err *err);
bool sim_activated_env(Arena *a, Str prefix, StrMap *out, Err *err); // the whole environment a program gets

// The installs this server started. Each runs in a thread of its own and goes on after the call that started it.
typedef struct SimInstalls SimInstalls;
SimInstalls *sim_installs_new(void);
void sim_installs_free(SimInstalls *i); // cancels what still runs and waits for it
typedef struct SimJob {
    const SimProgress *progress; // optional
    bool ended, ok;
    SimReceipt receipt; // when ok
    Err error;          // when ended and not ok
    int64_t took_ms;
} SimJob;
// Attaches to the install in flight or starts one, then waits up to wait_ms for its end.
void sim_installs_run(SimInstalls *i, Arena *a, const SimStore *s, const Simulator *e, bool force, int64_t wait_ms,
                      Cancel *cancel, SimJob *out);
bool sim_installs_peek(SimInstalls *i, Arena *a, Str id, SimJob *out); // false: this server started none

// ---- running --------------------------------------------------------------------------------------------------------
#define SIM_DEFAULT_TIMEOUT_S 600
#define SIM_MAX_TIMEOUT_S (24 * 60 * 60)
#define SIM_MAX_PURPOSE_CHARS 200
#define SIM_MAX_ASSUMPTIONS_CHARS 400
typedef struct SimPurpose {
    Str question, decision, assumptions;
} SimPurpose;
typedef struct SimRunRequest {
    Str simulator, program;
    StrList args;
    Str cwd;
    double timeout;
    SimPurpose purpose;
} SimRunRequest; // seconds
typedef enum RunState { RUN_RUNNING, RUN_SUCCEEDED, RUN_FAILED, RUN_TIMED_OUT, RUN_CANCELLED, RUN_LOST } RunState;
typedef enum FileKind { FILE_CREATED, FILE_MODIFIED } FileKind;
typedef struct FileChange {
    Str path;
    FileKind kind;
    uint64_t size_bytes;
} FileChange;
typedef LIST(FileChange) FileChangeList;
typedef struct RunRecord { // runs/<id>/run.json
    Str id, simulator, simulator_version, program;
    StrList args;
    Str cwd;
    RunState state;
    OptU32 pid;
    OptU64 pid_start_time;
    Str started_at, ended_at; // ended_at optional
    OptF64 duration_s;
    OptI32 exit_code, signal;
    double timeout_s;
    Str warning;               // optional
    const SimPurpose *purpose; // null only in old records
    FileChangeList files_changed;
    bool files_changed_truncated;
} RunRecord;
typedef LIST(RunRecord) RunRecordList;
typedef struct RunView { // the record is flattened into it
    RunRecord record;
    StrList stdout_tail, stderr_tail;
    struct RunLogs {
        Str stdout_path, stderr_path;
    } log_paths; // JSON: "stdout", "stderr"
} RunView;
typedef struct SimRuns SimRuns;                                                  // thread-safe
SimRuns *sim_runs_new(const SimStore *s, const Catalog *c, size_t max_parallel); // both must outlive it
void sim_runs_free(SimRuns *r); // leaves running processes alone, as the Rust server does
bool sim_run_start(SimRuns *r, Arena *a, const SimRunRequest *q, RunRecord *out, Err *err);
bool sim_run_wait(SimRuns *r, Arena *a, Str id, int64_t max_wait_ms, Cancel *cancel, RunView *out, Err *err);
bool sim_run_get(SimRuns *r, Arena *a, Str id, RunView *out, Err *err);
bool sim_run_list(SimRuns *r, Arena *a, size_t limit, RunRecordList *out, Err *err); // newest first
bool sim_run_cancel(SimRuns *r, Arena *a, Str id, RunView *out, Err *err);
bool sim_running(Arena *a, const SimStore *s, RunRecordList *out, Err *err); // store-wide; marks dead ones as lost

extern const Type T_SIMULATOR, T_SIM_PROGRESS, T_SIM_RECEIPT, T_LAST_INSTALL, T_SIM_STATUS, T_RUN_STATE, T_RUN_RECORD,
    T_RUN_VIEW, T_SIM_PURPOSE;
