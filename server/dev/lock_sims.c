// Writes the lockfiles of engines: src/sims/locks/<platform>/<id>.json, and <id>.cuda.json for those that gain from an
// NVIDIA GPU through conda packages. A developer's tool (`make lock-sims`); the server never solves anything.
//
//     lock-sims [--solver PATH] [--platform linux-64|osx-arm64|win-64] ENGINE...
//
// Without a platform each engine gets the locks of all it lists. Each lock is solved for a stated oldest computer,
// never for the one this runs on: an x86-64-v3 processor or an Apple M1, the oldest glibc or macOS that solves, no
// particular kernel, and no GPU, or the oldest CUDA driver that solves. The solver is micromamba
// (or what takes its arguments and prints its JSON); it reads package indexes and downloads no package. PyPI wheels are
// the pinned ones, taken from PyPI's JSON API; what they require must already be in the engine's conda specs.
#include "base/base.h"
#include "base/json.h"
#include "base/os.h"
#include "net/net.h"
#include "sims/sims.h"

#define SOLVE_TIMEOUT_MS (20 * 60 * 1000)
#define MAX_ANSWER ((size_t)64 * 1024 * 1024)

typedef struct Platform {
    const char *name, *archspec;
    const char *virtual;   // the package that stands for the system's version, which `oldest` lists, the oldest first
    const char *oldest[5];
    const char *variable;  // how the solver is told
} Platform;
static const Platform PLATFORMS[] = {
    // 2.28 is what RHEL 8 and Debian 10 ship.
    {"linux-64", "x86_64_v3", "__glibc", {"2.28", "2.34", "2.35", "2.39"}, "CONDA_OVERRIDE_GLIBC"},
    {"osx-arm64", "m1", "__osx", {"11.0", "12.0", "13.0", "14.0"}, "CONDA_OVERRIDE_OSX"},
    {"win-64", "x86_64_v3", "__win", {"10"}, "CONDA_OVERRIDE_WIN"},
};
static const char *const CUDA[] = {"11.8", "12.0", "12.1", "12.2", "12.3", "12.4",
                                   "12.5", "12.6", "12.8", "12.9", "13.0", "13.1"};

// The engines with a second lock for NVIDIA GPUs, each with what makes a solution the CUDA one. Every engine that uses
// a GPU through conda packages must be here; what comes from PyPI brings CUDA in its wheel.
static const struct {
    const char *engine, *spec;
} CUDA_BUILDS[] = {{"genesis", "pytorch * cuda*"}, {"warp", "warp-lang * cuda*"}},
  // Where solvers break a tie between builds differently and one choice costs users: the MPI Code_Aster is heavier and
  // needs AVX2.
    VARIANTS[] = {{"code-aster", "code-aster * *nompi*"}}; // on Linux; elsewhere there is one build

typedef struct Target {
    const Platform *on;
    const char *system, *cuda; // the version of glibc, macOS or Windows; "" for a computer without an NVIDIA GPU
} Target;

static Str scratch; // the solver's home, root and cache: set once in main, removed however the program ends

static void remove_scratch(void) {
    Arena *a = arena_new();
    Err err = {};
    if (!remove_tree(a, scratch, &err)) fprintf(stderr, "lock-sims: %.*s\n", STR_ARG(err.msg));
    arena_free(a);
}

[[noreturn]] static void fatal(Str engine, Str what) {
    fprintf(stderr, "lock-sims: %.*s: %.*s\n", STR_ARG(engine), STR_ARG(what));
    exit(1);
}

// ---- the solver -----------------------------------------------------------------------------------------------------

