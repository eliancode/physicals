// The simulation tools: list and inspect simulators, install and remove them, run a program of one in a project folder,
// and follow, cancel and clean up after runs. The engine is `sims`; these tools decide what the agent may ask for and
// say what happened in words it can act on.
#include "tools/internal.h"

#include <math.h>

#define MB (1024.0 * 1024.0)
// The most seconds one call waits for an install or a run to end.
#define MAX_WAIT_S 300
#define INSTALL_WAIT_S 120
#define RUN_WAIT_S 60
#define STATUS_LIMIT 10
#define MAX_STATUS_LIMIT 50

// ---- inputs ---------------------------------------------------------------------------------------------------------

#define INPUT(ctype, rust_name, fields_)                                                                               \
    {.kind = K_STRUCT, .name = rust_name, .size = sizeof(ctype), .fields = fields_, .deny_unknown = true}

static const Type opt_usize = {.kind = K_OPT, .size = sizeof(OptU64), .item = &T_USIZE};

typedef struct ListInput {
    Str domain;
    OptBool installed_only;
} ListInput;
static const Field list_fields[] = {FIELD(ListInput, domain, T_OPT_STR), FIELD(ListInput, installed_only, T_OPT_BOOL),
                                    FIELDS_END};
static const Type list_input = INPUT(ListInput, "ListInput", list_fields);

typedef struct SimulatorInput {
    Str simulator;
} SimulatorInput;
static const Field simulator_fields[] = {FIELD(SimulatorInput, simulator, T_STR), FIELDS_END};
static const Type simulator_input = INPUT(SimulatorInput, "SimulatorInput", simulator_fields);

typedef struct StatusInput {
    Str run_id;
    OptU64 wait_s, limit;
} StatusInput;
static const Field status_fields[] = {FIELD(StatusInput, run_id, T_OPT_STR), FIELD(StatusInput, wait_s, T_OPT_U64),
                                      FIELD(StatusInput, limit, opt_usize), FIELDS_END};
static const Type status_input = INPUT(StatusInput, "StatusInput", status_fields);

typedef struct InstallInput {
    Str simulator;
    bool force;
    OptU64 wait_s;
} InstallInput;
static const Field install_fields[] = {FIELD(InstallInput, simulator, T_STR),
                                       FIELD_F(InstallInput, force, T_BOOL, F_DEFAULT),
                                       FIELD(InstallInput, wait_s, T_OPT_U64), FIELDS_END};
static const Type install_input = INPUT(InstallInput, "InstallInput", install_fields);

typedef struct RunInput {
    Str simulator, program;
    StrList args;
    Str cwd, question, decision, assumptions;
    OptU64 timeout_s, wait_s;
} RunInput;
static const Field run_fields[] = {FIELD(RunInput, simulator, T_STR),
                                   FIELD(RunInput, program, T_STR),
                                   FIELD_F(RunInput, args, T_STR_LIST, F_DEFAULT),
                                   FIELD(RunInput, cwd, T_STR),
                                   FIELD(RunInput, question, T_STR),
                                   FIELD(RunInput, decision, T_STR),
                                   FIELD(RunInput, assumptions, T_STR),
                                   FIELD(RunInput, timeout_s, T_OPT_U64),
                                   FIELD(RunInput, wait_s, T_OPT_U64),
                                   FIELDS_END};
static const Type run_input = INPUT(RunInput, "RunInput", run_fields);

typedef struct CancelInput {
    Str run_id;
} CancelInput;
static const Field cancel_fields[] = {FIELD(CancelInput, run_id, T_STR), FIELDS_END};
static const Type cancel_input = INPUT(CancelInput, "CancelInput", cancel_fields);

// ---- shared ---------------------------------------------------------------------------------------------------------

// A mistake the agent or the person can fix is TOOL_INVALID, a failure of the machine or the network TOOL_FAILED. The
// message is the error's own text, which says what to do next. Always returns false.
static bool sim_error(Arena *a, const Err *cause, Err *err) {
    return fail(a, err, sim_err_is_failure(cause->kind) ? TOOL_FAILED : TOOL_INVALID, "%.*s", STR_ARG(cause->msg));
}

