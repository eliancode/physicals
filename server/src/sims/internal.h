// Shared by the files of this component only.
#pragma once
#include "sims/sims.h"

// ---- errors.c: every text of SimError ------------------------------------------------------------------------------
bool err_unknown_simulator(Arena *a, Err *err, Str id, const Catalog *c);
bool err_not_installed(Arena *a, Err *err, Str id, uint64_t approx_size_mb);
bool err_broken(Arena *a, Err *err, Str id, Str reason);
bool err_busy(Arena *a, Err *err, Str id, Str what);
bool err_no_disk(Arena *a, Err *err, uint64_t needed_mb, uint64_t free_mb);
bool err_platform(Arena *a, Err *err, Str id, Str platform, const StrList *supported);
bool err_already_installed(Arena *a, Err *err, Str id);
bool err_check_failed(Arena *a, Err *err, Str id, Str output);
bool err_resolve(Arena *a, Err *err, Str detail);
bool err_download(Arena *a, Err *err, Str detail);
bool err_pypi(Arena *a, Err *err, Str detail);
bool err_build(Arena *a, Err *err, Str id, size_t step, Str command, Str tail, Str log);
bool err_invalid_request(Arena *a, Err *err, Str detail);
bool err_program_not_allowed(Arena *a, Err *err, Str id, Str program, const StrList *allowed);
bool err_program_not_found(Arena *a, Err *err, Str id, Str program, const StrList *in_bin);
bool err_too_many_runs(Arena *a, Err *err, size_t max, const StrList *running);
bool err_run_not_found(Arena *a, Err *err, Str id);
bool err_run_not_running(Arena *a, Err *err, Str id, Str state);
bool err_catalog(Arena *a, Err *err, Str detail);
bool err_data(Arena *a, Err *err, Str what, Str detail);
bool err_io(Arena *a, Err *err, Str what, int errnum);
bool err_io_at(Arena *a, Err *err, Str path, int errnum); // "Cannot use `path`"
Str tail_lines(Str text, size_t lines);

// ---- store.c: paths, locks, small files -----------------------------------------------------------------------------
Str sim_lock_path(Arena *a, const SimStore *s, Str id);
Str sim_progress_path(Arena *a, const SimStore *s, Str id);
Str sim_pkgs_dir(Arena *a, const SimStore *s);
Str sim_repodata_dir(Arena *a, const SimStore *s);
Str sim_install_record_path(Arena *a, const SimStore *s, Str id);
typedef enum LockResult { LOCK_TAKEN, LOCK_BUSY, LOCK_FAILED } LockResult;
LockResult sim_lock(Arena *a, const SimStore *s, Str id, bool exclusive, int *fd,
                    Err *err);                                  // retried for 100 ms. LOCK_BUSY fills err too
bool runs_gate(Arena *a, const SimStore *s, int *fd, Err *err); // waits. Close the fd to let go of either
bool sim_write_atomic(Arena *a, Str path, Str data, Err *err);
bool sim_receipt_write(Arena *a, Str path, const SimReceipt *r, Err *err);
bool sim_last_install_write(Arena *a, const SimStore *s, Str id, const LastInstall *r, Err *err);
void tree_sizes(Arena *a, Str dir, uint64_t *bytes, uint64_t *exclusive); // hard links count once
Str truncate_output(Str text);                                            // the last MAX_CHECK_OUTPUT_CHARS

// ---- install side ---------------------------------------------------------------------------------------------------
void sim_base_env(Arena *a, StrMap *out); // PATH, HOME and a few more. Nothing secret
bool sim_run_check(Arena *a, Str prefix, const Simulator *e, Cancel *cancel, Str *output, Err *err);
