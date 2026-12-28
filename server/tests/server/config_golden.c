// The config transcripts, through the program. The files are those of tests/golden/server/scenarios/config.py.
#include "server/_cli_run.h"

typedef struct Case {
    const char *name, *text;
} Case;

static const Case good[] = {
    {"empty", ""},
    {"comments only", "# nothing\n"},
    {"listen ipv6", "listen = \"[::1]:9000\""},
    {"listen another address", "listen = \"10.1.2.3:80\""},
    {"tailscale false", "tailscale = false"},
    {"data_dir home", "data_dir = \"~/d\""},
    {"roots empty", "roots = []"},
    {"roots home", "roots = [\"~\", \"~/a\", \"relative\"]"},
    {"mode ask", "[permissions]\nmode = \"ask\""},
    {"mode design", "[permissions]\nmode = \"design\""},
    {"every extra",
     "[permissions]\nextra = [\"read_workspace\",\"write_workspace\",\"run_cad\",\"slice\",\"simulate\","
     "\"read_devices\",\"request_print\",\"manage_filament\",\"start_print\",\"camera\",\"feedback\",\"memory\"]"},
    {"extra twice", "[permissions]\nextra = [\"camera\",\"camera\"]"},
    {"device with config", "[[devices]]\nid = \"dev_a\"\ndriver = \"elegoo-cc2\"\n[devices.config]\nhost = "
                           "\"192.0.2.1\"\naccess_code_file = \"~/code\""},
    {"two devices and a plugin",
     "[[devices]]\nid = \"a\"\nname = \"A\"\ndriver = \"x\"\n[[devices]]\nid = \"b\"\ndriver = \"x\"\n[[plugins]]\nid "
     "= \"x\"\ncommand = [\"~/bin/p\", \"-v\"]\nworking_dir = \"~\"\nenv = { A = \"1\" }\ncall_timeout_ms = "
     "1\nupload_timeout_ms = 2\nrestart_backoff_ms = 3\nrestart_backoff_max_ms = 4\ninline_upload_max_bytes = 5"},
    {"sims", "[sims]\ndir = \"~/s\"\nmax_parallel_runs = 16"},
    {"notify with old key", "[notify]\ndesktop = false\nnotify_send = \"~/n\"\nt3_cli = \"/x\""},
    {"slicer and cad", "[slicer]\norca_path = \"~/o\"\n[cad]\npython = \"~/p\"\nscript = \"~/s.py\""},
    {"model name with symbols", "[print_log]\nsummary_model = \"a.b_c-d:e/f[1]@2\""},
};

#define LONG_MODEL "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

static const Case bad[] = {
    {"not toml", "this is not toml"},
    {"unterminated string", "listen = \"127.0.0.1:1"},
    {"duplicate key", "tailscale = true\ntailscale = false"},
    {"unknown key", "colour = 1"},
    {"unknown key in permissions", "[permissions]\nmod = 1"},
    {"unknown section", "[printer]\nx = 1"},
    {"listen not an address", "listen = \"localhost:80\""},
    {"listen without port", "listen = \"127.0.0.1\""},
    {"listen number", "listen = 7878"},
    {"listen everything", "listen = \"0.0.0.0:80\""},
    {"listen everything v6", "listen = \"[::]:80\""},
    {"tailscale string", "tailscale = \"yes\""},
    {"data_dir relative", "data_dir = \"data\""},
    {"data_dir other user", "data_dir = \"~bob/data\""},
    {"roots not a list", "roots = \"/a\""},
    {"mode unknown", "[permissions]\nmode = \"yolo\""},
    {"extra unknown", "[permissions]\nextra = [\"fly\"]"},
    {"extra not a list", "[permissions]\nextra = \"camera\""},
    {"device without id", "[[devices]]\ndriver = \"x\""},
    {"device without driver", "[[devices]]\nid = \"a\""},
    {"device empty id", "[[devices]]\nid = \" \"\ndriver = \"x\""},
    {"device empty driver", "[[devices]]\nid = \"a\"\ndriver = \"\""},
    {"device twice", "[[devices]]\nid = \"a\"\ndriver = \"x\"\n[[devices]]\nid = \"a\"\ndriver = \"y\""},
    {"device config not a table", "[[devices]]\nid = \"a\"\ndriver = \"x\"\nconfig = 5"},
    {"device unknown key", "[[devices]]\nid = \"a\"\ndriver = \"x\"\nhost = \"h\""},
    {"devices not a list", "[devices]\nid = \"a\""},
    {"plugin without command", "[[plugins]]\nid = \"p\""},
    {"plugin empty command", "[[plugins]]\nid = \"p\"\ncommand = []"},
    {"plugin blank program", "[[plugins]]\nid = \"p\"\ncommand = [\" \"]"},
    {"plugin empty id", "[[plugins]]\nid = \"\"\ncommand = [\"x\"]"},
    {"plugin twice", "[[plugins]]\nid = \"p\"\ncommand = [\"x\"]\n[[plugins]]\nid = \"p\"\ncommand = [\"x\"]"},
    {"plugin negative timeout", "[[plugins]]\nid = \"p\"\ncommand = [\"x\"]\ncall_timeout_ms = -1"},
    {"sims dir relative", "[sims]\ndir = \"x\""},
    {"sims zero", "[sims]\nmax_parallel_runs = 0"},
    {"sims seventeen", "[sims]\nmax_parallel_runs = 17"},
    {"sims float", "[sims]\nmax_parallel_runs = 1.5"},
    {"print log folder relative", "[print_log]\nfolder = \"x\""},
    {"summary model empty", "[print_log]\nsummary_model = \"\""},
    {"summary model with space", "[print_log]\nsummary_model = \"a b\""},
    {"summary model long", "[print_log]\nsummary_model = \"" LONG_MODEL "\""},
    {"photo interval negative", "[print_log]\nphoto_every_s = -1"},
    {"print log unknown", "[print_log]\nphoto = true"},
    {"slicer unknown", "[slicer]\npath = 1"},
    {"cad unknown", "[cad]\nworker = 1"},
    {"notify unknown", "[notify]\nphone = 1"},
    {"not utf-8", "\xff\xfe"},
};

