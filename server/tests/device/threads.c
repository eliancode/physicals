// Many threads on the registry and its printers while devices come and go, and that ending things is prompt and leaves
// no process behind.
#include "support.h"
#include <stdatomic.h>
#include <unistd.h>

// The first start is the plugin that is given; every later one never says a word.
PROCESS(silent_later) {
    if (file_exists(args->items[0])) {
        sleep_ms(60000);
        return 0;
    }
    Err err = {};
    if (!file_write(a, args->items[0], S(""), 0600, &err)) return 1;
    ProcSpec spec = {.cwd = STR_NONE, .in = FD_INHERIT, .out = FD_INHERIT, .err = FD_INHERIT, .die_with_parent = true};
    for (size_t i = 1; i < args->len; i++) list_push(a, &spec.argv, args->items[i]);
    Proc p;
    return proc_start(a, &spec, &p, &err) ? process_end(&p, -1) : 1;
}

static atomic_int connects;

// Fails the first two of every three connects.
static Printer *flaky_connect(Driver *d, Arena *a, DeviceId id, Str name, const Json *config, Err *err) {
    int n = atomic_fetch_add(&connects, 1);
    if (n % 3 != 2) {
        fail(a, err, DEVICE_UNREACHABLE, "not yet (%d)", n);
        return nullptr;
    }
    sleep_ms(2);
    return (Printer *)fake_printer_new(id, name, nullptr);
}

static Driver *flaky_driver(void) {
    static Driver driver;
    driver = (Driver){.id = S("flaky"), .connect = flaky_connect};
    return &driver;
}

typedef struct Shared {
    Devices *devices;
    atomic_bool stop;
    atomic_int uses;
} Shared;

static const Str ids[] = {S("dev_fake"), S("dev_flaky"), S("dev_plugin")};

static void use(void *arg) {
    Shared *s = arg;
    Arena *a = arena_new();
    for (unsigned i = 0; !atomic_load(&s->stop); i++) {
        arena_reset(a);
        Printer *p = devices_get(s->devices, ids[i % 3]);
        if (p) {
            Err err = {};
            DeviceStatus status;
            PrinterProfile profile;
            printer_status(p, a, &status, &err);
            printer_profile(p, a, &profile);
            printer_upload(p, a, S("a.gcode"), S("G28\n"), nullptr, &err);
            Sub *sub = p->updates ? topic_subscribe(p->updates) : nullptr;
            printer_start(p, a, S("a.gcode"), (StartOptions){}, &err);
            printer_pause(p, a, &err);
            printer_resume(p, a, &err);
            printer_stop(p, a, &err);
            if (sub) drain(a, sub);
            sub_free(sub);
            printer_unref(p);
            atomic_fetch_add(&s->uses, 1);
        }
        PrinterRefs refs;
        devices_list(s->devices, a, &refs);
        printer_refs_free(&refs);
    }
    arena_free(a);
}

static PluginConfig mock_plugin(Arena *a, Str log, const char *mode, const char *argument) {
    PluginConfig c = plugin_config_default();
    c.id = S("mock");
    c.restart_backoff_ms = 10;
    list_push(a, &c.command, S("python3"));
    list_push(a, &c.command, S("-I"));
    list_push(a, &c.command, path_real(a, golden(a, "device/plugin.py")));
    list_push(a, &c.command, log);
    list_push(a, &c.command, str_from(mode));
    if (argument) list_push(a, &c.command, str_from(argument));
    return c;
}