// Nothing of the developer's own conda setup is read or written, and the target's virtual packages replace this
// computer's.
static StrMap solver_env(Arena *a, Target target) {
    StrMap env = {};
    strmap_set(a, &env, S("HOME"), scratch);
    static const char *const below[][2] = {
        {"MAMBA_ROOT_PREFIX", "root"}, {"CONDA_PKGS_DIRS", "pkgs"}, {"XDG_CACHE_HOME", "cache"}};
    for (size_t i = 0; i < COUNT_OF(below); i++)
        strmap_set(a, &env, str_from(below[i][0]), path_join(a, scratch, str_from(below[i][1])));
    static const char *const kept[] = {"PATH", "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY", "https_proxy", "SSL_CERT_FILE"};
    for (size_t i = 0; i < COUNT_OF(kept); i++)
        if (str_is_some(env_get(kept[i]))) strmap_set(a, &env, str_from(kept[i]), env_get(kept[i]));
    strmap_set(a, &env, S("MAMBA_ADD_PIP_AS_PYTHON_DEPENDENCY"), S("false")); // as conda-forge declares python
    strmap_set(a, &env, str_from(target.on->variable), str_from(target.system));
    strmap_set(a, &env, S("CONDA_OVERRIDE_LINUX"), S("0"));
    strmap_set(a, &env, S("CONDA_OVERRIDE_ARCHSPEC"), str_from(target.on->archspec));
    strmap_set(a, &env, S("CONDA_OVERRIDE_CUDA"), str_from(target.cuda)); // empty: there is no __cuda
    return env;
}

// The packages to link, in the solver's order; null when there is no solution, with `why`.
static const Json *solve(Arena *a, Str solver, const Simulator *e, Target target, const char *extra, Str *why) {
    StrMap env = solver_env(a, target);
    ProcSpec spec = {
        .env = &env, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true, .die_with_parent = true};
    static const char *const fixed[] = {"create",
                                        "--dry-run",
                                        "--json",
                                        "--no-rc",
                                        "--yes",
                                        "--override-channels",
                                        "--channel-priority",
                                        "strict",
                                        "--name",
                                        "lock"};
    list_push(a, &spec.argv, solver);
    for (size_t i = 0; i < COUNT_OF(fixed); i++) list_push(a, &spec.argv, str_from(fixed[i]));
    list_push(a, &spec.argv, S("--platform"));
    list_push(a, &spec.argv, str_from(target.on->name));
    list_for(Str, channel, &e->channels) {
        list_push(a, &spec.argv, S("--channel"));
        list_push(a, &spec.argv, *channel);
    }
    list_for(Str, s, &e->specs) list_push(a, &spec.argv, *s);
    if (extra) list_push(a, &spec.argv, str_from(extra));

    ProcResult r = {};
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = SOLVE_TIMEOUT_MS, .max_out = MAX_ANSWER}, &r, &err))
        fatal(e->id, str_fmt(a, "cannot run the solver `%.*s`: %.*s", STR_ARG(solver), STR_ARG(err.msg)));
    if (r.timed_out || r.out_cut) fatal(e->id, S("the solver took too long or printed too much"));
    Json *answer = NEW(a, Json);
    if (!json_parse(a, r.out, answer, &err))
        fatal(e->id, str_fmt(a, "the solver did not answer in JSON: %.*s", STR_ARG(utf8_lossy(a, r.err))));
    const Json *link = json_path(answer, "actions.LINK");
    if (r.exit_code == 0 && json_bool(json_get(answer, "success"), false) && json_len(link)) return link;
    *why = str_sub(json_text(a, answer), 0, 2000);
    return nullptr;
}

// ---- what goes into a lock ------------------------------------------------------------------------------------------

