// The lockfiles (<id>.json and, for NVIDIA GPUs, <id>.cuda.json, embedded), and which of them this computer can run. A
// lock was solved for the oldest computer it supports, described by virtual packages such as __glibc and
// __cuda; nothing is solved again, so a computer that lacks what the packages ask for is refused before anything is
// downloaded.
#include "sims/parts.h"

#include <ctype.h>
#include <dlfcn.h>
#include <limits.h>
#ifdef __linux__
#include <gnu/libc-version.h>
#include <sys/utsname.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#define MAX_PACKAGES 4096

// ---- the embedded files ---------------------------------------------------------------------------------------------

// Of the platform this is built for (locks/<platform>/, which the Makefile adds to the places #embed looks in). An
// engine that does not exist there has none.
static const char lock_calculix[] = {
#if __has_embed("calculix.json")
#embed "calculix.json"
#endif
};
static const char lock_chrono[] = {
#if __has_embed("chrono.json")
#embed "chrono.json"
#endif
};
static const char lock_code_aster[] = {
#if __has_embed("code-aster.json")
#embed "code-aster.json"
#endif
};
static const char lock_elmer[] = {
#if __has_embed("elmer.json")
#embed "elmer.json"
#endif
};
static const char lock_fenicsx[] = {
#if __has_embed("fenicsx.json")
#embed "fenicsx.json"
#endif
};
static const char lock_genesis[] = {
#if __has_embed("genesis.json")
#embed "genesis.json"
#endif
};
static const char lock_genesis_cuda[] = {
#if __has_embed("genesis.cuda.json")
#embed "genesis.cuda.json"
#endif
};
static const char lock_gmsh[] = {
#if __has_embed("gmsh.json")
#embed "gmsh.json"
#endif
};
static const char lock_meshio[] = {
#if __has_embed("meshio.json")
#embed "meshio.json"
#endif
};
static const char lock_mujoco[] = {
#if __has_embed("mujoco.json")
#embed "mujoco.json"
#endif
};
static const char lock_openfoam[] = {
#if __has_embed("openfoam.json")
#embed "openfoam.json"
#endif
};
static const char lock_pybullet[] = {
#if __has_embed("pybullet.json")
#embed "pybullet.json"
#endif
};
static const char lock_pyvista[] = {
#if __has_embed("pyvista.json")
#embed "pyvista.json"
#endif
};
static const char lock_scikit_fem[] = {
#if __has_embed("scikit-fem.json")
#embed "scikit-fem.json"
#endif
};
static const char lock_sfepy[] = {
#if __has_embed("sfepy.json")
#embed "sfepy.json"
#endif
};
static const char lock_su2[] = {
#if __has_embed("su2.json")
#embed "su2.json"
#endif
};
static const char lock_taichi[] = {
#if __has_embed("taichi.json")
#embed "taichi.json"
#endif
};
static const char lock_warp[] = {
#if __has_embed("warp.json")
#embed "warp.json"
#endif
};
static const char lock_warp_cuda[] = {
#if __has_embed("warp.cuda.json")
#embed "warp.cuda.json"
#endif
};

#define LOCK(id, data) {id, data, sizeof(data)}

typedef struct Embedded {
    const char *id, *data;
    size_t len;
} Embedded;

static Str embedded(const Embedded *locks, size_t count, Str id) {
    for (size_t i = 0; i < count; i++)
        if (locks[i].len && str_eq(id, str_from(locks[i].id))) return (Str){locks[i].data, locks[i].len};
    return STR_NONE;
}

Str lockfile_text(Str id) {
    static const Embedded locks[] = {
        LOCK("calculix", lock_calculix),
        LOCK("chrono", lock_chrono),
        LOCK("code-aster", lock_code_aster),
        LOCK("elmer", lock_elmer),
        LOCK("fenicsx", lock_fenicsx),
        LOCK("genesis", lock_genesis),
        LOCK("gmsh", lock_gmsh),
        LOCK("meshio", lock_meshio),
        LOCK("mujoco", lock_mujoco),
        LOCK("openfoam", lock_openfoam),
        LOCK("pybullet", lock_pybullet),
        LOCK("pyvista", lock_pyvista),
        LOCK("scikit-fem", lock_scikit_fem),
        LOCK("sfepy", lock_sfepy),
        LOCK("su2", lock_su2),
        LOCK("taichi", lock_taichi),
        LOCK("warp", lock_warp),
    };
    return embedded(locks, COUNT_OF(locks), id);
}

