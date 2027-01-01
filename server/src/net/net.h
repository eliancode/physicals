// Sockets, HTTP/1.1, WebSocket, TLS and MQTT 3.1.1. Blocking calls with deadlines; every wait ends early when its
// Cancel fires. err->kind is one of NetErr.
#pragma once
#include "base/json.h"
#include "base/os.h"

typedef enum NetErr {
    NET_OTHER,
    NET_REFUSED,
    NET_TIMEOUT,
    NET_UNREACHABLE,
    NET_NAME,
    NET_CLOSED,
    NET_CANCELLED,
    NET_PROTOCOL,
    NET_TLS,
    NET_TOO_BIG,
} NetErr;

// ---- streams --------------------------------------------------------------------------------------------------------
typedef struct Conn Conn; // a TCP or TLS connection. One thread reads and one writes at a time
// Everywhere here timeout_ms < 0 waits forever and 0 does not wait. The messages of conn_read and conn_write are
// constants (they have no arena).
Conn *conn_dial(Arena *a, Str host, uint16_t port, bool tls, int64_t timeout_ms, Cancel *cancel, Err *err);
Conn *conn_from_fd(int fd);
void conn_close(Conn *c);    // frees it
void conn_shutdown(Conn *c); // unblocks other threads that use it
ptrdiff_t conn_read(Conn *c, void *buf, size_t len, int64_t timeout_ms, Cancel *cancel,
                    Err *err); // 0: closed; -1: error
bool conn_write(Conn *c, const void *data, size_t len, int64_t timeout_ms, Cancel *cancel, Err *err); // all of it
int conn_fd(const Conn *c);
int tcp_listen(Arena *a, Str ip, uint16_t port, Err *err); // -1 on failure; port 0 picks a free one
uint16_t socket_port(int fd);

// ---- URLs -----------------------------------------------------------------------------------------------------------
typedef struct Url {
    Str scheme, host, path;
    uint16_t port;
} Url; // path includes the query; at least "/"
bool url_parse(Arena *a, Str text, Url *out, Err *err);
Str url_decode(Arena *a, Str s, bool plus_is_space); // STR_NONE when it is malformed
Str url_encode(Arena *a, Str s);

typedef struct Header {
    Str name, value;
} Header;
typedef LIST(Header) Headers;
Str header_get(const Headers *h, const char *name); // ignores case; STR_NONE when absent
void header_set(Arena *a, Headers *h, const char *name, Str value);

// ---- HTTP client ----------------------------------------------------------------------------------------------------
typedef struct HttpClient HttpClient; // keeps one connection per host open for reuse; not shared between threads
HttpClient *http_client_new(void);
void http_client_free(HttpClient *c);
typedef struct HttpCall {
    const char *method; // null: GET
    Str url;            // http:// or https://. Certificates are checked against the system's roots
    Headers headers;
    Str body;
    bool (*body_next)(void *ctx, Str *chunk); // instead of body: gives chunks until false; content_length must be set
    void *body_ctx;
    uint64_t content_length;
    int64_t timeout_ms;                   // the whole call, 0: 30 s
    int64_t idle_timeout_ms;              // no byte for this long, 0: none
    int max_redirects;                    // 0: none are followed
    size_t max_body;                      // 0: 64 MiB. Ignored with on_data
    bool (*on_data)(void *ctx, Str data); // gets the body as it comes instead of `body` below; false stops the call
    void *data_ctx;
    Cancel *cancel;
    bool no_retry;   // never send the request a second time (with body_next, it is not once a chunk was taken)
    bool reuse_only; // only over the connection kept from an earlier call, else NET_CLOSED; also never retried
} HttpCall;
typedef struct HttpReply {
    int status;
    Headers headers;
    Str body;
    Str final_url;
} HttpReply;
bool http_call(Arena *a, HttpClient *c, const HttpCall *call, HttpReply *out, Err *err); // any status is a success