static bool wait_arg(Arena *a, const char *tool, OptU64 wait_s, uint64_t fallback, int64_t *ms, Err *err) {
    uint64_t s = wait_s.has ? wait_s.v : fallback;
    if (s > MAX_WAIT_S)
        return fail(a, err, TOOL_INVALID,
                    "`wait_s` for `%s` is %llu; the most is %d seconds. Use a smaller wait and call again to keep "
                    "waiting.",
                    tool, (unsigned long long)s, MAX_WAIT_S);
    *ms = (int64_t)s * 1000;
    return true;
}

static double round1(double x) { return round(x * 10.0) / 10.0; }

static Json strings(Arena *a, const StrList *list) {
    Json out = json_arr();
    list_for(Str, it, list) json_push(a, &out, json_from_str(*it));
    return out;
}

static const char *gpu_name(Gpu gpu) {
    switch (gpu) {
    case GPU_NONE: return "none";
    case GPU_OPTIONAL: return "optional";
    case GPU_REQUIRED: return "required";
    }
    return "none";
}

static const Simulator *require(Arena *a, const ToolContext *ctx, Str id, Err *err) {
    Err e = {};
    const Simulator *entry = catalog_require(a, ctx->deps->sim_catalog, id, &e);
    if (!entry) sim_error(a, &e, err);
    return entry;
}

// ---- list_simulators ------------------------------------------------------------------------------------------------

static void table_row(Buf *table, const char *id, const char *version, const char *status, const char *size,
                      const char *gpu, const char *domains) {
    buf_fmt(table, "%-22s %-8s %-13s %9s %-9s %s\n", id, version, status, size, gpu, domains);
}

static bool list_simulators(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    ListInput in = {};
    if (!tool_input(a, "list_simulators", &list_input, input, &in, err)) return false;
    const SimStore *store = ctx->deps->sim_store;
    Json rows = json_arr();
    Buf table = {};
    table_row(&table, "ID", "VERSION", "STATUS", "SIZE MB", "GPU", "DOMAINS");
    list_for(Simulator, e, &ctx->deps->sim_catalog->entries) {
        if (!sim_available(e) || (str_is_some(in.domain) && !strlist_has(&e->domains, in.domain))) continue;
        SimStatus st;
        sim_status(a, store, e, &st);
        if (in.installed_only.has && in.installed_only.v && st.status == SIM_STATE_NOT_INSTALLED) continue;
        bool approx = st.status != SIM_STATE_INSTALLED;
        double size_mb = approx ? (double)e->approx_size_mb : round1((double)st.installed.size_bytes / MB);

        Json row = json_obj();
        json_set(a, &row, "id", json_from_str(e->id));
        json_set(a, &row, "name", json_from_str(e->name));
        json_set(a, &row, "version", json_from_str(e->version));
        json_set(a, &row, "domains", strings(a, &e->domains));
        json_set(a, &row, "summary", json_from_str(e->summary));
        json_set(a, &row, "status", json_lit(sim_state_name(st.status)));
        json_set(a, &row, "size_mb", json_from_f64(size_mb));
        json_set(a, &row, "size_is_approx", json_from_bool(approx));
        json_set(a, &row, "gpu", json_lit(gpu_name(e->gpu)));
        json_set(a, &row, "system_copy", json_from_str(st.system_copy));
        json_push(a, &rows, row);

        Str size = str_fmt(a, "%s%.1f", approx ? "~" : "", size_mb);
        Str domains = str_join(a, e->domains.items, e->domains.len, S(","));
        table_row(&table, str_c(a, e->id), str_c(a, e->version), sim_state_name(st.status), str_c(a, size),
                  gpu_name(e->gpu), str_c(a, domains));
    }
    SimDiskUsage usage;
    sim_disk_usage(a, store, &usage);
    Json disk = json_obj();
    json_set(a, &disk, "envs_bytes", json_from_u64(usage.envs_bytes));
    json_set(a, &disk, "cache_bytes", json_from_u64(usage.cache_bytes));
    json_set(a, &disk, "total_unique_bytes", json_from_u64(usage.total_unique_bytes));

    *out = json_obj();
    json_set(a, out, "count", json_from_u64(rows.arr.len));
    bool none = rows.arr.len == 0;
    json_set(a, out, "simulators", rows);
    json_set(a, out, "table", json_from_str(buf_take(&table, a)));
    json_set(a, out, "store", disk);
    Str elsewhere = sims_elsewhere(a, ctx->deps->sim_catalog);
    const char *no_match = "No simulator matches these filters. Call without filters to see the catalog.";
    json_set(a, out, "note",
             json_from_str(
                 str_fmt(a, "%s%s%.*s", none ? no_match : "", none && elsewhere.len ? " " : "", STR_ARG(elsewhere))));
    return true;
}