Str lockfile_cuda_text(Str id) {
    static const Embedded locks[] = {LOCK("genesis", lock_genesis_cuda), LOCK("warp", lock_warp_cuda)};
    return embedded(locks, COUNT_OF(locks), id);
}

// ---- reading --------------------------------------------------------------------------------------------------------

static bool bad(Arena *a, Err *err, const char *what) { return err_data(a, err, S("a lockfile"), str_from(what)); }

// Names, versions and file names become names of files: nothing may climb out of a folder.
static bool safe_part(Str s) {
    if (!s.len || s.len > 200 || s.ptr[0] == '.') return false;
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!isalnum(c) && !strchr("._-+!~=", c)) return false;
        if (!c) return false;
    }
    return true;
}

static bool string_list(Arena *a, const Json *v, StrList *out) {
    *out = (StrList){};
    if (!v) return true;
    if (!json_is(v, J_ARR)) return false;
    for (size_t i = 0; i < v->arr.len; i++) {
        Str s = json_str(&v->arr.items[i]);
        if (!str_is_some(s)) return false;
        list_push(a, out, s);
    }
    return true;
}

bool package_from_record(Arena *a, const Json *record, Package *out, Err *err) {
    *out = (Package){.record = record};
    out->name = json_str(json_get(record, "name"));
    out->version = json_str(json_get(record, "version"));
    out->build = json_str(json_get(record, "build"));
    out->subdir = json_str(json_get(record, "subdir"));
    out->url = json_str(json_get(record, "url"));
    out->fn = json_str(json_get(record, "fn"));
    out->sha256 = json_str(json_get(record, "sha256"));
    out->site_packages = json_str(json_get(record, "python_site_packages_path"));
    if (!safe_part(out->name) || !safe_part(out->version) || !safe_part(out->build) || !safe_part(out->fn))
        return bad(a, err, "a package without a usable name, version, build or file name");
    if (!str_is_some(out->url) || !is_hex(out->sha256, 64) || !json_u64(json_get(record, "size"), &out->size))
        return bad(a, err, "a package without url, sha256 or size");
    const Json *noarch = json_get(record, "noarch");
    if (json_is(noarch, J_STR))
        out->noarch = noarch->s;
    else if (json_is(noarch, J_BOOL) && noarch->b)
        out->noarch = S("generic");
    if (!string_list(a, json_get(record, "depends"), &out->depends) ||
        !string_list(a, json_get(record, "constrains"), &out->constrains))
        return bad(a, err, "a package whose dependencies are not a list of texts");
    return true;
}

Str package_dir_name(Arena *a, const Package *p) {
    return str_fmt(a, "%.*s-%.*s-%.*s", STR_ARG(p->name), STR_ARG(p->version), STR_ARG(p->build));
}

static bool read_wheel(const Json *v, Wheel *w) {
    w->name = json_str(json_get(v, "name"));
    w->version = json_str(json_get(v, "version"));
    w->filename = json_str(json_get(v, "filename"));
    w->url = json_str(json_get(v, "url"));
    w->sha256 = json_str(json_get(v, "sha256"));
    return safe_part(w->name) && safe_part(w->version) && safe_part(w->filename) && str_is_some(w->url) &&
           is_hex(w->sha256, 64) && json_u64(json_get(v, "size"), &w->size);
}

