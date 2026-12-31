// The status rules and the shapes of the store's files against the Rust server's (tests/golden/sims), and the sizes.
#include "sims/internal.h"
#include "test.h"

#include <sys/stat.h>
#include <unistd.h>

static Json golden_json(Arena *a, const char *path) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &v, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
    return v;
}

static void put(Arena *a, Str path, Str data, mode_t mode) {
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0777, &err) || !file_write(a, path, data, mode, &err))
        die("%.*s", STR_ARG(err.msg));
    chmod(str_c(a, path), mode);
}

static Str status_text(Arena *a, const SimStore *s, const Simulator *e) {
    SimStatus st;
    sim_status(a, s, e, &st);
    Json v = type_to_json(a, &T_SIM_STATUS, &st);
    return json_text(a, &v);
}

TEST(status) {
    Arena *a = arena_new();
    Catalog c;
    Err err = {};
    REQUIRE(catalog_builtin(a, &c, &err));
    const Simulator *e = catalog_get(&c, S("calculix"));
    Json cases = golden_json(a, "sims/status.json");
    Str path_before = str_dup(a, env_get("PATH"));
    setenv("PATH", "", 1);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *k = json_at(&cases, i);
        Str name = json_str(json_get(k, "name"));
        test_context = str_c(a, name);
        Str root = temp_dir(a, "sim-status");
        SimStore store = {path_join(a, root, S("store"))};
        REQUIRE(sim_store_prepare(a, &store, &err));
        if (str_eq(name, S("system_copy"))) {
            put(a, path_join(a, root, S("a/ccx")), S("x"), 0644);
            put(a, path_join(a, root, S("b/ccx" EXE)), S("x"), 0755);
            put(a, path_join(a, store.root, S("envs/calculix/bin/ccx" EXE)), S("x"), 0755);
            Str path = str_fmt(a, "%.*s/envs/calculix/bin" PATH_SEP "%.*s/a" PATH_SEP "%.*s/b", STR_ARG(store.root),
                               STR_ARG(root), STR_ARG(root));
            setenv("PATH", str_c(a, path), 1);
            Str got = str_replace(a, status_text(a, &store, e), root, S("{ROOT}"));
            got = str_replace(a, got, S("ccx" EXE), S("ccx"));
            CHECK_STR(got, json_str(json_get(k, "status_json")));
            setenv("PATH", "", 1);
        } else {
            if (json_bool(json_get(k, "env_dir_exists"), false))
                REQUIRE(make_dirs(a, sim_env_dir(a, &store, e->id), 0777, &err));
            const Json *files = json_get(k, "files");
            for (size_t f = 0; f < json_len(files); f++)
                put(a, path_join(a, store.root, json_str(json_get(json_at(files, f), "path"))),
                    json_str(json_get(json_at(files, f), "content")), 0644);
            int fd = -1;
            if (json_bool(json_get(k, "lock_file"), false)) {
                REQUIRE(sim_lock(a, &store, e->id, true, &fd, &err) == LOCK_TAKEN);
                if (!json_bool(json_get(k, "exclusive_lock_held"), false)) {
                    close(fd);
                    fd = -1;
                }
            }
            // The golden's store is its root; the placeholder is the scratch folder around it.
            Str got = str_replace(a, status_text(a, &store, e), store.root, S("{SCRATCH}/status"));
            CHECK_STR(got, json_str(json_get(k, "status_json")));
            if (fd >= 0) close(fd);
        }
        remove_tree(a, root, nullptr);
    }
    setenv("PATH", str_c(a, path_before), 1);
    CHECK_STR(str_from(sim_state_name(SIM_STATE_OUTDATED)), S("outdated"));
    arena_free(a);
}

