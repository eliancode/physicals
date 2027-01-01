// The stand-in simulators of the run tests, as the golden recorder makes them: shell scripts and a receipt.
#include "sims/internal.h"
#include "test.h"

#include <sys/stat.h>

static const char *const scripts[][2] = {
    {"work", nullptr},     {"sleepy", nullptr},   {"fail", nullptr},     {"envprint", nullptr},  {"args", nullptr},
    {"selfkill", nullptr}, {"selfterm", nullptr}, {"stubborn", nullptr}, {"polite", nullptr},    {"orphan", nullptr},
    {"loglong", nullptr},  {"logwide", nullptr},  {"loghuge", nullptr},  {"manyfiles", nullptr}, {"tree", nullptr},
};

static void put(Arena *a, Str path, Str data, mode_t mode) {
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0777, &err) || !file_write(a, path, data, mode, &err))
        die("%.*s", STR_ARG(err.msg));
    chmod(str_c(a, path), mode);
}

static void install_fake(Arena *a, const SimStore *s, const Json *runs, const char *id, const char *version) {
    Str bin = path_join(a, sim_env_dir(a, s, str_from(id)), S("bin"));
    for (size_t i = 0; i < json_len(runs); i++) {
        const Json *k = json_at(runs, i);
        const Json *request = json_get(k, "request");
        Str script = json_str(json_get(k, "script")), program = json_str(json_get(request, "program"));
        if (str_is_some(script) && str_is_some(program)) put(a, path_join(a, bin, program), script, 0755);
    }
    put(a, path_join(a, bin, S("not-executable")), S("data"), 0644);
    SimReceipt r = {.id = str_from(id),
                    .catalog_version = str_from(version),
                    .installed_at = S("2026-12-08T10:00:00+00:00"),
                    .check_output = S("fake")};
    list_push(a, &r.specs, str_fmt(a, "%s ==%s", id, version));
    Err err = {};
    if (!sim_receipt_write(a, sim_receipt_path(a, s, str_from(id)), &r, &err)) die("%.*s", STR_ARG(err.msg));
}

void fixture_new(Arena *a, const Json *runs, Str *root, SimStore *store, Str *work) {
    *root = path_real(a, temp_dir(a, "sim-runs")); // as a program sees it: /tmp is a link on macOS
    store->root = path_join(a, *root, S("sims"));
    Err err = {};
    if (!sim_store_prepare(a, store, &err)) die("%.*s", STR_ARG(err.msg));
    install_fake(a, store, runs, "fake", "1.0");
    install_fake(a, store, runs, "old", "0.9");
    if (!make_dirs(a, sim_env_dir(a, store, S("half")), 0777, &err)) die("half");
    *work = path_join(a, *root, S("work"));
    static const char *const files[] = {"input.txt", "gone.txt", "touched.txt"};
    for (size_t i = 0; i < COUNT_OF(files); i++) put(a, path_join(a, *work, str_from(files[i])), S("before\n"), 0644);
}

void fixture_catalog(Arena *a, Catalog *out) {
    static const char *const entries[][2] = {{"fake", "1.0"}, {"ghost", "1.0"}, {"old", "1.0"}, {"half", "1.0"}};
    Buf programs = {};
    for (size_t i = 0; i < COUNT_OF(scripts); i++) buf_fmt(&programs, "\"%s\", ", scripts[i][0]);
    StrPair files[COUNT_OF(entries)];
    for (size_t i = 0; i < COUNT_OF(entries); i++) {
        const char *id = entries[i][0], *v = entries[i][1];
        files[i].key = str_fmt(a, "%s.toml", id);
        files[i].value = str_fmt(
            a,
            "id = \"%s\"\nname = \"Fake %s\"\nversion = \"%s\"\nsummary = \"A stand-in.\"\ndomains = [\"fea\"]\n"
            "homepage = \"https://example.invalid\"\nlicense = \"MIT\"\ngpu = \"none\"\napprox_size_mb = 1\n"
            "platforms = [\"linux-64\", \"osx-arm64\", \"win-64\"]\n"
            "channels = [\"conda-forge\"]\nspecs = [\"%s ==%s\"]\n"
            "programs = [%.*s\"missing\", \"not-executable\"]\n[results]\nformats = [\"vtu\"]\nhow = \"Test.\"\n"
            "[check]\nprogram = \"work\"\nargs = []\nexpect = \"1\"\n[usage]\nnotes = \"Test.\"\n",
            id, id, v, id, v, (int)programs.len, programs.ptr);
    }
    buf_free(&programs);
    Err err = {};
    if (!catalog_from(a, files, COUNT_OF(files), out, &err)) die("%.*s", STR_ARG(err.msg));
}

void golden_runs_json(Arena *a, Json *out) {
    Err err = {};
    if (!json_parse(a, golden_read(a, "sims/runs.json"), out, &err)) die("%.*s", STR_ARG(err.msg));
}
