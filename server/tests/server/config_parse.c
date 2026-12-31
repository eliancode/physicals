// config_parse and the accessors, and input that the transcripts do not have.
#include "server/server.h"
#include "test.h"

#ifdef _WIN32
#define DRIVE "D:"
#else
#define DRIVE ""
#endif

static bool parse(Arena *a, const char *text, Config *out, Str *why) {
    Err err = {};
    bool ok = config_parse(a, str_from(text), out, &err);
    *why = err.msg;
    return ok;
}

static Str first_line(Str s) {
    Str before, after;
    str_cut(s, S("\n"), &before, &after);
    return before;
}

TEST(defaults_and_accessors) {
    Arena *a = arena_new();
    Config c;
    Str why, home = home_dir(a);
    REQUIRE(parse(a, "", &c, &why));
    CHECK_STR(c.listen, S("127.0.0.1:7878"));
    CHECK_STR(c.listen_ip, S("127.0.0.1"));
    CHECK_INT(c.listen_port, 7878);
    CHECK(!c.tailscale);
    CHECK_STR(c.data_dir, path_join(a, home, S(".local/share/physical-tools")));
    CHECK_INT(c.permissions.mode, MODE_PLAN);
    CHECK_INT(c.permissions.extra, 0);
    CHECK_INT(c.max_parallel_runs, 2);
    CHECK_STR(config_sims_dir(a, &c), path_join(a, c.data_dir, S("sims")));
    CHECK_STR(config_print_log_file(a, &c), path_join(a, c.data_dir, S("print-log.jsonl")));
    CHECK_STR(config_print_log_folder(a, &c), path_join(a, c.data_dir, S("print-log")));
    CHECK(config_notifies(&c) && !str_is_some(c.notify_send));
    CHECK(str_ends(config_cad_program(a, &c), S("/physical-cad" EXE)));
    CHECK(!config_takes_photos(&c) && !config_shows_photos(&c));
    CHECK(!str_is_some(config_summary_model(&c)));
    StrList roots = {};
    config_roots(a, &c, &roots);
    CHECK_STR(roots.items[0], path_join(a, home, S("Repos")));
    arena_free(a);
}

TEST(every_field_is_read) {
    Arena *a = arena_new();
    Config c;
    Str why, home = home_dir(a);
    REQUIRE(parse(
        a,
        "listen = \"[0:0::1]:09000\"\ntailscale = true\ndata_dir = \"" DRIVE "/srv/p\"\n"
        "permissions = { mode = \"design\", extra = [\"simulate\", \"camera\"] }\n"
        "slicer.orca_path = \"/o\"\ncad.program = \"~/cad\"\nnotify = { notify_send = \"/n\" }\n"
        "sims = { max_parallel_runs = 3 }\n"
        "[print_log]\nenabled = true\nphotos = true\nshow_photos_to_agent = true\nagent_summary = true\n"
        "photo_every_s = 0\nfolder = \"~//prints\"\nsummary_model = \"claude-haiku-5-5\"\n"
        "[[devices]]\nid = \"d\"\ndriver = \"elegoo-cc2\"\nconfig = { host = \"h\", access_code_file = \"~/c\" }\n"
        "[[plugins]]\nid = \"p\"\ncommand = [\"~/bin/p\", \"~/not-expanded\"]\nenv.B = \"2\"\nenv.A = \"1\"\n",
        &c, &why));
    CHECK_STR(c.listen, S("[::1]:9000"));
    CHECK_STR(c.listen_ip, S("::1"));
    CHECK_INT(c.listen_port, 9000);
    CHECK(c.tailscale);
    CHECK_INT(c.permissions.mode, MODE_DESIGN);
    CHECK_INT(c.permissions.extra, (1U << CAP_SIMULATE) | (1U << CAP_CAMERA));
    CHECK_STR(c.orca_path, S("/o"));
    CHECK_STR(config_cad_program(a, &c), path_join(a, home, S("cad")));
    CHECK(config_notifies(&c));
    CHECK_STR(c.notify_send, S("/n"));
    CHECK_INT(c.max_parallel_runs, 3);
    CHECK(config_shows_photos(&c));
    CHECK_STR(config_summary_model(&c), S("claude-haiku-5-5"));
    CHECK_STR(config_print_log_folder(a, &c), path_join(a, home, S("prints")));
    REQUIRE(c.devices.len == 1 && c.plugins.len == 1);
    CHECK(!str_is_some(c.devices.items[0].name));
    CHECK_STR(json_str(json_get(&c.devices.items[0].config, "access_code_file")), path_join(a, home, S("c")));
    PluginConfig *p = &c.plugins.items[0];
    CHECK_STR(p->command.items[0], path_join(a, home, S("bin/p")));
    CHECK_STR(p->command.items[1], S("~/not-expanded"));
    CHECK_STR(strmap_get(&p->env, S("A")), S("1"));
    CHECK_INT(p->env.len, 2);
    CHECK_INT(p->call_timeout_ms, 15000);
    CHECK_INT(p->upload_timeout_ms, 300000);
    CHECK_INT(p->inline_upload_max_bytes, 256 * 1024);
    REQUIRE(parse(a, "[notify]\ndesktop = false\n", &c, &why));
    CHECK(!config_notifies(&c));
    arena_free(a);
}

