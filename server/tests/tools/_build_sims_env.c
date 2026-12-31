#include "tools/_build_sims_env.h"

#include <sys/stat.h>

void build_put(Arena *a, Str path, const char *data, mode_t mode) {
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0755, &err) || !file_write(a, path, str_from(data), mode, &err))
        die("%.*s", STR_ARG(err.msg));
    chmod(str_c(a, path), mode);
}

PROCESS(work) {
    (void)a, (void)args;
    puts("done");
    return 0;
}

PROCESS(sleepy) {
    (void)a, (void)args;
    sleep(30);
    return 0;
}

static void fake_engine(BuildSims *s) {
    Arena *a = s->k->a;
    Str env = sim_env_dir(a, &s->store, S("fake"));
    stand_in_process(a, path_join(a, env, S("bin/work")), "work");
    stand_in_process(a, path_join(a, env, S("bin/sleepy")), "sleepy");
    build_put(a, sim_receipt_path(a, &s->store, S("fake")),
              "{\"id\":\"fake\",\"catalog_version\":\"1.0\",\"specs\":[\"fake ==1.0\"],\"packages\":[],"
              "\"installed_at\":\"2026-12-08T10:00:00+00:00\",\"check_output\":\"1\",\"size_bytes\":1234,"
              "\"exclusive_bytes\":1234}",
              0644);
    StrPair file = {
        S("fake.toml"),
        S("id = \"fake\"\nname = \"Fake\"\nversion = \"1.0\"\nsummary = \"A stand-in.\"\ndomains = [\"fea\"]\n"
          "homepage = \"https://example.invalid\"\nlicense = \"MIT\"\ngpu = \"none\"\napprox_size_mb = 1\n"
          "platforms = [\"linux-64\", \"osx-arm64\", \"win-64\"]\n"
          "channels = [\"conda-forge\"]\nspecs = [\"fake ==1.0\"]\n"
          "programs = [\"work\", \"sleepy\"]\n[results]\nformats = [\"vtu\"]\nhow = \"Test.\"\n"
          "[check]\nprogram = \"work\"\nargs = []\nexpect = \"1\"\n[usage]\nnotes = \"Test.\"\n")};
    Err err = {};
    if (!catalog_from(a, &file, 1, &s->catalog, &err)) die("%.*s", STR_ARG(err.msg));
}

BuildSims *build_sims_new(bool builtin) {
    Kit *k = kit_new();
    Arena *a = k->a;
    BuildSims *s = NEW(a, BuildSims);
    s->k = k;
    s->store.root = path_join(a, k->dir, S("data/sims"));
    Err err = {};
    if (!sim_store_prepare(a, &s->store, &err)) die("%.*s", STR_ARG(err.msg));
    if (builtin) {
        if (!catalog_builtin(a, &s->catalog, &err)) die("%.*s", STR_ARG(err.msg));
    } else {
        fake_engine(s);
    }
    // The transcripts were recorded on a machine without any engine of its own: hide this one's.
    setenv("PATH", "/nonexistent", 1);
    k->deps.sim_store = &s->store;
    k->deps.sim_catalog = &s->catalog;
    k->deps.sim_runs = sim_runs_new(&s->store, &s->catalog, 4);
    k->deps.sim_installs = sim_installs_new();
    s->r = tools_new();
    add_sim_tools(s->r, &k->deps);
    add_simulation_card_tools(s->r, &k->deps);
    return s;
}

void build_sims_free(BuildSims *s) {
    tools_free(s->r);
    sim_installs_free(s->k->deps.sim_installs);
    sim_runs_free(s->k->deps.sim_runs);
    kit_free(s->k);
}
