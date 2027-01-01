// What `physical-server install` writes around the programs, and the hook that makes Claude Code ask the person.
#include "server/install.h"
#include "test.h"

#include <sys/stat.h>

typedef struct Home {
    Arena *a;
    Str dir;
    Setup s;
} Home;

static Home home_new(void) {
    Arena *a = arena_new();
    Str dir = path_real(a, temp_dir(a, "physical-setup-"));
    setenv(HOME_VAR, str_c(a, dir), 1);
    unsetenv("XDG_CONFIG_HOME");
    return (Home){a, dir, setup_places(a, S("/opt/my programs/physical-server"))};
}

static void home_end(Home *h) {
    Err err = {};
    CHECK(remove_tree(h->a, h->dir, &err));
    arena_free(h->a);
}

static void put(Home *h, Str path, const char *text) {
    Err err = {};
    if (!make_dirs(h->a, path_dir(path), 0777, &err) || !file_write(h->a, path, str_from(text), 0644, &err))
        die("%.*s", STR_ARG(err.msg));
}

static Str text_of(Home *h, Str path) {
    Str text = STR_NONE;
    return file_read(h->a, path, 1 << 20, &text, nullptr) ? text : STR_NONE;
}

#define SECRET "s3cret-code"
static const char PRINTER[] = "# my printer\nPHYSICAL_PRINTER_HOST=old\nPHYSICAL_PRINTER_HOST=\"192.0.2.7\"\n"
                              "PHYSICAL_PRINTER_SN='CC2_1'\nPHYSICAL_PRINTER_ACCESS_CODE=" SECRET "\r\n";

TEST(the_config_is_read_by_the_server_and_never_holds_the_code) {
    Home h = home_new();
    Err err = {};
    put(&h, h.s.printer_env, PRINTER);
    CHECK(make_dirs(h.a, path_join(h.a, h.dir, S(".t3/scratch")), 0777, &err));
    REQUIRE(setup_config(&h.s, &err));
    Str text = text_of(&h, h.s.config);
    CHECK(!str_has(text, S(SECRET)));
    Config c;
    REQUIRE(config_parse(h.a, text, &c, &err));
    CHECK_STR(c.listen, S("127.0.0.1:7878"));
    CHECK_STR(c.data_dir, h.s.data);
    CHECK_INT(c.permissions.mode, MODE_PLAN);
    CHECK_INT(c.permissions.extra, (1U << CAP_START_PRINT) | (1U << CAP_CAMERA));
    CHECK(!c.print_log.enabled);
    StrList roots = {};
    config_roots(h.a, &c, &roots);
    REQUIRE(roots.len == 2 && c.devices.len == 1);
    CHECK_STR(roots.items[0], path_join(h.a, h.dir, S("Repos")));
    CHECK_STR(roots.items[1], path_join(h.a, h.dir, S(".t3/scratch")));
    const Json *printer = &c.devices.items[0].config;
    CHECK_STR(json_str(json_get(printer, "host")), S("192.0.2.7"));
    CHECK_STR(json_str(json_get(printer, "serial")), S("CC2_1"));
    CHECK_STR(json_str(json_get(printer, "access_code_file")), h.s.access_code);

    REQUIRE(setup_access_code(&h.s, &err));
    CHECK_STR(text_of(&h, h.s.access_code), S(SECRET "\n"));
    struct stat st = {};
    CHECK(stat(str_c(h.a, h.s.access_code), &st) == 0);
    CHECK_MODE(st.st_mode, 0600);

    // The person's own config stays as it is.
    put(&h, h.s.config, "tailscale = true\n");
    CHECK(setup_config(&h.s, &err));
    CHECK_STR(text_of(&h, h.s.config), S("tailscale = true\n"));
    home_end(&h);
}

