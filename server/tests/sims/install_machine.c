// The lockfiles of every platform, versions, and the check that a machine can run a lock.
#include "_install_support.h"

static const char *const PLATFORMS[] = {"linux-64", "osx-arm64", "win-64"};

// The lockfile of a platform in the source; the program holds those of its own.
static Str lock_file(Arena *a, const char *platform, Str id, bool cuda) {
    Str text, path = str_fmt(a, "%s/src/sims/locks/%s/%.*s%s.json", PHYSICAL_ROOT, platform, STR_ARG(id),
                             cuda ? ".cuda" : "");
    return file_read(a, path, SIZE_MAX, &text, nullptr) ? text : STR_NONE;
}

#ifdef __linux__
static bool one_of(Str id, const char *first, const char *second) {
    return str_eq(id, str_from(first)) || str_eq(id, str_from(second));
}
#endif

// Whether all of `text` fits `pattern`, in which `*` is anything.
static bool fits(Str pattern, Str text) {
    if (!pattern.len) return !text.len;
    if (pattern.ptr[0] != '*')
        return text.len && pattern.ptr[0] == text.ptr[0] && fits(str_from_pos(pattern, 1), str_from_pos(text, 1));
    for (size_t i = 0; i <= text.len; i++)
        if (fits(str_from_pos(pattern, 1), str_from_pos(text, i))) return true;
    return false;
}

static Machine machine(const char *glibc, int cpu_level, const char *cuda) {
    return (Machine){.glibc = str_from(glibc),
                     .kernel = S("5.4.0"),
                     .cuda = cuda ? str_from(cuda) : STR_NONE,
                     .cpu_level = cpu_level};
}

static bool asks_for_cuda(const Lockfile *l) {
    list_for(Package, p, &l->packages) list_for(Str, spec, &p->depends) if (str_starts(*spec, S("__cuda"))) return true;
    return false;
}

static void same_list(const StrList *got, const StrList *want) {
    CHECK_INT(got->len, want->len);
    for (size_t i = 0; i < MIN(got->len, want->len); i++) CHECK_STR(got->items[i], want->items[i]);
}

// "name", "name version", "name version build" or "name ==version=build", held against the packages of a lock. A
// package that is not there satisfies a constraint, and no dependency.
static bool satisfied(const Lockfile *l, const Index *by_name, Str spec, bool required) {
    Str fields[3] = {STR_NONE, STR_NONE, STR_NONE};
    size_t n = 0;
    for (size_t at = 0; at < spec.len && n < 3;) {
        while (at < spec.len && spec.ptr[at] == ' ') at++;
        size_t end = at;
        while (end < spec.len && spec.ptr[end] != ' ') end++;
        if (end > at) fields[n++] = str_sub(spec, at, end);
        at = end;
    }
    size_t i;
    if (!index_get(by_name, fields[0], &i)) return !required;
    Str version = fields[1], build = fields[2];
    if (str_is_some(version) && str_starts(version, S("="))) { // also "=version=build" and "==version=build"
        size_t skip = str_starts(version, S("==")) ? 2 : 1;
        ptrdiff_t next = str_find_char(str_from_pos(version, skip), '=');
        if (next >= 0) {
            build = str_from_pos(version, skip + (size_t)next + 1);
            version = str_sub(version, 0, skip + (size_t)next);
        }
    }
    const Package *p = &l->packages.items[i];
    if (str_is_some(version) && !version_matches(p->version, version)) return false;
    return !str_is_some(build) || fits(build, p->build);
}

static void check_closed(Arena *a, const Lockfile *l) {
    Index *by_name = index_new(a, l->packages.len);
    for (size_t i = 0; i < l->packages.len; i++) index_put(by_name, l->packages.items[i].name, i);
    list_for(Str, spec, &l->specs) {
        test_checks++;
        if (!satisfied(l, by_name, *spec, true)) CHECK_FAILED("the spec `%.*s` is not met", STR_ARG(*spec));
    }
    list_for(Package, p, &l->packages) {
        list_for(Str, spec, &p->depends) {
            if (str_starts(*spec, S("__"))) continue;
            test_checks++;
            if (!satisfied(l, by_name, *spec, true))
                CHECK_FAILED("%.*s needs `%.*s`, which the lock does not hold", STR_ARG(p->name), STR_ARG(*spec));
        }
        list_for(Str, spec, &p->constrains) {
            if (str_starts(*spec, S("__"))) continue;
            test_checks++;
            if (!satisfied(l, by_name, *spec, false))
                CHECK_FAILED("%.*s excludes what the lock holds: `%.*s`", STR_ARG(p->name), STR_ARG(*spec));
        }
    }
}