// ---- simulator_info -------------------------------------------------------------------------------------------------

static bool simulator_info(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SimulatorInput in = {};
    if (!tool_input(a, "simulator_info", &simulator_input, input, &in, err)) return false;
    const SimStore *store = ctx->deps->sim_store;
    const Simulator *entry = require(a, ctx, in.simulator, err);
    if (!entry) return false;
    SimStatus st;
    sim_status(a, store, entry, &st);

    Json receipt = json_null();
    SimReceipt r;
    bool found = false;
    Err e = {};
    if (!sim_receipt_read(a, sim_receipt_path(a, store, entry->id), &found, &r, &e)) return sim_error(a, &e, err);
    if (found) {
        receipt = json_obj();
        json_set(a, &receipt, "installed_at", json_from_str(r.installed_at));
        json_set(a, &receipt, "catalog_version", json_from_str(r.catalog_version));
        json_set(a, &receipt, "size_bytes", json_from_u64(r.size_bytes));
        json_set(a, &receipt, "packages", json_from_u64(r.packages.len));
        json_set(a, &receipt, "specs", strings(a, &r.specs));
    }
    LastInstall last;
    bool has_last = sim_last_install(a, store, entry->id, &last);

    *out = json_obj();
    json_set(a, out, "simulator", json_from_str(entry->id));
    json_set(a, out, "catalog", type_to_json(a, &T_SIMULATOR, entry));
    json_set(a, out, "status", type_to_json(a, &T_SIM_STATUS, &st));
    json_set(a, out, "receipt", receipt);
    json_set(a, out, "last_install", has_last ? type_to_json(a, &T_LAST_INSTALL, &last) : json_null());
    json_set(a, out, "env_path", json_from_str(sim_env_dir(a, store, entry->id)));
    json_set(a, out, "approx_size_mb", json_from_u64(entry->approx_size_mb));
    json_set(a, out, "usage_notes", json_from_str(entry->usage.notes));
    // Any engine's script can write this for motion and plots, so every entry carries it.
    json_set(a, out, "result_json_format", json_lit(SIMRES_GUIDE));
    return true;
}

// ---- runs -----------------------------------------------------------------------------------------------------------

// A run as the agent sees it: the record without the process ids, the last log lines and the log paths.
static Json run_json(Arena *a, const RunView *view) {
    Json v = type_to_json(a, &T_RUN_RECORD, &view->record);
    json_remove(&v, "pid");
    json_remove(&v, "pid_start_time");
    json_set(a, &v, "stdout_tail", strings(a, &view->stdout_tail));
    json_set(a, &v, "stderr_tail", strings(a, &view->stderr_tail));
    Json paths = json_obj();
    json_set(a, &paths, "stdout", json_from_str(view->log_paths.stdout_path));
    json_set(a, &paths, "stderr", json_from_str(view->log_paths.stderr_path));
    json_set(a, &v, "log_paths", paths);
    return v;
}

static void note_if_running(Arena *a, const RunView *view, Str id, Json *v) {
    if (view->record.state != RUN_RUNNING) return;
    Str note = str_fmt(a,
                       "still running; call simulation_status with run_id `%.*s` (wait_s up to 300) to see the result "
                       "— do not start it again",
                       STR_ARG(id));
    json_set(a, v, "note", json_from_str(note));
}

