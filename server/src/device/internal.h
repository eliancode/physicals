// What the files of this component share and nothing outside it needs, except the tests.
#pragma once
#include "device/device.h"

#define PLUGIN_PROTOCOL_VERSION 1u

// The registry's reconnect thread sets this around `connect`, so that a driver which waits for something (a plugin's
// handshake) gives up at once when the device is removed or the registry ends. Per thread, so it needs no lock.
extern _Thread_local Cancel *device_connect_abort;

// A message for `updates` holding a deep copy of the status.
Msg *device_status_msg(const DeviceStatus *s);

// ---- one line of a plugin's stdout ----------------------------------------------------------------------------------
typedef enum LineKind { LINE_BAD, LINE_IGNORED, LINE_STATUS, LINE_RESPONSE } LineKind;
typedef struct PluginLine {
    LineKind kind;
    Str why;             // LINE_BAD
    DeviceStatus status; // LINE_STATUS, without the device id
    uint64_t id;         // LINE_RESPONSE, like the rest
    bool ok;
    Json result;
    DeviceErr error_kind;
    Str error_message;
} PluginLine;
void plugin_parse_line(Arena *a, Str line, PluginLine *out); // `out` points into the arena
// A status as a plugin reports it; the timestamp is now and the device id is left empty.
bool plugin_read_status(Arena *a, const Json *v, DeviceStatus *out, Err *err);

// ---- one running plugin process -------------------------------------------------------------------------------------
typedef struct Conn Conn;
typedef void (*ConnEvent)(void *ctx, DeviceStatus *status); // called on the reading thread
// `abort` (may be null) kills the process when it fires before conn_handshake_done.
Conn *conn_spawn(Arena *a, const PluginConfig *config, ConnEvent on_event, void *ctx, Cancel *abort, Err *err);
void conn_handshake_done(Conn *c);
Conn *conn_ref(Conn *c);
void conn_unref(Conn *c); // the last one kills the process and waits for it
bool conn_is_closed(const Conn *c);
int conn_closed_fd(const Conn *c); // readable once the process is gone
bool conn_call(Conn *c, Arena *a, const char *method, Json params, uint64_t timeout_ms, Cancel *cancel, Json *result,
               Err *err);

Driver *plugin_driver_new(Arena *a, const PluginConfig *config, Err *err);
