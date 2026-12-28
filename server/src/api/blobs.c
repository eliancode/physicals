// GET /v1/blobs/{sha256}. A blob is named by what it holds, so a URL never changes its meaning and may be cached
// forever.
#include "api/internal.h"

static bool is_sha256_hex(Str s) {
    if (s.len != 64) return false;
    for (size_t i = 0; i < s.len; i++)
        if (!((s.ptr[i] >= '0' && s.ptr[i] <= '9') || (s.ptr[i] >= 'a' && s.ptr[i] <= 'f'))) return false;
    return true;
}

// Whether the client's If-None-Match names this tag. A header that is not plain text names nothing.
static bool client_has(const HttpReq *req, Str etag) {
    Str value = header_get(&req->headers, "if-none-match"), part;
    if (!str_is_some(value)) return false;
    for (size_t i = 0; i < value.len; i++) {
        unsigned char c = (unsigned char)value.ptr[i];
        if (c != '\t' && (c < 32 || c >= 127)) return false;
    }
    while (str_next_split(&value, ',', &part)) {
        part = str_trim(part);
        if (str_eq(part, etag) || str_eq(part, S("*"))) return true;
    }
    return false;
}

void api_blob(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    Str sha = req_param(req, "sha256");
    if (!is_sha256_hex(sha)) {
        api_fail(res, 400, "invalid_blob_id", "a blob id is 64 lowercase hex characters (SHA-256)");
        return;
    }
    Str etag = str_fmt(res->a, "\"%.*s\"", STR_ARG(sha)), bytes = S("");
    bool fresh = client_has(req, etag);
    Err err = {};
    if (!fresh && !blob_get(req->a, s->blobs, sha, &bytes, &err)) {
        api_fail_store(res, &err);
        return;
    }
    header_set(res->a, &res->headers, "cache-control", S("public, max-age=31536000, immutable"));
    header_set(res->a, &res->headers, "etag", etag);
    if (fresh) {
        res->status = 304;
        return;
    }
    res_text(res, 200, sniff_media_type(bytes), bytes);
    header_set(res->a, &res->headers, "x-content-type-options", S("nosniff"));
}