static bool simulation_status(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    StatusInput in = {};
    if (!tool_input(a, "simulation_status", &status_input, input, &in, err)) return false;
    SimRuns *runs = ctx->deps->sim_runs;
    Err e = {};
    if (str_is_some(in.run_id)) {
        int64_t wait = 0;
        if (!wait_arg(a, "simulation_status", in.wait_s, 0, &wait, err)) return false;
        RunView view;
        if (!sim_run_wait(runs, a, in.run_id, wait, ctx->cancel, &view, &e)) return sim_error(a, &e, err);
        *out = run_json(a, &view);
        note_if_running(a, &view, in.run_id, out);
        return true;
    }
    if (in.wait_s.has)
        return fail(a, err, TOOL_INVALID,
                    "`wait_s` needs a `run_id`: without one, the recent runs are listed and nothing is waited for.");
    uint64_t limit = in.limit.has ? in.limit.v : STATUS_LIMIT;
    if (limit < 1 || limit > MAX_STATUS_LIMIT)
        return fail(a, err, TOOL_INVALID, "`limit` must be between 1 and %d, got %llu.", MAX_STATUS_LIMIT,
                    (unsigned long long)limit);
    RunRecordList records = {};
    if (!sim_run_list(runs, a, limit, &records, &e)) return sim_error(a, &e, err);
    Json rows = json_arr();
    list_for(RunRecord, r, &records) {
        // Reading a run settles it: a process that is gone shows as `lost`, not `running`.
        RunView view;
        const RunRecord *rec = sim_run_get(runs, a, r->id, &view, &(Err){}) ? &view.record : r;
        Json row = json_obj();
        json_set(a, &row, "id", json_from_str(rec->id));
        json_set(a, &row, "simulator", json_from_str(rec->simulator));
        json_set(a, &row, "program", json_from_str(rec->program));
        json_set(a, &row, "state", json_lit(enum_name(&T_RUN_STATE, rec->state)));
        json_set(a, &row, "started_at", json_from_str(rec->started_at));
        json_set(a, &row, "duration_s", rec->duration_s.has ? json_from_f64(rec->duration_s.v) : json_null());
        json_set(a, &row, "exit_code", rec->exit_code.has ? json_from_i64(rec->exit_code.v) : json_null());
        json_set(a, &row, "cwd", json_from_str(rec->cwd));
        json_push(a, &rows, row);
    }
    *out = json_obj();
    json_set(a, out, "count", json_from_u64(rows.arr.len));
    bool none = rows.arr.len == 0;
    json_set(a, out, "runs", rows);
    json_set(a, out, "note", json_lit(none ? "No simulation has been run yet." : ""));
    return true;
}

static bool run_simulation(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    RunInput in = {};
    if (!tool_input(a, "run_simulation", &run_input, input, &in, err)) return false;
    Str cwd;
    if (!resolve_folder(a, &ctx->roots, in.cwd, &cwd, err)) return false;
    if (!ensure_writable(a, cwd, err)) return false;
    uint64_t timeout = SIM_DEFAULT_TIMEOUT_S;
    if (in.timeout_s.has) {
        timeout = in.timeout_s.v;
        if (timeout == 0 || timeout > SIM_MAX_TIMEOUT_S)
            return fail(a, err, TOOL_INVALID, "`timeout_s` must be between 1 and %d seconds, got %llu.",
                        SIM_MAX_TIMEOUT_S, (unsigned long long)timeout);
    }
    int64_t wait = 0;
    if (!wait_arg(a, "run_simulation", in.wait_s, RUN_WAIT_S, &wait, err)) return false;
    SimRunRequest request = {
        .simulator = in.simulator,
        .program = in.program,
        .args = in.args,
        .cwd = cwd,
        .timeout = (double)timeout,
        .purpose = {.question = in.question, .decision = in.decision, .assumptions = in.assumptions}};
    RunRecord record;
    Err e = {};
    if (!sim_run_start(ctx->deps->sim_runs, a, &request, &record, &e)) return sim_error(a, &e, err);
    RunView view;
    if (!sim_run_wait(ctx->deps->sim_runs, a, record.id, wait, ctx->cancel, &view, &e)) return sim_error(a, &e, err);
    *out = run_json(a, &view);
    note_if_running(a, &view, record.id, out);
    return true;
}

