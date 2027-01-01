// The fixture packages are fetched into a cache and linked into the same paths as the Rust server did, and the
// trees, conda-meta records, cache locks and activation are held against tests/golden/sims/link/*.json.
#include "_install_support.h"

#include <fcntl.h>

typedef struct Case {
    Str pkgs, env;
    PackageList packages;
    bool linked;
    Err error;
    int calls;
} Case;

static void one_linked(void *ctx) { ((Case *)ctx)->calls++; }

static void run_case(Arena *a, const char *folder, const char *env_rel, const char *const *stems, Case *c) {
    *c = (Case){};
    Str base = it_scratch(a, str_c(a, str_fmt(a, "link/%s", folder)));
    c->pkgs = path_join(a, base, S("pkgs"));
    c->env = path_join(a, S(IT_SCRATCH "/link"), str_from(env_rel));
    Err err = {};
    remove_tree(a, c->env, nullptr);
    make_dirs(a, path_dir(c->env), 0755, &err);
    Str url = str_fmt(a, "file://%.*s", STR_ARG(it_fixtures(a)));
    HttpClient *client = http_client_new();
    for (size_t i = 0; stems[i]; i++) {
        Package p;
        it_package(a, stems[i], str_c(a, url), &p);
        list_push(a, &c->packages, p);
        CHECK(cache_fetch(a, client, c->pkgs, &p, (Meter){}, nullptr, &err));
        if (err.msg.len) CHECK_FAILED("fetch: %.*s", STR_ARG(err.msg));
    }
    http_client_free(client);
    c->linked = link_environment(a, c->pkgs, &c->packages, c->env, one_linked, c, nullptr, &c->error);
}

static void compare(Arena *a, const char *name, const Case *c) {
    Json want = it_golden_json(a, str_c(a, str_fmt(a, "sims/link/%s.json", name)));
    if (!c->linked) {
        CHECK_FAILED("%s: %.*s", name, STR_ARG(c->error.msg));
        return;
    }
    CHECK_INT(c->calls, c->packages.len);
    StrMap inodes;
    it_inodes(a, c->pkgs, &inodes);
    Json got = it_tree(a, c->env, &inodes, IT_CONTENT);
    it_same_tree(a, name, &got, json_get(&want, "env"));

    // conda-meta, field by field and in the same order.
    const Json *meta = json_get(&want, "conda_meta");
    for (size_t i = 0; i < json_len(meta); i++) {
        Str file = meta->obj.fields[i].key, text;
        Err err = {};
        Str path = path_join(a, path_join(a, c->env, S("conda-meta")), file);
        if (!file_read(a, path, SIZE_MAX, &text, &err)) {
            CHECK_FAILED("%s: %.*s", name, STR_ARG(err.msg));
            continue;
        }
        const Json *wanted = &meta->obj.fields[i].value;
        if (json_is(wanted, J_STR)) { // conda-meta/history
            CHECK_STR(text, wanted->s);
            continue;
        }
        Json record;
        if (!json_parse(a, text, &record, &err)) {
            CHECK_FAILED("%.*s: %.*s", STR_ARG(file), STR_ARG(err.msg));
            continue;
        }
        Json scrubbed = it_scrubbed(a, &record);
        CHECK_STR(json_text(a, &scrubbed), json_text(a, wanted));
    }
}

static void golden_case(const char *name, const char *folder, const char *env_rel, const char *const *stems) {
    Arena *a = arena_new();
    it_fix_env();
    Case c;
    run_case(a, folder, env_rel, stems, &c);
    compare(a, name, &c);
    arena_free(a);
}

static const char *const main_set[] = {"fix-base-1.0-h0_0", "python-3.12.1-h0_0", "fix-noarch-1.0-pyh0_0",
                                       "fix-legacy-0.1-0", nullptr};
static const char *const three[] = {"fix-base-1.0-h0_0", "python-3.12.1-h0_0", "fix-noarch-1.0-pyh0_0", nullptr};

TEST(main_case) {
    Arena *a = arena_new();
    it_fix_env();
    Case c;
    run_case(a, "main", "main/env", main_set, &c);
    compare(a, "main", &c);
    Json want = it_golden_json(a, "sims/link/main.json");
    Json pkgs = it_tree(a, c.pkgs, nullptr, IT_LOCKS);
    it_same_tree(a, "pkgs", &pkgs, json_get(&want, "pkgs"));

    StrMap base, env;
    sim_base_env(a, &base);
    Err err = {};
    Str script = activation_script(a, c.env, &base, &err);
    CHECK_STR(script, it_unscrubbed(a, json_str(json_get(&want, "activation_script"))));
    CHECK(sim_activated_env(a, c.env, &env, &err));
    const Json *activated = json_get(&want, "activated_env");
    CHECK_INT(env.len, json_len(activated));
    for (size_t i = 0; i < json_len(activated); i++)
        CHECK_STR(strmap_get(&env, activated->obj.fields[i].key),
                  it_unscrubbed(a, json_str(&activated->obj.fields[i].value)));
    arena_free(a);
}

