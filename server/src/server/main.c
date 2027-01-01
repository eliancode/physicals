// `physical-server`: the physical-tools server. One binary; see deploy/ for how Linux runs it and install.c for the
// other systems.
#include "server/args.h"
#include "server/install.h"

#include <stdio.h>
#include <stdlib.h>

#define CONFIG_HELP "Config file. Defaults to $PHYSICAL_CONFIG, then ~/.config/physical-tools/server.toml"

static const ArgSpec run_options[] = {
    {"config", "CONFIG", CONFIG_HELP, ARG_PATH},
    {"demo", nullptr, "Serve in-memory fakes instead of the real services (nothing is stored)"},
    {"log-file", "FILE", "Write the log to the end of this file instead of the terminal", ARG_PATH | ARG_HIDDEN},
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

#ifndef __linux__ // there it is deploy/install.sh and systemctl
static const ArgSpec install_options[] = {{"dry-run", nullptr, "Print what each step would do. Changes nothing"},
                                          {"enable", nullptr, "Also start the server now, and whenever you log in"},
                                          {}};
static const ArgCmd install_cmd = {
    "install", "Install the programs beside this one, the config and the approval prompts, for you alone",
    install_options};
static const ArgCmd uninstall_cmd = {"uninstall", "Stop the server and remove the programs. Your config and data stay"};
static const ArgCmd start_cmd = {"start", "Start the installed server"};
static const ArgCmd stop_cmd = {"stop", "Stop the installed server until you log in again"};
static const ArgCmd restart_cmd = {"restart", "Stop the installed server and start it again"};
static const ArgCmd status_cmd = {"status", "Whether the installed server runs. Exits 0 when it does"};
static const ArgCmd ask_hook = {"ask-hook", "Answers Claude Code before a print starts: ask the person. For its hook"};
#endif
#ifdef _WIN32
static const ArgCmd keep_running = {"keep-running", "What the installed service is: `run`, and again when it fails"};
#endif

static const ArgCmd *const commands[] = {
    &run,          &health,        &doctor,    &allow_roots, &print_schema_cmd, &SIM_COMMAND, &print_log,
#ifndef __linux__
    &install_cmd,  &uninstall_cmd, &start_cmd, &stop_cmd,    &restart_cmd,      &status_cmd,  &ask_hook,
#endif
#ifdef _WIN32
    &keep_running,
#endif
    nullptr};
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

static int installed(const Args *args) { // the commands about the installed server; -1: none of them
#ifndef __linux__
    if (args->cmd == &install_cmd) return command_install(args_flag(args, "dry-run"), args_flag(args, "enable"));
    if (args->cmd == &uninstall_cmd) return command_uninstall();
    if (args->cmd == &start_cmd) return command_start();
    if (args->cmd == &stop_cmd) return command_stop();
    if (args->cmd == &restart_cmd) return command_restart();
    if (args->cmd == &status_cmd) return command_status();
    if (args->cmd == &ask_hook) return command_ask_hook();
#endif
#ifdef _WIN32
    if (args->cmd == &keep_running) return command_keep_running();
#endif
    (void)args;
    return -1;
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
            code = serve(config, args_option(&args, "log-file"), args_flag(&args, "demo"));
        else if (args.cmd == &health)
            code = command_health(args_option(&args, "url"), config);
        else if (args.cmd == &doctor)
            code = command_doctor(config);
        else if (args.cmd == &allow_roots)
            code = command_allow_roots(config);
        else if (args.cmd == &print_schema_cmd)
            code = command_print_schema();
        else if (args.cmd == &print_log)
            code = command_print_log(args_flag(&args, "json"), config);
        else
            code = installed(&args);
    }
    arena_free(a);
    return code;
}
