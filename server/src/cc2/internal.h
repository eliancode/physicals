// What the files of the Centauri Carbon 2 driver share, and what its tests reach into. Not for other components.
//
// Failures that reach a caller carry a DeviceErr kind, except in http.c, whose errors are NetErr kinds.
#pragma once
#include "cc2/cc2.h"
#include "net/net.h"

// The longest wait that is added to a clock: configured times can be any u64.
#define CC2_FOREVER_MS ((int64_t)1000000000000)

enum {
    M_STATUS = 1002,
    M_START = 1020,
    M_PAUSE = 1021,
    M_STOP = 1022,
    M_RESUME = 1023,
    M_HISTORY = 1036,
    M_CAMERA_STREAM = 1042, // turns the camera's stream on port 8080 on or off
    M_FILE_DETAIL = 1046,
    M_RENDER_TIME_LAPSE = 1051,
};
#define CC2_COMPOSING 12 // the machine status while it makes a time-lapse video

// Every time limit, so that tests can shorten them. The defaults are the printer's.
typedef struct Cc2Timings {
    int64_t register_ms, discovery_ms, backoff_initial_ms, backoff_max_ms;
    int64_t first_wait_ms;   // how long connect() waits for the first session to settle
    int64_t suback_grace_ms; // how long to wait for the SUBACKs before registering anyway
    int64_t mqtt_connect_ms;
    int64_t puback_ms; // how long a publisher stands waiting for the PUBACK, which nothing depends on
    uint16_t keep_alive_s;
    int64_t camera_ms, camera_start_ms, camera_retry_ms;
    int64_t http_connect_ms, chunk_ms, download_ms;
} Cc2Timings;
Cc2Timings cc2_default_timings(void);
Cc2Timings *cc2_driver_timings(Driver *d); // for tests: what the next connect() uses

// ---- driver.c -------------------------------------------------------------------------------------------------------
bool cc2_check_file_name(Arena *a, Str name, Err *err);
Json cc2_start_params(Arena *a, Str file_name, StartOptions opts);
PrinterProfile cc2_profile(Arena *a);
Str cc2_duration(Arena *a, uint64_t ms); // Rust's `{:?}` of a Duration: "300ms", "1.5s", "8s"

// ---- config.c -------------------------------------------------------------------------------------------------------
typedef struct Cc2Config {
    Str host;
    Str serial;                            // optional
    Str access_code_file, access_code_env; // exactly one
    uint32_t mqtt_port, http_port, discovery_port, camera_port;
    uint64_t poll_interval_ms, request_timeout_ms;
} Cc2Config;
bool cc2_config_read(Arena *a, const Json *config, Cc2Config *out, Err *err);
bool cc2_access_code(Arena *a, const Cc2Config *c, Str *code, Err *err);
bool cc2_serial_valid(Str s);

// ---- status.c -------------------------------------------------------------------------------------------------------
const char *cc2_error_text(int64_t code);
const char *cc2_machine_status(int64_t code, PrinterState *state);   // the label
const char *cc2_print_sub_status(int64_t code, PrinterState *state); // null: a code we do not know
void cc2_classify(Arena *a, int64_t machine, int64_t sub, Str print_state, PrinterState *state, Str *message,
                  bool *job_cancelled);
DeviceStatus cc2_map_status(Arena *a, DeviceId id, const Json *status); // a 1002 result
bool cc2_int(const Json *v, int64_t *out);                              // any number; a float is rounded

// ---- session.c: the MQTT session, one thread of its own -------------------------------------------------------------
typedef struct Cc2Session Cc2Session;
typedef struct Cc2SessionOptions {
    Str host, serial, code; // serial may be absent: it is then discovered
    uint16_t mqtt_port, discovery_port;
    uint64_t request_timeout_ms;
    Cc2Timings timings;
} Cc2SessionOptions;
typedef enum Cc2Link { LINK_STARTING, LINK_UP, LINK_DOWN } Cc2Link;

Cc2Session *cc2_session_new(const Cc2SessionOptions *o); // copies what it keeps and starts the thread
void cc2_session_stop(Cc2Session *s);                    // ends every wait; does not block
bool cc2_session_stopping(Cc2Session *s);
void cc2_session_free(Cc2Session *s); // stops and joins. No other thread may still use the session
// The link now. `why` (copied into `a`) and `refused` are set when it is down; `seq` changes with every change.
Cc2Link cc2_session_link(Cc2Session *s, Arena *a, Str *why, bool *refused, uint64_t *seq);
// Returns when the link changed since `seq`, the session is stopping, or `ms` passed (below 0: never).
void cc2_session_wait(Cc2Session *s, uint64_t seq, int64_t ms);
// Sends one request and waits for its reply, which is an object. Fails DEVICE_UNREACHABLE or, for a non-zero
// error_code, DEVICE_REFUSED. A request is sent at most once.
bool cc2_session_call(Cc2Session *s, Arena *a, int method, Json params, Cancel *cancel, Json *result, Err *err);

// ---- discovery.c ----------------------------------------------------------------------------------------------------
typedef struct Cc2Found {
    Str ip, serial, name, machine, protocol; // all but ip optional
    bool needs_access_code, lan_only;
} Cc2Found;
bool cc2_parse_reply(Arena *a, Str raw, Str from_ip, Cc2Found *out);
bool cc2_probe_serial(Arena *a, Str host, uint16_t port, int64_t wait_ms, Str *serial, Err *err);

// ---- http.c: reading the printer's HTTP replies ---------------------------------------------------------------------
typedef struct Cc2Reader {
    Conn *conn;
    Cancel *cancel;
    int64_t deadline; // mono_ms()
    Buf buf;          // buf[pos..] is not consumed yet
    size_t pos;
} Cc2Reader;
typedef struct Cc2Reply {
    int status;
    Buf body;        // the caller frees it
    bool keep_alive; // the connection may carry another request
} Cc2Reply;
// What conn_dial's message says after naming the address, which our messages name themselves.
Str cc2_dial_reason(Arena *a, Str message, Str host, uint16_t port);
void cc2_reader_free(Cc2Reader *r);
bool cc2_read_reply(Cc2Reader *r, Arena *a, size_t max_body, Cc2Reply *out, Err *err);

// ---- upload.c, time_lapse.c, camera.c -------------------------------------------------------------------------------
typedef struct Cc2Http {
    Str host, code;
    uint16_t port;
    int64_t connect_ms, chunk_ms, download_ms;
} Cc2Http;
Conn *cc2_dial_file_port(Arena *a, const Cc2Http *to, Cancel *cancel, Err *err);
// Every chunk on one connection, never retried. The name and the data are already checked.
bool cc2_upload(Arena *a, const Cc2Http *to, Str name, Str data, Cancel *cancel, Err *err);
bool cc2_download_video(Arena *a, const Cc2Http *from, Str url, Str *video, Err *err);
bool cc2_time_lapse(Cc2Session *s, const Cc2Http *http, DeviceId id, Arena *a, Str file_name, TimeLapseState *state,
                    Str *video, Err *err);
// One JPEG from the camera's stream.
bool cc2_grab_jpeg(Arena *a, Str host, uint16_t port, int64_t timeout_ms, Str *jpeg, Err *err);