TEST(long_prefix) {
    char env[200] = "deep-";
    memset(env + 5, 'd', 130);
    memcpy(env + 135, "/env", sizeof "/env");
    golden_case("long_prefix", "long_prefix", env, three);
}

TEST(prefix_with_space) { golden_case("prefix_with_space", "prefix_with_space", "with space/env", three); }

TEST(clobber) {
    static const char *const set[] = {"fix-clash-c-1-0", "fix-clash-b-1-0", "fix-clash-a-1-0", nullptr};
    golden_case("clobber", "clobber", "clobber/env", set);
}

TEST(text_prefix_grows) {
    static const char *const set[] = {"fix-growtext-1-0", nullptr};
    golden_case("text_prefix_grows", "text_prefix_grows", "growtext/env", set);
}

TEST(binary_prefix_grows) {
    static const char *const set[] = {"fix-grow-1-0", nullptr};
    Arena *a = arena_new();
    it_fix_env();
    Case c;
    run_case(a, "binary_prefix_grows", "grow/env", set, &c);
    CHECK(!c.linked);
    CHECK(str_has(c.error.msg, S("target prefix cannot be longer than the placeholder prefix (encoding 'utf-8')")));
    CHECK(str_has(c.error.msg, S("lib/grow.bin")));
    arena_free(a);
}

// The Rust server failed on a directory entry; the rewrite creates the folder.
TEST(directory_entry) {
    static const char *const set[] = {"fix-dir-1-0", nullptr};
    Arena *a = arena_new();
    it_fix_env();
    Case c;
    run_case(a, "directory_entry", "dir/env", set, &c);
    CHECK(c.linked);
    CHECK(dir_exists(path_join(a, c.env, S("share/emptydir"))));
    arena_free(a);
}

// A second link over the first one must not write through hard links into the cache.
TEST(relink_keeps_the_cache) {
    Arena *a = arena_new();
    it_fix_env();
    Case c;
    run_case(a, "relink", "relink/env", main_set, &c);
    REQUIRE(c.linked);
    Json before = it_tree(a, c.pkgs, nullptr, 0);
    Err err = {};
    CHECK(link_environment(a, c.pkgs, &c.packages, c.env, nullptr, nullptr, nullptr, &err));
    Json after = it_tree(a, c.pkgs, nullptr, 0);
    it_same_tree(a, "cache after relink", &after, &before);
    // A cached folder is reused as long as the lock names the wanted hash; else it is fetched again.
    Str lock = path_join(a, c.pkgs, S("fix-base-1.0-h0_0.lock")), text;
    HttpClient *client = http_client_new();
    CHECK(cache_fetch(a, client, c.pkgs, &c.packages.items[0], (Meter){}, nullptr, &err));
    CHECK(file_read(a, lock, 100, &text, &err));
    CHECK_INT(text.ptr[7], 2);
    remove_tree(a, path_join(a, c.pkgs, S("fix-base-1.0-h0_0/info")), nullptr);
    CHECK(cache_fetch(a, client, c.pkgs, &c.packages.items[0], (Meter){}, nullptr, &err));
    CHECK(file_read(a, lock, 100, &text, &err));
    CHECK_INT(text.ptr[7], 4);
    http_client_free(client);
    arena_free(a);
}

static Str sorted_names(Arena *a, const PackageList *list) {
    PackageRefs order;
    packages_sort(a, list, &order);
    Buf b = {};
    list_for(const Package *, p, &order) buf_fmt(&b, "%.*s ", STR_ARG((*p)->name));
    return buf_take(&b, a);
}

static void add(Arena *a, PackageList *list, const char *name, const char *depends, bool noarch) {
    Package p = {.name = str_from(name), .noarch = noarch ? S("python") : STR_NONE};
    Str rest = str_from(depends), word;
    while (str_next_split(&rest, ',', &word))
        if (word.len) list_push(a, &p.depends, word);
    list_push(a, list, p);
}

// rattler's order: dependencies first, roots from the last name back, a cycle cut at a noarch package.
TEST(order) {
    Arena *a = arena_new();
    PackageList l = {};
    add(a, &l, "a", "", false);
    add(a, &l, "b", "a >=1", false);
    add(a, &l, "c", "", false);
    CHECK_STR(sorted_names(a, &l), S("c a b "));
    PackageList cycle = {};
    add(a, &cycle, "python", "pip", false);
    add(a, &cycle, "pip", "python >=3.12", true);
    add(a, &cycle, "tool", "pip", false);
    CHECK_STR(sorted_names(a, &cycle), S("python pip tool "));
    PackageList self = {};
    add(a, &self, "x", "x,__glibc >=2.17", false);
    add(a, &self, "y", "z", false);
    add(a, &self, "z", "y", false);
    CHECK_STR(sorted_names(a, &self), S("y z x "));
    arena_free(a);
}

TEST_MAIN
