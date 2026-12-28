// What the CC2 tests share: the fake printer (tests/golden/cc2/fake_printer.py), a recording proxy that stands in
// front of it, and small one-shot servers. Everything listens on 127.0.0.1 and connects only there.
#pragma once
#include "cc2/internal.h"
#include "test.h"

#define ACCESS_CODE "SECRET-7731"
#define SERIAL "F012AB"

typedef struct Fake {
    Proc proc;
    Buf pending; // bytes of its stdout not yet taken as a line
    uint16_t mqtt, http, camera, discovery;
} Fake;
void fake_start(Arena *a, Fake *f, const char *flag, const char *value); // flag and value may be null
Json fake_command(Arena *a, Fake *f, const Json *command);
void fake_apply(Arena *a, Fake *f, const Json *settings); // a `set` command
void fake_set_text(Arena *a, Fake *f, const char *settings_json);
size_t fake_requests(Arena *a, Fake *f, int method); // how many of this method it got
void fake_end(Fake *f);

typedef struct Proxy Proxy;
Proxy *proxy_new(uint16_t upstream);
uint16_t proxy_port(const Proxy *p);
void proxy_free(Proxy *p);
void proxy_kill(Proxy *p);                  // cuts every connection
void proxy_refuse(Proxy *p, bool refuse);   // new connections are closed at once
void proxy_swallow(Proxy *p, bool swallow); // nothing from the printer arrives
void proxy_reject_login(Proxy *p, int connack_code);
size_t proxy_connections(Proxy *p); // those that sent something
Str proxy_sent(Arena *a, Proxy *p, size_t conn);
size_t proxy_accept_times(Proxy *p, int64_t *ms, size_t max); // every accept, refused ones too

// A port that refuses connections for as long as *fd stays open.
uint16_t closed_port(int *fd);

// A server for one connection: reads the request, then writes the segments.
#define ANY_REQUEST SIZE_MAX // answer after the first bytes, which need not be HTTP
typedef struct Script {
    const Str *segments;
    size_t count;
    size_t body_bytes; // bytes after the request head to read before answering
    bool close;        // close after the last segment; otherwise wait for the client to leave
} Script;
typedef struct OneShot OneShot;
OneShot *one_shot(const Script *script); // copies nothing: the script outlives the server
uint16_t one_shot_port(const OneShot *s);
Str one_shot_request(Arena *a, OneShot *s);
void one_shot_free(OneShot *s);

// A file holding `content`, in a folder of its own.
Str secret_file(Arena *a, const char *content);
Json make_config(Arena *a, Str code_path, uint16_t mqtt, uint16_t http, uint16_t camera, uint16_t discovery);
// The status as the goldens write it: without the time.
Json status_value(Arena *a, const DeviceStatus *s);
// Waits for a status with this state on a subscription; false after `ms`.
bool wait_state(Sub *sub, PrinterState state, int64_t ms);
