// Installing the server on macOS and Windows: `physical-server install`, `start`, `stop` and the rest. On Linux
// deploy/install.sh does this, with systemd.
#pragma once
#include "server/server.h"

// ---- setup.c: the files around the programs. The same on every system, and tested on every one ----------------------
typedef struct Setup {
    Arena *a;
    bool dry;        // only say what would be done
    Str home;        // the person's home folder
    Str config;      // server.toml
    Str access_code; // the printer's, in a file only the person can read
    Str printer_env; // where the printer's address and code come from, if it is there
    Str data;        // events, files, the log
    Str log;         // what the running service writes
    Str settings;    // Claude Code's settings.json
    Str server;      // the installed physical-server, which the ask hook runs
} Setup;
Setup setup_places(Arena *a, Str server);
[[gnu::format(printf, 1, 2)]] void setup_say(const char *fmt, ...); // an indented line for the person
bool setup_config(const Setup *s, Err *err);                        // writes server.toml unless it exists
bool setup_access_code(const Setup *s, Err *err);
bool setup_ask_hook(const Setup *s, Err *err);
bool setup_remove_hook(const Setup *s, Err *err);
int command_ask_hook(void);

// ---- install.c: the commands ----------------------------------------------------------------------------------------
int command_install(bool dry, bool enable);
int command_uninstall(void);
int command_start(void);
int command_stop(void);
int command_restart(void);
int command_status(void);

// ---- service_mac.c, service_win.c: how the system runs it -----------------------------------------------------------
typedef enum ServiceState {
    STATE_NOT_ENABLED, // does not start by itself, and does not run
    STATE_STOPPED,
    STATE_RUNNING
} ServiceState;
enum { SERVICE_STOP_MS = 330000 }; // stopping waits for a print start that is being sent, at most 5 minutes

Str service_programs(Arena *a);                           // the folder the programs go to
bool service_is_program(Str name);                        // whether a file of the build folder goes there
bool service_place(Arena *a, Str from, Str to, Err *err); // copies one, also over one that runs
bool service_remove(Arena *a, Str path, Err *err);        // deletes one, also one that runs
ServiceState service_state(Arena *a, const Setup *s);
bool service_enable(Arena *a, const Setup *s, Err *err);  // from now on it starts when the person logs in
bool service_disable(Arena *a, const Setup *s, Err *err); // undoes that; it does not run any more
bool service_start(Arena *a, const Setup *s, Err *err);   // and goes on after a crash
bool service_stop(Arena *a, const Setup *s, Err *err);    // waits until it has ended
#ifdef _WIN32
int command_keep_running(void); // what the service runs: `run`, and again when it fails
#endif
