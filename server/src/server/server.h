// The program: configuration, command line, and the one place where the components are put together.
#pragma once
#include "api/api.h"
#include "tools/tools.h"

// ---- config.c: server.toml. Unknown keys are errors
// ------------------------------------------------------------------
typedef struct PrintLogConfig {
    bool enabled, photos, show_photos_to_agent, agent_summary;
    Str folder; // optional
    uint32_t photo_every_s;
    Str summary_model;
} PrintLogConfig;
typedef struct Config {
    Str listen; // "127.0.0.1:7878"
    Str listen_ip;
    uint16_t listen_port; // from `listen`
    bool tailscale;
    Str data_dir;
    StrList roots; // as written; config_roots() expands them
    Permissions permissions;
    DeviceConfigList devices;
    LIST(PluginConfig) plugins;
    Str orca_path;   // optional
    Str cad_program; // [cad] program: optional; else physical-cad beside this program. `python` and `script` from
                     // before the C rewrite are accepted and ignored
    OptBool notify_desktop;
    Str notify_send; // `t3_cli` is accepted and ignored
    Str sims_dir;
    size_t max_parallel_runs;
    PrintLogConfig print_log;
} Config;
typedef struct LoadedConfig {
    Config config;
    Str path;
    bool from_file;
} LoadedConfig;
bool config_load(Arena *a, Str flag, LoadedConfig *out,
                 Err *err); // flag optional; else $PHYSICAL_CONFIG, else the default path
bool config_parse(Arena *a, Str text, Config *out, Err *err);
void config_roots(Arena *a, const Config *c, StrList *out);
Str config_folder(Arena *a);           // $XDG_CONFIG_HOME, else ~/.config: on every system, so the docs name one place
bool config_notifies(const Config *c); // whether desktop notifications are wanted
Str config_cad_program(Arena *a, const Config *c);
Str config_print_log_file(Arena *a, const Config *c);
Str config_print_log_folder(Arena *a, const Config *c);
Str config_sims_dir(Arena *a, const Config *c);
bool config_takes_photos(const Config *c);
bool config_shows_photos(const Config *c);
Str config_summary_model(const Config *c); // STR_NONE: off

// What the person types to restart the installed server, to see whether it runs, and to read its log.
#ifdef __linux__
#define RESTART_HINT "systemctl --user restart physical-server"
#define STATUS_HINT "systemctl --user status physical-server"
#define LOG_HINT "journalctl --user -u physical-server | grep photo"
#else
#define RESTART_HINT "physical-server restart"
#define STATUS_HINT "physical-server status"
#define LOG_HINT "~/.local/share/physical-tools/server.log"
#endif

// ---- checks.c: for `doctor` and /health -----------------------------------------------------------------------------
typedef enum CheckLevel { CHECK_OK, CHECK_WARN, CHECK_FAIL } CheckLevel;
typedef struct Check {
    CheckLevel level;
    Str name, detail;
} Check;
typedef LIST(Check) CheckList;
bool data_dir_writable(Arena *a, Str dir, Str *problem);
bool tailscale_ipv4(Arena *a, Str *ip, Str *problem);
void check_tools(Arena *a, const Config *c, CheckList *out);
void check_sims(Arena *a, const Config *c, CheckList *out);
void health_warnings(Arena *a, const Config *c, StrList *out);

// ---- wiring.c and serve.c -------------------------------------------------------------------------------------------
extern const char INSTRUCTIONS[]; // instructions.md
typedef struct App App;
App *app_start(Arena *a, const Config *c, bool demo, Router *router, Cancel *shutdown, Err *err);
void app_stop(App *app); // ends every thread it started, in the right order
// Waits while a print start is being sent to a printer, so that whoever asked for it still gets the answer.
void app_finish_starts(App *app);
int serve(Str config_path, Str log_file, bool demo); // log_file: optional

// ---- demo.c: what `run --demo` uses instead of the event log, the files and the printers
// ------------------------------
typedef struct Demo {
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    PrintManager *printing;
    Str temp;
} Demo;
bool demo_open(Arena *a, Demo *out, Err *err); // on failure, what was opened is closed again
void demo_close(Demo *d);                      // the parts app_stop has not closed, and the temporary folder

// ---- followers of the event log, one thread each -------------------------------------------------------------------
// Their loop (desktop.c): on_row gets every row after `after` once, in order, until `stop` fires. Rows the live feed
// dropped because the follower fell behind are read from the log. With `drain`, what is already written when `stop`
// fires is still handled.
void follow_events(EventStore *events, Sub *sub, int64_t after, Cancel *stop, bool drain,
                   void (*on_row)(void *ctx, const StoredEvent *row), void *ctx);
typedef struct BedPrompts BedPrompts; // desktop.c: "bed clear? print next" as a desktop notification
typedef struct Desktop {              // how to ask, in plain text; tests replace it. The clicked action or STR_NONE
    Str (*ask)(void *ctx, Arena *a, Str title, Str body, const StrPair *actions, size_t count, Cancel *cancel);
    void *ctx;
} Desktop;
BedPrompts *bed_prompts_start(EventStore *events, PrintManager *printing, Desktop desktop);
void bed_prompts_stop(BedPrompts *b);
Desktop desktop_system(void);             // the system's own way to ask: desktop_<system>.c
Desktop desktop_notify_send(Str program); // a program that takes notify-send's arguments; keeps a copy

typedef struct PrintPhotos PrintPhotos; // photos.c: the camera while a print runs, and once after it
PrintPhotos *print_photos_new(PrintLog *log, PrintManager *printing, Devices *devices,
                              int64_t every_ms); // 0: only after
void print_photos_resume(PrintPhotos *p);
void print_photos_start(PrintPhotos *p, const PrintRequest *r);
void print_photos_stop(PrintPhotos *p, Str request_id);
void print_photos_after(PrintPhotos *p, const PrintRequest *r);
void print_photos_free(PrintPhotos *p);

typedef struct PrintLogger PrintLogger; // memory.c: writes each print that ends to the world log and the print log
PrintLogger *print_logger_start(EventStore *events, WorldLog *world, PrintManager *printing, Devices *devices,
                                PrintLog *log, PrintPhotos *photos); // log, photos may be null
void print_logger_stop(PrintLogger *l);

// ---- commands. Each returns the exit code ---------------------------------------------------------------------------
int command_health(Str url, Str config_path);
int command_doctor(Str config_path);
int command_print_schema(void);
int command_print_log(bool json, Str config_path);
int command_allow_roots(Str config_path);                            // unit_linux.c, install.c
void closed_folders(Arena *a, const StrList *folders, StrList *out); // folders the installed service may not write to
int command_sim(int argc, char **argv);                              // sim.c: `physical-server sim ...`