// The oldest computer a lock says it was solved for. Only that is recorded: nothing about the computer that solved.
static Machine assumed_by(Arena *a, Str text, const char *platform, bool cuda) {
    Json root;
    Err err = {};
    if (!json_parse(a, text, &root, &err)) die("lock: %.*s", STR_ARG(err.msg));
    const Json *list = json_get(&root, "virtual_packages");
    Machine m = {};
    bool on_linux = strcmp(platform, "linux-64") == 0, on_windows = strcmp(platform, "win-64") == 0;
    CHECK_INT(json_len(list), (on_linux ? 4 : on_windows ? 2 : 3) + cuda);
    for (size_t i = 0; i < json_len(list); i++) {
        Str name = json_str(json_get(json_at(list, i), "name"));
        Str version = json_str(json_get(json_at(list, i), "version"));
        Str build = json_str(json_get(json_at(list, i), "build"));
        if (str_eq(name, S("__unix")) && !on_windows) {
            CHECK_STR(version, S("0"));
        } else if (str_eq(name, S("__linux")) && on_linux) {
            CHECK_STR(version, S("0")); // no kernel in particular
            m.kernel = version;
        } else if (str_eq(name, S("__glibc")) && on_linux) {
            CHECK(version_compare(version, S("2.28")) >= 0 && version_compare(version, S("2.39")) <= 0);
            m.glibc = version;
        } else if (str_eq(name, S("__osx")) && !on_linux && !on_windows) {
            CHECK(version_compare(version, S("11.0")) >= 0 && version_compare(version, S("13.0")) <= 0);
            m.macos = version;
        } else if (str_eq(name, S("__win")) && on_windows) {
            CHECK_STR(version, S("10"));
            m.windows = version;
        } else if (str_eq(name, S("__archspec"))) {
            CHECK_STR(build, on_linux || on_windows ? S("x86_64_v3") : S("m1"));
            m.cpu_level = on_linux || on_windows ? 3 : 0;
        } else if (str_eq(name, S("__cuda"))) {
            CHECK(cuda);
            m.cuda = version;
        } else {
            CHECK_FAILED("a lock assumes `%.*s`", STR_ARG(name));
        }
    }
    return m;
}