TEST(printer_settings_that_do_not_fit_are_left_out) {
    static const char *const bad[] = {
        "", "PHYSICAL_PRINTER_HOST=192.0.2.7\n", "PHYSICAL_PRINTER_ACCESS_CODE=x\n",
        "PHYSICAL_PRINTER_HOST=a\"\nlisten = \"0.0.0.0:1\nPHYSICAL_PRINTER_ACCESS_CODE=x\n",
        "PHYSICAL_PRINTER_HOST=a b\nPHYSICAL_PRINTER_ACCESS_CODE=x\n"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        Home h = home_new();
        put(&h, h.s.printer_env, bad[i]);
        Err err = {};
        REQUIRE(setup_config(&h.s, &err));
        Config c;
        REQUIRE(config_parse(h.a, text_of(&h, h.s.config), &c, &err));
        CHECK_INT(c.devices.len, 0);
        home_end(&h);
    }
}

TEST(a_dry_run_writes_nothing) {
    Home h = home_new();
    put(&h, h.s.printer_env, PRINTER);
    h.s.dry = true;
    Err err = {};
    CHECK(setup_config(&h.s, &err) && setup_access_code(&h.s, &err) && setup_ask_hook(&h.s, &err));
    CHECK(!file_exists(h.s.config) && !file_exists(h.s.access_code) && !file_exists(h.s.settings));
    home_end(&h);
}

// ---- Claude Code's settings -----------------------------------------------------------------------------------------

#define OURS                                                                                                           \
    "{\"matcher\":\"mcp__physical__(start_print|cancel_print|printer_snapshot|export_time_lapse)\",\"hooks\":"         \
    "[{\"type\":\"command\",\"command\":\"/opt/my programs/physical-server\",\"args\":[\"ask-hook\"],\"timeout\":10,"  \
    "\"onFailure\":\"block\"}]}"

static Str settings_of(Home *h) {
    Json v;
    Err err = {};
    if (!json_parse(h->a, text_of(h, h->s.settings), &v, &err)) return err.msg;
    return json_text(h->a, &v);
}

TEST(the_hook_is_added_once_and_everything_else_stays) {
    static const struct {
        const char *before, *after, *removed;
    } cases[] = {
        {nullptr, "{\"hooks\":{\"PreToolUse\":[" OURS "]}}", "{}"},
        {" \n", "{\"hooks\":{\"PreToolUse\":[" OURS "]}}", "{}"},
        {"{\"model\":\"x\",\"n\":1.5,\"big\":18446744073709551615}",
         "{\"model\":\"x\",\"n\":1.5,\"big\":18446744073709551615,\"hooks\":{\"PreToolUse\":[" OURS "]}}",
         "{\"model\":\"x\",\"n\":1.5,\"big\":18446744073709551615}"},
        // The two old rules go, others stay, and so do the hooks of others: also one beside ours in one group.
        {"{\"permissions\":{\"ask\":[\"Bash\",\"mcp__physical__start_print\",\"mcp__physical__cancel_print\"],"
         "\"allow\":[]},\"hooks\":{\"Stop\":[1],\"PreToolUse\":[{\"matcher\":\"Bash\",\"hooks\":[{\"command\":\"x\"}]},"
         "{\"hooks\":[{\"command\":\"old/physical-server\",\"args\":[\"ask-hook\"]},{\"command\":\"y\"}]}]},\"z\":0}",
         "{\"permissions\":{\"ask\":[\"Bash\"],\"allow\":[]},\"hooks\":{\"Stop\":[1],\"PreToolUse\":[{\"matcher\":"
         "\"Bash\",\"hooks\":[{\"command\":\"x\"}]},{\"hooks\":[{\"command\":\"y\"}]}," OURS "]},\"z\":0}",
         "{\"permissions\":{\"ask\":[\"Bash\"],\"allow\":[]},\"hooks\":{\"Stop\":[1],\"PreToolUse\":[{\"matcher\":"
         "\"Bash\",\"hooks\":[{\"command\":\"x\"}]},{\"hooks\":[{\"command\":\"y\"}]}]},\"z\":0}"},
        {"{\"permissions\":{\"ask\":[\"mcp__physical__start_print\"]},\"a\":1,\"b\":2}",
         "{\"a\":1,\"b\":2,\"hooks\":{\"PreToolUse\":[" OURS "]}}", "{\"a\":1,\"b\":2}"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].before ? cases[i].before : "no file";
        Home h = home_new();
        if (cases[i].before) put(&h, h.s.settings, cases[i].before);
        Err err = {};
        REQUIRE(setup_ask_hook(&h.s, &err));
        CHECK_STR(settings_of(&h), str_from(cases[i].after));
        CHECK(setup_ask_hook(&h.s, &err)); // a second time changes nothing
        CHECK_STR(settings_of(&h), str_from(cases[i].after));
        if (cases[i].before) { // and the first backup of the day is the one that is kept
            Str today = time_local(h.a, now_ms(), "%Y-%m-%d");
            Str backup = str_fmt(h.a, "%.*s.bak-%.*s", STR_ARG(h.s.settings), STR_ARG(today));
            CHECK_STR(text_of(&h, backup), str_from(cases[i].before));
        }
        CHECK(setup_remove_hook(&h.s, &err));
        CHECK_STR(settings_of(&h), str_from(cases[i].removed));
        home_end(&h);
    }
}