bool lockfile_parse(Arena *a, Str text, Lockfile *out, Err *err) {
    *out = (Lockfile){};
    Json *root = NEW(a, Json);
    Err why = {};
    if (!json_parse(a, text, root, &why)) return err_data(a, err, S("a lockfile"), why.msg);
    out->id = json_str(json_get(root, "id"));
    if (!str_is_some(out->id) || !string_list(a, json_get(root, "specs"), &out->specs) ||
        !string_list(a, json_get(root, "pypi"), &out->pypi))
        return bad(a, err, "no id, specs or pypi");
    const Json *packages = json_get(root, "packages");
    if (!json_is(packages, J_ARR) || !packages->arr.len || packages->arr.len > MAX_PACKAGES)
        return bad(a, err, "no list of packages");
    Index *seen = index_new(a, packages->arr.len);
    for (size_t i = 0; i < packages->arr.len; i++) {
        Package p;
        if (!package_from_record(a, &packages->arr.items[i], &p, err)) return false;
        if (!index_put(seen, p.name, i)) return bad(a, err, "one package twice");
        list_push(a, &out->packages, p);
    }
    const Json *wheels = json_get(root, "wheels");
    for (size_t i = 0; i < json_len(wheels); i++) {
        Wheel w;
        if (!read_wheel(json_at(wheels, i), &w)) return bad(a, err, "a wheel without name, file, url, sha256 or size");
        list_push(a, &out->wheels, w);
    }
    return true;
}

// ---- versions -------------------------------------------------------------------------------------------------------

// One run of digits or of letters. An absent one is the number 0.
typedef struct Part {
    Str text;
    bool number;
} Part;

static Part part_next(Str component, size_t *pos) {
    size_t start = *pos;
    if (start >= component.len) return (Part){S("0"), true};
    bool number = isdigit((unsigned char)component.ptr[start]);
    size_t end = start;
    while (end < component.len && (bool)isdigit((unsigned char)component.ptr[end]) == number) end++;
    *pos = end;
    return (Part){str_sub(component, start, end), number};
}

// As conda orders them: dev < other letters < numbers < post.
static int part_rank(Part p) {
    if (p.number) return 2;
    if (str_eq_nocase(p.text, S("dev"))) return 0;
    return str_eq_nocase(p.text, S("post")) ? 3 : 1;
}

static int part_compare(Part x, Part y) {
    int rx = part_rank(x), ry = part_rank(y);
    if (rx != ry) return rx < ry ? -1 : 1;
    if (x.number) {
        while (x.text.len && x.text.ptr[0] == '0') x.text = str_from_pos(x.text, 1);
        while (y.text.len && y.text.ptr[0] == '0') y.text = str_from_pos(y.text, 1);
        if (x.text.len != y.text.len) return x.text.len < y.text.len ? -1 : 1;
    }
    // "0.4.1.RC" is "0.4.1.rc".
    for (size_t i = 0; i < x.text.len && i < y.text.len; i++) {
        int cx = tolower((unsigned char)x.text.ptr[i]), cy = tolower((unsigned char)y.text.ptr[i]);
        if (cx != cy) return cx < cy ? -1 : 1;
    }
    return (x.text.len > y.text.len) - (x.text.len < y.text.len);
}

static bool component_next(Str *rest, Str *component) {
    if (!rest->len) return false;
    size_t end = 0;
    while (end < rest->len && !strchr("._-", rest->ptr[end])) end++;
    *component = str_sub(*rest, 0, end);
    *rest = str_from_pos(*rest, end + 1);
    return true;
}

// "1!2.0": the number before "!" outranks all that follows; without one it is 0.
static Str take_epoch(Str *version) {
    Str epoch, rest;
    if (!str_cut(*version, S("!"), &epoch, &rest)) return S("0");
    *version = rest;
    return epoch;
}

int version_compare(Str x, Str y) {
    Part ex = {take_epoch(&x), true}, ey = {take_epoch(&y), true};
    int epochs = part_compare(ex, ey);
    if (epochs) return epochs;
    for (;;) {
        Str cx = STR_NONE, cy = STR_NONE;
        bool more_x = component_next(&x, &cx), more_y = component_next(&y, &cy);
        if (!more_x && !more_y) return 0;
        // A component that starts with a letter has a 0 in front, so that 1.0a < 1.0.
        bool zero_x = cx.len && !isdigit((unsigned char)cx.ptr[0]);
        bool zero_y = cy.len && !isdigit((unsigned char)cy.ptr[0]);
        size_t px = 0, py = 0;
        while (px < cx.len || py < cy.len || zero_x || zero_y) {
            Part a = zero_x ? (Part){S("0"), true} : part_next(cx, &px);
            Part b = zero_y ? (Part){S("0"), true} : part_next(cy, &py);
            zero_x = zero_y = false;
            int c = part_compare(a, b);
            if (c) return c;
        }
    }
}