// A solver's record as repodata has it: these fields, the time in milliseconds, and the channel it came from.
static Json record_of(Arena *a, Str engine, const Json *from) {
    static const char *const keys[] = {
        "build",          "build_number", "constrains", "depends",   "license",
        "license_family", "md5",          "name",       "noarch",    "python_site_packages_path",
        "sha256",         "size",         "subdir",     "timestamp", "track_features",
        "version",        "fn",           "url"};
    Json out = json_obj();
    for (size_t i = 0; i < COUNT_OF(keys); i++) {
        const Json *v = json_get(from, keys[i]);
        if (!v || json_is(v, J_NULL) || (json_is(v, J_STR) && !v->s.len)) continue;
        if (strcmp(keys[i], "constrains") == 0 && !json_len(v)) continue;
        uint64_t time = 0;
        Json value = json_copy(a, v);
        if (strcmp(keys[i], "timestamp") == 0 && json_u64(v, &time) && time < 100000000000ull)
            value = json_from_u64(time * 1000);
        json_set(a, &out, keys[i], value);
    }
    // micromamba escapes the "!" of an epoch in a URL.
    Str url = url_decode(a, json_str(json_get(from, "url")), false), subdir = json_str(json_get(from, "subdir")),
        fn = json_str(json_get(from, "fn"));
    Str tail = str_fmt(a, "%.*s/%.*s", STR_ARG(subdir), STR_ARG(fn));
    if (!str_is_some(url) || !str_ends(url, tail) || !str_is_some(json_str(json_get(from, "sha256"))))
        fatal(engine, str_fmt(a, "the solver gave a package without url or sha256: %.*s", STR_ARG(json_text(a, from))));
    json_set(a, &out, "url", json_from_str(url));
    json_set(a, &out, "channel", json_from_str(str_sub(url, 0, url.len - tail.len)));
    return out;
}

// "2.28" as 2028, so that versions compare as numbers; -1 when it is not "major<sep>minor".
static int version_number(Str version, const char *sep) {
    Str major, minor;
    uint64_t x = 0, y = 0;
    bool read = str_cut(version, str_from(sep), &major, &minor) && str_to_u64(major, &x) && str_to_u64(minor, &y);
    return read && x < 1000 && y < 1000 ? (int)(x * 1000 + y) : -1;
}

// The glibc or macOS a platform tag asks for, as major * 1000 + minor; 0 when it asks for none, -1 for another platform.
static int tag_asks(const Platform *on, Str tag) {
    if (str_eq(tag, S("any"))) return 0;
    if (str_eq(str_from(on->name), S("win-64"))) return str_eq(tag, S("win_amd64")) ? 0 : -1;
    if (str_eq(str_from(on->name), S("osx-arm64"))) {
        bool fits = str_starts(tag, S("macosx_")) && (str_ends(tag, S("_arm64")) || str_ends(tag, S("_universal2")));
        return fits ? version_number(str_sub(tag, 7, (size_t)str_rfind_char(tag, '_')), "_") : -1;
    }
    if (!str_ends(tag, S("_x86_64")) || !str_starts(tag, S("manylinux"))) return -1;
    Str libc = str_sub(tag, 9, tag.len - 7);
    if (str_eq(libc, S("1"))) return 2005;
    if (str_eq(libc, S("2010"))) return 2012;
    if (str_eq(libc, S("2014"))) return 2017;
    return str_starts(libc, S("_")) ? version_number(str_from_pos(libc, 1), "_") : -1;
}

// How well a wheel fits CPython `cp` ("cp312") on a system: the newest version of it that the wheel was built for and
// that is old enough, or -1.
static int wheel_fit(Arena *a, const Platform *on, Str filename, Str cp, int system) {
    if (!str_ends(filename, S(".whl"))) return -1;
    StrList parts = {};
    Str rest = str_sub(filename, 0, filename.len - 4), part;
    while (str_next_split(&rest, '-', &part)) list_push(a, &parts, part);
    if (parts.len < 5) return -1;
    Str python = parts.items[parts.len - 3], abi = parts.items[parts.len - 2], tags = parts.items[parts.len - 1];
    bool runs = (str_has(python, cp) && (str_eq(abi, cp) || str_eq(abi, S("abi3")) || str_eq(abi, S("none")))) ||
                (str_has(python, S("py3")) && str_eq(abi, S("none")));
    int best = -1;
    Str tag;
    while (runs && str_next_split(&tags, '.', &tag)) {
        int asks = tag_asks(on, tag);
        if (asks >= 0 && asks <= system && asks > best) best = asks;
    }
    return best;
}

// "Flask_SQLAlchemy >=2" -> "flask-sqlalchemy"
static Str package_name(Arena *a, Str requirement) {
    size_t n = 0;
    while (n < requirement.len && !strchr(" <>=!~;[(", requirement.ptr[n])) n++;
    char *name = str_c(a, str_lower(a, str_sub(requirement, 0, n)));
    for (char *c = name; *c; c++)
        if (*c == '_' || *c == '.') *c = '-';
    return str_from(name);
}