// ---- HTTP server ----------------------------------------------------------------------------------------------------
typedef struct HttpReq {
    Arena *a;                        // freed after the answer
    Str method, target, path, query; // path is still percent-encoded
    Headers headers;
    Str body;
    bool body_too_big;    // over the route's limit; `body` is empty
    LIST(StrPair) params; // from {name} in the route, decoded
    Str peer;             // "127.0.0.1"
    Cancel *shutdown;
    Conn *conn;
    bool http10; // the request was HTTP/1.0
} HttpReq;
typedef struct HttpRes {
    Arena *a;
    int status; // starts as 200
    Headers headers;
    Str body;
    bool taken; // the handler took the connection over (WebSocket); nothing more is sent
} HttpRes;
Str req_param(const HttpReq *r, const char *name);
Str req_query(const HttpReq *r, const char *name); // decoded; STR_NONE when absent
void res_text(HttpRes *res, int status, const char *content_type, Str body);
void res_json(HttpRes *res, int status, const Json *v);

typedef void (*HttpHandler)(void *ctx, HttpReq *req, HttpRes *res);
typedef struct Router Router;
Router *router_new(Arena *a);
// method "GET" also answers HEAD, as axum does. pattern: "/v1/devices/{id}/status". max_body 0: 2 MiB (axum's default).
void router_add(Router *r, const char *method, const char *pattern, HttpHandler fn, void *ctx, size_t max_body);
void router_fallback(Router *r, HttpHandler fn, void *ctx); // no route has that path
void router_method_not_allowed(Router *r, HttpHandler fn,
                               void *ctx); // the path exists, the method does not; `Allow` is set
void router_dispatch(const Router *r, HttpReq *req, HttpRes *res); // also for tests, without a socket

typedef struct HttpServer HttpServer;
// Serves on a listening socket: one thread per connection, keep-alive, at most max_conns (0: 256) at once. Header
// lines and sizes are limited; a slow client is dropped after 30 s without a complete request head.
HttpServer *http_serve(int listen_fd, const Router *router, int max_conns, Cancel *shutdown);
void http_server_join(HttpServer *s, int64_t grace_ms); // after shutdown fired: waits for running requests, then closes

// ---- WebSocket ------------------------------------------------------------------------------------------------------
typedef struct Ws Ws;
bool ws_wanted(const HttpReq *req);                           // the request asks for an upgrade
Ws *ws_accept(HttpReq *req, HttpRes *res);                    // null: the answer is already in res (400, 426)
Ws *ws_dial(Arena *a, Str url, int64_t timeout_ms, Err *err); // a client, for tests
typedef enum WsKind { WS_TEXT, WS_BINARY, WS_CLOSE, WS_TIMEOUT, WS_GONE } WsKind;
WsKind ws_recv(Ws *ws, Arena *a, Str *data, int *close_code, int64_t timeout_ms,
               int also_fd); // answers pings; WS_TIMEOUT also when also_fd is readable
WsKind ws_recv_or(Ws *ws, Arena *a, Str *data, int *close_code, int64_t timeout_ms, const int *also,
                  size_t count); // the same for several descriptors; -1 is passed over
bool ws_send_text(Ws *ws, Str text);
void ws_close(Ws *ws, int code, Str reason); // sends a close frame, waits briefly for the other side, frees it

// ---- MQTT 3.1.1 client ----------------------------------------------------------------------------------------------
typedef struct Mqtt Mqtt; // one background thread reads and keeps the connection alive
typedef struct MqttOptions {
    Str host;
    uint16_t port;
    Str client_id, username, password;
    uint16_t keep_alive_s;
    int64_t timeout_ms;
    size_t max_packet;                                     // 0: 1 MiB
    void (*on_message)(void *ctx, Str topic, Str payload); // on the background thread
    void (*on_lost)(void *ctx, Str reason);                // once, on the background thread
    void *ctx;
} MqttOptions;
// err->kind NET_REFUSED with "bad user name or password" and so on when the broker turns the login down.
Mqtt *mqtt_connect(Arena *a, const MqttOptions *o, Cancel *cancel, Err *err);
bool mqtt_subscribe(Mqtt *m, Arena *a, Str topic, int qos, int64_t timeout_ms, Err *err); // waits for the SUBACK
bool mqtt_publish(Mqtt *m, Arena *a, Str topic, Str payload, int qos, int64_t timeout_ms,
                  Err *err); // qos 1 waits for the PUBACK
void mqtt_close(Mqtt *m);    // says goodbye, joins the thread, frees it

// ---- UDP ------------------------------------------------------------------------------------------------------------
// Sends one datagram and calls on_reply for every answer until the time is over or it returns false.
bool udp_ask(Arena *a, Str host, uint16_t port, Str data, bool broadcast, int64_t timeout_ms,
             bool (*on_reply)(void *ctx, Str from_ip, Str data), void *ctx, Err *err);
