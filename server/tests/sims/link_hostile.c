// Hostile packages: whatever an archive or its records name, nothing is written outside the cache and the
// environment. Each case unpacks and links packages built here, then looks at a folder beside them.
#include "_install_support.h"

#include <fcntl.h>
#include <unistd.h>

typedef struct World {
    Arena *a;
    Str dir, pkgs, env, outside, canary;
    PackageList packages;
    Err error;
    bool ok;
} World;

static World world(const char *name) {
    World w = {.a = arena_new()};
    w.dir = it_scratch(w.a, name);
    w.pkgs = path_join(w.a, w.dir, S("pkgs"));
    w.env = path_join(w.a, w.dir, S("env"));
    w.outside = path_join(w.a, w.dir, S("outside"));
    w.canary = path_join(w.a, w.outside, S("canary"));
    it_write(w.a, w.canary, S("untouched"));
    return w;
}

// Only the canary is outside, as it was, and nothing appeared beside the folders.
static void nothing_escaped(World *w) {
    Str text = S("");
    Err err = {};
    CHECK(file_read(w->a, w->canary, SIZE_MAX, &text, &err));
    CHECK_STR(text, S("untouched"));
    struct stat st;
    CHECK(stat(str_c(w->a, w->canary), &st) == 0 && st.st_nlink == 1);
    StrList names = {};
    CHECK(list_dir(w->a, w->outside, &names, &err));
    CHECK_INT(names.len, 1);
    names = (StrList){};
    CHECK(list_dir(w->a, w->dir, &names, &err));
    list_for(Str, n, &names)
        CHECK(str_eq(*n, S("pkgs")) || str_eq(*n, S("env")) || str_eq(*n, S("outside")) || str_eq(*n, S("served")));
}

static Str conda(Arena *a, const ItFile *files, size_t count, const ItFile *info, size_t infos) {
    ItFile members[] = {{.name = "pkg-x.tar.zst", .content = it_zstd(a, it_tar(a, files, count)), .mode = 0644},
                        {.name = "info-x.tar.zst", .content = it_zstd(a, it_tar(a, info, infos)), .mode = 0644}};
    return it_zip(a, members, COUNT_OF(members));
}

static void record(Arena *a, World *w, const char *name, const char *ext, Str bytes, const char *extra, Package *out) {
    Str file = str_fmt(a, "%s-1-0.%s", name, ext);
    Str path = path_join(a, path_join(a, w->dir, S("served")), file);
    it_write(a, path, bytes);
    Str text = str_fmt(a,
                       "{\"name\":\"%s\",\"version\":\"%s\",\"build\":\"0\",\"subdir\":\"linux-64\",\"fn\":\"%.*s\","
                       "\"url\":\"file://%.*s\",\"sha256\":\"%.*s\",\"size\":%zu%s}",
                       name, strcmp(name, "python") == 0 ? "3.12.0" : "1", STR_ARG(file), STR_ARG(path),
                       STR_ARG(sha256_hex(a, bytes)), bytes.len, extra);
    Json *json = NEW(a, Json);
    Err err = {};
    if (!json_parse(a, text, json, &err) || !package_from_record(a, json, out, &err))
        die("record: %.*s", STR_ARG(err.msg));
}

// One entry of info/paths.json.
static const char *entry(Arena *a, const char *path, const char *type, const char *more) {
    return str_c(a, str_fmt(a, "{\"_path\":\"%s\",\"path_type\":\"%s\"%s}", path, type, more));
}

// A package of these files with these lines of paths.json.
static void add(World *w, const char *name, const ItFile *files, size_t count, const char *paths, const char *link_json,
                const char *extra) {
    Arena *a = w->a;
    ItFile info[3] = {
        {.name = "info/index.json", .content = S("{}"), .mode = 0644},
        {.name = "info/paths.json", .content = str_fmt(a, "{\"paths_version\":1,\"paths\":[%s]}", paths), .mode = 0644},
    };
    size_t infos = 2;
    if (link_json) info[infos++] = (ItFile){.name = "info/link.json", .content = str_from(link_json), .mode = 0644};
    Package p;
    record(a, w, name, "conda", conda(a, files, count, info, infos), extra, &p);
    list_push(a, &w->packages, p);
}

static bool fetch(World *w, const Package *p) {
    HttpClient *client = http_client_new();
    w->error = (Err){};
    bool ok = cache_fetch(w->a, client, w->pkgs, p, (Meter){}, nullptr, &w->error);
    http_client_free(client);
    return ok;
}

