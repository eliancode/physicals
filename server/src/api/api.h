// The HTTP and WebSocket API for people's clients: GET /health, GET /api/versions and the routes under /v1.
// The list of routes is in docs/api-v1.md.
#pragma once
#include "net/net.h"
#include "printing/printing.h"

typedef struct ApiState { // everything here outlives the router
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    PrintManager *printing;
    Str data_dir; // /health reports the free space under it
    Str version;
    int64_t started;  // mono_ms()
    StrList warnings; // shown by /health
    Cancel *shutdown; // open WebSockets end when it fires
    // For tests; 0 is what the server uses.
    int64_t heartbeat_ms;     // between two pings on /v1/stream: 30 s
    int64_t probe_timeout_ms; // for a printer's status: 3 s on the device routes, 2 s in /health
} ApiState;
void api_routes(Router *r, const ApiState *s); // sets the router's fallback answers too

// {"error": message, "code": code}
void api_fail(HttpRes *res, int status, const char *code, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
// By content; never a type that a browser would run.
const char *sniff_media_type(Str bytes);
