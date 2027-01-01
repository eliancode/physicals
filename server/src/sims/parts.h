// Shared by the files that install engines: lockfiles, downloads, the package cache, linking, wheels and source builds.
#pragma once
#include "base/hash.h"
#include "net/net.h"
#include "sims/internal.h"

#include <sys/stat.h>

// ---- lock.c: the lockfiles and what a machine must have to run one --------------------------------------------------
typedef struct Package {
    Str name, version, build, subdir, url, fn, sha256;
    uint64_t size;
    Str noarch;        // "python", "generic" or none
    Str site_packages; // where a python package puts noarch modules, when it says so
    StrList depends, constrains;
    const Json *record; // the whole record, as conda-meta repeats it
} Package;
typedef LIST(Package) PackageList;
typedef struct Wheel {
    Str name, version, filename, url, sha256;
    uint64_t size;
} Wheel;
typedef LIST(Wheel) WheelList;
typedef struct Lockfile {
    Str id;
    StrList specs, pypi;
    PackageList packages; // in the order of the solve, which is also the receipt's
    WheelList wheels;
} Lockfile;
bool package_from_record(Arena *a, const Json *record, Package *out, Err *err);
Str package_dir_name(Arena *a, const Package *p); // "<name>-<version>-<build>", of the cache folder and conda-meta
bool lockfile_parse(Arena *a, Str text, Lockfile *out, Err *err);
Str lockfile_text(Str id);      // the embedded lockfile that needs no GPU; none when there is none
Str lockfile_cuda_text(Str id); // the one for NVIDIA GPUs, which few engines have
int version_compare(Str a, Str b);
bool version_matches(Str version, Str spec); // ">=2.17,<3.0.a0|3.1.*"

typedef struct Machine {
    Str glibc, kernel;   // versions, on Linux
    Str macos, windows;  // the same on those two
    Str cuda, cuda_arch; // none without an NVIDIA driver
    int cpu_level;       // x86-64 microarchitecture level, 1 to 4; 0 for another processor
} Machine;
void machine_detect(Arena *a, Machine *out);
// Every virtual package and wheel tag the lock asks for. err->kind SIM_PLATFORM.
bool lockfile_check_machine(Arena *a, const Lockfile *l, const Machine *m, Err *err);
// The first lockfile of an engine that this computer can run: the one for NVIDIA GPUs, then the one without. The
// refusal is the latter's.
bool lockfile_select(Arena *a, Str id, const Machine *m, Lockfile *out, Err *err);

// ---- fetch.c: downloads ---------------------------------------------------------------------------------------------
typedef struct Meter { // counts downloaded bytes; delta is negative when an attempt is thrown away
    void (*add)(void *ctx, int64_t delta);
    void *ctx;
} Meter;
typedef struct Download {
    Str url;       // http, https or file
    Str sha256;    // wanted
    uint64_t size; // 0: unknown
    Str dest;      // kept when it is there with the right hash
} Download;
// `got` (optional) is set when the content has another hash. err->kind SIM_DOWNLOAD.
bool fetch_file(Arena *a, HttpClient *client, const Download *d, Meter meter, Cancel *cancel, Str *got, Err *err);
// Runs fn for every index on up to `threads` threads. The first failure, or `cancel`, fires `stop` for the others.
typedef bool (*JobFn)(void *ctx, size_t index, Arena *a, HttpClient *client, Cancel *stop, Err *err);
bool jobs_run(Arena *a, size_t count, size_t threads, JobFn fn, void *ctx, Cancel *cancel, Err *err);

// ---- conda.c: files below a folder, the package cache ---------------------------------------------------------------
// Everything an archive names goes through these: the kernel refuses any path that leaves `root` (openat2
// RESOLVE_BENEATH), also through symbolic links.
bool rel_is_safe(Str rel);                                    // relative, without "..", "." or NUL
int beneath_open(Arena *a, int root, Str rel, int flags);     // -1 with errno
int beneath_parent(Arena *a, int root, Str rel, Str *name);   // the folder of `rel`, made as needed
int beneath_create(Arena *a, int root, Str rel, mode_t mode); // a new file in place of what was there
bool beneath_mkdir(Arena *a, int root, Str rel);              // and its parents
bool write_all(int fd, const void *data, size_t len);

bool cache_fetch(Arena *a, HttpClient *client, Str pkgs, const Package *p, Meter meter, Cancel *cancel, Err *err);