static bool cancel_simulation(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    CancelInput in = {};
    if (!tool_input(a, "cancel_simulation", &cancel_input, input, &in, err)) return false;
    RunView view;
    Err e = {};
    if (!sim_run_cancel(ctx->deps->sim_runs, a, in.run_id, &view, &e)) return sim_error(a, &e, err);
    *out = run_json(a, &view);
    return true;
}

// ---- the store ------------------------------------------------------------------------------------------------------

static Json installing_json(Arena *a, Str id, const SimProgress *p) {
    Json progress = json_null();
    if (p) {
        Json all = type_to_json(a, &T_SIM_PROGRESS, p);
        static const char *const keys[] = {"phase",      "packages_done", "packages_total",
                                           "bytes_done", "bytes_total",   "updated_at"};
        progress = json_obj();
        for (size_t i = 0; i < COUNT_OF(keys); i++) {
            const Json *value = json_get(&all, keys[i]);
            json_set(a, &progress, keys[i], value ? *value : json_null());
        }
    }
    Json out = json_obj();
    json_set(a, &out, "simulator", json_from_str(id));
    json_set(a, &out, "status", json_lit("installing"));
    json_set(a, &out, "progress", progress);
    json_set(a, &out, "note",
             json_lit("still installing; call simulator_info later to see when it is done — do not call "
                      "install_simulator again"));
    return out;
}

static bool install_simulator(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    InstallInput in = {};
    if (!tool_input(a, "install_simulator", &install_input, input, &in, err)) return false;
    const Simulator *entry = require(a, ctx, in.simulator, err);
    if (!entry) return false;
    int64_t wait = 0;
    if (!wait_arg(a, "install_simulator", in.wait_s, INSTALL_WAIT_S, &wait, err)) return false;
    SimJob job = {};
    sim_installs_run(ctx->deps->sim_installs, a, ctx->deps->sim_store, entry, in.force, wait, ctx->cancel, &job);
    if (!job.ended) {
        *out = installing_json(a, entry->id, job.progress);
        return true;
    }
    if (!job.ok) return sim_error(a, &job.error, err);
    *out = json_obj();
    json_set(a, out, "simulator", json_from_str(entry->id));
    json_set(a, out, "status", json_lit("installed"));
    json_set(a, out, "version", json_from_str(entry->version));
    json_set(a, out, "installed_at", json_from_str(job.receipt.installed_at));
    json_set(a, out, "size_bytes", json_from_u64(job.receipt.size_bytes));
    json_set(a, out, "packages", json_from_u64(job.receipt.packages.len));
    json_set(a, out, "duration_s", json_from_f64(round1((double)job.took_ms / 1000.0)));
    return true;
}

static bool uninstall_simulator(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SimulatorInput in = {};
    if (!tool_input(a, "uninstall_simulator", &simulator_input, input, &in, err)) return false;
    const Simulator *entry = require(a, ctx, in.simulator, err);
    if (!entry) return false;
    uint64_t freed = 0;
    Err e = {};
    if (!sim_uninstall(a, ctx->deps->sim_store, entry, &freed, &e)) return sim_error(a, &e, err);
    *out = json_obj();
    json_set(a, out, "simulator", json_from_str(entry->id));
    json_set(a, out, "status", json_lit("not_installed"));
    json_set(a, out, "freed_bytes", json_from_u64(freed));
    json_set(a, out, "note",
             json_lit("The environment is removed. Shared package cache files stay until clean_simulator_cache."));
    return true;
}

static bool clean_simulator_cache(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    uint64_t freed = 0;
    Err e = {};
    if (!sim_gc(a, ctx->deps->sim_store, &freed, &e)) return sim_error(a, &e, err);
    *out = json_obj();
    json_set(a, out, "freed_bytes", json_from_u64(freed));
    json_set(a, out, "note",
             json_lit("Cache files that an installed simulator still uses stay until it is uninstalled."));
    return true;
}

#define DESTRUCTIVE "{\"destructiveHint\":true,\"readOnlyHint\":false}"