static void install(World *w) {
    w->ok = true;
    for (size_t i = 0; w->ok && i < w->packages.len; i++) w->ok = fetch(w, &w->packages.items[i]);
    if (w->ok) w->ok = link_environment(w->a, w->pkgs, &w->packages, w->env, nullptr, nullptr, nullptr, &w->error);
}

static void refused(World *w, const char *message) {
    CHECK(!w->ok);
    CHECK_INT(w->error.kind, SIM_DOWNLOAD);
    if (!w->ok && !str_has(w->error.msg, str_from(message)))
        CHECK_FAILED("`%s` not in: %.*s", message, STR_ARG(w->error.msg));
    nothing_escaped(w);
    arena_free(w->a);
}

static bool in_env(World *w, const char *rel) { return file_exists(path_join(w->a, w->env, str_from(rel))); }

#define FILE_(n, c) {.name = (n), .content = S(c), .mode = 0644}
#define SYMLINK_(n, to) {.name = (n), .mode = 0777, .type = '2', .link = (to)}
#define HARDLINK_(n, to) {.name = (n), .mode = 0644, .type = '1', .link = (to)}

// ---- unpacking ------------------------------------------------------------------------------------------------------

TEST(members_that_climb_are_left_out) {
    World w = world("hostile-climb");
    ItFile files[] = {FILE_("../../outside/climbed", "x"), FILE_("a/../../../outside/climbed2", "x"),
                      FILE_("share/good", "fine")};
    add(&w, "p", files, COUNT_OF(files), entry(w.a, "share/good", "hardlink", ""), nullptr, "");
    install(&w);
    if (!w.ok) CHECK_FAILED("%.*s", STR_ARG(w.error.msg));
    CHECK(in_env(&w, "share/good"));
    nothing_escaped(&w);
    arena_free(w.a);
}

TEST(absolute_names_are_refused) {
    World w = world("hostile-absolute");
    ItFile files[] = {{.name = str_c(w.a, path_join(w.a, w.outside, S("absolute"))), .content = S("x"), .mode = 0644}};
    add(&w, "p", files, 1, "", nullptr, "");
    install(&w);
    refused(&w, "unsafe path");
}

TEST(nothing_is_written_through_a_link) {
    for (int absolute = 0; absolute < 2; absolute++) {
        World w = world("hostile-through");
        const char *to = absolute ? str_c(w.a, w.outside) : "../../outside";
        ItFile files[] = {SYMLINK_("lib", to), FILE_("lib/through", "x")};
        add(&w, "p", files, 2, "", nullptr, "");
        install(&w);
        refused(&w, "cannot unpack `lib/through`");

        w = world("hostile-through-folder");
        to = absolute ? str_c(w.a, w.outside) : "../../outside";
        ItFile folder[] = {SYMLINK_("lib", to), {.name = "lib/made/", .mode = 0755, .type = '5'}};
        add(&w, "p", folder, 2, "", nullptr, "");
        install(&w);
        refused(&w, "cannot unpack `lib/made`");

        w = world("hostile-through-link");
        to = absolute ? str_c(w.a, w.outside) : "../../outside";
        ItFile link[] = {SYMLINK_("lib", to), SYMLINK_("lib/made", "x")};
        add(&w, "p", link, 2, "", nullptr, "");
        install(&w);
        refused(&w, "cannot unpack `lib/made`");
    }
}

TEST(a_file_replaces_a_link_and_leaves_its_target) {
    World w = world("hostile-over");
    ItFile files[] = {SYMLINK_("note", "../../outside/canary"), FILE_("note", "new")};
    add(&w, "p", files, 2, entry(w.a, "note", "hardlink", ""), nullptr, "");
    install(&w);
    if (!w.ok) CHECK_FAILED("%.*s", STR_ARG(w.error.msg));
    nothing_escaped(&w);
    arena_free(w.a);
}

TEST(hard_links_stay_inside) {
    const char *targets[] = {"../../outside/canary", nullptr, "door/canary"};
    for (size_t i = 0; i < COUNT_OF(targets); i++) {
        World w = world("hostile-hardlink");
        const char *target = targets[i] ? targets[i] : str_c(w.a, w.canary);
        ItFile files[] = {SYMLINK_("door", "../../outside"), HARDLINK_("stolen", target)};
        add(&w, "p", files, 2, "", nullptr, "");
        install(&w);
        refused(&w, "cannot unpack `stolen`");
    }
}

