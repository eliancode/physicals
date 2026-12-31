// OrcaSlicer's command line run as a supervised child, with the printer's embedded presets.
//
// A slice is two passes in a work folder of its own (2026-11-29): first `--assemble` the model with the machine,
// process and filament settings into project.3mf, then `--slice 0` that project, which writes plate_1.gcode. The CLI
// never writes the preview picture into that G-code, so it is added here. A pass that outlives the timeout is killed
// with its whole process group. The G-code is read back, checked for the stability alert Orca gives when supports are
// off, and stored in the blob store.
//
// The binary is the configured path, or else: on Linux an OrcaSlicer*.AppImage in ~/Applications, then `orca-slicer` on
// PATH; on macOS and Windows one on PATH, which is there because somebody wanted it, then where its installer puts it.
// A configured path that does not exist is an error, not a fallback.
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/os.h"
#include "workers/internal.h"

#define COMPONENT "orca"
// Lines of Orca's output kept in the log of a slice, per pass.
#define LOG_LINES 40
#define DEFAULT_TIMEOUT_MS 600000
#define MAX_RESULT_JSON ((size_t)16 * 1024 * 1024)
// Orca's warnings that mean a part collapses or floats without support.
static const char *const STABILITY_ALERTS[] = {"floating", "cantilever"};

struct Orca {
    Arena *arena; // the strings below
    BlobStore *blobs;
    Str binary, work_root;
    int64_t timeout_ms;
    atomic_uint_fast64_t slices;
};

Orca *orca_new(BlobStore *blobs, const OrcaConfig *config) {
    Orca *o = xmalloc(sizeof *o);
    o->arena = arena_new();
    o->blobs = blobs;
    o->binary = str_dup(o->arena, config->binary);
    o->work_root = str_dup(o->arena, config->work_root);
    if (!str_is_some(o->work_root)) o->work_root = path_join(o->arena, temp_root(o->arena), S("physical-orca"));
    o->timeout_ms = config->timeout_ms > 0 ? config->timeout_ms : DEFAULT_TIMEOUT_MS;
    atomic_init(&o->slices, 0);
    return o;
}

void orca_free(Orca *o) {
    if (!o) return;
    arena_free(o->arena);
    free(o);
}

// ---- finding the program --------------------------------------------------------------------------------------------
static bool is_file(Arena *a, Str path) {
    struct stat st;
    return stat(str_c(a, path), &st) == 0 && S_ISREG(st.st_mode);
}

static bool unavailable(Arena *a, Err *err, Str why) {
    return fail(a, err, WORKER_UNAVAILABLE, "worker orca is not available: %.*s; " ORCA_INSTALL_HINT, STR_ARG(why));
}

// Where OrcaSlicer is when it was installed as its makers say.
static Str installed(Arena *a) {
#ifdef _WIN32
    static const char *const vars[] = {"ProgramFiles", "ProgramW6432"}; // the second for a 32-bit or emulated parent
    for (size_t i = 0; i < COUNT_OF(vars); i++) {
        Str programs = env_get(vars[i]);
        if (!str_is_some(programs)) continue;
        Str path = path_join(a, path_from_outside(a, programs), S("OrcaSlicer/orca-slicer.exe"));
        if (is_file(a, path)) return path;
    }
    return STR_NONE;
#elifdef __APPLE__
    Str home = home_dir(a);
    Str folders[] = {str_is_some(home) ? path_join(a, home, S("Applications")) : STR_NONE, S("/Applications")};
    for (size_t i = 0; i < COUNT_OF(folders); i++) {
        if (!str_is_some(folders[i])) continue;
        Str path = path_join(a, folders[i], S("OrcaSlicer.app/Contents/MacOS/OrcaSlicer"));
        if (is_file(a, path)) return path;
    }
    return STR_NONE;
#else
    Str home = home_dir(a);
    if (!str_is_some(home)) return STR_NONE;
    // The last by name of the AppImages.
    Str dir = path_join(a, home, S("Applications"));
    StrList names = {};
    Err ignored = {};
    if (!list_dir(a, dir, &names, &ignored)) return STR_NONE;
    for (size_t i = names.len; i-- > 0;) {
        Str name = names.items[i];
        if (!str_starts(name, S("OrcaSlicer")) || !str_ends(name, S(".AppImage")) || !utf8_valid(name)) continue;
        Str path = path_join(a, dir, name);
        if (is_file(a, path)) return path;
    }
    return STR_NONE;
#endif
}

