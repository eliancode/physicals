// The cards' door: the viewer app shows a print request or the queue live and lets the person reorder, remove and start
// with a "bed is clear" button.
//
// The app cannot go through the harness for this (T3 Code refuses tool calls once the thread has stopped, which is the
// normal case when a print ends), so it talks to the server. A click is the person's own statement that the bed is
// clear, so these routes start prints without a harness prompt. Every request needs the token that the server writes
// into the viewer app's HTML: a web page cannot read that, and it is never part of a tool result, so the model does not
// see it. As with the rest of the HTTP API, this guards against mistakes and other web pages, not against a program on
// this machine that goes looking.
#include "tools/internal.h"

typedef struct Card {
    PrintManager *printing;
    Devices *devices;
    Str token;
} Card;

// In the same time for every wrong token of a length. Without a token nothing is let through.
static bool token_is(const Card *card, Str given) {
    Str want = card->token;
    if (!want.len) return false;
    size_t differs = given.len ^ want.len;
    for (size_t i = 0; i < given.len; i++)
        differs |= (size_t)((unsigned char)given.ptr[i] ^ (unsigned char)want.ptr[i % want.len]);
    return differs == 0;
}

// The app's frame is sandboxed, so its origin is `null`; the token is what keeps others out.
static void cors(HttpRes *res) {
    header_set(res->a, &res->headers, "access-control-allow-origin", S("*"));
    header_set(res->a, &res->headers, "access-control-allow-methods", S("GET, POST"));
    header_set(res->a, &res->headers, "access-control-allow-headers", S("content-type"));
    header_set(res->a, &res->headers, "access-control-allow-private-network", S("true"));
}

static void reply(HttpRes *res, int status, const Json *body) {
    res_json(res, status, body);
    cors(res);
}

static void refuse(HttpRes *res, int status, Str why) {
    Json body = json_obj();
    json_set(res->a, &body, "error", json_from_str(why));
    reply(res, status, &body);
}

static void print_refusal(HttpRes *res, const Err *cause) {
    if (cause->kind == PRINT_REFUSED)
        refuse(res, 409, cause->msg);
    else if (cause->kind == PRINT_NOT_FOUND)
        refuse(res, 404, print_error_text(res->a, cause));
    else
        refuse(res, 500, cause->msg);
}

static void preflight(void *ctx, HttpReq *req, HttpRes *res) {
    res->status = 204;
    cors(res);
}

// The queue, and with `request_id` (the request a print card shows) that request's state, also after it has left the
// queue.
static void send_queue(const Card *card, HttpRes *res, Str request_id) {
    Json v;
    Err err = {};
    if (!queue_snapshot(res->a, card->printing, card->devices, &v, &err)) {
        print_refusal(res, &err);
        return;
    }
    if (str_is_some(request_id)) {
        PrintRequest request = {};
        if (!print_get(card->printing, res->a, request_id, &request, &err)) {
            print_refusal(res, &err);
            return;
        }
        json_set(res->a, &v, "request", request_view(res->a, &request));
    }
    reply(res, 200, &v);
}

static void read_queue(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    QueryField fields[] = {{.name = "token"}, {.name = "request_id"}};
    if (!query_fields(req, res, fields, COUNT_OF(fields))) return;
    if (!token_is(card, fields[0].value)) {
        refuse(res, 403, S("this card is out of date"));
        return;
    }
    send_queue(card, res, fields[1].value);
}

// What a printer is printing, for the live print card.
static void running(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    QueryField fields[] = {{.name = "token"}, {.name = "device_id", .required = true}, {.name = "request_id"}};
    if (!query_fields(req, res, fields, COUNT_OF(fields))) return;
    if (!token_is(card, fields[0].value)) {
        refuse(res, 403, S("this card is out of date"));
        return;
    }
    Printer *printer = devices_get(card->devices, fields[1].value);
    if (!printer) {
        refuse(res, 404, S("no such printer"));
        return;
    }
    Json v;
    Err err = {};
    bool ok = print_now(res->a, card->printing, printer, &v, &err);
    printer_unref(printer);
    Str request_id = fields[2].value;
    if (ok && str_is_some(request_id)) {
        PrintRequest request = {};
        ok = print_get(card->printing, res->a, request_id, &request, &err);
        if (ok) json_set(res->a, &v, "request_state", json_lit(print_state_name(request.state)));
    }
    if (ok)
        reply(res, 200, &v);
    else
        print_refusal(res, &err);
}

// ---- the buttons
// -----------------------------------------------------------------------------------------------------