// The place is found however the key is written.
TEST(refusals_name_the_place) {
    static const struct {
        const char *text, *line;
    } cases[] = {
        {"\"colour\" = 1", "TOML parse error at line 1, column 1"},
        {"a = \"#\" # [x]\n", "TOML parse error at line 1, column 1"},
        {"tailscale = false\n  'listn' = \"\"\"\n[sims]\n\"\"\"\n", "TOML parse error at line 2, column 3"},
        {"permissions.mode = 3\n", "TOML parse error at line 1, column 20"},
        {"permissions = { mode = \"ask\", mod = 1 }", "TOML parse error at line 1, column 31"},
        {"[permissions]\nextra = [\n  \"camera\",\n  7,\n]\n", "TOML parse error at line 4, column 3"},
        {"[[devices]]\nid = \"a\"\ndriver = \"x\"\n[[devices]]\nid = 4\n", "TOML parse error at line 5, column 6"},
        {"devices = [{ id = \"a\", driver = \"x\" }, { id = \"b\" }]", "TOML parse error at line 1, column 40"},
        {"[[plugins]]\nid = \"p\"\ncommand = [\"x\"]\n[plugins.env]\nA = 1\n", "TOML parse error at line 5, column 5"},
        {"\xEF\xBB\xBF"
         "listen = 1\n",
         "TOML parse error at line 1, column 11"},
        {"[sims]\nmax_parallel_runs = 9999999999999999999999\n", "TOML parse error at line 2, column 21"},
        {"[print_log]\nphoto_every_s = 5000000000\n", "TOML parse error at line 2, column 17"},
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].text;
        Config c;
        Str why = S("");
        CHECK(!parse(a, cases[i].text, &c, &why));
        CHECK_STR(first_line(why), str_from(cases[i].line));
    }
    arena_free(a);
}

TEST(addresses) {
    static const char *const refused[] = {
        "",
        ":1",
        "127.0.0.1:",
        "127.0.0.1:65536",
        "127.0.0.1:+80",
        "127.0.0.01:80",
        "::1:80",
        "[127.0.0.1]:80",
        "localhost:80",
        "127.0.0.1:80 ",
        "[::1]",
        "[::1%x]:80",
        "0.0.0.0:1",
        "[::]:1",
        "[0:0::0]:1",
        "[::ffff:0.0.0.0]:80",
        "1.2.3.4.5:80",
    };
    static const char *const accepted[] = {"127.0.0.1:0", "192.168.0.2:65535", "[fe80::1%2]:80", "[::ffff:10.0.0.1]:8"};
    Arena *a = arena_new();
    Config c;
    Str why;
    for (size_t i = 0; i < COUNT_OF(refused); i++) {
        test_context = refused[i];
        CHECK(!parse(a, str_c(a, str_fmt(a, "listen = \"%s\"", refused[i])), &c, &why));
    }
    for (size_t i = 0; i < COUNT_OF(accepted); i++) {
        test_context = accepted[i];
        CHECK(parse(a, str_c(a, str_fmt(a, "listen = \"%s\"", accepted[i])), &c, &why));
        CHECK_STR(c.listen, str_from(accepted[i]));
    }
    arena_free(a);
}

// Cut short, with bytes changed: it must answer, and every refusal must say something.
TEST(damaged_files) {
    static const char seed[] =
        "listen = \"127.0.0.1:1\"\nroots = [\"~/a\", 'b', \"\"\"c\"\"\"]\n[permissions]\nmode = \"plan\"\nextra = "
        "[\"camera\"]\n[[devices]]\nid = \"a\"\ndriver = \"x\"\n[devices.config]\nport = 1.5\nat = 1979-05-27 07:32:00Z\n"
        "[[plugins]]\nid = \"p\"\ncommand = [\"x\"]\nenv = { A = \"1\", \"b.c\" = '2' }\n[sims]\nmax_parallel_runs = 2\n";
    static const char bytes[] = "[]{}=.,\"'\\#\n x1-:~";
    Arena *a = arena_new();
    size_t n = sizeof seed - 1;
    uint32_t state = 12345;
    for (size_t round = 0; round < 6000; round++) {
        arena_reset(a);
        char *text = str_c(a, S(seed));
        size_t len = round < n ? round : n;
        for (int k = 0; round >= n && k < (int)(1 + round % 3); k++) {
            state = state * 1103515245 + 12345;
            size_t at = (state >> 8) % n;
            state = state * 1103515245 + 12345;
            text[at] = bytes[(state >> 8) % (sizeof bytes - 1)];
        }
        Config c;
        Err err = {};
        if (!config_parse(a, (Str){text, len}, &c, &err)) CHECK(err.msg.len > 0);
    }
    arena_free(a);
}

TEST_MAIN