TEST(used_and_removed_by_many_threads) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-device-test-");
    Shared s = {.devices = devices_new(5)};
    Err err = {};
    PluginConfig plugin = mock_plugin(a, path_join(a, dir, S("log")), "mock", nullptr);
    REQUIRE(devices_add_plugin(s.devices, a, &plugin, &err));
    devices_add_driver(s.devices, fake_driver_new());
    devices_add_driver(s.devices, flaky_driver());
    DeviceConfigList configs = {};
    static const char *const drivers[] = {"fake", "flaky", "mock"};
    for (int i = 0; i < 3; i++) list_push(a, &configs, (DeviceConfig){.id = ids[i], .driver = str_from(drivers[i])});
    LoadReport report;
    devices_load(s.devices, a, &configs, &report);
    CHECK_INT(report.online.len, 2);
    CHECK_INT(report.offline.len, 1);

    Thread *threads[8];
    for (int i = 0; i < 8; i++) threads[i] = thread_start("user", use, &s);
    for (int round = 0; round < 30; round++) {
        sleep_ms(20);
        int i = round % 3;
        CHECK(devices_remove(s.devices, ids[i]));
        DeviceConfigList one = {.items = &configs.items[i], .len = 1, .cap = 1};
        devices_load(s.devices, a, &one, &report);
        CHECK_INT(report.rejected.len, 0);
    }
    atomic_store(&s.stop, true);
    for (int i = 0; i < 8; i++) thread_join(threads[i]);
    CHECK(atomic_load(&s.uses) > 100);
    // Printers held past the end of the registry still answer.
    Printer *held[3];
    for (int i = 0; i < 3; i++) held[i] = devices_get(s.devices, ids[i]);
    int64_t began = mono_ms();
    devices_free(s.devices);
    CHECK(mono_ms() - began < 2000);
    for (int i = 0; i < 3; i++) {
        REQUIRE(held[i] != nullptr);
        DeviceStatus status;
        CHECK(printer_status(held[i], a, &status, &err));
        printer_unref(held[i]);
    }
    CHECK(no_children());
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST(the_offline_printer_becomes_the_real_one) {
    Arena *a = arena_new();
    atomic_store(&connects, 0);
    Devices *d = devices_new(20);
    devices_add_driver(d, flaky_driver());
    DeviceConfigList configs = {};
    list_push(a, &configs, (DeviceConfig){.id = S("dev_a"), .driver = S("flaky")});
    LoadReport report;
    devices_load(d, a, &configs, &report);
    CHECK_INT(report.offline.len, 1);
    Printer *offline = devices_get(d, S("dev_a"));
    Sub *sub = topic_subscribe(offline->updates);
    Msg *m = nullptr;
    REQUIRE(sub_recv(sub, 5000, &m, nullptr) == SUB_OK);
    msg_unref(m);
    Printer *real = devices_get(d, S("dev_a"));
    CHECK(real != offline);
    CHECK_STR(real->info.model, S("Fake Printer"));
    CHECK_STR(offline->info.model, S("flaky"));
    fake_fail((FakePrinter *)real, S("jam"));
    REQUIRE(sub_recv(sub, 5000, &m, nullptr) == SUB_OK);
    CHECK_STR(((const DeviceStatus *)msg_data(m))->message, S("jam"));
    msg_unref(m);
    // Removed, and let go of: subscribers are told that nothing more comes.
    CHECK(devices_remove(d, S("dev_a")));
    printer_unref(offline);
    CHECK_INT(sub_recv(sub, 5000, &m, nullptr), SUB_CLOSED);
    printer_unref(real);
    sub_free(sub);
    devices_free(d);
    arena_free(a);
}

TEST(ending_while_a_handshake_hangs) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-device-test-");
    PluginConfig plugin = mock_plugin(a, path_join(a, dir, S("log")), "never", "info");
    plugin.call_timeout_ms = 3000;
    Devices *d = devices_new(10);
    Err err = {};
    REQUIRE(devices_add_plugin(d, a, &plugin, &err));
    DeviceConfigList configs = {};
    list_push(a, &configs, (DeviceConfig){.id = S("dev_p"), .driver = S("mock")});
    LoadReport report;
    devices_load(d, a, &configs, &report);
    CHECK_INT(report.offline.len, 1);
    sleep_ms(200); // the reconnect thread is now waiting for `info`
    int64_t began = mono_ms();
    devices_free(d);
    CHECK(mono_ms() - began < 1000);
    CHECK(no_children());
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST(ending_while_a_restart_hangs_and_cancelling_an_upload) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-device-test-");
    Str flag = path_join(a, dir, S("started"));
    PluginConfig mock = mock_plugin(a, path_join(a, dir, S("log")), "never", "upload");
    PluginConfig plugin = mock;
    plugin.command = (StrList){};
    list_push(a, &plugin.command, self_exe(a));
    list_push(a, &plugin.command, S("--process"));
    list_push(a, &plugin.command, S("silent_later"));
    list_push(a, &plugin.command, flag);
    list_for(Str, arg, &mock.command) list_push(a, &plugin.command, *arg);
    plugin.upload_timeout_ms = 60000;

    Devices *d = devices_new(0);
    Err err = {};
    DeviceInfo info;
    REQUIRE(devices_add_plugin(d, a, &plugin, &err));
    REQUIRE(devices_add_device(d, a, S("dev_p"), S("mock"), S("P"), nullptr, &info, &err));
    Printer *p = devices_get(d, S("dev_p"));

    Cancel *cancel = cancel_new();
    cancel_fire(cancel);
    int64_t began = mono_ms();
    CHECK(!printer_upload(p, a, S("a.gcode"), S("G28"), cancel, &err));
    CHECK_INT(err.kind, DEVICE_OTHER);
    CHECK(mono_ms() - began < 1000);
    cancel_unref(cancel);

    printer_unref(p);
    CHECK(devices_remove(d, S("dev_p")));
    CHECK(no_children());

    REQUIRE(unlink(str_c(a, flag)) == 0);
    PluginConfig crashing = plugin;
    crashing.id = S("crashing");
    crashing.command.items[crashing.command.len - 2] = S("exit_on");
    crashing.command.items[crashing.command.len - 1] = S("pause");
    REQUIRE(devices_add_plugin(d, a, &crashing, &err));
    REQUIRE(devices_add_device(d, a, S("dev_c"), S("crashing"), S("C"), nullptr, &info, &err));
    p = devices_get(d, S("dev_c"));
    CHECK(!printer_pause(p, a, &err));
    sleep_ms(300); // the restarted process says nothing now, in its handshake
    printer_unref(p);
    began = mono_ms();
    devices_free(d);
    CHECK(mono_ms() - began < 1000);
    CHECK(no_children());
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST_MAIN
