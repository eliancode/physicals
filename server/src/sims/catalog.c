// The catalog: one TOML file per simulator in server/sims/, embedded, so the server and the command line always agree
// on what can be installed.
#include "base/text.h"
#include "sims/internal.h"

#define MAX_NOTES_CHARS 1500
#define MAX_HOW_CHARS 400
#define MAX_SUMMARY_CHARS 120

const char *const SIM_DOMAINS[] = {"fea", "thermal", "cfd", "motion", "softbody", "meshing", "results", nullptr};
const char *const SIM_RESULT_FORMATS[] = {"frd", "vtu", "vtp", "vtk", "pvd", "series", "json", "csv", nullptr};

// A new simulator is a new file in sims/ and two lines here.
static const char calculix[] = {
#embed "../../sims/calculix.toml"
};
static const char chrono_[] = {
#embed "../../sims/chrono.toml"
};
static const char code_aster[] = {
#embed "../../sims/code-aster.toml"
};
static const char elmer[] = {
#embed "../../sims/elmer.toml"
};
static const char fenicsx[] = {
#embed "../../sims/fenicsx.toml"
};
static const char genesis[] = {
#embed "../../sims/genesis.toml"
};
static const char gmsh[] = {
#embed "../../sims/gmsh.toml"
};
static const char meshio[] = {
#embed "../../sims/meshio.toml"
};
static const char mujoco[] = {
#embed "../../sims/mujoco.toml"
};
static const char openfoam[] = {
#embed "../../sims/openfoam.toml"
};
static const char pybullet[] = {
#embed "../../sims/pybullet.toml"
};
static const char pyvista[] = {
#embed "../../sims/pyvista.toml"
};
static const char scikit_fem[] = {
#embed "../../sims/scikit-fem.toml"
};
static const char sfepy[] = {
#embed "../../sims/sfepy.toml"
};
static const char su2[] = {
#embed "../../sims/su2.toml"
};
static const char taichi[] = {
#embed "../../sims/taichi.toml"
};
static const char warp[] = {
#embed "../../sims/warp.toml"
};

#define ENTRY(name, array)                                                                                             \
    {                                                                                                                  \
        S(name), { array, sizeof(array) }                                                                              \
    }

bool catalog_builtin(Arena *a, Catalog *out, Err *err) {
    static const StrPair files[] = {
        ENTRY("calculix.toml", calculix),
        ENTRY("chrono.toml", chrono_),
        ENTRY("code-aster.toml", code_aster),
        ENTRY("elmer.toml", elmer),
        ENTRY("fenicsx.toml", fenicsx),
        ENTRY("genesis.toml", genesis),
        ENTRY("gmsh.toml", gmsh),
        ENTRY("meshio.toml", meshio),
        ENTRY("mujoco.toml", mujoco),
        ENTRY("openfoam.toml", openfoam),
        ENTRY("pybullet.toml", pybullet),
        ENTRY("pyvista.toml", pyvista),
        ENTRY("scikit-fem.toml", scikit_fem),
        ENTRY("sfepy.toml", sfepy),
        ENTRY("su2.toml", su2),
        ENTRY("taichi.toml", taichi),
        ENTRY("warp.toml", warp),
    };
    return catalog_from(a, files, COUNT_OF(files), out, err);
}

const char *host_platform(void) {
#if defined(__linux__) && defined(__x86_64__)
    return "linux-64";
#elif defined(__APPLE__) && defined(__aarch64__)
    return "osx-arm64";
#elif defined(_WIN32) && defined(__x86_64__)
    return "win-64";
#else
    return nullptr;
#endif
}

bool sim_available(const Simulator *s) {
    const char *platform = host_platform();
    return platform && strlist_has(&s->platforms, str_from(platform));
}