// The wheel of "name ==version". `packages` are the lock's conda records: they must cover what the wheel requires.
static Json wheel_of(Arena *a, HttpClient *client, Str engine, Str pin, const Json *packages, Target target) {
    Str name, version, python = STR_NONE;
    if (!str_cut(pin, S("=="), &name, &version))
        fatal(engine, str_fmt(a, "pin `%.*s` as \"name ==version\"", STR_ARG(pin)));
    name = str_trim(name), version = str_trim(version);
    StrList have = {};
    for (size_t i = 0; i < json_len(packages); i++) {
        const Json *p = json_at(packages, i);
        list_push(a, &have, package_name(a, json_str(json_get(p, "name"))));
        if (str_eq(json_str(json_get(p, "name")), S("python"))) python = json_str(json_get(p, "version"));
    }
    Str major, rest, minor;
    if (!str_cut(python, S("."), &major, &rest)) fatal(engine, S("an engine with `pypi` needs python in its specs"));
    str_cut(rest, S("."), &minor, &rest);
    Str cp = str_fmt(a, "cp%.*s%.*s", STR_ARG(major), STR_ARG(minor));

    HttpCall call = {.url = str_fmt(a, "https://pypi.org/pypi/%.*s/%.*s/json", STR_ARG(name), STR_ARG(version)),
                     .timeout_ms = 60000,
                     .max_redirects = 5};
    HttpReply reply = {};
    Err err = {};
    Json release;
    if (!http_call(a, client, &call, &reply, &err) || reply.status != 200 || !json_parse(a, reply.body, &release, &err))
        fatal(engine, str_fmt(a, "%.*s: %.*s (HTTP %d)", STR_ARG(call.url), STR_ARG(err.msg), reply.status));
    const Json *requires = json_path(&release, "info.requires_dist");
    for (size_t i = 0; i < json_len(requires); i++) {
        Str requirement = json_str(json_at(requires, i));
        // One with a marker is for another platform or an extra.
        if (str_find_char(requirement, ';') < 0 && !strlist_has(&have, package_name(a, requirement)))
            fatal(engine, str_fmt(a, "%.*s requires `%.*s`: add it to the specs", STR_ARG(name), STR_ARG(requirement)));
    }

    // Windows' "10" has no minor version, and its tags ask for none.
    int wanted = MAX(0, version_number(str_from(target.system), ".")), best = -1;
    const Json *files = json_get(&release, "urls"), *chosen = nullptr;
    for (size_t i = 0; i < json_len(files); i++) {
        const Json *f = json_at(files, i);
        int fit = wheel_fit(a, target.on, json_str(json_get(f, "filename")), cp, wanted);
        if (fit > best && !json_bool(json_get(f, "yanked"), false)) best = fit, chosen = f;
    }
    if (!chosen)
        fatal(engine, str_fmt(a, "PyPI has no wheel of %.*s for %.*s on %s with %s %s", STR_ARG(pin), STR_ARG(cp),
                              target.on->name, target.on->virtual, target.system));
    Json out = json_obj();
    json_set(a, &out, "name", json_from_str(name));
    json_set(a, &out, "version", json_from_str(version));
    json_set(a, &out, "filename", json_copy(a, json_get(chosen, "filename")));
    json_set(a, &out, "url", json_copy(a, json_get(chosen, "url")));
    json_set(a, &out, "sha256", json_from_str(json_str(json_path(chosen, "digests.sha256"))));
    json_set(a, &out, "size", json_copy(a, json_get(chosen, "size")));
    return out;
}

// ---- writing --------------------------------------------------------------------------------------------------------

static Json strings(Arena *a, const StrList *list) {
    Json out = json_arr();
    list_for(Str, s, list) json_push(a, &out, json_from_str(*s));
    return out;
}