TEST(settings_nobody_can_read_are_left_alone) {
    static const char *const bad[] = {"{\"a\":1,}", "[]", "// mine\n{}", "{\"hooks\":[]}",
                                      "{\"hooks\":{\"PreToolUse\":{}}}"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        Home h = home_new();
        put(&h, h.s.settings, bad[i]);
        Err err = {};
        CHECK(!setup_ask_hook(&h.s, &err));
        CHECK(str_has(err.msg, S("settings.json")));
        CHECK_STR(text_of(&h, h.s.settings), str_from(bad[i]));
        home_end(&h);
    }
}

// ---- the answer -----------------------------------------------------------------------------------------------------

PROCESS(ask) { return command_ask_hook(); }

static Str answer(Arena *a, const char *call) {
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_PIPE, .out = FD_PIPE, .err = FD_PIPE};
    list_push(a, &spec.argv, self_exe(a));
    list_push(a, &spec.argv, S("--process"));
    list_push(a, &spec.argv, S("ask"));
    ProcResult r;
    Err err = {};
    if (!proc_run(a, spec, (ProcLimits){.input = str_from(call)}, &r, &err)) die("%.*s", STR_ARG(err.msg));
    CHECK_INT(r.exit_code, 0);
    return r.out;
}

// No call that reaches the hook goes on without the person: whatever it says, and whether or not it can be read.
TEST(the_person_is_always_asked) {
    static const struct {
        const char *call, *says;
    } cases[] = {
        {"{\"tool_name\":\"mcp__physical__start_print\",\"tool_input\":{\"bed_clear\":true,\"filament_loaded\":true}}",
         "Print now? Approve only if the bed is clear"},
        {"{\"tool_name\":\"mcp__physical__start_print\",\"tool_input\":{\"not_before\":\"2026-12-12T19:00:00+01:00\"}}",
         "Schedule an automatic start for 2026-12-12T19:00:00+01:00?"},
        {"{\"tool_name\":\"mcp__physical__start_print\",\"tool_input\":{\"not_before\":\"\\\"},\\\"allow\\\"\"}}",
         "Schedule an automatic start for"},
        {"{\"tool_name\":\"mcp__physical__cancel_print\"}", "Cancel this job?"},
        {"{\"tool_name\":\"mcp__physical__printer_snapshot\"}", "Take a photo inside the printer?"},
        {"{\"tool_name\":\"mcp__physical__export_time_lapse\"}", "Save this print's time-lapse"},
        {"{\"tool_name\":7}", "Allow this on the printer?"},
        {"not json", "Allow this on the printer?"},
        {"", "Allow this on the printer?"},
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].call;
        Json v;
        Err err = {};
        REQUIRE(json_parse(a, answer(a, cases[i].call), &v, &err));
        const Json *said = json_get(&v, "hookSpecificOutput");
        CHECK_STR(json_str(json_get(said, "hookEventName")), S("PreToolUse"));
        CHECK_STR(json_str(json_get(said, "permissionDecision")), S("ask"));
        CHECK(str_starts(json_str(json_get(said, "permissionDecisionReason")), str_from(cases[i].says)));
    }
    arena_free(a);
}

TEST_MAIN