// "1.*" and "=1": the version is that one or continues it.
static bool version_within(Str version, Str prefix) {
    return str_eq(version, prefix) || (str_starts(version, prefix) && version.ptr[prefix.len] == '.');
}

static bool version_atom(Str version, Str atom) {
    static const char *const ops[] = {">=", "<=", "==", "!=", ">", "<", "="};
    int op = -1;
    for (int i = 0; i < (int)COUNT_OF(ops) && op < 0; i++)
        if (str_starts(atom, str_from(ops[i]))) op = i;
    if (op >= 0) atom = str_trim(str_from_pos(atom, strlen(ops[op])));
    bool star = str_ends(atom, S("*"));
    if (star) atom = str_sub(atom, 0, atom.len - 1);
    if (str_ends(atom, S("."))) atom = str_sub(atom, 0, atom.len - 1);
    if (!atom.len) return true; // "*"
    int c = version_compare(version, atom);
    switch (op) {
    case 0: return c >= 0;
    case 1: return c <= 0;
    case 3: return star ? !version_within(version, atom) : c != 0;
    case 4: return c > 0;
    case 5: return c < 0;
    case 6: return version_within(version, atom);
    default: return star ? version_within(version, atom) : c == 0;
    }
}

// ">=2.17,<3.0.a0", alternatives divided by "|".
bool version_matches(Str version, Str spec) {
    Str alternatives = spec, group;
    while (str_next_split(&alternatives, '|', &group)) {
        Str atoms = group, atom;
        bool all = true;
        while (all && str_next_split(&atoms, ',', &atom)) all = version_atom(version, str_trim(atom));
        if (all) return true;
    }
    return false;
}

// ---- the machine ----------------------------------------------------------------------------------------------------

static const struct {
    const char *name;
    int level;
} cpu_names[] = {
    {"x86_64", 1},    {"x86_64_v2", 2},      {"nehalem", 2},        {"westmere", 2},    {"sandybridge", 2},
    {"ivybridge", 2}, {"bulldozer", 2},      {"piledriver", 2},     {"steamroller", 2}, {"x86_64_v3", 3},
    {"alderlake", 3}, {"arrowlake", 3},      {"arrowlake_s", 3},    {"mic_knl", 3},     {"haswell", 3},
    {"broadwell", 3}, {"skylake", 3},        {"excavator", 3},      {"zen", 3},         {"zen2", 3},
    {"zen3", 3},      {"x86_64_v4", 4},      {"skylake_avx512", 4}, {"cascadelake", 4}, {"cannonlake", 4},
    {"icelake", 4},   {"sapphirerapids", 4}, {"zen4", 4},           {"zen5", 4},        {"zen6", 4},
};

static int cpu_level(void) {
#ifdef __x86_64__
    __builtin_cpu_init();
    if (!(__builtin_cpu_supports("popcnt") && __builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("ssse3")))
        return 1;
    if (!(__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
          __builtin_cpu_supports("fma")))
        return 2;
    if (!(__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
          __builtin_cpu_supports("avx512cd") && __builtin_cpu_supports("avx512dq") &&
          __builtin_cpu_supports("avx512vl")))
        return 3;
    return 4;
#else
    return 0;
#endif
}

// dlsym gives an object pointer and C has no cast from that to a function; copying the bytes is the POSIX way.
static bool symbol(void *library, const char *name, void *function) {
    void *found = dlsym(library, name);
    memcpy(function, &found, sizeof found);
    return found != nullptr;
}