TEST(store_shapes) {
    Arena *a = arena_new();
    Json want = golden_json(a, "sims/store-shapes.json");
    SimProgress progress = {.phase = PHASE_RESOLVING, .started_at = S("T"), .updated_at = S("T"), .pid = 1};
    CHECK_STR(type_to_text(a, &T_SIM_PROGRESS, &progress), json_str(json_get(&want, "progress_file_compact")));
    for (int i = 0; i <= PHASE_CHECKING; i++) {
        progress.phase = (SimPhase)i;
        Json v = type_to_json(a, &T_SIM_PROGRESS, &progress);
        CHECK_STR(json_str(json_get(&v, "phase")), json_str(json_at(json_get(&want, "phases"), (size_t)i)));
    }
    SimStore store = {temp_dir(a, "sim-shapes")};
    Err err = {};
    REQUIRE(sim_store_prepare(a, &store, &err));
    Str text;
    LastInstall failed = {S("T"), S("U"), INSTALL_FAILED, S("E \"q\" \n é \x1b"), 7}, back;
    REQUIRE(sim_last_install_write(a, &store, S("x"), &failed, &err));
    REQUIRE(file_read(a, sim_install_record_path(a, &store, S("x")), SIZE_MAX, &text, &err));
    CHECK_STR(text, json_str(json_get(&want, "install_record_failed_pretty")));
    REQUIRE(sim_last_install(a, &store, S("x"), &back));
    CHECK_STR(back.error, failed.error);
    CHECK_INT(back.outcome, INSTALL_FAILED);
    LastInstall installed = {S("T"), S("U"), INSTALL_INSTALLED, STR_NONE, 7};
    REQUIRE(sim_last_install_write(a, &store, S("x"), &installed, &err));
    REQUIRE(file_read(a, sim_install_record_path(a, &store, S("x")), SIZE_MAX, &text, &err));
    CHECK_STR(text, json_str(json_get(&want, "install_record_installed_pretty")));
    CHECK(!sim_last_install(a, &store, S("none"), &back));

    SimPackage package = {S("n"), S("1"), S("pypi"), S("u"), STR_NONE};
    SimReceipt receipt = {
        .id = S("x"), .catalog_version = S("1"), .installed_at = S("T"), .check_output = S("o"), .size_bytes = 1};
    list_push(a, &receipt.packages, package);
    Str path = sim_receipt_path(a, &store, S("x"));
    REQUIRE(make_dirs(a, path_dir(path), 0777, &err));
    REQUIRE(sim_receipt_write(a, path, &receipt, &err));
    REQUIRE(file_read(a, path, SIZE_MAX, &text, &err));
    Str pretty = json_str(json_get(&want, "receipt_pretty"));
    CHECK_STR(text, pretty);
    bool found;
    SimReceipt read;
    REQUIRE(sim_receipt_read(a, path, &found, &read, &err));
    CHECK(found && read.packages.len == 1 && !str_is_some(read.packages.items[0].sha256));
    StrList names = {};
    REQUIRE(list_dir(a, path_dir(path), &names, &err));
    CHECK_INT(names.len, 1); // no temporary file is left
    REQUIRE(sim_receipt_read(a, sim_receipt_path(a, &store, S("none")), &found, &read, &err));
    CHECK(!found);

    // Truncated and mutated files: an error or a receipt, nothing worse.
    for (size_t cut = 0; cut < pretty.len; cut++) {
        Arena *t = arena_new();
        put(t, path, str_sub(pretty, 0, cut), 0644);
        CHECK(!sim_receipt_read(t, path, &found, &read, &err) && err.kind == SIM_DATA);
        char *copy = str_c(t, pretty);
        copy[cut] = "\"[]{}:,0\xffn"[cut % 10];
        put(t, path, (Str){copy, pretty.len}, 0644);
        sim_receipt_read(t, path, &found, &read, &err);
        arena_free(t);
    }

    Str chars = json_str(json_get(&want, "progress_file_compact"));
    Buf b = {};
    for (int i = 0; i < 2001; i++) buf_str(&b, S("é"));
    CHECK_INT(utf8_count(truncate_output(buf_view(&b))), 2000);
    CHECK_STR(truncate_output(chars), chars);
    buf_free(&b);
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

TEST(sizes) {
    Arena *a = arena_new();
    SimStore store = {temp_dir(a, "sim-sizes")};
    Err err = {};
    REQUIRE(sim_store_prepare(a, &store, &err));
    Str cached = path_join(a, sim_pkgs_dir(a, &store), S("pkg/lib.so"));
    Buf b = {};
    for (int i = 0; i < 1000; i++) buf_char(&b, 'x');
    put(a, cached, buf_view(&b), 0644);
    Str env = sim_env_dir(a, &store, S("gmsh")), linked = path_join(a, env, S("lib/lib.so"));
    REQUIRE(make_dirs(a, path_dir(linked), 0777, &err));
    REQUIRE(link(str_c(a, cached), str_c(a, linked)) == 0);
    put(a, path_join(a, env, S("own.txt")), S("0123456789"), 0644);
    put(a, path_join(a, sim_pkgs_dir(a, &store), S("only-cached")), S("abcd"), 0644);
    uint64_t bytes, exclusive;
    tree_sizes(a, env, &bytes, &exclusive);
    CHECK_INT(bytes, 1010);
    CHECK_INT(exclusive, 10);
    SimDiskUsage usage;
    sim_disk_usage(a, &store, &usage);
    CHECK_INT(usage.envs_bytes, 1010);
    CHECK_INT(usage.cache_bytes, 4);
    CHECK_INT(usage.total_unique_bytes, 1014);
    buf_free(&b);
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

TEST_MAIN