// ---- linking --------------------------------------------------------------------------------------------------------

TEST(listed_paths_stay_inside) {
    const char *bad[] = {"../outside/x", "a/../../x", "/etc/passwd", "", "./x", "a//b"};
    for (size_t i = 0; i < COUNT_OF(bad); i++)
        for (int directory = 0; directory < 2; directory++) {
            World w = world("hostile-listed");
            add(&w, "p", nullptr, 0, entry(w.a, bad[i], directory ? "directory" : "hardlink", ""), nullptr, "");
            install(&w);
            refused(&w, "lists an unsafe path");
        }
}

TEST(a_listed_path_is_not_read_through_a_link) {
    World w = world("hostile-source");
    ItFile files[] = {SYMLINK_("door", "../../outside")};
    add(&w, "p", files, 1, entry(w.a, "door/canary", "hardlink", ""), nullptr, "");
    install(&w);
    CHECK(!file_exists(path_join(w.a, w.env, S("door/canary"))));
    refused(&w, "failed to link");
}

TEST(a_link_of_one_package_is_not_a_door_for_the_next) {
    static const char *const kinds[] = {"hardlink", "softlink", "directory", "patched", "copied"};
    for (size_t i = 0; i < COUNT_OF(kinds); i++) {
        World w = world("hostile-door");
        test_context = kinds[i];
        ItFile door[] = {SYMLINK_("share", str_c(w.a, w.outside))};
        add(&w, "p", door, 1, entry(w.a, "share", "softlink", ""), nullptr, "");
        ItFile file[] = {FILE_("share/evil", "/placeholder/placeholder/placeholder/placeholder/x")};
        ItFile link[] = {SYMLINK_("share/evil", "x")};
        const char *line = entry(w.a, "share/evil", "hardlink", "");
        if (i == 1) line = entry(w.a, "share/evil", "softlink", "");
        if (i == 2) line = entry(w.a, "share/evil", "directory", "");
        if (i == 3)
            line = entry(
                w.a, "share/evil", "hardlink",
                ",\"file_mode\":\"text\",\"prefix_placeholder\":\"/placeholder/placeholder/placeholder/placeholder\"");
        if (i == 4) line = entry(w.a, "share/evil", "hardlink", ",\"no_link\":true");
        add(&w, "q", i == 1 ? link : file, i == 2 ? 0 : 1, line, nullptr, ",\"depends\":[\"p\"]");
        install(&w);
        refused(&w, "failed to link q-1-0.conda");
    }
}

// The door is set aside as clobbered, and the file of the later package takes its place.
TEST(a_clobbered_link_is_not_written_through) {
    World w = world("hostile-clobber");
    ItFile door[] = {SYMLINK_("note", str_c(w.a, w.canary))};
    add(&w, "p", door, 1, entry(w.a, "note", "softlink", ""), nullptr, "");
    ItFile file[] = {FILE_("note", "mine")};
    add(&w, "q", file, 1, entry(w.a, "note", "hardlink", ""), nullptr, ",\"depends\":[\"p\"]");
    install(&w);
    if (!w.ok) CHECK_FAILED("%.*s", STR_ARG(w.error.msg));
    Str text = S("");
    CHECK(file_read(w.a, path_join(w.a, w.env, S("note")), SIZE_MAX, &text, nullptr));
    CHECK_STR(text, S("mine"));
    nothing_escaped(&w);
    arena_free(w.a);
}

TEST(entry_points_stay_in_bin) {
    static const char *const bad[] = {"../../outside/e = os:getcwd",
                                      "/tmp/e = os:getcwd",
                                      "a/b = os:getcwd",
                                      ".. = os:getcwd",
                                      " = os:getcwd",
                                      "nonsense"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        World w = world("hostile-entry");
        add(&w, "python", nullptr, 0, "", nullptr, "");
        const char *link =
            str_c(w.a, str_fmt(w.a, "{\"noarch\":{\"type\":\"python\",\"entry_points\":[\"%s\"]}}", bad[i]));
        add(&w, "p", nullptr, 0, "", link, ",\"noarch\":\"python\",\"depends\":[\"python\"]");
        install(&w);
        refused(&w, "entry point");
    }
}

TEST(site_packages_stays_inside) {
    World w = world("hostile-site");
    add(&w, "python", nullptr, 0, "", nullptr, ",\"python_site_packages_path\":\"../outside\"");
    install(&w);
    refused(&w, "outside the environment");
}