// The driver's CUDA version and the lowest compute capability of its GPUs, from NVIDIA's management library.
static void detect_nvml(Arena *a, void *library, Machine *m) {
    int (*init)(void) = nullptr, (*stop)(void) = nullptr, (*driver)(int *) = nullptr;
    int (*count)(unsigned *) = nullptr, (*handle)(unsigned, void **) = nullptr;
    int (*capability)(void *, int *, int *) = nullptr;
    if (!symbol(library, "nvmlInit_v2", &init) || !symbol(library, "nvmlShutdown", &stop) ||
        !symbol(library, "nvmlSystemGetCudaDriverVersion_v2", &driver) || init() != 0)
        return;
    int version = 0;
    if (driver(&version) == 0 && version > 0) m->cuda = str_fmt(a, "%d.%d", version / 1000, version % 1000 / 10);
    unsigned devices = 0;
    if (symbol(library, "nvmlDeviceGetCount_v2", &count) && symbol(library, "nvmlDeviceGetHandleByIndex_v2", &handle) &&
        symbol(library, "nvmlDeviceGetCudaComputeCapability", &capability) && count(&devices) == 0) {
        int lowest_major = 0, lowest_minor = 0;
        for (unsigned i = 0; i < devices; i++) {
            void *device = nullptr;
            int major = 0, minor = 0;
            if (handle(i, &device) != 0 || capability(device, &major, &minor) != 0) continue;
            if (!lowest_major || major < lowest_major || (major == lowest_major && minor < lowest_minor))
                lowest_major = major, lowest_minor = minor;
        }
        if (lowest_major) m->cuda_arch = str_fmt(a, "%d.%d", lowest_major, lowest_minor);
    }
    stop();
}

#ifdef _WIN32
#define NVML "nvml.dll"
#define CUDA "nvcuda.dll"
#else
#define NVML "libnvidia-ml.so.1"
#define CUDA "libcuda.so.1"
#endif

