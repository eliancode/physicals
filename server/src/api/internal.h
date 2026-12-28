// What the files of the API share. Not for other components.
#pragma once
#include "api/api.h"

void api_fail_str(HttpRes *res, int status, const char *code, Str message);
void api_fail_internal(HttpRes *res, Str detail); // logs the detail, tells the client nothing about it
void api_fail_not_found(HttpRes *res, Str what);  // 404 "<what> not found"
void api_fail_print(HttpRes *res, const Err *err);
void api_fail_store(HttpRes *res, const Err *err);
// A 200 (or `status`) answer with what was written to `body`, which is freed.
void api_send(HttpRes *res, int status, Buf *body);
void api_send_type(HttpRes *res, int status, const Type *type, const void *value);

// Request bodies and queries. False: the answer is already in res.
bool api_json_body(HttpReq *req, HttpRes *res, const Type *type, void *out);
// The same for a body that may be left out: then `out` keeps what it held. The content type is not looked at.
bool api_optional_json_body(HttpReq *req, HttpRes *res, const Type *type, void *out);
bool api_query_i64(HttpReq *req, HttpRes *res, const char *name, int64_t *out);
bool api_query_bool(HttpReq *req, HttpRes *res, const char *name, bool *out);

// The status of every printer, asked at the same time. One that fails or does not answer in time is offline.
typedef struct DeviceProbe {
    DeviceStatus status;
    bool answered; // the driver gave a status in time
} DeviceProbe;
void api_probe_devices(Arena *a, const PrinterRefs *printers, int64_t timeout_ms, DeviceProbe *out);

void api_health(void *ctx, HttpReq *req, HttpRes *res);
void api_device_list(void *ctx, HttpReq *req, HttpRes *res);
void api_device_status(void *ctx, HttpReq *req, HttpRes *res);
void api_start_next(void *ctx, HttpReq *req, HttpRes *res);
void api_print_request(void *ctx, HttpReq *req, HttpRes *res);
void api_cancel_request(void *ctx, HttpReq *req, HttpRes *res);
void api_queue(void *ctx, HttpReq *req, HttpRes *res);
void api_reorder_queue(void *ctx, HttpReq *req, HttpRes *res);
void api_spools(void *ctx, HttpReq *req, HttpRes *res);
void api_add_spool(void *ctx, HttpReq *req, HttpRes *res);
void api_load_spool(void *ctx, HttpReq *req, HttpRes *res);
void api_set_spool_weight(void *ctx, HttpReq *req, HttpRes *res);
void api_spool_history(void *ctx, HttpReq *req, HttpRes *res);
void api_remove_spool(void *ctx, HttpReq *req, HttpRes *res);
void api_blob(void *ctx, HttpReq *req, HttpRes *res);
void api_stream(void *ctx, HttpReq *req, HttpRes *res);
