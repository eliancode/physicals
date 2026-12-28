// Print requests, the shared queue and filament. Person-only calls: no agent tool reaches these routes.
//
// The one way a real print starts from here is POST /v1/devices/{id}/start-next with a body that says that the bed is
// clear and the filament is loaded.
#include "api/internal.h"

#include <math.h>

typedef struct ReorderQueue {
    StrList order; // the queued requests, the first to print first
} ReorderQueue;
typedef struct LoadSpool {
    Str device_id; // the printer the spool goes into; absent unloads it
} LoadSpool;

static const Field reorder_fields[] = {FIELD(ReorderQueue, order, T_STR_LIST), FIELDS_END};
static const Type reorder_type = TYPE_STRUCT(ReorderQueue, reorder_fields);
static const Field load_fields[] = {FIELD(LoadSpool, device_id, T_OPT_STR), FIELDS_END};
static const Type load_type = TYPE_STRUCT(LoadSpool, load_fields);

static bool device_exists(const ApiState *s, HttpReq *req, HttpRes *res, Str id) {
    Printer *printer = devices_get(s->devices, id);
    if (printer) {
        printer_unref(printer);
        return true;
    }
    Buf b = {};
    buf_str(&b, S("device "));
    buf_str(&b, id);
    api_fail_not_found(res, buf_take(&b, req->a));
    return false;
}

// The answer of a call on one print request.
static void send_request(HttpRes *res, bool ok, const PrintRequest *request, const Err *err) {
    if (ok)
        api_send_type(res, 200, &T_PRINT_REQUEST, request);
    else
        api_fail_print(res, err);
}

void api_print_request(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    PrintRequest out = {};
    Err err = {};
    bool ok = print_get(s->printing, req->a, req_param(req, "id"), &out, &err);
    send_request(res, ok, &out, &err);
}

void api_cancel_request(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    PrintRequest out = {};
    Err err = {};
    // This route is the person's: the log records who cancelled.
    bool ok = print_cancel(s->printing, req->a, req_param(req, "id"), ACTOR_PERSON, &out, &err);
    send_request(res, ok, &out, &err);
}

void api_queue(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    QueueView view = {};
    print_queue(s->printing, req->a, &view);
    api_send_type(res, 200, &T_QUEUE_VIEW, &view);
}

void api_reorder_queue(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    ReorderQueue body = {};
    if (!api_json_body(req, res, &reorder_type, &body)) return;
    Index *seen = index_new(req->a, body.order.len);
    for (size_t i = 0; i < body.order.len; i++) {
        if (!index_put(seen, body.order.items[i], i)) {
            api_fail(res, 422, "duplicate_ids", "a request appears twice in the new order");
            return;
        }
    }
    Err err = {};
    if (!print_reorder(s->printing, req->a, &body.order, &err)) {
        api_fail_print(res, &err);
        return;
    }
    res->status = 204;
}

// The person arms the next queued print. Refused unless the body confirms both that the bed is clear and that the
// filament is loaded; the print manager checks the rest.
void api_start_next(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    bool level_bed = false;
    StartPrint said = {};
    if (!api_query_bool(req, res, "level_bed", &level_bed) || !api_json_body(req, res, &T_START_PRINT, &said)) return;
    if (!(said.bed_clear && said.filament_loaded)) {
        api_fail(res, 422, "confirmation_required",
                 "a print starts only when both bed_clear and filament_loaded are true");
        return;
    }
    Str device_id = req_param(req, "id");
    if (!device_exists(s, req, res, device_id)) return;
    said.level_bed = said.level_bed || level_bed;
    PrintRequest out = {};
    Err err = {};
    bool ok = print_start_next(s->printing, req->a, device_id, said, &out, &err);
    send_request(res, ok, &out, &err);
}

void api_spools(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    SpoolList spools = {};
    print_spools(s->printing, req->a, &spools);
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("spools"));
    jw_arr(&w);
    list_for(const Spool, spool, &spools) type_write(&w, &T_SPOOL, spool);
    jw_arr_end(&w);
    jw_obj_end(&w);
    api_send(res, 200, &b);
}

void api_add_spool(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    AddSpool add = {};
    if (!api_json_body(req, res, &T_ADD_SPOOL, &add)) return;
    const char *problem = nullptr;
    if (!str_trim(add.material).len || !str_trim(add.color).len)
        problem = "a spool needs a material and a color";
    else if (!(isfinite(add.initial_g) && add.initial_g > 0 && add.initial_g <= 20000))
        problem = "initial_g must be a weight in grams between 0 and 20000";
    else if (add.diameter_mm.has && !(isfinite(add.diameter_mm.v) && add.diameter_mm.v > 0 && add.diameter_mm.v <= 5))
        problem = "diameter_mm must be between 0 and 5";
    if (problem) {
        api_fail(res, 422, "invalid_spool", "%s", problem);
        return;
    }
    Spool out = {};
    Err err = {};
    if (!print_add_spool(s->printing, req->a, &add, &out, &err)) {
        api_fail_print(res, &err);
        return;
    }
    api_send_type(res, 201, &T_SPOOL, &out);
}

void api_load_spool(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    LoadSpool body = {.device_id = STR_NONE};
    if (!api_optional_json_body(req, res, &load_type, &body)) return;
    if (str_is_some(body.device_id) && !device_exists(s, req, res, body.device_id)) return;
    Err err = {};
    if (!print_load_spool(s->printing, req->a, req_param(req, "id"), body.device_id, &err)) {
        api_fail_print(res, &err);
        return;
    }
    res->status = 204;
}

void api_set_spool_weight(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    SetSpoolWeight body = {.note = STR_NONE};
    if (!api_json_body(req, res, &T_SET_SPOOL_WEIGHT, &body)) return;
    Spool out = {};
    Err err = {};
    if (!print_set_spool_weight(s->printing, req->a, req_param(req, "id"), body.remaining_g, body.note, ACTOR_PERSON,
                                &out, &err)) {
        api_fail_print(res, &err);
        return;
    }
    api_send_type(res, 200, &T_SPOOL, &out);
}

void api_spool_history(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    SpoolHistory out = {};
    Err err = {};
    if (!print_spool_history(s->printing, req->a, req_param(req, "id"), &out, &err)) {
        api_fail_print(res, &err);
        return;
    }
    api_send_type(res, 200, &T_SPOOL_HISTORY, &out);
}

void api_remove_spool(void *ctx, HttpReq *req, HttpRes *res) {
    const ApiState *s = ctx;
    Err err = {};
    if (!print_remove_spool(s->printing, req->a, req_param(req, "id"), &err)) {
        api_fail_print(res, &err);
        return;
    }
    res->status = 204;
}