// The Rust server's list of [cad] keys, to which `program` was added.
static Str as_recorded(World *w, Str out) {
    return str_replace(w->a, out, S("expected one of `program`, `python`, `script`"),
                       S("expected `python` or `script`"));
}

TEST(accepted_files) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    for (size_t i = 0; i < COUNT_OF(good); i++) {
        world_write(&w, "c.toml", str_fmt(a, "%s\n", good[i].text));
        Run r = world_run(&w, "doctor\n--config\n@c.toml");
        CHECK_STEP(&w, "config_good", good[i].name, r);
    }
    world_end(&w);
    arena_free(a);
}

TEST(refused_files) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        world_write(&w, "c.toml", str_fmt(a, "%s\n", bad[i].text));
        Run r = world_run(&w, "doctor\n--config\n@c.toml");
        r.out = as_recorded(&w, r.out);
        const char *step = str_c(a, str_fmt(a, "%s (doctor)", bad[i].name));
        CHECK_STEP(&w, "config_broken", step, r);
        // `run` would serve, on port 7878, a file that was wrongly accepted: only ask once doctor refused it.
        if (r.code != 1 || !str_has(r.out, S("FAIL  Config"))) continue;
        r = world_run(&w, "run\n--config\n@c.toml");
        r.err = as_recorded(&w, r.err);
        step = str_c(a, str_fmt(a, "%s (run)", bad[i].name));
        CHECK_STEP(&w, "config_broken", step, r);
    }
    world_end(&w);
    arena_free(a);
}

TEST(which_file_is_read) {
    Arena *a = arena_new();
    World w = world_new_cli(a);
    world_write(&w, "xdg/physical-tools/server.toml", S("[permissions]\nmode = \"ask\"\n"));
    CHECK_STEP(&w, "config_paths", "XDG_CONFIG_HOME", world_run(&w, "doctor"));
    world_write(&w, "home/.config/physical-tools/server.toml", S("[permissions]\nmode = \"design\"\n"));
    strmap_set(a, &w.env, S("XDG_CONFIG_HOME"), S(""));
    CHECK_STEP(&w, "config_paths", "HOME/.config when XDG_CONFIG_HOME is empty", world_run(&w, "doctor"));
    strmap_set(a, &w.env, S("XDG_CONFIG_HOME"), world_path(&w, "xdg"));
    world_write(&w, "home/env.toml", S("[permissions]\nextra = [\"camera\"]\n"));
    strmap_set(a, &w.env, S("PHYSICAL_CONFIG"), S("~/env.toml"));
    CHECK_STEP(&w, "config_paths", "PHYSICAL_CONFIG with ~", world_run(&w, "doctor"));
    CHECK_STEP(&w, "config_paths", "--config wins", world_run(&w, "doctor\n--config\n@xdg/physical-tools/server.toml"));
    strmap_set(a, &w.env, S("PHYSICAL_CONFIG"), S(""));
    CHECK_STEP(&w, "config_paths", "empty PHYSICAL_CONFIG", world_run(&w, "doctor"));
    CHECK_STEP(&w, "config_paths", "--config with ~", world_run(&w, "doctor\n--config\n~/env.toml"));
    Err err = {};
    CHECK(make_dirs(a, world_path(&w, "home/.t3/scratch"), 0777, &err));
    CHECK(make_dirs(a, world_path(&w, "home/Repos"), 0777, &err));
    world_write(&w, "c.toml", S(""));
    CHECK_STEP(&w, "config_paths", "default roots with the scratch folder", world_run(&w, "doctor\n--config\n@c.toml"));
    world_end(&w);
    arena_free(a);
}

TEST_MAIN
