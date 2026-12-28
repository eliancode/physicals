// The MCP endpoint T3 Code connects to: one URL, `/mcp`.
//
// The minimal subset of MCP's "Streamable HTTP" transport: JSON-RPC 2.0 messages are POSTed and answered with
// `application/json` (no SSE stream), notifications get `202 Accepted`, and `GET` is `405` (the server never opens a
// stream of its own). Supported methods: `initialize`, `notifications/*`, `ping`, `tools/list`, `tools/call`,
// `resources/list`, `resources/read`. Every tool call goes through tools_invoke, where permissions are enforced; this
// file never decides anything about permissions.
//
// `GET /viewer/data` serves the pages of `preview_data` straight to the viewer app, for when its host cannot call
// tools. Any web page may read it (CORS), and a file is named by its sha256.
//
// A POST to `/mcp` must say `Content-Type: application/json`. A web page can only send that after a CORS preflight,
// which `/mcp` never grants, so no page (the viewer included) can call tools behind the harness's back.
#include "tools/internal.h"

// The protocol version offered when the client asks for one we do not know (the client then decides whether it can go
// on).
#define PROTOCOL_VERSION "2025-03-26"

// Versions a client may ask for and get echoed back. The parts this endpoint uses are the same in all of them.
static const char *const SUPPORTED_VERSIONS[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};

enum {
    RPC_PARSE_ERROR = -32700,
    RPC_INVALID_REQUEST = -32600,
    RPC_METHOD_NOT_FOUND = -32601,
    RPC_INVALID_PARAMS = -32602,
    RPC_RESOURCE_NOT_FOUND = -32002, // MCP's reserved range
};

typedef struct Mcp {
    const ToolRegistry *registry;
    const ToolContext *ctx;
    Str instructions;
    const McpResource *resources;
    size_t count;
} Mcp;

static Json error_reply(Arena *a, Json id, int code, Str message) {
    Json error = json_obj();
    json_set(a, &error, "code", json_from_i64(code));
    json_set(a, &error, "message", json_from_str(message));
    Json v = json_obj();
    json_set(a, &v, "jsonrpc", json_lit("2.0"));
    json_set(a, &v, "id", id);
    json_set(a, &v, "error", error);
    return v;
}

static Json ok_reply(Arena *a, Json id, Json result) {
    Json v = json_obj();
    json_set(a, &v, "jsonrpc", json_lit("2.0"));
    json_set(a, &v, "id", id);
    json_set(a, &v, "result", result);
    return v;
}

static Json initialize_result(const Mcp *st, Arena *a, const Json *params) {
    Str wanted = json_str(json_get(params, "protocolVersion"));
    Str version = S(PROTOCOL_VERSION);
    for (size_t i = 0; i < COUNT_OF(SUPPORTED_VERSIONS); i++)
        if (str_is_some(wanted) && str_eq(wanted, str_from(SUPPORTED_VERSIONS[i]))) version = wanted;
    Json capabilities = json_obj();
    json_set(a, &capabilities, "tools", json_obj());
    json_set(a, &capabilities, "resources", json_obj());
    Json info = json_obj();
    json_set(a, &info, "name", json_lit("physical"));
    json_set(a, &info, "version", json_lit(PHYSICAL_VERSION));
    Json v = json_obj();
    json_set(a, &v, "protocolVersion", json_from_str(version));
    json_set(a, &v, "capabilities", capabilities);
    json_set(a, &v, "serverInfo", info);
    json_set(a, &v, "instructions", json_from_str(st->instructions));
    return v;
}

// ---- resources
// -------------------------------------------------------------------------------------------------------

// An entry of `resources/list` (no contents) or of `resources/read`.
static Json resource_entry(Arena *a, const McpResource *r, bool contents) {
    Json v = json_obj();
    json_set(a, &v, "uri", json_from_str(r->uri));
    if (!contents) json_set(a, &v, "name", json_from_str(r->name));
    json_set(a, &v, "mimeType", json_from_str(r->mime_type));
    if (contents) json_set(a, &v, "text", json_from_str(r->text));
    if (r->meta.type != J_NULL) json_set(a, &v, "_meta", r->meta);
    return v;
}

static Json list_resources(const Mcp *st, Arena *a) {
    Json list = json_arr();
    for (size_t i = 0; i < st->count; i++) json_push(a, &list, resource_entry(a, &st->resources[i], false));
    Json v = json_obj();
    json_set(a, &v, "resources", list);
    return v;
}