typedef struct Token {
    Str token, request_id;
} Token;
static const Field token_fields[] = {
    FIELD_F(Token, token, T_STR, F_DEFAULT),
    FIELD_F(Token, request_id, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_TOKEN = TYPE_STRUCT(Token, token_fields);

// A JSON body that carries the token. `Content-Type` is required so a web page has to ask first.
static bool click(const Card *card, HttpReq *req, HttpRes *res, const Type *t, void *out) {
    if (!body_fits(req, res)) return false;
    if (!is_json_request(req)) {
        refuse(res, 415, S("send application/json"));
        return false;
    }
    Token token = {.token = S("")};
    Err err = {};
    if (!type_parse(req->a, &T_TOKEN, req->body, &token, &err)) {
        refuse(res, 400, S("unreadable request"));
        return false;
    }
    if (!token_is(card, token.token)) {
        refuse(res, 403, S("this card is out of date; ask the agent to show the queue again"));
        return false;
    }
    if (!type_parse(req->a, t, req->body, out, &err)) {
        refuse(res, 400, S("unreadable request"));
        return false;
    }
    return true;
}

typedef struct Start {
    Str request_id;
    bool bed_clear, filament_loaded;
    Str not_before;
} Start;
static const Field start_fields[] = {
    FIELD(Start, request_id, T_STR),
    FIELD(Start, bed_clear, T_BOOL),
    FIELD(Start, filament_loaded, T_BOOL),
    FIELD_F(Start, not_before, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_START = TYPE_STRUCT(Start, start_fields);

// The person pressed "bed is clear": start the request now, or at `not_before`. Answers with the queue.
static void start(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    Start in = {};
    if (!click(card, req, res, &T_START, &in)) return;
    Ts at = 0;
    bool later = str_is_some(in.not_before);
    if (later && !parse_time(in.not_before, &at)) {
        refuse(res, 400, S("unreadable time"));
        return;
    }
    StartPrint said = {.bed_clear = in.bed_clear, .filament_loaded = in.filament_loaded};
    PrintRequest request = {};
    ScheduledStart scheduled = {};
    Err err = {};
    bool ok = later ? print_schedule(card->printing, res->a, in.request_id, at, said, &scheduled, &err)
                    : print_start_request(card->printing, res->a, in.request_id, said, &request, &err);
    if (ok)
        send_queue(card, res, in.request_id);
    else
        print_refusal(res, &err);
}

typedef struct Reorder {
    StrList order;
} Reorder;
static const Field reorder_fields[] = {FIELD(Reorder, order, T_STR_LIST), FIELDS_END};
static const Type T_REORDER = TYPE_STRUCT(Reorder, reorder_fields);

// The person moved a print in the queue. Answers with the queue.
static void reorder(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    Reorder in = {};
    if (!click(card, req, res, &T_REORDER, &in)) return;
    Err err = {};
    if (print_reorder(card->printing, res->a, &in.order, &err))
        send_queue(card, res, STR_NONE);
    else if (err.kind == PRINT_REFUSED) // the only refusal: the card's list is no longer the queue
        refuse(res, 409, S("The queue changed in the meantime. Try again."));
    else
        print_refusal(res, &err);
}

typedef struct Remove {
    Str request_id;
} Remove;
static const Field remove_fields[] = {FIELD(Remove, request_id, T_STR), FIELDS_END};
static const Type T_REMOVE = TYPE_STRUCT(Remove, remove_fields);

// The person took a waiting print out of the queue. One that has started meanwhile is refused, not stopped.
static void remove_waiting(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    Remove in = {};
    if (!click(card, req, res, &T_REMOVE, &in)) return;
    PrintRequest request = {};
    Err err = {};
    if (print_remove_from_queue(card->printing, res->a, in.request_id, ACTOR_PERSON, &request, &err))
        send_queue(card, res, in.request_id);
    else if (err.kind == PRINT_REFUSED)
        refuse(res, 409, S("This print is no longer waiting in the queue."));
    else
        print_refusal(res, &err);
}

typedef struct Unschedule {
    Str device_id, request_id;
} Unschedule;
static const Field unschedule_fields[] = {
    FIELD(Unschedule, device_id, T_STR),
    FIELD_F(Unschedule, request_id, T_OPT_STR, F_DEFAULT),
    FIELDS_END,
};
static const Type T_UNSCHEDULE = TYPE_STRUCT(Unschedule, unschedule_fields);

static void unschedule(void *ctx, HttpReq *req, HttpRes *res) {
    const Card *card = ctx;
    Unschedule in = {};
    if (!click(card, req, res, &T_UNSCHEDULE, &in)) return;
    bool had = false;
    ScheduledStart dropped = {};
    Err err = {};
    if (print_unschedule(card->printing, res->a, in.device_id, S(UNSCHEDULED_BY_PERSON), &had, &dropped, &err))
        send_queue(card, res, in.request_id);
    else
        print_refusal(res, &err);
}

void card_routes(Router *router, PrintManager *m, Devices *d, Str token) {
    // Lives as long as the router, which has no end of its own to free it at.
    Card *card = xmalloc(sizeof *card);
    char *own = xmalloc(token.len + 1);
    if (token.len) memcpy(own, token.ptr, token.len);
    *card = (Card){.printing = m, .devices = d, .token = {own, token.len}};

    router_add(router, "GET", "/viewer/queue", read_queue, card, 0);
    router_add(router, "GET", "/viewer/queue/print", running, card, 0);
    static const struct {
        const char *path;
        HttpHandler button;
    } buttons[] = {{"/viewer/queue/start", start},
                   {"/viewer/queue/reorder", reorder},
                   {"/viewer/queue/remove", remove_waiting},
                   {"/viewer/queue/unschedule", unschedule}};
    for (size_t i = 0; i < COUNT_OF(buttons); i++) {
        router_add(router, "POST", buttons[i].path, buttons[i].button, card, 0);
        router_add(router, "OPTIONS", buttons[i].path, preflight, card, 0);
    }
}