Str sims_elsewhere(Arena *a, const Catalog *c) {
    StrList ids = {};
    list_for(Simulator, s, &c->entries) if (!sim_available(s)) list_push(a, &ids, s->id);
    if (!ids.len) return S("");
    const char *platform = host_platform();
    Str list = str_join(a, ids.items, ids.len, S(", "));
    return str_fmt(a, "Not available for this computer (%s): %.*s.", platform ? platform : "unknown", STR_ARG(list));
}

// ---- validation -----------------------------------------------------------------------------------------------------

[[gnu::format(printf, 3, 4)]] static void problem(Arena *a, StrList *out, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    list_push(a, out, str_vfmt(a, fmt, args));
    va_end(args);
}

static bool one_of(const char *const *names, Str s) {
    for (; *names; names++)
        if (str_eq(str_from(*names), s)) return true;
    return false;
}

static Str listed(Arena *a, const char *const *names) {
    StrList all = {};
    for (; *names; names++) list_push(a, &all, str_from(*names));
    return str_join(a, all.items, all.len, S(", "));
}

static bool valid_id(Str id) {
    for (size_t i = 0; i < id.len; i++) {
        char c = id.ptr[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return id.len > 0;
}

// Whether a requirement has `== <version>`.
static bool pins(Str requirement, Str version) {
    Str name, pinned;
    return str_cut(requirement, S("=="), &name, &pinned) && str_eq(str_trim(pinned), version);
}

static void source_problems(Arena *a, const Simulator *s, StrList *out) {
    const SimSource *source = s->source;
    if (s->pypi.len) problem(a, out, "an entry builds from `source` or installs from `pypi`, not both");
    bool kind_ok =
        str_ends(source->url, S(".tar.gz")) || str_ends(source->url, S(".tgz")) || str_ends(source->url, S(".zip"));
    if (!str_starts(source->url, S("https://")) || !str_has(source->url, s->version) || !kind_ok)
        problem(a, out, "the source url must be https, end in .tar.gz, .tgz or .zip, and contain the version `%.*s`",
                STR_ARG(s->version));
    bool hex = source->sha256.len == 64;
    for (size_t i = 0; i < source->sha256.len && hex; i++) {
        char c = source->sha256.ptr[i];
        hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    }
    if (!hex) problem(a, out, "the source `sha256` must be 64 lowercase hex characters");
    bool empty = source->build.len == 0;
    list_for(StrList, command, &source->build) empty |= command->len == 0;
    if (empty) problem(a, out, "the source `build` needs at least one non-empty command");
}

void simulator_problems(Arena *a, Str file, const Simulator *s, StrList *out) {
    if (!str_eq(file, str_fmt(a, "%.*s.toml", STR_ARG(s->id))))
        problem(a, out, "the id `%.*s` must match the file name `%.*s`", STR_ARG(s->id), STR_ARG(file));
    if (!valid_id(s->id)) problem(a, out, "the id `%.*s` must match ^[a-z0-9-]+$", STR_ARG(s->id));
    if (!s->specs.len) problem(a, out, "`specs` must not be empty");
    // The engine itself is the first PyPI requirement, the source archive, or the first conda spec.
    if (s->source) {
        source_problems(a, s, out);
    } else if (s->pypi.len) {
        if (!pins(s->pypi.items[0], s->version))
            problem(a, out, "the first PyPI requirement `%.*s` must pin the version with `== %.*s`",
                    STR_ARG(s->pypi.items[0]), STR_ARG(s->version));
    } else if (s->specs.len && !pins(s->specs.items[0], s->version)) {
        problem(a, out, "the first spec `%.*s` must pin the version with `== %.*s`", STR_ARG(s->specs.items[0]),
                STR_ARG(s->version));
    }
    list_for(Str, req, &s->pypi) if (!str_has(*req, S("==")))
        problem(a, out, "the PyPI requirement `%.*s` must pin a version with `==`", STR_ARG(*req));
    list_for(Str, d, &s->domains) {
        if (one_of(SIM_DOMAINS, *d)) continue;
        Str all = listed(a, SIM_DOMAINS);
        problem(a, out, "the domain `%.*s` is not one of %.*s", STR_ARG(*d), STR_ARG(all));
    }
    if (!s->domains.len) problem(a, out, "`domains` must not be empty");
    list_for(Str, f, &s->results.formats) {
        if (one_of(SIM_RESULT_FORMATS, *f)) continue;
        Str all = listed(a, SIM_RESULT_FORMATS);
        problem(a, out, "the result format `%.*s` is not one of %.*s", STR_ARG(*f), STR_ARG(all));
    }
    Str how = str_trim(s->results.how);
    if (!how.len || utf8_count(how) > MAX_HOW_CHARS) problem(a, out, "`results.how` must be 1 to 400 characters");
    if (!(s->programs.len == 1 && str_eq(s->programs.items[0], S("*")))) {
        if (!s->programs.len) problem(a, out, "`programs` must not be empty");
        if (!strlist_has(&s->programs, s->check.program))
            problem(a, out, "the check program `%.*s` must be one of `programs`", STR_ARG(s->check.program));
    }
    if (!strlist_has(&s->platforms, S("linux-64"))) problem(a, out, "`platforms` must contain \"linux-64\"");
    if (!s->channels.len) problem(a, out, "`channels` must not be empty");
    Str notes = str_trim(s->usage.notes);
    if (!notes.len)
        problem(a, out, "`usage.notes` must not be empty");
    else if (utf8_count(notes) >= MAX_NOTES_CHARS)
        problem(a, out, "`usage.notes` must be under %d characters", MAX_NOTES_CHARS);
    if (str_find_char(s->summary, '\n') >= 0 || utf8_count(s->summary) >= MAX_SUMMARY_CHARS)
        problem(a, out, "`summary` must be one line under 120 characters");
}

// ---- reading --------------------------------------------------------------------------------------------------------

static bool refused(Arena *a, Err *err, Str file, const char *what, Str detail) {
    Str parts[] = {S("`"), file, str_from(what), detail};
    return err_catalog(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
}

bool catalog_from(Arena *a, const StrPair *files, size_t count, Catalog *out, Err *err) {
    *out = (Catalog){};
    for (size_t i = 0; i < count; i++) {
        Str file = files[i].key;
        Json tree;
        Simulator s = {};
        Err why = {};
        if (!toml_parse(a, files[i].value, &tree, &why) || !type_read(a, &T_SIMULATOR, &tree, &s, &why))
            return refused(a, err, file, "` does not parse: ", why.msg);
        StrList problems = {};
        simulator_problems(a, file, &s, &problems);
        if (problems.len)
            return refused(a, err, file, "` is not valid: ", str_join(a, problems.items, problems.len, S("; ")));
        // Sorted by id.
        size_t at = 0;
        while (at < out->entries.len && str_cmp(out->entries.items[at].id, s.id) < 0) at++;
        if (at < out->entries.len && str_eq(out->entries.items[at].id, s.id)) {
            Str parts[] = {S("the id in `"), file, S("` is used twice")};
            return err_catalog(a, err, str_join(a, parts, COUNT_OF(parts), S("")));
        }
        list_push(a, &out->entries, s);
        memmove(&out->entries.items[at + 1], &out->entries.items[at], (out->entries.len - 1 - at) * sizeof s);
        out->entries.items[at] = s;
    }
    return true;
}

const Simulator *catalog_get(const Catalog *c, Str id) {
    list_for(Simulator, s, &c->entries) if (str_eq(s->id, id)) return s;
    return nullptr;
}

const Simulator *catalog_require(Arena *a, const Catalog *c, Str id, Err *err) {
    const Simulator *s = catalog_get(c, id);
    if (!s) err_unknown_simulator(a, err, id, c);
    return s;
}

bool simulator_allows(const Simulator *s, Str program) {
    list_for(Str, p, &s->programs) if (str_eq(*p, S("*")) || str_eq(*p, program)) return true;
    return false;
}
