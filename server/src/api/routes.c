// The routes, and the answers for what is not one. Everything version 1 lives under /v1, so that a v2 can sit beside
// it without touching stored data. docs/api-v1.md lists the routes.
#include "api/internal.h"

#define SUPPORTED_VERSION "v1"

static void versions(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("server_version"));
    jw_str(&w, s->version);
    jw_key(&w, S("supported"));
    jw_arr(&w);
    jw_str(&w, S(SUPPORTED_VERSION));
    jw_arr_end(&w);
    jw_obj_end(&w);
    api_send(res, 200, &b);
}

// `/v7/...` says that v7 is not served, so that a newer client can pick an older version.
static void not_found(void *ctx, HttpReq *req, HttpRes *res) {
    size_t from = 0;
    while (from < req->path.len && req->path.ptr[from] == '/') from++;
    Str rest = str_from_pos(req->path, from), first;
    str_cut(rest, S("/"), &first, &rest);
    bool version = first.len > 1 && first.ptr[0] == 'v';
    for (size_t i = 1; version && i < first.len; i++) version = first.ptr[i] >= '0' && first.ptr[i] <= '9';
    if (version && !str_eq(first, S(SUPPORTED_VERSION))) {
        api_fail(res, 404, "unsupported_version", "this server does not serve API %.*s; it serves: " SUPPORTED_VERSION,
                 STR_ARG(first));
        return;
    }
    api_fail(res, 404, "not_found", "no such route");
}

// The router has one such handler. /mcp and /viewer/ are not the API's: there the 405 has no body.
static void method_not_allowed(void *ctx, HttpReq *req, HttpRes *res) {
    if (str_eq(req->path, S("/mcp")) || str_starts(req->path, S("/viewer/"))) return;
    api_fail(res, 405, "method_not_allowed", "that method is not allowed on this route");
}

void api_routes(Router *r, const ApiState *s) {
    static const struct {
        const char *method, *pattern;
        HttpHandler fn;
    } routes[] = {
        {"GET", "/health", api_health},
        {"GET", "/api/versions", versions},
        {"GET", "/v1/devices", api_device_list},
        {"GET", "/v1/devices/{id}/status", api_device_status},
        // The person's calls. start-next is the only route that starts a print.
        {"POST", "/v1/devices/{id}/start-next", api_start_next},
        {"GET", "/v1/print-requests/{id}", api_print_request},
        {"POST", "/v1/print-requests/{id}/cancel", api_cancel_request},
        {"GET", "/v1/queue", api_queue},
        {"POST", "/v1/queue/reorder", api_reorder_queue},
        {"GET", "/v1/spools", api_spools},
        {"POST", "/v1/spools", api_add_spool},
        {"POST", "/v1/spools/{id}/load", api_load_spool},
        {"POST", "/v1/spools/{id}/weight", api_set_spool_weight},
        {"GET", "/v1/spools/{id}/history", api_spool_history},
        {"DELETE", "/v1/spools/{id}", api_remove_spool},
        {"GET", "/v1/blobs/{sha256}", api_blob},
        {"GET", "/v1/stream", api_stream},
    };
    for (size_t i = 0; i < COUNT_OF(routes); i++)
        router_add(r, routes[i].method, routes[i].pattern, routes[i].fn, (void *)s, 0);
    router_fallback(r, not_found, nullptr);
    router_method_not_allowed(r, method_not_allowed, nullptr);
}
