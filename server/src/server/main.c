// `physical-server`: the physical-tools server. One binary; see deploy/ for the systemd user unit.
#include "server/args.h"
#include "server/server.h"

#include <stdio.h>
#include <stdlib.h>

#define CONFIG_HELP "Config file. Defaults to $PHYSICAL_CONFIG, then ~/.config/physical-tools/server.toml"

static const ArgSpec run_options[] = {
    {"config", "CONFIG", CONFIG_HELP, ARG_PATH},
    {"demo", nullptr, "Serve in-memory fakes instead of the real services (nothing is stored)"},
    {}};
static const ArgSpec health_options[] = {
    {"url", "URL", "Full URL of the health endpoint. Defaults to the configured listen address"},
    {"config", "CONFIG", "", ARG_PATH},
    {}};
static const ArgSpec config_only[] = {{"config", "CONFIG", "", ARG_PATH}, {}};
static const ArgSpec print_log_options[] = {{"json", nullptr, "Print the joined log as JSON instead of a table"},
                                            {"config", "CONFIG", CONFIG_HELP, ARG_PATH},
                                            {}};

static const ArgCmd run = {"run", "Serve the API until SIGINT or SIGTERM", run_options};
static const ArgCmd health = {
    "health", "Ask a running server for its health and print a summary. Exits 0 when it is healthy", health_options};
static const ArgCmd doctor = {
    "doctor", "Check the config, the data directory and the tools the server uses. Exits 1 on any FAIL", config_only};
static const ArgCmd allow_roots = {
    "allow-roots",
    "Let the systemd service write in the folders `roots` lists and in the print log's folder. Run it after changing "
    "either, then restart",
    config_only};
static const ArgCmd print_schema_cmd = {"print-schema",
                                        "Print the JSON Schema of the client-facing API and event types"};
static const ArgCmd print_log = {
    "print-log",
    "The print log: each print's metadata and how it turned out, newest first. Off unless `[print_log]` enables it",
    print_log_options};

static const ArgCmd *const commands[] = {&run,         &health,    &doctor, &allow_roots, &print_schema_cmd,
                                         &SIM_COMMAND, &print_log, nullptr};
static const ArgCmd root = {"physical-server", "The physical-tools server", nullptr, nullptr, commands, true};

// Only `run` logs. The other commands print for a person, and `sim run --detach` reads its own child's first line.
static void no_logging(void) {
    Arena *a = arena_new();
    Str given = str_dup(a, env_get("RUST_LOG")); // the programs `sim run` starts still see it
    setenv("RUST_LOG", "off", 1);
    log_init();
    if (str_is_some(given))
        setenv("RUST_LOG", str_c(a, given), 1);
    else
        unsetenv("RUST_LOG");
    arena_free(a);
}

int main(int argc, char **argv) {
    // `sim` parses its own arguments; help about it still comes from here.
    if (argc > 1 && strcmp(argv[1], "sim") == 0) {
        no_logging();
        return command_sim(argc, argv);
    }
    Arena *a = arena_new();
    Args args;
    int code = args_parse(a, &root, argc, argv, &args);
    if (code < 0) {
        Str config = args_option(&args, "config");
        if (args.cmd != &run) no_logging();
        if (args.cmd == &run)
            code = serve(config, args_flag(&args, "demo"));
        else if (args.cmd == &health)
            code = command_health(args_option(&args, "url"), config);
        else if (args.cmd == &doctor)
            code = command_doctor(config);
        else if (args.cmd == &allow_roots)
            code = command_allow_roots(config);
        else if (args.cmd == &print_schema_cmd)
            code = command_print_schema();
        else
            code = command_print_log(args_flag(&args, "json"), config);
    }
    arena_free(a);
    return code;
}
