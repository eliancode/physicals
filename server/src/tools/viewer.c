// The viewer app: the workbench (`apps/viewer.html`) as this server has it, the MCP resource a card is made from
// (`apps/card.html` around it) and `GET /viewer/app`, where a saved card asks for a newer one. Also the small things
// the three HTTP doors of this component share.
#include "base/hash.h"
#include "tools/internal.h"

static const char viewer_html[] = {
#embed "../../apps/viewer.html"
};
static const char card_html[] = {
#embed "../../apps/card.html"
};
static const char geist_woff2[] = {
#embed "../../apps/fonts/geist-latin.woff2"
};
// The typeface's licence goes where the typeface goes, also into offline queue and status cards.
static const char geist_license[] = {
#embed "../../apps/fonts/Geist-OFL.txt"
};

#define EMBEDDED(array) ((Str){(array), sizeof(array)})

void viewer_app(Arena *a, Str server_url, ViewerApp *out) {
    Str geist = base64_encode(a, EMBEDDED(geist_woff2));
    Str html = EMBEDDED(viewer_html);
    html = str_replace(a, html, S("__VIEWER_DATA_URL__"), str_fmt(a, "%.*s/viewer/data", STR_ARG(server_url)));
    html = str_replace(a, html, S("__VIEWER_QUEUE_URL__"), str_fmt(a, "%.*s/viewer/queue", STR_ARG(server_url)));
    html = str_replace(a, html, S("__GEIST_LICENSE__"), EMBEDDED(geist_license));
    html = str_replace(a, html, S("__GEIST_WOFF2__"), geist);
    *out = (ViewerApp){.server_url = str_dup(a, server_url), .html = html, .version = sha256_hex(a, html)};
}

// The host saves this resource with each card, and from then on the card asks `/viewer/app` for a newer workbench. The
// workbench loads three.js from jsdelivr and fetches from this server; the CSP must declare both, and a saved card
// keeps the CSP it was made with, so a newer workbench cannot use further hosts in old cards.
//
// `card_token` lets the queue card read the queue and start prints (card.c); empty means the card only shows what the
// tool result said.
void viewer_resource(Arena *a, const ViewerApp *v, Str card_token, McpResource *out) {
    // Inside a script element `<` could end it, so it goes in escaped.
    Json html = json_from_str(v->html);
    Str app = str_replace(a, json_text(a, &html), S("<"), S("\\u003c"));
    Str text = EMBEDDED(card_html);
    text = str_replace(a, text, S("__CARD_SERVER__"), v->server_url);
    text = str_replace(a, text, S("__CARD_TOKEN__"), card_token);
    text = str_replace(a, text, S("__CARD_VERSION__"), v->version);
    text = str_replace(a, text, S("__CARD_APP__"), app);

    Json resources = json_arr();
    json_push(a, &resources, json_lit("https://cdn.jsdelivr.net"));
    Json connect = json_arr();
    json_push(a, &connect, json_from_str(str_dup(a, v->server_url)));
    Json csp = json_obj();
    json_set(a, &csp, "resourceDomains", resources);
    json_set(a, &csp, "connectDomains", connect);
    Json ui = json_obj();
    json_set(a, &ui, "csp", csp);
    json_set(a, &ui, "prefersBorder", json_from_bool(true));
    Json meta = json_obj();
    json_set(a, &meta, "ui", ui);

    *out = (McpResource){.uri = S(VIEWER_URI),
                         .name = S("Physical tools workbench"),
                         .mime_type = S("text/html;profile=mcp-app"),
                         .text = text,
                         .meta = meta};
}

// ---- GET /viewer/app
// -------------------------------------------------------------------------------------------------