static void detect_cuda(Arena *a, Machine *m) {
    // RTLD_NODELETE: unloaded, NVIDIA's libraries lose what they allocated, again on every check.
    void *library = dlopen(NVML, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (library) {
        detect_nvml(a, library, m);
        dlclose(library);
    }
    if (str_is_some(m->cuda)) return;
    library = dlopen(CUDA, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (!library) return;
    int (*driver)(int *) = nullptr;
    int version = 0;
    if (symbol(library, "cuDriverGetVersion", &driver) && driver(&version) == 0 && version > 0)
        m->cuda = str_fmt(a, "%d.%d", version / 1000, version % 1000 / 10);
    dlclose(library);
}

void machine_detect(Arena *a, Machine *out) {
    *out = (Machine){.cpu_level = cpu_level()};
#ifdef __linux__
    out->glibc = str_dup(a, str_from(gnu_get_libc_version()));
    struct utsname u;
    if (uname(&u) == 0) out->kernel = str_dup(a, (Str){u.release, strspn(u.release, "0123456789.")});
#elifdef __APPLE__
    char version[32] = "";
    size_t len = sizeof version - 1;
    if (sysctlbyname("kern.osproductversion", version, &len, nullptr, 0) == 0)
        out->macos = str_dup(a, str_from(version));
#elifdef _WIN32
    out->windows = S("10"); // the server itself runs on nothing older, and no package asks for more
#endif
    detect_cuda(a, out);
}

// ---- what a lock asks for -------------------------------------------------------------------------------------------

// What this computer lacks for a lock: of each kind, the most any package asks for.
typedef struct Lacks {
    Str glibc, kernel, macos, cuda_arch; // the oldest version that would do
    Str cuda;                            // the same; empty when any driver would
    int cpu_level;
    Str other; // a requirement this code cannot put into words, as written
} Lacks;

static void at_least(Str *most, Str version) {
    if (!str_is_some(*most) || version_compare(version, *most) > 0) *most = version;
}

// The version of the first ">=" in a spec such as ">=2.17,<3.0.a0"; none without one.
static Str lower_bound(Str spec) {
    Str rest = spec, atom;
    while (str_next_split(&rest, ',', &atom)) {
        atom = str_trim(atom);
        if (str_starts(atom, S(">="))) return str_trim(str_from_pos(atom, 2));
    }
    return STR_NONE;
}

// The lowest level among the names of an __archspec build such as `^(zen4|icelake)$` that this machine would need;
// 0 when it has one of them ("*" is any), or when none is known.
static int cpu_needed(int level, Str build) {
    if (str_starts(build, S("^"))) build = str_from_pos(build, 1);
    if (str_ends(build, S("$"))) build = str_sub(build, 0, build.len - 1);
    if (str_starts(build, S("(")) && str_ends(build, S(")"))) build = str_sub(build, 1, build.len - 1);
    if (str_eq(build, S("*"))) return 0;
    int lowest = 0;
    Str rest = build, name;
    while (str_next_split(&rest, '|', &name))
        for (size_t i = 0; i < COUNT_OF(cpu_names); i++)
            if (str_eq(name, str_from(cpu_names[i].name)) && (!lowest || cpu_names[i].level < lowest))
                lowest = cpu_names[i].level;
    if (!lowest) return INT_MAX; // only other processors, such as `m1`
    return level >= lowest ? 0 : lowest;
}

// The version of a virtual package on this machine; none when it is absent.
static Str virtual_version(const Machine *m, Str name) {
    if (str_eq(name, S("__unix"))) return str_is_some(m->windows) ? STR_NONE : S("0");
    if (str_eq(name, S("__osx"))) return m->macos;
    if (str_eq(name, S("__win"))) return m->windows;
    if (str_eq(name, S("__linux"))) return m->kernel;
    if (str_eq(name, S("__glibc"))) return m->glibc;
    if (str_eq(name, S("__cuda"))) return m->cuda;
    if (str_eq(name, S("__cuda_arch"))) return m->cuda_arch;
    if (str_eq(name, S("__archspec"))) return S("1");
    return STR_NONE;
}

// One "__name version build" of a depends or constrains list. `required`: a depends entry.
static void check_virtual(Str spec, bool required, const Machine *m, Lacks *lacks) {
    size_t end = 0;
    while (end < spec.len && !strchr(" <>=!~[", spec.ptr[end])) end++;
    Str name = str_sub(spec, 0, end), rest = str_trim(str_from_pos(spec, end)), build = STR_NONE;
    ptrdiff_t bracket = str_find_char(rest, '[');
    if (bracket >= 0) {
        Str options = str_from_pos(rest, (size_t)bracket);
        rest = str_trim(str_sub(rest, 0, (size_t)bracket));
        ptrdiff_t at = str_find(options, S("build=\""));
        if (at >= 0) {
            Str value = str_from_pos(options, (size_t)at + 7);
            ptrdiff_t quote = str_find_char(value, '"');
            if (quote >= 0) build = str_sub(value, 0, (size_t)quote);
        }
    } else {
        Str version, after;
        if (str_cut(rest, S(" "), &version, &after)) {
            rest = version, build = str_trim(after);
        } else if (rest.len > 1 && rest.ptr[0] == '=' && rest.ptr[1] != '=') { // "name=version=build"
            ptrdiff_t at = str_find_char(str_from_pos(rest, 1), '=');
            if (at >= 0) build = str_from_pos(rest, (size_t)at + 2), rest = str_sub(rest, 0, (size_t)at + 1);
        }
    }
    Str have = virtual_version(m, name), bound = lower_bound(rest);
    bool present = str_is_some(have);
    if (!present && !required) return;
    bool version_ok = present && (!rest.len || version_matches(have, rest));
    int cpu = str_eq(name, S("__archspec")) && str_is_some(build) ? cpu_needed(m->cpu_level, build) : 0;
    if (version_ok && !cpu) return;
    if (version_ok && cpu != INT_MAX)
        lacks->cpu_level = MAX(lacks->cpu_level, cpu);
    else if (str_eq(name, S("__cuda")) && (str_is_some(bound) || !present))
        at_least(&lacks->cuda, str_is_some(bound) ? bound : S(""));
    else if (str_eq(name, S("__cuda_arch")) && str_is_some(bound))
        at_least(&lacks->cuda_arch, bound);
    else if (str_eq(name, S("__glibc")) && str_is_some(bound))
        at_least(&lacks->glibc, bound);
    else if (str_eq(name, S("__linux")) && str_is_some(bound))
        at_least(&lacks->kernel, bound);
    else if (str_eq(name, S("__osx")) && present && str_is_some(bound))
        at_least(&lacks->macos, bound);
    else
        lacks->other = spec;
}

// The oldest glibc a wheel's platform tags allow ("manylinux_2_27_x86_64", "manylinux2014_x86_64"); none when one of
// them runs anywhere.
static Str wheel_glibc(Arena *a, const Wheel *w) {
    Str stem = w->filename;
    if (str_ends(stem, S(".whl"))) stem = str_sub(stem, 0, stem.len - 4);
    ptrdiff_t dash = str_rfind_char(stem, '-');
    Str tags = str_from_pos(stem, (size_t)(dash + 1)), tag, oldest = STR_NONE;
    while (str_next_split(&tags, '.', &tag)) {
        if (str_eq(tag, S("any")) || str_eq(tag, S("linux_x86_64"))) return STR_NONE;
        if (!str_ends(tag, S("_x86_64")) || !str_starts(tag, S("manylinux"))) continue;
        Str libc = str_sub(tag, 9, tag.len - 7);
        if (str_eq(libc, S("1")))
            libc = S("_2_5");
        else if (str_eq(libc, S("2010")))
            libc = S("_2_12");
        else if (str_eq(libc, S("2014")))
            libc = S("_2_17");
        Str empty, numbers, major, minor;
        if (!str_cut(libc, S("_"), &empty, &numbers) || empty.len || !str_cut(numbers, S("_"), &major, &minor))
            continue;
        Str version = str_fmt(a, "%.*s.%.*s", STR_ARG(major), STR_ARG(minor));
        if (!str_is_some(oldest) || version_compare(version, oldest) < 0) oldest = version;
    }
    return oldest;
}

// The same for macOS: "macosx_11_0_arm64" and "macosx_10_9_universal2" ask for 11.0 and 10.9.
static Str wheel_macos(Arena *a, const Wheel *w) {
    Str tags = w->filename, tag, oldest = STR_NONE;
    if (str_ends(tags, S(".whl"))) tags = str_sub(tags, 0, tags.len - 4);
    tags = str_from_pos(tags, (size_t)(str_rfind_char(tags, '-') + 1));
    while (str_next_split(&tags, '.', &tag)) {
        if (str_eq(tag, S("any"))) return STR_NONE;
        Str rest = tag, part[3] = {};
        for (size_t i = 0; i < COUNT_OF(part); i++)
            if (!str_next_split(&rest, '_', &part[i])) part[i] = S("");
        if (!str_eq(part[0], S("macosx")) || !part[1].len || !part[2].len) continue;
        Str version = str_fmt(a, "%.*s.%.*s", STR_ARG(part[1]), STR_ARG(part[2]));
        if (!str_is_some(oldest) || version_compare(version, oldest) < 0) oldest = version;
    }
    return oldest;
}

// "`x` needs glibc 2.39 or newer; this computer has 2.31."
static bool refuse(Arena *a, Str id, const Machine *m, const Lacks *lacks, Err *err) {
    StrList needs = {}, has = {};
    if (str_is_some(lacks->glibc)) {
        list_push(a, &needs, str_fmt(a, "glibc %.*s or newer", STR_ARG(lacks->glibc)));
        list_push(a, &has, str_fmt(a, "glibc %.*s", STR_ARG(m->glibc)));
    }
    if (str_is_some(lacks->kernel)) {
        list_push(a, &needs, str_fmt(a, "Linux %.*s or newer", STR_ARG(lacks->kernel)));
        list_push(a, &has, str_fmt(a, "Linux %.*s", STR_ARG(m->kernel)));
    }
    if (str_is_some(lacks->macos)) {
        list_push(a, &needs, str_fmt(a, "macOS %.*s or newer", STR_ARG(lacks->macos)));
        list_push(a, &has, str_fmt(a, "macOS %.*s", STR_ARG(m->macos)));
    }
    if (lacks->cpu_level) {
        list_push(a, &needs,
                  str_fmt(a, "an x86-64-v%d processor%s", lacks->cpu_level,
                          lacks->cpu_level == 3 ? " (with AVX2, as most since 2013 have)" : ""));
        list_push(a, &has, str_fmt(a, "an x86-64-v%d one", m->cpu_level));
    }
    if (str_is_some(lacks->cuda)) {
        if (!str_is_some(m->cuda)) {
            list_push(a, &needs, S("an NVIDIA GPU with its driver"));
            list_push(a, &has, S("none"));
        } else {
            list_push(a, &needs, str_fmt(a, "an NVIDIA driver for CUDA %.*s or newer", STR_ARG(lacks->cuda)));
            list_push(a, &has, str_fmt(a, "one for CUDA %.*s", STR_ARG(m->cuda)));
        }
    }
    if (str_is_some(lacks->cuda_arch)) {
        list_push(a, &needs,
                  str_fmt(a, "an NVIDIA GPU of compute capability %.*s or newer", STR_ARG(lacks->cuda_arch)));
        list_push(a, &has, str_is_some(m->cuda_arch) ? str_fmt(a, "one of %.*s", STR_ARG(m->cuda_arch)) : S("none"));
    }
    if (str_is_some(lacks->other)) {
        list_push(a, &needs, str_fmt(a, "`%.*s`", STR_ARG(lacks->other)));
        list_push(a, &has, S("nothing that provides it"));
    }
    // With glibc the only thing missing, "this computer has 2.31" needs no second "glibc".
    if (needs.len == 1 && str_is_some(lacks->glibc)) has.items[0] = m->glibc;
    return fail(a, err, SIM_PLATFORM, "`%.*s` needs %.*s; this computer has %.*s.", STR_ARG(id),
                STR_ARG(str_join(a, needs.items, needs.len, S(" and "))),
                STR_ARG(str_join(a, has.items, has.len, S(" and "))));
}

bool lockfile_check_machine(Arena *a, const Lockfile *l, const Machine *m, Err *err) {
    // In a lock solved without a GPU, a constraint on __cuda only says which drivers its optional GPU use would take:
    // it must not refuse a computer with an older driver.
    bool cuda_lock = false;
    list_for(Package, p, &l->packages) list_for(Str, spec, &p->depends) cuda_lock =
        cuda_lock || str_starts(*spec, S("__cuda"));
    Lacks lacks = {};
    list_for(Package, p, &l->packages) {
        list_for(Str, spec, &p->depends) if (str_starts(*spec, S("__"))) check_virtual(*spec, true, m, &lacks);
        list_for(Str, spec,
                 &p->constrains) if (str_starts(*spec, S("__")) && (cuda_lock || !str_starts(*spec, S("__cuda"))))
            check_virtual(*spec, false, m, &lacks);
    }
    list_for(Wheel, w, &l->wheels) {
        Str glibc = str_is_some(m->glibc) ? wheel_glibc(a, w) : STR_NONE;
        if (str_is_some(glibc) && version_compare(m->glibc, glibc) < 0) at_least(&lacks.glibc, glibc);
        Str macos = str_is_some(m->macos) ? wheel_macos(a, w) : STR_NONE;
        if (str_is_some(macos) && version_compare(m->macos, macos) < 0) at_least(&lacks.macos, macos);
    }
    if (str_is_some(lacks.glibc) || str_is_some(lacks.kernel) || str_is_some(lacks.macos) || str_is_some(lacks.cuda) ||
        str_is_some(lacks.cuda_arch) || str_is_some(lacks.other) || lacks.cpu_level)
        return refuse(a, l->id, m, &lacks, err);
    return true;
}

bool lockfile_select(Arena *a, Str id, const Machine *m, Lockfile *out, Err *err) {
    Str cuda = lockfile_cuda_text(id);
    if (str_is_some(cuda)) {
        Err why = {};
        if (!lockfile_parse(a, cuda, out, err)) return false;
        if (lockfile_check_machine(a, out, m, &why)) return true;
    }
    Str text = lockfile_text(id);
    if (!str_is_some(text))
        return err_catalog(
            a, err,
            str_fmt(a, "`%.*s` has no lockfile (src/sims/locks/<platform>/%.*s.json)", STR_ARG(id), STR_ARG(id)));
    return lockfile_parse(a, text, out, err) && lockfile_check_machine(a, out, m, err);
}