static Json read_resource(const Mcp *st, Arena *a, Json id, const Json *params) {
    Str uri = json_str(json_get(params, "uri"));
    if (!str_is_some(uri)) return error_reply(a, id, RPC_INVALID_PARAMS, S("resources/read needs params.uri"));
    for (size_t i = 0; i < st->count; i++) {
        if (!str_eq(st->resources[i].uri, uri)) continue;
        Json contents = json_arr();
        json_push(a, &contents, resource_entry(a, &st->resources[i], true));
        Json result = json_obj();
        json_set(a, &result, "contents", contents);
        return ok_reply(a, id, result);
    }
    return error_reply(a, id, RPC_RESOURCE_NOT_FOUND, str_fmt(a, "resource not found: %.*s", STR_ARG(uri)));
}

// ---- tools
// -----------------------------------------------------------------------------------------------------------

static Json text_result(Arena *a, Str text, bool is_error) {
    Json block = json_obj();
    json_set(a, &block, "type", json_lit("text"));
    json_set(a, &block, "text", json_from_str(text));
    Json content = json_arr();
    json_push(a, &content, block);
    Json v = json_obj();
    json_set(a, &v, "content", content);
    json_set(a, &v, "isError", json_from_bool(is_error));
    return v;
}

// Whether only the viewer app calls the tool.
static bool app_only(const Mcp *st, Arena *a, Str name) {
    const Tool *tool = tools_get(st->registry, name);
    if (!tool || !tool->meta) return false;
    Json meta = json_const(a, tool->meta);
    const Json *visibility = json_path(&meta, "ui.visibility");
    return json_is(visibility, J_ARR) && visibility->arr.len == 1 && str_eq(json_str(json_at(visibility, 0)), S("app"));
}

// A successful result. A tool that returns a picture puts it under `image` ({mime_type, data}); it goes out as an MCP
// image block, so the model sees it rather than a megabyte of base64 text, and stays out of structuredContent. The data
// for the viewer app goes out as structuredContent alone: repeating megabytes of geometry as text would only double the
// message.
static Json call_result(const Mcp *st, Arena *a, Str name, Json value) {
    Json image = json_null();
    const Json *picture = json_get(&value, "image");
    if (json_is(json_get(picture, "data"), J_STR) && json_is(json_get(picture, "mime_type"), J_STR)) {
        image = *picture;
        json_remove(&value, "image");
    }
    Str text;
    if (value.type == J_OBJ && app_only(st, a, name))
        text = S("Data for the viewer app (see structuredContent).");
    else if (value.type == J_STR)
        text = value.s; // plain text (the briefing) reads as text, not as a quoted JSON string
    else
        text = json_text(a, &value);
    Json result = text_result(a, text, false);
    if (image.type != J_NULL) {
        Json block = json_obj();
        json_set(a, &block, "type", json_lit("image"));
        json_set(a, &block, "data", *json_get(&image, "data"));
        json_set(a, &block, "mimeType", *json_get(&image, "mime_type"));
        Json content = *json_get(&result, "content");
        json_push(a, &content, block);
        json_set(a, &result, "content", content);
    }
    if (value.type == J_OBJ) json_set(a, &result, "structuredContent", value);
    return result;
}

// A JSON-RPC error means the request itself is malformed; a tool that fails answers with `isError`, which is what lets
// the model read it and react.
static Json call_tool(const Mcp *st, Arena *a, Json id, const Json *params) {
    Str name = json_str(json_get(params, "name"));
    if (!str_is_some(name)) return error_reply(a, id, RPC_INVALID_PARAMS, S("tools/call needs params.name"));
    Json value = json_null();
    Err err = {};
    if (tools_invoke(st->registry, st->ctx, a, name, json_get(params, "arguments"), &value, &err))
        return ok_reply(a, id, call_result(st, a, name, value));
    const char *how = err.kind == TOOL_DENIED ? "DENIED" : "ERROR";
    return ok_reply(a, id, text_result(a, str_fmt(a, "%s. %.*s", how, STR_ARG(err.msg)), true));
}

// ---- messages
// --------------------------------------------------------------------------------------------------------