// One item per line, so that a changed package shows as a changed line.
static void lines(Arena *a, Buf *out, const char *key, const Json *items) {
    buf_fmt(out, ",\n  \"%s\": [\n", key);
    for (size_t i = 0; i < json_len(items); i++) {
        buf_str(out, S("    "));
        buf_str(out, json_text(a, json_at(items, i)));
        buf_str(out, i + 1 < json_len(items) ? S(",\n") : S("\n"));
    }
    buf_str(out, S("  ]"));
}

static Str lock_path(Arena *a, const Simulator *e, const Platform *on, bool cuda) {
    return str_fmt(a, "%s/src/sims/locks/%s/%.*s%s.json", PHYSICAL_ROOT, on->name, STR_ARG(e->id),
                   cuda ? ".cuda" : "");
}

static void write_lock(Arena *a, const Simulator *e, Target target, const Json *link) {
    bool cuda = *target.cuda;
    Json packages = json_arr(), wheels = json_arr();
    uint64_t bytes = 0, size = 0;
    for (size_t i = 0; i < json_len(link); i++) {
        Json record = record_of(a, e->id, json_at(link, i));
        if (json_u64(json_get(&record, "size"), &size)) bytes += size;
        json_push(a, &packages, record);
    }
    HttpClient *client = http_client_new();
    list_for(Str, pin, &e->pypi) {
        Json wheel = wheel_of(a, client, e->id, *pin, &packages, target);
        if (json_u64(json_get(&wheel, "size"), &size)) bytes += size;
        json_push(a, &wheels, wheel);
    }
    http_client_free(client);

    Json virtuals = json_arr();
    bool linux_ = strcmp(target.on->virtual, "__glibc") == 0, windows = strcmp(target.on->virtual, "__win") == 0;
    const char *assumed[][3] = {{windows ? nullptr : "__unix", "0", "0"},
                                {linux_ ? "__linux" : nullptr, "0", "0"},
                                {target.on->virtual, target.system, "0"},
                                {"__archspec", "1", target.on->archspec},
                                {cuda ? "__cuda" : nullptr, target.cuda, "0"}};
    for (size_t i = 0; i < COUNT_OF(assumed); i++) {
        if (!assumed[i][0]) continue;
        Json v = json_obj();
        json_set(a, &v, "name", json_lit(assumed[i][0]));
        json_set(a, &v, "version", json_lit(assumed[i][1]));
        json_set(a, &v, "build", json_lit(assumed[i][2]));
        json_push(a, &virtuals, v);
    }
    Json id = json_from_str(e->id), specs = strings(a, &e->specs), pypi = strings(a, &e->pypi),
         now = json_from_str(time_rfc3339(a, now_ms(), false));
    Buf out = {};
    buf_fmt(&out, "{\n  \"id\": %s", str_c(a, json_text(a, &id)));
    buf_fmt(&out, ",\n  \"specs\": %s", str_c(a, json_text(a, &specs)));
    buf_fmt(&out, ",\n  \"pypi\": %s", str_c(a, json_text(a, &pypi)));
    buf_fmt(&out, ",\n  \"resolved_at\": %s", str_c(a, json_text(a, &now)));
    buf_fmt(&out, ",\n  \"virtual_packages\": %s", str_c(a, json_text(a, &virtuals)));
    lines(a, &out, "packages", &packages);
    if (json_len(&wheels)) lines(a, &out, "wheels", &wheels);
    buf_str(&out, S("\n}\n"));
    Str path = lock_path(a, e, target.on, cuda);
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0755, &err) || !file_write_atomic(a, path, buf_view(&out), 0644, &err))
        fatal(e->id, err.msg);
    printf("%s/%.*s%s: %zu packages, %s %s%s%s, %llu MB\n", target.on->name, STR_ARG(e->id), cuda ? ".cuda" : "",
           json_len(&packages) + json_len(&wheels), target.on->virtual, target.system, cuda ? ", cuda " : "", target.cuda,
           (unsigned long long)((bytes + 999999) / 1000000));
    buf_free(&out);
}

// ---- one engine -----------------------------------------------------------------------------------------------------