static Str on_path(Arena *a) {
    static const char *const names[] = {"orca-slicer", "orcaslicer", "OrcaSlicer"};
    Str path_var = env_get("PATH");
    for (size_t i = 0; i < COUNT_OF(names) && str_is_some(path_var); i++) {
        Str path = find_program(a, str_from(names[i]), path_var);
        if (str_is_some(path)) return path;
    }
    return STR_NONE;
}

static bool find_binary(Arena *a, Str configured, Str *binary, Err *err) {
    if (str_is_some(configured)) {
        if (is_file(a, configured)) {
            *binary = str_dup(a, configured);
            return true;
        }
        return unavailable(a, err, str_fmt(a, "the configured OrcaSlicer %.*s does not exist", STR_ARG(configured)));
    }
#ifdef __linux__
    *binary = installed(a);
    if (!str_is_some(*binary)) *binary = on_path(a);
#else
    *binary = on_path(a);
    if (!str_is_some(*binary)) *binary = installed(a);
#endif
    return str_is_some(*binary) || unavailable(a, err, S("no OrcaSlicer was found"));
}

bool orca_find(Arena *a, const OrcaConfig *config, Str *binary, Err *err) {
    return find_binary(a, config->binary, binary, err);
}

// ---- one slice ------------------------------------------------------------------------------------------------------
typedef struct Slice {
    Orca *orca;
    Arena *a;   // the caller's: the error and the result
    Arena *tmp; // everything else; freed with the slice
    Err *err;
    Cancel *cancel;
    Str work;
    Buf log;
} Slice;

[[gnu::format(printf, 2, 3)]] static bool reported(Slice *s, const char *format, ...) {
    va_list args;
    va_start(args, format);
    Str what = str_vfmt(s->tmp, format, args);
    va_end(args);
    return fail(s->a, s->err, WORKER_REPORTED, "worker reported: %.*s", STR_ARG(what));
}

static bool cancelled(Slice *s) { return fail(s->a, s->err, WORKER_OTHER, "the slice was cancelled"); }

// The file extension Orca needs to read a model, from its name or its media type.
static const char *model_extension(Slice *s, const BlobRef *model) {
    static const char *const known[] = {"stl", "3mf", "obj"};
    if (str_is_some(model->name)) {
        Str ext = path_ext(model->name);
        for (size_t i = 0; i < COUNT_OF(known); i++)
            if (str_is_some(ext) && str_eq_nocase(ext, str_from(known[i]))) return known[i];
    }
    if (str_is_some(model->media_type)) {
        for (size_t i = 0; i < 2; i++)
            if (str_ends(model->media_type, str_from(known[i]))) return known[i];
    }
    Str name = str_is_some(model->name) ? model->name : model->sha256;
    reported(s, "cannot slice %.*s: Orca reads STL, 3MF or OBJ", STR_ARG(name));
    return nullptr;
}

