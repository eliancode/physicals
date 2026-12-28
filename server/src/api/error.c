// Every error has one shape. Messages that reach a client are written here or are a refusal's reason; anything
// unexpected is a plain 500, so an answer cannot leak paths or internals.
#include "api/internal.h"

#define COMPONENT "physical_api"

void api_send(HttpRes *res, int status, Buf *body) {
    res_text(res, status, "application/json", buf_take(body, res->a));
}

void api_send_type(HttpRes *res, int status, const Type *type, const void *value) {
    res_text(res, status, "application/json", type_to_text(res->a, type, value));
}

void api_fail_str(HttpRes *res, int status, const char *code, Str message) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("error"));
    jw_str(&w, message);
    jw_key(&w, S("code"));
    jw_str(&w, str_from(code));
    jw_obj_end(&w);
    api_send(res, status, &b);
}

void api_fail(HttpRes *res, int status, const char *code, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str message = str_vfmt(res->a, fmt, args);
    va_end(args);
    api_fail_str(res, status, code, message);
}

void api_fail_internal(HttpRes *res, Str detail) {
    log_error("internal error serving a request: %.*s", STR_ARG(detail));
    api_fail_str(res, 500, "internal", S("internal error"));
}

void api_fail_not_found(HttpRes *res, Str what) {
    Buf b = {};
    buf_str(&b, what);
    buf_str(&b, S(" not found"));
    api_fail_str(res, 404, "not_found", buf_take(&b, res->a));
}

void api_fail_print(HttpRes *res, const Err *err) {
    switch ((PrintErr)err->kind) {
    case PRINT_NOT_FOUND: api_fail_not_found(res, err->msg); return;
    case PRINT_REFUSED: api_fail_str(res, 409, "refused", err->msg); return;
    case PRINT_OTHER: break;
    }
    api_fail_internal(res, err->msg);
}

void api_fail_store(HttpRes *res, const Err *err) {
    if (err->kind != STORE_NOT_FOUND) {
        api_fail_internal(res, err->msg);
        return;
    }
    Str what = err->msg, prefix = S("not found: ");
    api_fail_not_found(res, str_starts(what, prefix) ? str_from_pos(what, prefix.len) : what);
}
