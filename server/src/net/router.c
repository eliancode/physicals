// Routes as axum (and its matcher, matchit) match them: on the path as it was sent, `{name}` taking one segment.
// A parameter may be empty in the middle of a pattern, not at its end.
#include "net/internal.h"

enum { DEFAULT_MAX_BODY = 2 << 20 };

typedef struct Route {
    Str method, pattern;
    HttpHandler fn;
    void *ctx;
    size_t max_body;
} Route;

struct Router {
    Arena *a;
    LIST(Route) routes; // in the order they were added: `Allow` follows it
    HttpHandler fallback, not_allowed;
    void *fallback_ctx, *not_allowed_ctx;
};

Router *router_new(Arena *a) {
    Router *r = NEW(a, Router);
    r->a = a;
    return r;
}

void router_add(Router *r, const char *method, const char *pattern, HttpHandler fn, void *ctx, size_t max_body) {
    Route route = {str_dup(r->a, str_from(method)), str_dup(r->a, str_from(pattern)), fn, ctx,
                   max_body ? max_body : DEFAULT_MAX_BODY};
    list_push(r->a, &r->routes, route);
}

void router_fallback(Router *r, HttpHandler fn, void *ctx) {
    r->fallback = fn;
    r->fallback_ctx = ctx;
}

void router_method_not_allowed(Router *r, HttpHandler fn, void *ctx) {
    r->not_allowed = fn;
    r->not_allowed_ctx = ctx;
}

static bool is_param(Str segment) {
    return segment.len >= 2 && segment.ptr[0] == '{' && segment.ptr[segment.len - 1] == '}';
}

static bool matches(Str pattern, Str path) {
    if (!path.len || path.ptr[0] != '/') return false;
    Str want, got;
    while (str_next_split(&pattern, '/', &want)) {
        if (!str_next_split(&path, '/', &got)) return false;
        bool last = !str_is_some(pattern);
        if (is_param(want)) {
            if (last && !got.len) return false;
        } else if (!str_eq(want, got)) {
            return false;
        }
    }
    return !str_next_split(&path, '/', &got);
}

// Whether `a` wins over `b` for a path both match: the one with a literal where the other first has a parameter.
static bool more_literal(Str a, Str b) {
    Str x, y;
    while (str_next_split(&a, '/', &x) && str_next_split(&b, '/', &y))
        if (is_param(x) != is_param(y)) return is_param(y);
    return false;
}

static Str best_pattern(const Router *r, Str path) {
    Str best = STR_NONE;
    list_for(const Route, it,
             &r->routes) if (matches(it->pattern, path) && (!str_is_some(best) || more_literal(it->pattern, best)))
        best = it->pattern;
    return best;
}

static const Route *find_route(const Router *r, Str pattern, Str method) {
    list_for(const Route, it, &r->routes) if (str_eq(it->pattern, pattern) && str_eq(it->method, method)) return it;
    if (str_eq(method, S("HEAD"))) return find_route(r, pattern, S("GET"));
    return nullptr;
}

bool router_max_body(const Router *r, Str method, Str path, size_t *max_body) {
    Str pattern = best_pattern(r, path);
    const Route *route = str_is_some(pattern) ? find_route(r, pattern, method) : nullptr;
    *max_body = route ? route->max_body : DEFAULT_MAX_BODY;
    return route != nullptr;
}

static void add_allowed(Buf *b, const char *method) {
    Str rest = buf_view(b), part, want = str_from(method);
    while (str_next_split(&rest, ',', &part))
        if (str_eq(part, want)) return;
    if (b->len) buf_char(b, ',');
    buf_str(b, want);
}

static Str allowed_methods(const Router *r, Str pattern, Arena *a) {
    Buf b = {};
    list_for(const Route, it, &r->routes) {
        if (!str_eq(it->pattern, pattern)) continue;
        add_allowed(&b, str_c(a, it->method));
        if (str_eq(it->method, S("GET"))) add_allowed(&b, "HEAD");
    }
    return buf_take(&b, a);
}

// Fills req->params. False when one is not UTF-8; res then holds axum's answer.
static bool take_params(Str pattern, HttpReq *req, HttpRes *res) {
    Str path = req->path, want, got;
    req->params.len = 0;
    while (str_next_split(&pattern, '/', &want) && str_next_split(&path, '/', &got)) {
        if (!is_param(want)) continue;
        Str name = str_dup(req->a, str_sub(want, 1, want.len - 1));
        Str value = http_decode_lenient(req->a, got, false);
        if (!utf8_valid(value)) {
            res_text(res, 400, "text/plain; charset=utf-8",
                     str_fmt(res->a, "Invalid URL: Invalid UTF-8 in `%.*s`", STR_ARG(name)));
            return false;
        }
        list_push(req->a, &req->params, ((StrPair){name, value}));
    }
    return true;
}

void router_dispatch(const Router *r, HttpReq *req, HttpRes *res) {
    if (!res->a) res->a = req->a;
    if (!res->status) res->status = 200;
    Str pattern = best_pattern(r, req->path);
    if (!str_is_some(pattern)) {
        if (r->fallback)
            r->fallback(r->fallback_ctx, req, res);
        else
            res->status = 404;
        return;
    }
    const Route *route = find_route(r, pattern, req->method);
    if (route) {
        if (take_params(pattern, req, res)) route->fn(route->ctx, req, res);
        return;
    }
    res->status = 405;
    if (r->not_allowed) r->not_allowed(r->not_allowed_ctx, req, res);
    header_set(res->a, &res->headers, "allow", allowed_methods(r, pattern, res->a));
}

Str req_param(const HttpReq *r, const char *name) {
    Str want = str_from(name);
    list_for(const StrPair, it, &r->params) if (str_eq(it->key, want)) return it->value;
    return STR_NONE;
}

Str req_query(const HttpReq *r, const char *name) {
    Str rest = r->query, part, want = str_from(name);
    if (!str_is_some(rest)) return STR_NONE;
    while (str_next_split(&rest, '&', &part)) {
        if (!part.len) continue;
        Str key, value;
        if (!str_cut(part, S("="), &key, &value)) value = S("");
        if (str_eq(http_decode_lenient(r->a, key, true), want))
            return utf8_lossy(r->a, http_decode_lenient(r->a, value, true));
    }
    return STR_NONE;
}

void res_text(HttpRes *res, int status, const char *content_type, Str body) {
    res->status = status;
    if (content_type) header_set(res->a, &res->headers, "content-type", str_from(content_type));
    res->body = body;
}

void res_json(HttpRes *res, int status, const Json *v) {
    res_text(res, status, "application/json", json_text(res->a, v));
}
