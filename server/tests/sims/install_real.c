// One real install of CalculiX (about 20 MB from conda-forge) into a store below /tmp, held against
// tests/golden/sims/real-calculix. It needs the network, so it runs only with PHYSICAL_REAL_INSTALL=1.
#include "_install_support.h"

#include <unistd.h>

typedef struct Snapshots {
    Arena *a;
    LIST(SimProgress) list;
    bool file_matches;
    Str progress_path;
} Snapshots;

static void on_progress(void *ctx, const SimProgress *p) { // called one at a time
    Snapshots *s = ctx;
    SimProgress copy;
    type_copy(s->a, &T_SIM_PROGRESS, &copy, p);
    list_push(s->a, &s->list, copy);
    Str file = S("");
    Err err = {};
    if (!file_read(s->a, s->progress_path, 1 << 20, &file, &err) ||
        !str_eq(file, type_to_text(s->a, &T_SIM_PROGRESS, p)))
        s->file_matches = false;
}

static Json parsed(Arena *a, Str text) {
    Json out = {};
    Err err = {};
    if (!json_parse(a, text, &out, &err)) die("json: %.*s", STR_ARG(err.msg));
    return out;
}

static Json golden_tree(Arena *a, const char *path) {
    Json out = json_arr(), line;
    for (Str rest = golden_read(a, path); golden_line(a, &rest, &line);) json_push(a, &out, line);
    return out;
}

static uint64_t number(const Json *v, const char *key) {
    uint64_t n = 0;
    if (!json_u64(json_get(v, key), &n)) die("golden without %s", key);
    return n;
}

