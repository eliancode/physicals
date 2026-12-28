// What comes in at /mcp and /viewer/data is from outside: cut off or changed, it is answered or refused.
#include "test.h"
#include "tools/_core_kit.h"

// One request in an arena of its own: an answer that carries the viewer app is large.
static int answer(const Kit *k, const Router *router, const char *method, const char *target, const char *type,
                  Str body) {
    Kit own = *k;
    own.a = arena_new();
    HttpRes res = kit_http(&own, router, method, target, type, body);
    Json parsed;
    Err err = {};
    // A bad query string is refused in plain text, as axum did.
    if (res.status == 400 && str_eq(str_from(method), S("GET")))
        CHECK(str_starts(res.body, S("Failed to deserialize query string: ")));
    else
        CHECK(!res.body.len || json_parse(own.a, res.body, &parsed, &err));
    arena_free(own.a);
    return res.status;
}

static const char *const requests[] = {
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\"}}",
    "{\"jsonrpc\":\"2.0\",\"id\":\"a\",\"method\":\"tools/call\",\"params\":{\"name\":\"show_card\",\"arguments\":"
    "{\"view\":\"model\",\"model_sha256\":\"00\",\"tab\":\"parts\"}}}",
    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"preview_data\",\"arguments\":"
    "{\"kind\":\"gcode\",\"sha256\":\"zz\",\"page\":1}}}",
    "[{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/read\",\"params\":{\"uri\":\"ui://physical/viewer\"}},"
    "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"},{\"id\":-1.5,\"method\":\"tools/list\"}]",
};
static const char *const queries[] = {
    "/viewer/data?kind=gcode&sha256=0000000000000000000000000000000000000000000000000000000000000000&page=1",
    "/viewer/data?kind=model&sha256=%20%41&page=18446744073709551616",
};

TEST(broken_requests_are_answered) {
    Kit *k = kit_new();
    ToolRegistry *tools = tools_new();
    add_preview_tools(tools, &k->deps);
    add_show_tools(tools, &k->deps);
    ViewerApp app = {};
    viewer_app(k->a, S("http://127.0.0.1:1"), &app);
    McpResource resource = {};
    viewer_resource(k->a, &app, S(""), &resource);
    Router *router = router_new(k->a);
    mcp_routes(router, tools, &k->ctx, S("instructions"), &resource, 1);

    static const char marks[] = "{}[]\",:-9e.% \\\0\xff";
    for (size_t r = 0; r < COUNT_OF(requests); r++) {
        Str good = str_from(requests[r]);
        for (size_t at = 0; at < good.len; at++) {
            Str changed = str_dup(k->a, good);
            ((char *)changed.ptr)[at] = marks[at % (sizeof marks - 1)];
            const Str both[] = {str_sub(good, 0, at), changed};
            for (size_t v = 0; v < 2; v++) {
                int status = answer(k, router, "POST", "/mcp", "application/json", both[v]);
                CHECK(status == 200 || status == 202 || status == 400);
            }
        }
    }
    tools_free(tools);
    kit_free(k);
}

TEST(broken_queries_are_answered) {
    Kit *k = kit_new();
    ToolRegistry *tools = tools_new();
    add_preview_tools(tools, &k->deps);
    Router *router = router_new(k->a);
    mcp_routes(router, tools, &k->ctx, S(""), nullptr, 0);
    static const char marks[] = "?&=%+#x0-";
    for (size_t q = 0; q < COUNT_OF(queries); q++) {
        Str good = str_from(queries[q]);
        for (size_t at = strlen("/viewer/data?"); at < good.len; at++) {
            char *cut = str_c(k->a, str_sub(good, 0, at));
            char *changed = str_c(k->a, good);
            changed[at] = marks[at % (sizeof marks - 1)];
            const char *both[] = {cut, changed};
            for (size_t v = 0; v < 2; v++) {
                int status = answer(k, router, "GET", both[v], nullptr, S(""));
                CHECK(status == 200 || status == 400 || status == 404);
            }
        }
    }
    tools_free(tools);
    kit_free(k);
}

TEST_MAIN