// False when no reply is due (a notification or a client's response).
static bool handle_message(const Mcp *st, Arena *a, const Json *message, Json *reply) {
    if (message->type != J_OBJ) {
        *reply = error_reply(a, json_null(), RPC_INVALID_REQUEST, S("a message must be a JSON object"));
        return true;
    }
    Str method = json_str(json_get(message, "method"));
    const Json *id = json_get(message, "id");
    // A response to a request we never send, or garbage, has no method. A message without an id is a notification.
    if (!id) return false;
    if (!str_is_some(method)) {
        *reply = error_reply(a, *id, RPC_INVALID_REQUEST, S("missing method"));
        return true;
    }
    const Json *params = json_get(message, "params");

    if (str_eq(method, S("initialize"))) {
        *reply = ok_reply(a, *id, initialize_result(st, a, params));
    } else if (str_eq(method, S("ping"))) {
        *reply = ok_reply(a, *id, json_obj());
    } else if (str_eq(method, S("tools/list"))) {
        Json result = json_obj();
        json_set(a, &result, "tools", tools_describe(st->registry, a));
        *reply = ok_reply(a, *id, result);
    } else if (str_eq(method, S("tools/call"))) {
        *reply = call_tool(st, a, *id, params);
    } else if (str_eq(method, S("resources/list"))) {
        *reply = ok_reply(a, *id, list_resources(st, a));
    } else if (str_eq(method, S("resources/read"))) {
        *reply = read_resource(st, a, *id, params);
    } else {
        *reply = error_reply(a, *id, RPC_METHOD_NOT_FOUND, str_fmt(a, "method not found: %.*s", STR_ARG(method)));
    }
    return true;
}

static void refuse(HttpRes *res, int status, int code, Str message) {
    Json body = error_reply(res->a, json_null(), code, message);
    res_json(res, status, &body);
}

static void handle_post(void *ctx, HttpReq *req, HttpRes *res) {
    const Mcp *st = ctx;
    if (!body_fits(req, res)) return;
    if (!is_json_request(req)) {
        refuse(res, 415, RPC_INVALID_REQUEST, S("Content-Type must be application/json"));
        return;
    }
    Arena *a = res->a;
    Json message;
    Err err = {};
    if (!json_parse(a, req->body, &message, &err)) {
        refuse(res, 400, RPC_PARSE_ERROR, str_fmt(a, "parse error: %.*s", STR_ARG(err.msg)));
        return;
    }
    Json reply;
    if (message.type != J_ARR) {
        if (handle_message(st, a, &message, &reply))
            res_json(res, 200, &reply);
        else
            res->status = 202;
        return;
    }
    if (!message.arr.len) {
        refuse(res, 400, RPC_INVALID_REQUEST, S("empty batch"));
        return;
    }
    Json replies = json_arr();
    for (size_t i = 0; i < message.arr.len; i++)
        if (handle_message(st, a, &message.arr.items[i], &reply)) json_push(a, &replies, reply);
    if (replies.arr.len)
        res_json(res, 200, &replies);
    else
        res->status = 202;
}

static void post_only(void *ctx, HttpReq *req, HttpRes *res) {
    res->status = 405;
    header_set(res->a, &res->headers, "allow", S("POST"));
}

static void viewer_data(void *ctx, HttpReq *req, HttpRes *res) {
    const Mcp *st = ctx;
    QueryField fields[] = {
        {.name = "kind", .required = true}, {.name = "sha256", .required = true}, {.name = "page", .number = true}};
    if (!query_fields(req, res, fields, COUNT_OF(fields))) return;
    Arena *a = res->a;
    Json input = json_obj();
    json_set(a, &input, "kind", json_from_str(fields[0].value));
    json_set(a, &input, "sha256", json_from_str(fields[1].value));
    json_set(a, &input, "page", json_from_u64(fields[2].parsed));
    Json page;
    Err err = {};
    if (tools_invoke(st->registry, st->ctx, a, S("preview_data"), &input, &page, &err)) {
        res_json(res, 200, &page);
    } else {
        Str why = err.kind == TOOL_DENIED ? str_fmt(a, "permission denied: %.*s", STR_ARG(err.msg)) : err.msg;
        Json body = json_obj();
        json_set(a, &body, "error", json_from_str(why));
        res_json(res, 404, &body);
    }
    // The app's frame is sandboxed, so its origin is `null`.
    header_set(a, &res->headers, "access-control-allow-origin", S("*"));
}

void mcp_routes(Router *router, const ToolRegistry *r, const ToolContext *ctx, Str instructions,
                const McpResource *resources, size_t count) {
    // Lives as long as the router, which has no end of its own to free it at.
    Mcp *st = xmalloc(sizeof *st);
    *st = (Mcp){.registry = r, .ctx = ctx, .instructions = instructions, .resources = resources, .count = count};
    router_add(router, "POST", "/mcp", handle_post, st, 0);
    router_add(router, "GET", "/mcp", post_only, st, 0);
    router_add(router, "DELETE", "/mcp", post_only, st, 0);
    router_add(router, "GET", "/viewer/data", viewer_data, st, 0);
}