static Str read_text(Arena *a, Str path) {
    Str text = S("");
    Err err = {};
    if (!file_read(a, path, SIZE_MAX, &text, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
    return text;
}

static void names_of(Arena *a, const SimStore *s, const Json *top, const char *folder) {
    for (size_t i = 0; i < json_len(top); i++) {
        const Json *want = json_at(top, i);
        if (!str_eq(json_str(json_get(want, "dir")), str_from(folder))) continue;
        StrList names = {};
        Err err = {};
        CHECK(list_dir(a, path_join(a, s->root, str_from(folder)), &names, &err));
        Json got = json_arr();
        list_for(Str, n, &names) json_push(a, &got, json_from_str(*n));
        it_same_json(a, folder, &got, json_get(want, "entries"));
    }
}

static void same_env(Arena *a, const SimStore *s, Str env) {
    StrMap cache = {};
    it_inodes(a, path_join(a, s->root, S("pkgs")), &cache);
    Json got = it_tree(a, env, &cache, 0), want = golden_tree(a, "sims/real-calculix/env-tree.jsonl");
    // The receipt holds the time of the install: it is compared by itself.
    Json *trees[] = {&got, &want};
    for (size_t t = 0; t < 2; t++) {
        Json without = json_arr();
        for (size_t i = 0; i < json_len(trees[t]); i++)
            if (!str_eq(json_str(json_get(json_at(trees[t], i), "path")), S(".physical-sim.json")))
                json_push(a, &without, *json_at(trees[t], i));
        *trees[t] = without;
    }
    it_same_tree(a, "env", &got, &want);

    Json meta = it_golden_json(a, "sims/real-calculix/conda-meta.json");
    Str dir = path_join(a, env, S("conda-meta"));
    StrList names = {};
    Err err = {};
    CHECK(list_dir(a, dir, &names, &err));
    size_t records = 0;
    list_for(Str, n, &names) {
        if (!str_ends(*n, S(".json"))) continue;
        records++;
        Json one = parsed(a, read_text(a, path_join(a, dir, *n)));
        Json scrubbed = it_scrubbed(a, &one);
        const Json *golden_record = json_get(&meta, str_c(a, *n));
        if (!golden_record)
            CHECK_FAILED("conda-meta/%.*s is not in the golden", STR_ARG(*n));
        else
            it_same_json(a, "conda-meta", &scrubbed, golden_record);
    }
    CHECK_INT(records + 1, meta.obj.len); // the golden also holds the empty history file
}

static void same_receipt(Arena *a, const SimStore *s, const Json *want_text) {
    Str got = read_text(a, sim_receipt_path(a, s, S("calculix")));
    Str want = it_unscrubbed(a, json_str(want_text));
    Json g = parsed(a, got), w = parsed(a, want);
    Str mine = json_str(json_get(&g, "installed_at")), theirs = json_str(json_get(&w, "installed_at"));
    CHECK(mine.len > 0);
    // Byte for byte, apart from the time.
    CHECK_STR(str_replace(a, got, mine, S("<time>")), str_replace(a, want, theirs, S("<time>")));
}

static void same_progress(const Snapshots *s, const Json *want) {
    CHECK(s->file_matches);
    REQUIRE(s->list.len > 0 && json_len(want) > 0);
    // The phases, in the order they are entered. Linking is reported like a package count, at most twice a second, as
    // by the Rust server, so a quick link may not show.
    static const char *const names[] = {"resolving", "downloading", "linking", "pypi", "building", "checking"};
    Str got_phases[16], want_phases[16];
    size_t got = 0, wanted = 0;
    list_for(SimProgress, p, &s->list) if (p->phase != PHASE_LINKING && got < 16 &&
                                           (!got || !str_eq(got_phases[got - 1], str_from(names[p->phase]))))
        got_phases[got++] = str_from(names[p->phase]);
    for (size_t i = 0; i < json_len(want); i++) {
        Str phase = json_str(json_get(json_at(want, i), "phase"));
        if (!str_eq(phase, S("linking")) && wanted < 16 && (!wanted || !str_eq(want_phases[wanted - 1], phase)))
            want_phases[wanted++] = phase;
    }
    CHECK_INT(got, wanted);
    for (size_t i = 0; i < MIN(got, wanted); i++) CHECK_STR(got_phases[i], want_phases[i]);
    const Json *last = json_at(want, json_len(want) - 1);
    const SimProgress *mine = &s->list.items[s->list.len - 1];
    CHECK_INT(mine->packages_total, number(last, "packages_total"));
    CHECK_INT(mine->packages_done, number(last, "packages_done"));
    CHECK_INT(mine->bytes_total, number(last, "bytes_total"));
    CHECK_INT(mine->bytes_done, number(last, "bytes_done"));
    uint64_t before = 0;
    list_for(SimProgress, p, &s->list) {
        CHECK(p->bytes_done >= before); // nothing broke, so it only grows
        before = p->bytes_done;
    }
}

TEST(calculix) {
    if (!str_eq(env_get("PHYSICAL_REAL_INSTALL"), S("1"))) {
        printf("skipped: set PHYSICAL_REAL_INSTALL=1 to install CalculiX from conda-forge\n");
        test_checks++;
        return;
    }
    it_fix_env();
    Arena *a = arena_new();
    SimStore store = {path_join(a, it_scratch(a, "real"), S("sims"))};
    Err err = {};
    Catalog catalog;
    REQUIRE(catalog_builtin(a, &catalog, &err));
    const Simulator *e = catalog_get(&catalog, S("calculix"));
    REQUIRE(e != nullptr);
    Json want = it_golden_json(a, "sims/real-calculix/install.json");

    Snapshots seen = {.a = a, .file_matches = true, .progress_path = sim_progress_path(a, &store, e->id)};
    SimReceipt receipt = {};
    int64_t started = mono_ms();
    if (!sim_install(a, &store, e, false, on_progress, &seen, nullptr, &receipt, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return;
    }
    printf("installed in %lld ms\n", (long long)(mono_ms() - started));

    Str env = sim_env_dir(a, &store, e->id);
    same_env(a, &store, env);
    Json got_pkgs = it_tree(a, path_join(a, store.root, S("pkgs")), nullptr, 0);
    Json want_pkgs = golden_tree(a, "sims/real-calculix/pkgs-tree.jsonl");
    it_same_tree(a, "pkgs", &got_pkgs, &want_pkgs);
    const Json *top = json_get(&want, "store_top_level");
    names_of(a, &store, top, "envs");
    names_of(a, &store, top, "installs");
    names_of(a, &store, top, "locks");
    names_of(a, &store, top, "pkgs");
    same_receipt(a, &store, json_get(&want, "receipt_text"));
    same_progress(&seen, json_get(&want, "progress_snapshots"));

    Str record = read_text(a, sim_install_record_path(a, &store, e->id));
    Json r = parsed(a, record);
    CHECK_STR(json_str(json_get(&r, "outcome")), S("installed"));
    CHECK(json_is(json_get(&r, "error"), J_NULL));

    CHECK_STR(receipt.check_output, json_str(json_get(&want, "check_output")));
    CHECK_INT(receipt.size_bytes, number(&want, "size_bytes"));
    CHECK_INT(receipt.exclusive_bytes, number(&want, "exclusive_bytes"));

    StrMap activated;
    REQUIRE(sim_activated_env(a, env, &activated, &err));
    const Json *wanted_env = json_get(&want, "activated_env");
    CHECK_INT(activated.len, wanted_env->obj.len);
    for (size_t i = 0; i < wanted_env->obj.len; i++) {
        const JsonField *f = &wanted_env->obj.fields[i];
        CHECK_STR(strmap_get(&activated, f->key), it_unscrubbed(a, json_str(&f->value)));
    }

    Str output = S("");
    CHECK(sim_verify(a, &store, e, &output, &err));
    CHECK_STR(output, receipt.check_output);

    const Json *wanted_status = json_get(&want, "status_json");
    SimStatus status;
    sim_status(a, &store, e, &status);
    REQUIRE(status.status == SIM_STATE_INSTALLED);
    CHECK_STR(status.installed.version, json_str(json_get(wanted_status, "version")));
    CHECK_INT(status.installed.size_bytes, number(wanted_status, "size_bytes"));
    CHECK_STR(status.system_copy, json_str(json_get(wanted_status, "system_copy")));

    err = (Err){};
    SimReceipt again;
    CHECK(!sim_install(a, &store, e, false, nullptr, nullptr, nullptr, &again, &err));
    CHECK_STR(err.msg, json_str(json_get(&want, "install_again_error")));

    // Once more over the server's way: everything comes from the cache, so nothing is downloaded.
    SimInstalls *installs = sim_installs_new();
    SimJob job = {};
    sim_installs_run(installs, a, &store, e, true, -1, nullptr, &job);
    CHECK(job.ended);
    if (!job.ok)
        CHECK_FAILED("%.*s", STR_ARG(job.error.msg));
    else {
        CHECK_INT(job.receipt.packages.len, receipt.packages.len);
        CHECK_STR(job.receipt.check_output, receipt.check_output);
        CHECK(job.progress && job.progress->phase == PHASE_CHECKING);
    }
    sim_installs_free(installs);
    same_env(a, &store, env);

    // The numbers of the golden also count the Rust solver's repodata cache, which there is none of here: cleaning
    // frees what of the cache no environment links to.
    uint64_t receipt_bytes = 0;
    CHECK(file_size(sim_receipt_path(a, &store, e->id), &receipt_bytes));
    CHECK_INT(sim_uninstall_frees(a, &store, e->id), number(&want, "exclusive_bytes") + receipt_bytes);
    uint64_t cache_only = 0, freed = 0;
    Json env_files = golden_tree(a, "sims/real-calculix/env-tree.jsonl");
    for (size_t i = 0; i < json_len(&want_pkgs); i++) {
        const Json *f = json_at(&want_pkgs, i);
        Str type = json_str(json_get(f, "type"));
        if (str_eq(type, S("dir"))) continue;
        bool linked = false;
        for (size_t k = 0; !linked && k < json_len(&env_files); k++)
            linked =
                str_eq(json_str(json_get(json_at(&env_files, k), "hardlink_of_pkgs")), json_str(json_get(f, "path")));
        if (!linked) // a symbolic link takes as many bytes as its target is long
            cache_only += str_eq(type, S("symlink")) ? json_str(json_get(f, "target")).len : number(f, "size");
    }
    CHECK(sim_gc(a, &store, &freed, &err));
    CHECK_INT(freed, cache_only);
    CHECK_INT(sim_uninstall_frees(a, &store, e->id), number(&want, "size_bytes") + receipt_bytes);
    CHECK(sim_verify(a, &store, e, &output, &err)); // the environment does not need the cache
    uint64_t returned = 0;
    CHECK(sim_uninstall(a, &store, e, &returned, &err));
    CHECK_INT(returned, number(&want, "size_bytes") + receipt_bytes);
    printf("cache only %llu bytes, receipt %llu bytes\n", (unsigned long long)cache_only,
           (unsigned long long)receipt_bytes);
    Err removing = {};
    CHECK(remove_tree(a, path_dir(store.root), &removing));
    arena_free(a);
}

TEST_MAIN