void add_sim_tools(ToolRegistry *r, const ToolDeps *d) {
    static const Tool tools[] = {
        {.name = "list_simulators",
         .capability = CAP_READ_WORKSPACE,
         .description =
             "List the simulation engines the server can install, with each one's status (not_installed, installing, "
             "installed, outdated or broken), version, domains (for example fea or cfd), summary, size in MB (the real size "
             "when installed, otherwise an estimate marked size_is_approx), whether it needs a GPU, and any copy found on the "
             "system (information only; the server never uses it). Also gives the store's disk use. Read-only. Filter with "
             "`domain` (such as `fea`) and `installed_only` (true keeps the simulators with an environment on disk). Use "
             "`simulator_info` for the programs and usage notes of one simulator before you run it.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"domain\":{\"type\":\"string\",\"description\":\"Only simulators whose "
             "domains include this one.\"},\"installed_only\":{\"type\":\"boolean\",\"description\":\"Only simulators with an "
             "environment on disk.\"}},\"additionalProperties\":false}",
         .annotations = READ_ONLY,
         .call = list_simulators},
        {.name = "simulator_info",
         .capability = CAP_READ_WORKSPACE,
         .description =
             "Describe one simulator before you run it: the catalog entry (version, domains, homepage, license, channels, the "
             "programs that may run and their roles), its status, the receipt of the install (installed_at, size, package "
             "count), the outcome of the last install attempt (with its error, if it failed), the environment path, any "
             "system copy (not used by the server), and `usage_notes`, which say how to drive the program and what to check. "
             "Read-only. An unknown `simulator` id returns an error that lists the known ids.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"simulator\":{\"type\":\"string\",\"description\":\"The simulator id, "
             "such as `calculix`.\"}},\"required\":[\"simulator\"],\"additionalProperties\":false}",
         .annotations = READ_ONLY,
         .call = simulator_info},
        {.name = "simulation_status",
         .capability = CAP_READ_WORKSPACE,
         .description =
             "Read simulation runs. With `run_id`, returns that run: its state (running, succeeded, failed, timed_out, "
             "cancelled or lost), exit code, duration, the files it created or changed under its folder, and the last lines "
             "of its stdout and stderr. `wait_s` (default 0, max 300) waits for it to end first. Without a run id, lists the "
             "most recent runs (`limit`, default 10, max 50). Read-only; it never starts or stops anything.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"run_id\":{\"type\":\"string\",\"description\":\"The id a run_simulation "
             "call returned.\"},\"wait_s\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":300,\"description\":\"Seconds to "
             "wait for the run to end (needs run_id).\"},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":50,"
             "\"description\":\"How many recent runs to list (without run_id).\"}},\"additionalProperties\":false}",
         .annotations = READ_ONLY,
         .call = simulation_status},
        {.name = "install_simulator",
         .capability = CAP_SIMULATE,
         .description =
             "Install a simulation engine into the server's shared store, so `run_simulation` can use it: it downloads the "
             "conda-forge packages (their size is in `simulator_info`; a large one takes minutes) and runs the simulator's "
             "smoke check. It never runs by itself: only this tool installs, and `run_simulation` never installs anything. "
             "The install runs inside the server, so it goes on after this call returns; the call waits up to `wait_s` "
             "(default 120, max 300). If it is still going you get `status: installing` and its progress: call "
             "`simulator_info` later, and do not call this again (a second call attaches to the same install). Set `force` to "
             "true to reinstall a simulator that is already installed.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"simulator\":{\"type\":\"string\",\"description\":\"The simulator id, "
             "from `list_simulators`.\"},\"force\":{\"type\":\"boolean\",\"description\":\"Reinstall even if it is installed. "
             "Default false.\"},\"wait_s\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":300,\"description\":\"Seconds to "
             "wait for the install to finish. Default 120.\"}},\"required\":[\"simulator\"],\"additionalProperties\":false}",
         .call = install_simulator},
        {.name = "uninstall_simulator",
         .capability = CAP_SIMULATE,
         .description =
             "Remove an installed simulator's environment from the store, freeing its disk space. It is refused while a run "
             "or an install uses that simulator; the message says to cancel the run or wait. Files the package cache shares "
             "with other installs stay until `clean_simulator_cache`. Reinstall later with `install_simulator`. Only "
             "uninstall when the person asks for it or the simulator is broken.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"simulator\":{\"type\":\"string\",\"description\":\"The simulator id.\"}},"
             "\"required\":[\"simulator\"],\"additionalProperties\":false}",
         .annotations = DESTRUCTIVE,
         .call = uninstall_simulator},
        {.name = "run_simulation",
         .capability = CAP_SIMULATE,
         .description =
             "Run one program of an installed simulator in a folder of the project and return the result, with `program` one "
             "of the simulator's programs (see `simulator_info`) and `args` passed as given, with no shell. Simulate only "
             "when the run answers a real question about the part (see the briefing): every run states its `question`, the "
             "`decision` that depends on the answer, and its `assumptions` (load, fixation, material values for the weak "
             "layer direction, safety factor), each short; the person sees them on the card. `cwd` is an absolute path to an "
             "existing folder inside the project, where the program runs and where its output files appear; the result lists "
             "the files it created or changed. Running never installs: a simulator that is not installed is refused with an "
             "error that tells you to call `install_simulator` first, and nothing is downloaded. The call waits up to "
             "`wait_s` (default 60, max 300); if the run is still going you get its id and `state: running`, so check it with "
             "`simulation_status` and do not start it again. `timeout_s` (default 600, max 86400) ends the run after that "
             "long.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"simulator\":{\"type\":\"string\",\"description\":\"The installed "
             "simulator id.\"},\"program\":{\"type\":\"string\",\"description\":\"A program of the simulator, a bare name "
             "such as `ccx`.\"},\"args\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Arguments, one "
             "string each. Default [].\"},\"cwd\":{\"type\":\"string\",\"description\":\"Absolute path of the project folder "
             "to run in, such as `/home/me/Repos/bracket/sim/study1`.\"},\"question\":{\"type\":\"string\",\"maxLength\":200,"
             "\"description\":\"What the run should find out, such as `Does the clip hold 20 N without yielding?`.\"},"
             "\"decision\":{\"type\":\"string\",\"maxLength\":200,\"description\":\"What changes depending on the answer, "
             "such as `If not, add a rib`.\"},\"assumptions\":{\"type\":\"string\",\"maxLength\":400,\"description\":\"Load, "
             "fixation and material values, such as `20 N at the tip, base fixed, PETG E=1.9 GPa across layers, safety factor "
             "2`.\"},\"timeout_s\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":86400,\"description\":\"Time limit in "
             "seconds. Default 600.\"},\"wait_s\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":300,"
             "\"description\":\"Seconds to wait for the run to end. Default 60.\"}},\"required\":[\"simulator\",\"program\","
             "\"cwd\",\"question\",\"decision\",\"assumptions\"],\"additionalProperties\":false}",
         .call = run_simulation},
        {.name = "cancel_simulation",
         .capability = CAP_SIMULATE,
         .description =
             "Stop a running simulation by its `run_id`: the program gets SIGTERM, then SIGKILL after 10 seconds. The result "
             "is the run's final record, with state `cancelled`. A run that has already ended is refused, and its result is "
             "in `simulation_status`. Cancel only when the person asks, or when the run is clearly stuck; files it already "
             "wrote stay.",
         .input_schema =
             "{\"type\":\"object\",\"properties\":{\"run_id\":{\"type\":\"string\",\"description\":\"The id a run_simulation "
             "call returned.\"}},\"required\":[\"run_id\"],\"additionalProperties\":false}",
         .annotations = DESTRUCTIVE,
         .call = cancel_simulation},
        {.name = "clean_simulator_cache",
         .capability = CAP_SIMULATE,
         .description =
             "Empty the package cache of the simulation store and report the bytes freed. Installed simulators are not "
             "touched: files they still use stay on disk, and only unused downloads are removed. Refused while an install is "
             "running. Use it when the disk is short; the next install downloads what it needs again.",
         .input_schema = "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}",
         .annotations = DESTRUCTIVE,
         .call = clean_simulator_cache},
    };
    for (size_t i = 0; i < COUNT_OF(tools); i++) {
        Err err = {};
        if (!tools_add(r, &tools[i], &err)) die("%.*s", STR_ARG(err.msg));
    }
}