// ---- damage ---------------------------------------------------------------------------------------------------------

static uint64_t next(uint64_t *seed) {
    *seed ^= *seed << 13, *seed ^= *seed >> 7, *seed ^= *seed << 17;
    return *seed;
}

static Str damaged(Arena *a, Str bytes, int round, uint64_t *seed) {
    Str copy = str_dup(a, bytes);
    char *p = (char *)copy.ptr;
    for (int change = 0; change <= round % 5; change++) {
        size_t at = next(seed) % copy.len;
        p[at] = (char)(round % 2 ? next(seed) : (uint64_t)(p[at] ^ 1 << (next(seed) % 8)));
    }
    if (round % 3 == 0) copy.len = 1 + next(seed) % copy.len;
    return copy;
}

static void damage_archives(const char *ext, Str original) {
    World w = world("hostile-damaged");
    uint64_t seed = 0x2545f4914f6cdd1dull;
    int survived = 0;
    for (int round = 0; round < 600; round++) {
        Arena *scratch = arena_new();
        World one = w;
        one.a = scratch;
        Package p;
        record(scratch, &one, "p", ext, damaged(scratch, original, round, &seed), "", &p);
        Err err = {};
        HttpClient *client = http_client_new();
        if (cache_fetch(scratch, client, one.pkgs, &p, (Meter){}, nullptr, &err)) {
            PathList paths;
            (void)package_paths(scratch, path_join(scratch, one.pkgs, S("p-1-0")), &paths, &err);
            survived++;
        } else {
            CHECK(str_is_some(err.msg));
        }
        http_client_free(client);
        Err removed = {};
        CHECK(remove_tree(scratch, one.pkgs, &removed));
        arena_free(scratch);
    }
    printf("%s: %d of 600 damaged archives still unpacked\n", ext, survived);
    nothing_escaped(&w);
    arena_free(w.a);
}

TEST(damaged_archives) {
    Arena *a = arena_new();
    ItFile files[] = {FILE_("share/a", "some text that compresses"), SYMLINK_("share/b", "a"),
                      HARDLINK_("share/c", "share/a")};
    ItFile info[] = {FILE_("info/index.json", "{}"),
                     FILE_("info/paths.json",
                           "{\"paths_version\":1,\"paths\":[{\"_path\":\"share/a\",\"path_type\":\"hardlink\"}]}")};
    damage_archives("conda", conda(a, files, COUNT_OF(files), info, COUNT_OF(info)));
    Str legacy;
    Err err = {};
    REQUIRE(file_read(a, path_join(a, it_fixtures(a), S("fix-legacy-0.1-0.tar.bz2")), SIZE_MAX, &legacy, &err));
    damage_archives("tar.bz2", legacy);
    arena_free(a);
}

TEST(damaged_records) {
    World w = world("hostile-records");
    Str dir = path_join(w.a, w.pkgs, S("p-1-0"));
    Str json = S("{\"paths_version\":1,\"paths\":[{\"_path\":\"share/a\",\"path_type\":\"hardlink\",\"sha256\":\"ab\","
                 "\"size_in_bytes\":3,\"file_mode\":\"binary\",\"prefix_placeholder\":\"/x\",\"no_link\":true}]}");
    Str old = S("share/a\n\"share/b c\"\n"), prefixes = S("/x binary share/a\n\"/y z\" text \"share/b c\"\nshare/a\n");
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (int round = 0; round < 3000; round++) {
        Arena *scratch = arena_new();
        bool legacy = round % 2;
        if (legacy) {
            unlink(str_c(scratch, path_join(scratch, dir, S("info/paths.json"))));
            it_write(scratch, path_join(scratch, dir, S("info/files")), damaged(scratch, old, round / 2, &seed));
            it_write(scratch, path_join(scratch, dir, S("info/has_prefix")),
                     damaged(scratch, prefixes, round / 2, &seed));
        } else {
            it_write(scratch, path_join(scratch, dir, S("info/paths.json")), damaged(scratch, json, round / 2, &seed));
        }
        PathList paths;
        Err err = {};
        if (package_paths(scratch, dir, &paths, &err)) {
            list_for(PathEntry, e, &paths) CHECK(rel_is_safe(e->path));
        } else {
            CHECK(str_is_some(err.msg));
        }
        arena_free(scratch);
    }
    nothing_escaped(&w);
    arena_free(w.a);
}

TEST_MAIN
