// The services the API needs, built in a temporary folder with a fake printer, and requests without a socket.
#pragma once
#include "api/api.h" // the tests include test.h themselves: the helpers define no test

typedef struct Harness {
    Arena *a;
    Str dir, events_path;
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    FakePrinter *printer; // the registry holds it
    PrintManager *printing;
    Cancel *shutdown;
    ApiState state;
    Router *router;
} Harness;

typedef struct Options {
    const char *id, *name; // of the printer: printer1, "Demo printer"
    bool no_printer;
} Options;

Harness *harness_new(Options options);
void harness_free(Harness *h);

typedef struct Reply {
    int status;
    Headers headers;
    Str body;
    Json json; // null when the body is not JSON
} Reply;

typedef struct Call {
    const char *method, *target;
    Str body; // STR_NONE: none
    const char *content_type, *header_name, *header_value;
    bool too_big;
} Call;

Reply call_full(Harness *h, Call call);
// `json` null: no body and no content type.
Reply call(Harness *h, const char *method, const char *target, const char *json);
Reply get(Harness *h, const char *target);
Reply post(Harness *h, const char *target, const char *json);

Str field(const Reply *r, const char *path); // the string there, or the value as text
BlobRef put(Harness *h, Str data);
Str seed(Harness *h);                 // files one request for the printer; its id
void log_rows(Harness *h, int count); // server_started rows

#define CHECK_ERROR(reply, status_, code_)                                                                             \
    do {                                                                                                               \
        Reply r_ = (reply);                                                                                            \
        test_checks++;                                                                                                 \
        if (r_.status != (status_) || !str_eq(field(&r_, "code"), str_from(code_)) || !field(&r_, "error").len)        \
            CHECK_FAILED("got %d %.*s, want %d %s", r_.status, STR_ARG(r_.body), (status_), (code_));                        \
    } while (0)