// The oldest system it solves for; none sets `why`.
static const Json *solve_oldest(Arena *a, Str solver, const Simulator *e, Target *target, const char *extra, Str *why) {
    for (size_t i = 0; i < COUNT_OF(target->on->oldest) && target->on->oldest[i]; i++) {
        target->system = target->on->oldest[i];
        const Json *link = solve(a, solver, e, *target, extra, why);
        if (link) return link;
    }
    return nullptr;
}

static void lock_platform(Arena *a, Str solver, const Simulator *e, const Platform *on, const char *cuda_build) {
    const char *variant = nullptr;
    for (size_t i = 0; i < COUNT_OF(VARIANTS); i++)
        if (str_eq(e->id, str_from(VARIANTS[i].engine)) && on == &PLATFORMS[0]) variant = VARIANTS[i].spec;
    if (strcmp(on->virtual, "__osx") == 0) cuda_build = nullptr;

    Str why = S("");
    Target target = {.on = on, .cuda = ""};
    const Json *link = solve_oldest(a, solver, e, &target, variant, &why);
    if (!link)
        fatal(e->id, str_fmt(a, "no solution for %s without a GPU; the solver's last answer: %.*s", on->name,
                             STR_ARG(why)));
    write_lock(a, e, target, link);

    link = nullptr;
    for (size_t c = 0; cuda_build && !link && c < COUNT_OF(CUDA); c++) {
        target.cuda = CUDA[c];
        link = solve_oldest(a, solver, e, &target, cuda_build, &why);
    }
    if (link)
        write_lock(a, e, target, link);
    else if (cuda_build)
        fatal(e->id, str_fmt(a, "no CUDA solution for %s; the solver's last answer: %.*s", on->name, STR_ARG(why)));
    else
        remove(str_c(a, lock_path(a, e, on, true)));
}

static void lock_engine(Str solver, Str only, Str id) {
    Arena *a = arena_new();
    Str file = str_fmt(a, "%.*s.toml", STR_ARG(id)), text;
    Err err = {};
    if (!file_read(a, path_join(a, path_join(a, S(PHYSICAL_ROOT), S("sims")), file), 1 << 20, &text, &err))
        fatal(id, err.msg);
    Catalog catalog;
    if (!catalog_from(a, &(StrPair){file, text}, 1, &catalog, &err)) fatal(id, err.msg);
    const Simulator *e = &catalog.entries.items[0];
    const char *cuda_build = nullptr;
    for (size_t i = 0; i < COUNT_OF(CUDA_BUILDS); i++)
        if (str_eq(e->id, str_from(CUDA_BUILDS[i].engine))) cuda_build = CUDA_BUILDS[i].spec;
    if (!cuda_build != (e->gpu == GPU_NONE || e->pypi.len))
        fatal(id, S("say in CUDA_BUILDS (dev/lock_sims.c) what its CUDA solution must hold"));

    size_t locked = 0;
    for (size_t i = 0; i < COUNT_OF(PLATFORMS); i++) {
        Str name = str_from(PLATFORMS[i].name);
        if (!strlist_has(&e->platforms, name) || (str_is_some(only) && !str_eq(only, name))) continue;
        lock_platform(a, solver, e, &PLATFORMS[i], cuda_build);
        locked++;
    }
    if (!locked) fatal(id, S("its `platforms` hold none that was asked for"));
    arena_free(a);
}

int main(int argc, char **argv) {
    Str solver = S("micromamba"), only = STR_NONE;
    int first = 1;
    for (; first + 1 < argc && argv[first][0] == '-'; first += 2) {
        if (strcmp(argv[first], "--solver") == 0)
            solver = str_from(argv[first + 1]);
        else if (strcmp(argv[first], "--platform") == 0)
            only = str_from(argv[first + 1]);
        else
            break;
    }
    if (first >= argc || argv[first][0] == '-') {
        fprintf(stderr, "usage: lock-sims [--solver PATH] [--platform PLATFORM] ENGINE...\n");
        return 2;
    }
    static Arena *kept; // holds `scratch` until the exit handler has used it
    kept = arena_new();
    scratch = temp_dir(kept, "physical-lock-");
    atexit(remove_scratch);
    for (int i = first; i < argc; i++) lock_engine(solver, only, str_from(argv[i]));
    return 0;
}