// 0, or the errno of what failed.
static int copy_file(Arena *a, Str from, Str to) {
    int in = open(str_c(a, from), O_RDONLY | O_CLOEXEC);
    if (in < 0) return errno;
    int out = open(str_c(a, to), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int failed = out < 0 ? errno : 0;
    char chunk[65536];
    while (!failed) {
        ssize_t n = read(in, chunk, sizeof chunk);
        if (n == 0) break;
        if (n < 0) {
            if (errno != EINTR) failed = errno;
            continue;
        }
        for (ssize_t done = 0; done < n && !failed;) {
            ssize_t w = write(out, chunk + done, (size_t)(n - done));
            if (w >= 0)
                done += w;
            else if (errno != EINTR)
                failed = errno;
        }
    }
    if (out >= 0 && close(out) != 0 && !failed) failed = errno;
    close(in);
    return failed;
}

static bool write_setting(Slice *s, const char *name, Str text) {
    Err err = {};
    if (file_write(s->tmp, path_join(s->tmp, s->work, str_from(name)), text, 0666, &err)) return true;
    Str why = os_error(s->tmp, err.kind);
    return reported(s, "could not write the settings: %.*s", STR_ARG(why));
}

// The last lines of Orca's output that are not blank, for a log or an error message.
static Str tail(Arena *a, Str text) {
    Str last[LOG_LINES], line;
    size_t count = 0;
    while (str_next_line(&text, &line))
        if (str_trim(line).len) last[count++ % LOG_LINES] = line;
    Buf b = {};
    size_t kept = MIN(count, (size_t)LOG_LINES);
    for (size_t i = 0; i < kept; i++) {
        if (i) buf_char(&b, '\n');
        buf_str(&b, last[(count - kept + i) % LOG_LINES]);
    }
    return buf_take(&b, a);
}

// The environment of a pass. AppImages need FUSE to mount themselves; APPIMAGE_EXTRACT_AND_RUN makes them unpack to a
// temporary folder instead (sandboxes have no FUSE).
static StrMap *environment(Arena *a) {
    StrMap *env = env_all(a);
    strmap_set(a, env, S("APPIMAGE_EXTRACT_AND_RUN"), S("1"));
    return env;
}

static bool run_pass(Slice *s, Str program, const StrList *argv, ProcResult *out) {
    ProcSpec spec = {.argv = *argv,
                     .cwd = s->work,
                     .env = environment(s->tmp),
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true};
    ProcLimits limits = {.timeout_ms = s->orca->timeout_ms, .keep_tail = true, .cancel = s->cancel};
    Err err = {};
    if (!proc_run(s->tmp, spec, limits, out, &err)) {
        Str os = os_error(s->tmp, err.kind);
        const char *how = err.kind == ENOENT   ? "was not found ("
                          : err.kind == EACCES ? "is not executable ("
                          : err.kind == EPERM  ? "is not executable ("
                                               : "could not be started: ";
        bool bracketed = how[strlen(how) - 1] == '(';
        return fail(s->a, s->err, WORKER_UNAVAILABLE, "worker orca is not available: `%.*s` %s%.*s%s", STR_ARG(program),
                    how, STR_ARG(os), bracketed ? ")" : "");
    }
    if (out->cancelled) return cancelled(s);
    if (out->timed_out) {
        int64_t ms = s->orca->timeout_ms;
        log_warn("OrcaSlicer pass timed out; killing it");
        // As Rust prints a Duration: "400ms", "600s", "1.5s".
        if (ms < 1000) return fail(s->a, s->err, WORKER_TIMEOUT, "worker timed out after %lldms", (long long)ms);
        Str fraction = str_fmt(s->tmp, ".%03lld", (long long)(ms % 1000));
        while (fraction.len && (fraction.ptr[fraction.len - 1] == '0' || fraction.ptr[fraction.len - 1] == '.'))
            fraction.len--;
        return fail(s->a, s->err, WORKER_TIMEOUT, "worker timed out after %lld%.*ss", (long long)(ms / 1000),
                    STR_ARG(fraction));
    }
    return true;
}

// Orca's own account of a failed or warned slice (result.json in the output folder), when it wrote one.
static void orca_result(Slice *s, Str *error, StrList *warnings) {
    *error = STR_NONE;
    *warnings = (StrList){};
    Str text;
    Err err = {};
    Json v;
    if (!file_read(s->tmp, path_join(s->tmp, s->work, S("result.json")), MAX_RESULT_JSON, &text, &err)) return;
    if (!utf8_valid(text) || !json_parse(s->tmp, text, &v, &err)) return;
    Str message = json_str(json_get(&v, "error_string"));
    if (message.len) *error = message;
    const Json *list = json_get(&v, "warnings");
    for (size_t i = 0; json_is(list, J_ARR) && i < list->arr.len; i++) {
        Str warning = json_str(json_get(&list->arr.items[i], "text"));
        if (str_is_some(warning)) list_push(s->tmp, warnings, warning);
    }
}

// Refuses the slice when Orca says a part will not stand without the supports that were turned off.
static bool check_stability(Slice *s, const StrList *warnings) {
    StrList alerts = {};
    list_for(Str, w, warnings) {
        Str lower = str_lower(s->tmp, *w);
        for (size_t i = 0; i < COUNT_OF(STABILITY_ALERTS); i++) {
            if (str_has(lower, str_from(STABILITY_ALERTS[i]))) {
                list_push(s->tmp, &alerts, *w);
                break;
            }
        }
    }
    if (alerts.len == 0) return true;
    Str joined = str_join(s->tmp, alerts.items, alerts.len, S(" | "));
    return reported(s,
                    "OrcaSlicer stability alert with supports off: %.*s (fix the geometry, orient it differently, or "
                    "slice with supports)",
                    STR_ARG(joined));
}

// The command line of a pass. Settings and the model are relative to the work folder, where each child runs.
static StrList pass_args(Slice *s, int pass, Str program, const char *model_file, size_t extruders) {
    Str data = path_join(s->tmp, s->work, S("data"));
    Buf filaments = {};
    for (size_t i = 0; i < MAX(extruders, (size_t)1); i++) {
        if (i) buf_char(&filaments, ';');
        buf_str(&filaments, S("filament.json"));
    }
    StrList argv = {};
    list_push(s->tmp, &argv, program);
    list_push(s->tmp, &argv, S("--datadir"));
    list_push(s->tmp, &argv, data);
    if (pass == 1) {
        // Orca places the part on the plate: a model built at the origin would otherwise hang off the bed's corner.
        // Its orientation stays as designed (`--orient 0`).
        const char *const args[] = {
            "--assemble",      "--arrange", "1", "--orient", "0", "--load-settings", "machine.json;process.json",
            "--load-filaments"};
        for (size_t i = 0; i < COUNT_OF(args); i++) list_push(s->tmp, &argv, str_from(args[i]));
        list_push(s->tmp, &argv, buf_take(&filaments, s->tmp));
        list_push(s->tmp, &argv, S("--outputdir"));
        list_push(s->tmp, &argv, s->work);
        list_push(s->tmp, &argv, S("--export-3mf"));
        list_push(s->tmp, &argv, S("project.3mf"));
        list_push(s->tmp, &argv, str_from(model_file));
    } else {
        list_push(s->tmp, &argv, S("--slice"));
        list_push(s->tmp, &argv, S("0"));
        list_push(s->tmp, &argv, S("--outputdir"));
        list_push(s->tmp, &argv, s->work);
        list_push(s->tmp, &argv, S("--export-statistics"));
        list_push(s->tmp, &argv, S("project.3mf"));
    }
    buf_free(&filaments);
    return argv;
}

static bool passes(Slice *s, const SliceRequest *r, Str program, const char *model_file, size_t extruders) {
    for (int pass = 1; pass <= 2; pass++) {
        if (cancel_fired(s->cancel)) return cancelled(s);
        StrList argv = pass_args(s, pass, program, model_file, extruders);
        ProcResult out;
        if (!run_pass(s, program, &argv, &out)) return false;
        Str said = utf8_lossy(s->tmp, out.out), complained = utf8_lossy(s->tmp, out.err);
        Str both = tail(s->tmp, str_fmt(s->tmp, "%.*s%.*s", STR_ARG(said), STR_ARG(complained)));
        buf_fmt(&s->log, "$ orca pass %d\n", pass);
        buf_str(&s->log, both);
        buf_char(&s->log, '\n');
        Str error;
        StrList warnings;
        orca_result(s, &error, &warnings);
        if (out.exit_code != 0) {
            Str why = str_is_some(error) ? error : tail(s->tmp, complained);
            Str code = out.signal ? S("signal") : str_fmt(s->tmp, "%d", out.exit_code);
            return reported(s, "OrcaSlicer failed (exit %.*s): %.*s", STR_ARG(code), STR_ARG(why));
        }
        if (pass == 2) {
            if (!r->supports && !check_stability(s, &warnings)) return false;
            list_for(Str, w, &warnings) buf_fmt(&s->log, "warning: %.*s\n", STR_ARG(*w));
        }
    }
    return true;
}

static bool slice_in(Slice *s, const SliceRequest *r, Str *gcode) {
    Str program;
    Err err = {};
    if (!find_binary(s->tmp, s->orca->binary, &program, &err))
        return fail(s->a, s->err, err.kind, "%.*s", STR_ARG(err.msg));
    SlicePlan plan;
    if (!slice_plan(s->tmp, r, &plan, &err)) return fail(s->a, s->err, err.kind, "%.*s", STR_ARG(err.msg));
    const char *ext = model_extension(s, &r->model);
    if (!ext) return false;
    Str local;
    if (!blob_path(s->tmp, s->orca->blobs, r->model.sha256, &local, &err))
        return reported(s, "could not read the model: %.*s", STR_ARG(err.msg));
    const char *model_file = str_c(s->tmp, str_fmt(s->tmp, "model.%s", ext));
    int failed = copy_file(s->tmp, local, path_join(s->tmp, s->work, str_from(model_file)));
    if (failed) {
        Str why = os_error(s->tmp, failed);
        return reported(s, "could not copy the model for Orca: %.*s", STR_ARG(why));
    }
    if (!make_dirs(s->tmp, path_join(s->tmp, s->work, S("data")), 0777, &err)) {
        Str why = os_error(s->tmp, err.kind);
        return reported(s, "could not prepare the slice: %.*s", STR_ARG(why));
    }
    if (!write_setting(s, "machine.json", plan.machine) ||
        !write_setting(s, "process.json", json_text_pretty(s->tmp, &plan.process)) ||
        !write_setting(s, "filament.json", json_text_pretty(s->tmp, &plan.filament)))
        return false;
    if (!passes(s, r, program, model_file, plan.extruder_count)) return false;

    if (!file_read(s->tmp, path_join(s->tmp, s->work, S("plate_1.gcode")), SIZE_MAX, gcode, &err))
        return reported(s, "OrcaSlicer wrote no G-code for the model");
    // A missing picture does not make the print wrong, so it is a warning and not a failed slice.
    Str with_picture;
    if (thumbnail_embed(s->tmp, *gcode, path_join(s->tmp, s->work, S("project.3mf")), plan.machine, &with_picture,
                        &err)) {
        *gcode = with_picture;
    } else {
        log_warn("the G-code has no preview picture: %.*s", STR_ARG(err.msg));
        buf_fmt(&s->log, "warning: the G-code has no preview picture: %.*s\n", STR_ARG(err.msg));
    }
    return true;
}

static Str work_dir(Slice *s) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t n = atomic_fetch_add_explicit(&s->orca->slices, 1, memory_order_relaxed);
    Str name = str_fmt(s->tmp, "slice-%d-%llu-%llu", (int)getpid(), (unsigned long long)n,
                       (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec);
    return path_join(s->tmp, s->orca->work_root, name);
}

static bool slice(Slice *s, const SliceRequest *r, SliceResult *out) {
    s->work = work_dir(s);
    Err err = {};
    if (!make_dirs(s->tmp, s->work, 0777, &err)) {
        Str why = os_error(s->tmp, err.kind);
        return reported(s, "could not create a work directory: %.*s", STR_ARG(why));
    }
    Str gcode = STR_NONE;
    bool ok = slice_in(s, r, &gcode);
    Err removal = {};
    if (!remove_tree(s->tmp, s->work, &removal)) log_warn("%.*s", STR_ARG(removal.msg));
    if (!ok) return false;
    if (cancel_fired(s->cancel)) return cancelled(s);

    Str stem = str_is_some(r->model.name) ? path_stem(r->model.name) : STR_NONE;
    if (!str_is_some(stem)) stem = S("part");
    Str name = str_fmt(s->tmp, "%.*s.gcode", STR_ARG(stem));
    if (!blob_put(s->a, s->orca->blobs, gcode, name, S("text/x.gcode"), &out->gcode, &err))
        return reported(s, "could not store the G-code: %.*s", STR_ARG(err.msg));
    out->log = str_dup(s->a, buf_view(&s->log));
    return true;
}

bool orca_slice(Orca *o, Arena *a, const SliceRequest *r, Cancel *cancel, SliceResult *out, Err *err) {
    Slice s = {.orca = o, .a = a, .tmp = arena_new(), .err = err, .cancel = cancel};
    bool ok = slice(&s, r, out);
    buf_free(&s.log);
    arena_free(s.tmp);
    return ok;
}

// ---- tables ---------------------------------------------------------------------------------------------------------
static const Field request_fields[] = {
    FIELD(SliceRequest, model, T_BLOB_REF),
    FIELD(SliceRequest, preset_family, T_STR),
    FIELD(SliceRequest, material, T_STR),
    FIELD(SliceRequest, quality, T_QUALITY),
    FIELD(SliceRequest, supports, T_BOOL),
    FIELD(SliceRequest, overrides, T_STRMAP),
    FIELDS_END,
};
const Type T_SLICE_REQUEST = TYPE_STRUCT(SliceRequest, request_fields);

static const Field result_fields[] = {
    FIELD(SliceResult, gcode, T_BLOB_REF),
    FIELD(SliceResult, log, T_STR),
    FIELDS_END,
};
const Type T_SLICE_RESULT = TYPE_STRUCT(SliceResult, result_fields);