typedef enum PathType { PATH_HARDLINK, PATH_SOFTLINK, PATH_DIRECTORY } PathType;
typedef struct PathEntry {
    Str path, sha256; // sha256 optional
    Str placeholder;  // optional: the prefix to replace
    bool binary;      // how to replace it
    OptU64 size;      // as listed
    bool no_link;
    PathType type;
} PathEntry;
typedef LIST(PathEntry) PathList;
// info/paths.json, or what old packages have instead, of an unpacked package.
bool package_paths(Arena *a, Str dir, PathList *out, Err *err);

// ---- prefix.c -------------------------------------------------------------------------------------------------------
// Replaces the placeholder by the prefix, in all the encodings and with the rules of rattler.
bool prefix_replace(Arena *a, Str data, bool binary, Str placeholder, Str prefix, Buf *out, Err *err);

// ---- link.c ---------------------------------------------------------------------------------------------------------
typedef LIST(const Package *) PackageRefs;
void packages_sort(Arena *a, const PackageList *packages, PackageRefs *out); // dependencies first
typedef void (*LinkedFn)(void *ctx);
// Links every package, unpacked in `pkgs`, into the environment `prefix`, with conda-meta. err->kind SIM_DOWNLOAD.
bool link_environment(Arena *a, Str pkgs, const PackageList *packages, Str prefix, LinkedFn linked, void *ctx,
                      Cancel *cancel, Err *err);

// ---- layout.c: where things are in an environment
// ----------------------------------------------------------------------
#ifdef _WIN32
#define ENV_SCRIPTS "Scripts/"  // where the commands of Python packages go
#define SCRIPT_END "-script.py" // the end of such a command's file name
#define SITE_PACKAGES "Lib/site-packages"
#else
#define ENV_SCRIPTS "bin/"
#define SCRIPT_END ""
#endif
Str native_path(Arena *a, Str path); // with the system's own separators
Str env_path(Arena *a, Str prefix);  // what the environment adds to PATH
Str env_python(Arena *a, Str prefix);
bool env_program(Arena *a, Str prefix, Str name, StrList *argv);   // the words that start a program of it
void env_programs(Arena *a, Str prefix, size_t max, StrList *out); // the names of some that are there

// ---- activate.c, and activate_posix.c or activate_win.c
// ----------------------------------------------------------------
#define ACTIVATION_SEPARATOR "____RATTLER_ENV_START____"
typedef LIST(StrPair) ActivationVars;
bool activation_vars(Arena *a, Str prefix, ActivationVars *out, Err *err); // what the packages declare
// The files of `dir` that have `ext` (none: all), sorted.
bool activation_files(Arena *a, Str dir, const char *ext, StrList *out, Err *err);
Str activation_script(Arena *a, Str prefix, const StrMap *base, Err *err); // none on failure
typedef struct ActivationRun { // what to run: it prints the environment, activates, and prints it again
    Str file, text;            // a script, and the name it needs
    StrList argv;              // from the folder with that file
    char record_end;           // after each NAME=value
} ActivationRun;
void activation_run(Arena *a, Str script, ActivationRun *out);

// ---- wheel.c --------------------------------------------------------------------------------------------------------
typedef struct Schemes { // the environment's sysconfig folders
    Str purelib, platlib, scripts, include, data;
} Schemes;
bool python_schemes(Arena *a, Str prefix, const StrMap *env, Cancel *cancel, Schemes *out, Err *err);
Str console_script_text(Arena *a, Str python, Str target); // none when `target` is not "module:attribute"
typedef struct ConsoleScript {
    Str name, target;
} ConsoleScript;
typedef LIST(ConsoleScript) ConsoleScripts;
void console_scripts(Arena *a, Str entry_points_txt, ConsoleScripts *out);
// `name` is the package's, for its headers folder. err->kind SIM_PYPI.
bool wheel_install(Arena *a, Str wheel, Str name, const Schemes *s, Str prefix, Err *err);

// ---- source.c -------------------------------------------------------------------------------------------------------
// Fetches the pinned archive and runs the entry's build steps into `prefix`. `line` is for the receipt.
bool source_build(Arena *a, const SimStore *s, const Simulator *e, Str prefix, const StrMap *env, Cancel *cancel,
                  SimPackage *line, Err *err);

// ---- gc.c -----------------------------------------------------------------------------------------------------------
// The lock between installs (shared) and cache cleaning (exclusive). Waits until `cancel` fires when shared. Close the
// fd to let go.
LockResult cache_gate(Arena *a, const SimStore *s, bool exclusive, Cancel *cancel, int *fd, Err *err);

// ---- install.c ------------------------------------------------------------------------------------------------------
// sim_install with the lockfile and the machine given.
bool sim_install_lockfile(Arena *a, const SimStore *s, const Simulator *e, const Lockfile *lock, const Machine *machine,
                          bool force, SimProgressFn fn, void *ctx, Cancel *cancel, SimReceipt *out, Err *err);