// Saved cards rely on this answer, so it can gain fields but not change.
static void current_app(void *ctx, HttpReq *req, HttpRes *res) {
    const ViewerApp *v = ctx;
    QueryField have = {.name = "have"};
    if (!query_fields(req, res, &have, 1)) return;
    // The card's frame is sandboxed, so its origin is `null`.
    header_set(res->a, &res->headers, "access-control-allow-origin", S("*"));
    if (str_eq(str_is_some(have.value) ? have.value : S(""), v->version)) {
        res->status = 204;
        return;
    }
    Json body = json_obj();
    json_set(res->a, &body, "app", json_lit("physical-viewer"));
    json_set(res->a, &body, "version", json_from_str(v->version));
    json_set(res->a, &body, "html", json_from_str(v->html));
    res_json(res, 200, &body);
}

void viewer_routes(Router *router, const ViewerApp *v) {
    router_add(router, "GET", "/viewer/app", current_app, (void *)v, 0);
}

// ---- shared by the HTTP doors
// ----------------------------------------------------------------------------------------

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// As `form_urlencoded`: `+` is a space, what is not an escape stays, and bytes that are no UTF-8 are replaced.
static Str form_decode(Arena *a, Str s) {
    char *out = arena_alloc(a, s.len + 1);
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        int hi = c == '%' && i + 2 < s.len ? hex_digit(s.ptr[i + 1]) : -1;
        int lo = hi >= 0 ? hex_digit(s.ptr[i + 2]) : -1;
        if (lo >= 0) {
            c = (char)(hi * 16 + lo);
            i += 2;
        } else if (c == '+') {
            c = ' ';
        }
        out[n++] = c;
    }
    return utf8_lossy(a, (Str){out, n});
}

static bool bad_query(HttpRes *res, Str why) {
    res_text(res, 400, "text/plain; charset=utf-8",
             str_fmt(res->a, "Failed to deserialize query string: %.*s", STR_ARG(why)));
    return false;
}

// Null when `text` is an unsigned integer, else why not, in the words of Rust's `ParseIntError`.
static const char *parse_number(Str text, uint64_t *out) {
    if (!text.len) return "cannot parse integer from empty string";
    if (str_to_u64(text, out)) return nullptr;
    size_t from = text.ptr[0] == '+' ? 1 : 0;
    bool digits = from < text.len;
    for (size_t i = from; i < text.len; i++) digits = digits && text.ptr[i] >= '0' && text.ptr[i] <= '9';
    return digits ? "number too large to fit in target type" : "invalid digit found in string";
}

bool query_fields(const HttpReq *req, HttpRes *res, QueryField *fields, size_t count) {
    for (size_t i = 0; i < count; i++) fields[i].value = STR_NONE, fields[i].parsed = 0;
    Str rest = str_is_some(req->query) ? req->query : S(""), part;
    while (str_next_split(&rest, '&', &part)) {
        if (!part.len) continue;
        Str name, value;
        if (!str_cut(part, S("="), &name, &value)) value = S("");
        name = form_decode(req->a, name);
        for (size_t i = 0; i < count; i++) {
            QueryField *f = &fields[i];
            if (!str_eq(name, str_from(f->name))) continue;
            if (str_is_some(f->value)) return bad_query(res, str_fmt(res->a, "duplicate field `%s`", f->name));
            f->value = form_decode(req->a, value);
            const char *why = f->number ? parse_number(f->value, &f->parsed) : nullptr;
            if (why) return bad_query(res, str_fmt(res->a, "%s: %s", f->name, why));
        }
    }
    for (size_t i = 0; i < count; i++)
        if (fields[i].required && !str_is_some(fields[i].value))
            return bad_query(res, str_fmt(res->a, "missing field `%s`", fields[i].name));
    return true;
}

bool is_json_request(const HttpReq *req) {
    Str type = header_get(&req->headers, "content-type");
    if (!str_is_some(type)) return false;
    Str essence, parameters;
    str_cut(type, S(";"), &essence, &parameters);
    return str_eq_nocase(str_trim(essence), S("application/json"));
}

bool body_fits(const HttpReq *req, HttpRes *res) {
    if (!req->body_too_big) return true;
    res_text(res, 413, "text/plain; charset=utf-8", S("Failed to buffer the request body: length limit exceeded"));
    return false;
}