static void check_lock(Arena *a, const Simulator *e, const char *platform, Str text, bool cuda) {
    Lockfile l;
    Err err = {};
    test_checks++;
    if (!lockfile_parse(a, text, &l, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return;
    }
    CHECK_STR(l.id, e->id);
    same_list(&l.specs, &e->specs);
    same_list(&l.pypi, &e->pypi);
    CHECK(l.wheels.len >= l.pypi.len);
    CHECK_INT(asks_for_cuda(&l), cuda);
    list_for(Package, p, &l.packages) CHECK(str_eq(p->subdir, str_from(platform)) || str_eq(p->subdir, S("noarch")));
    check_closed(a, &l);
    Machine m = assumed_by(a, text, platform, cuda);
    test_checks++;
    if (!lockfile_check_machine(a, &l, &m, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
}

// A simulator has a lock for each platform its entry lists, and for no other.
TEST(locks) {
    Arena *a = arena_new();
    Err err = {};
    Catalog catalog;
    REQUIRE(catalog_builtin(a, &catalog, &err));
    list_for(Simulator, e, &catalog.entries) {
        for (size_t p = 0; p < COUNT_OF(PLATFORMS); p++) {
            for (int cuda = 0; cuda < 2; cuda++) {
                const char *platform = PLATFORMS[p];
                test_context = str_c(a, str_fmt(a, "%s %.*s%s", platform, STR_ARG(e->id), cuda ? ".cuda" : ""));
                Str text = lock_file(a, platform, e->id, cuda);
                if (!cuda) CHECK_INT(str_is_some(text), strlist_has(&e->platforms, str_from(platform)));
                if (cuda && str_is_some(text)) CHECK(strlist_has(&e->platforms, str_from(platform)));
                if (str_is_some(text)) check_lock(a, e, platform, text, cuda);
                if (strcmp(platform, host_platform()) == 0)
                    CHECK(str_eq(text, cuda ? lockfile_cuda_text(e->id) : lockfile_text(e->id)));
            }
        }
    }
    test_context = "locks";
    CHECK(str_is_some(lock_file(a, "linux-64", S("genesis"), true)));
    CHECK(str_is_some(lock_file(a, "linux-64", S("warp"), true)));
    CHECK(str_is_some(lock_file(a, "win-64", S("warp"), true)));
    CHECK(!str_is_some(lockfile_text(S("nothing"))));
    CHECK(!str_is_some(lockfile_text(S("../calculix"))));
    arena_free(a);
}

TEST(what_the_other_systems_refuse) {
    Arena *a = arena_new();
    Lockfile l;
    Err err = {};
    REQUIRE(lockfile_parse(a, lock_file(a, "osx-arm64", S("genesis"), false), &l, &err));
    CHECK(!lockfile_check_machine(a, &l, &(Machine){.macos = S("12.7.6")}, &err));
    CHECK_INT(err.kind, SIM_PLATFORM);
    CHECK_STR(err.msg, S("`genesis` needs macOS 13.0 or newer; this computer has macOS 12.7.6."));
    CHECK(lockfile_check_machine(a, &l, &(Machine){.macos = S("26.2")}, &err));
    REQUIRE(lockfile_parse(a, lock_file(a, "win-64", S("warp"), true), &l, &err));
    err = (Err){};
    CHECK(!lockfile_check_machine(a, &l, &(Machine){.windows = S("10"), .cpu_level = 3}, &err));
    CHECK_STR(err.msg, S("`warp` needs an NVIDIA GPU with its driver; this computer has none."));
    // A lock of another system than this one's.
    REQUIRE(lockfile_parse(a, lock_file(a, "linux-64", S("calculix"), false), &l, &err));
    CHECK(!lockfile_check_machine(a, &l, &(Machine){.macos = S("26.2")}, &err));
    CHECK(!lockfile_check_machine(a, &l, &(Machine){.windows = S("10"), .cpu_level = 4}, &err));
    arena_free(a);
}

#ifdef __linux__
// Four made-up computers, and the lock each of them gets for every engine.
TEST(choosing_a_variant) {
    Arena *a = arena_new();
    const Machine old_cpu = machine("2.39", 2, nullptr), no_gpu = machine("2.28", 3, nullptr),
                  gpu = machine("2.28", 3, "12.0"), old_glibc = machine("2.12", 4, "13.5");
    Catalog catalog;
    REQUIRE(catalog_builtin(a, &catalog, &(Err){}));
    list_for(Simulator, e, &catalog.entries) {
        const Str id = e->id;
        test_context = str_c(a, id);
        Lockfile l;
        Err err = {};
        if (!lockfile_select(a, id, &no_gpu, &l, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
        CHECK(!asks_for_cuda(&l));

        err = (Err){};
        if (!lockfile_select(a, id, &gpu, &l, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
        CHECK_INT(asks_for_cuda(&l), one_of(id, "genesis", "warp"));

        err = (Err){};
        bool needs_v3 = one_of(id, "openfoam", "fenicsx");
        CHECK_INT(lockfile_select(a, id, &old_cpu, &l, &err), !needs_v3);
        if (needs_v3) {
            CHECK_INT(err.kind, SIM_PLATFORM);
            CHECK_STR(err.msg, str_fmt(a,
                                       "`%.*s` needs an x86-64-v3 processor (with AVX2, as most since 2013 have); this "
                                       "computer has an x86-64-v2 one.",
                                       STR_ARG(id)));
        }

        err = (Err){};
        CHECK(!lockfile_select(a, id, &old_glibc, &l, &err));
        CHECK_INT(err.kind, SIM_PLATFORM);
        CHECK(str_starts(err.msg, str_fmt(a, "`%.*s` needs glibc 2.", STR_ARG(id))));
        CHECK(str_ends(err.msg, S(" or newer; this computer has 2.12.")));
    }
    test_context = "choosing_a_variant";

    // A driver too old for the CUDA lock, or a system too old for it, still gets the one without.
    Lockfile l;
    Err err = {};
    Machine old_driver = machine("2.28", 3, "11.4"), old_system = machine("2.17", 3, "13.5");
    CHECK(lockfile_select(a, S("genesis"), &old_driver, &l, &err) && !asks_for_cuda(&l));
    CHECK(lockfile_select(a, S("warp"), &old_driver, &l, &err) && !asks_for_cuda(&l));
    CHECK(lockfile_select(a, S("warp"), &old_system, &l, &err) && !asks_for_cuda(&l));
    // Constraints on the driver in a lock without a GPU refuse nothing.
    CHECK(lockfile_select(a, S("su2"), &old_driver, &l, &err));
    CHECK(lockfile_select(a, S("code-aster"), &old_driver, &l, &err));
    CHECK(!lockfile_select(a, S("nothing"), &gpu, &l, &err));
    CHECK_INT(err.kind, SIM_CATALOG);
    arena_free(a);
}

TEST(refusals) {
    Arena *a = arena_new();
    Lockfile l;
    Err err = {};
    Machine m = machine("2.27", 3, nullptr);
    CHECK(!lockfile_select(a, S("su2"), &m, &l, &err));
    CHECK_STR(err.msg, S("`su2` needs glibc 2.28 or newer; this computer has 2.27."));
    m = machine("2.12", 2, nullptr);
    CHECK(!lockfile_select(a, S("openfoam"), &m, &l, &err));
    CHECK_STR(err.msg, S("`openfoam` needs glibc 2.28 or newer and an x86-64-v3 processor (with AVX2, as most since "
                         "2013 have); this computer has glibc 2.12 and an x86-64-v2 one."));
    arena_free(a);
}

#endif

static bool check_one(Arena *a, const char *kind, const char *spec, Machine m, Err *err) {
    Str text = str_fmt(a,
                       "{\"id\":\"x\",\"specs\":[],\"pypi\":[],\"packages\":[{\"name\":\"p\",\"version\":\"1\","
                       "\"build\":\"0\",\"subdir\":\"linux-64\",\"url\":\"u\",\"fn\":\"p-1-0.conda\",\"sha256\":"
                       "\"%064d\",\"size\":1,\"%s\":[\"%s\"]}]}",
                       0, kind, spec);
    Lockfile l;
    *err = (Err){};
    if (!lockfile_parse(a, text, &l, err)) die("test lock: %.*s", STR_ARG(err->msg));
    return lockfile_check_machine(a, &l, &m, err);
}

TEST(virtual_specs) {
    Arena *a = arena_new();
    Err err = {};
    Machine m = machine("2.44", 4, "13.5"), bare = machine("2.44", 4, nullptr), old = machine("2.44", 2, "13.5");
    CHECK(check_one(a, "depends", "__unix", bare, &err));
    CHECK(check_one(a, "depends", "__glibc >=2.17,<3.0.a0", m, &err));
    CHECK(!check_one(a, "depends", "__glibc >=2.45", m, &err));
    CHECK(check_one(a, "depends", "__linux >=4.18", m, &err));
    CHECK(!check_one(a, "depends", "__linux >=8", m, &err));
    CHECK_STR(err.msg, S("`x` needs Linux 8 or newer; this computer has Linux 5.4.0."));
    CHECK(check_one(a, "depends", "__cuda >=12,<14", m, &err));
    CHECK(!check_one(a, "depends", "__cuda >=14", m, &err));
    CHECK_STR(err.msg, S("`x` needs an NVIDIA driver for CUDA 14 or newer; this computer has one for CUDA 13.5."));
    CHECK(!check_one(a, "depends", "__cuda", bare, &err));
    CHECK_STR(err.msg, S("`x` needs an NVIDIA GPU with its driver; this computer has none."));
    // A constraint holds only where the virtual package exists, and one on the driver only in a lock for GPUs.
    CHECK(check_one(a, "constrains", "__cuda >=12", bare, &err));
    CHECK(check_one(a, "constrains", "__cuda >=14", m, &err));
    CHECK(!check_one(a, "constrains", "__glibc >=2.45", m, &err));
    CHECK(!check_one(a, "depends", "__osx >=10", m, &err));
    CHECK(str_has(err.msg, S("`__osx >=10`")));
    CHECK(check_one(a, "constrains", "__osx >=10", m, &err));
    CHECK(check_one(a, "depends", "__archspec 1 x86_64_v3", m, &err));
    CHECK(!check_one(a, "depends", "__archspec 1 x86_64_v3", old, &err));
    CHECK(str_has(err.msg, S("x86-64-v3 processor")));
    CHECK(check_one(a, "depends", "__archspec * *", old, &err));
    CHECK(check_one(a, "depends", "__archspec=1=x86_64_v4", m, &err));
    CHECK(!check_one(a, "depends", "__archspec 1 m1", m, &err));
    arena_free(a);
}

TEST(versions) {
    // The order conda documents for its versions. A leading "=" marks one that equals the one before it.
    static const char *const ORDER[] = {"0.4",   "0.4.1.rc",   "=0.4.1.RC",  "0.4.1",    "0.5a1",     "0.5b3",
                                        "0.5C1", "0.5",        "0.9.6",      "0.960923", "1.0",       "1.1dev1",
                                        "1.1a1", "1.1.0dev1",  "=1.1.dev1",  "1.1.a1",   "1.1.0rc1",  "1.1.0",
                                        "=1.1",  "1.1.0post1", "=1.1.post1", "1.1post1", "1996.07.12"};
    int ranks[COUNT_OF(ORDER)];
    const char *texts[COUNT_OF(ORDER)];
    for (size_t i = 0, rank = 0; i < COUNT_OF(ORDER); i++) {
        bool same = ORDER[i][0] == '=';
        texts[i] = ORDER[i] + same;
        ranks[i] = (int)(same ? rank : ++rank);
    }
    for (size_t i = 0; i < COUNT_OF(ORDER); i++)
        for (size_t j = 0; j < COUNT_OF(ORDER); j++) {
            int got = version_compare(str_from(texts[i]), str_from(texts[j]));
            int want = (ranks[i] > ranks[j]) - (ranks[i] < ranks[j]);
            if ((got > 0) - (got < 0) != want) CHECK_FAILED("%s against %s: %d", texts[i], texts[j], got);
            test_checks++;
        }
    CHECK_INT(version_compare(S("1.0"), S("1")), 0);
    CHECK_INT(version_compare(S("1.0"), S("1.0.0")), 0);
    CHECK_INT(version_compare(S("007"), S("7")), 0);
    CHECK_INT(version_compare(S("1!164.3095"), S("2000.1")), 1);
    CHECK_INT(version_compare(S("1!164.3095"), S("1!165")), -1);
    CHECK_INT(version_compare(S("0!1.0"), S("1.0")), 0);
}

// The golden is what VirtualPackage::detect saw; it says something only on the machine it was made on.
TEST(virtual_packages_of_this_machine) {
    Arena *a = arena_new();
    Json golden_machine = it_golden_json(a, "sims/virtual-packages.json");
    const Json *packages = json_get(&golden_machine, "virtual_packages");
    Machine m;
    machine_detect(a, &m);
    Str kernel = STR_NONE;
    for (size_t i = 0; i < json_len(packages); i++)
        if (str_eq(json_str(json_get(json_at(packages, i), "name")), S("__linux")))
            kernel = json_str(json_get(json_at(packages, i), "version"));
    if (!str_is_some(m.kernel) || !str_eq(m.kernel, kernel)) {
        printf("skipped: another machine than the golden's\n");
        arena_free(a);
        return;
    }
    for (size_t i = 0; i < json_len(packages); i++) {
        Str name = json_str(json_get(json_at(packages, i), "name"));
        Str version = json_str(json_get(json_at(packages, i), "version"));
        if (str_eq(name, S("__glibc"))) CHECK_STR(m.glibc, version);
        if (str_eq(name, S("__cuda"))) CHECK_STR(m.cuda, version);
        if (str_eq(name, S("__cuda_arch"))) CHECK_STR(m.cuda_arch, version);
        if (str_eq(name, S("__archspec"))) CHECK_INT(m.cpu_level, 4); // zen4
    }
    arena_free(a);
}

TEST(mutated_lockfiles) {
    Arena *a = arena_new();
    Str text = lockfile_text(S("calculix"));
    Str small = str_fmt(a, "%.*s", (int)MIN(text.len, 6000), text.ptr);
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (int round = 0; round < 4000; round++) {
        Arena *scratch = arena_new();
        Str copy = str_dup(scratch, round % 2 ? text : small);
        char *bytes = (char *)copy.ptr;
        for (int change = 0; change <= round % 7; change++) {
            seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
            bytes[seed % copy.len] = "{}[]\",:.0a-/\\\0 "[(seed >> 32) % 16];
        }
        if (round % 3 == 0) copy.len = (size_t)(seed % (copy.len + 1));
        Lockfile l;
        Err err = {};
        Machine m = machine("2.44", 4, "13.5");
        if (lockfile_parse(scratch, copy, &l, &err))
            (void)lockfile_check_machine(scratch, &l, &m, &err);
        else
            CHECK(str_is_some(err.msg));
        arena_free(scratch);
    }
    arena_free(a);
}

TEST_MAIN
