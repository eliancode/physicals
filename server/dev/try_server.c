// Uses a server that runs as an agent does: builds a part, looks at it, slices it, and says what came back. For CI and
// for trying a new system by hand (`make try-server`). Nothing is printed: it calls no tool that reaches a printer.
//
//     try-server [--slice] [--url http://127.0.0.1:7878] FOLDER
//
// The part is written to FOLDER, which has to be in the server's `roots`.
#include "base/base.h"
#include "base/json.h"
#include "base/os.h"
#include "net/net.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static const char PART[] = "#include \"cad.h\"\n\n"
                           "constexpr double SIZE = 20;\n\n"
                           "Shape part(void) {\n"
                           "    Shape plate = cut(rounded_box(SIZE * 2, SIZE, 4, 3), hole(5, 4));\n"
                           "    return cut(plate, move(extrude(text(\"OK\", 8, nullptr), 1), 12, 0, 3));\n"
                           "}\n";

[[noreturn, gnu::format(printf, 1, 2)]] static void fatal(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fflush(stdout);
    fputs("try-server: ", stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
    exit(1);
}

typedef struct Client {
    Arena *a;
    HttpClient *http;
    Str url;
    int64_t id;
} Client;

static Json ask(Client *c, const char *method, Json params) {
    Json request = json_obj();
    json_set(c->a, &request, "jsonrpc", json_lit("2.0"));
    json_set(c->a, &request, "id", json_from_i64(++c->id));
    json_set(c->a, &request, "method", json_lit(method));
    json_set(c->a, &request, "params", params);
    HttpCall call = {.method = "POST",
                     .url = str_fmt(c->a, "%.*s/mcp", STR_ARG(c->url)),
                     .body = json_text(c->a, &request),
                     .timeout_ms = 600000};
    header_set(c->a, &call.headers, "content-type", S("application/json"));
    header_set(c->a, &call.headers, "accept", S("application/json, text/event-stream"));
    HttpReply reply = {};
    Json answer;
    Err err = {};
    if (!http_call(c->a, c->http, &call, &reply, &err)) fatal("%s: %.*s", method, STR_ARG(err.msg));
    if (reply.status != 200) fatal("%s: status %d: %.*s", method, reply.status, STR_ARG(reply.body));
    if (!json_parse(c->a, reply.body, &answer, &err)) fatal("%s: %.*s", method, STR_ARG(err.msg));
    const Json *result = json_get(&answer, "result");
    if (!result) fatal("%s: %.*s", method, STR_ARG(reply.body));
    return *result;
}

// The tool's structured answer. *image says whether a picture came with it.
static Json use(Client *c, const char *tool, Json arguments, bool *image) {
    int64_t began = mono_ms();
    Json params = json_obj();
    json_set(c->a, &params, "name", json_lit(tool));
    json_set(c->a, &params, "arguments", arguments);
    Json result = ask(c, "tools/call", params);
    const Json *content = json_get(&result, "content"), *value = json_get(&result, "structuredContent");
    bool seen = false;
    for (size_t i = 0; i < json_len(content); i++)
        seen = seen || str_eq(json_str(json_get(json_at(content, i), "type")), S("image"));
    if (image) *image = seen;
    if (json_bool(json_get(&result, "isError"), false) || (value && !json_bool(json_get(value, "ok"), true)))
        fatal("%s failed: %.*s", tool, STR_ARG(json_text(c->a, &result)));
    printf("%s: ok after %.1f s\n", tool, (double)(mono_ms() - began) / 1000);
    return value ? *value : json_obj();
}

int main(int argc, char **argv) {
    Arena *a = arena_new();
    Client c = {.a = a, .http = http_client_new(), .url = S("http://127.0.0.1:7878")};
    Str folder = STR_NONE;
    bool slice = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--slice") == 0)
            slice = true;
        else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc)
            c.url = str_from(argv[++i]);
        else
            folder = path_from_outside(a, str_from(argv[i]));
    }
    if (!str_is_some(folder)) fatal("usage: try-server [--slice] [--url URL] FOLDER");
    Err err = {};
    if (!make_dirs(a, folder, 0777, &err)) fatal("%.*s", STR_ARG(err.msg));
    folder = path_real(a, folder);
    Str source = path_join(a, folder, S("plate.c")), model = path_join(a, folder, S("plate.stl"));
    if (!file_write(a, source, S(PART), 0666, &err)) fatal("%.*s", STR_ARG(err.msg));

    Json hello = json_const(a, "{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
                               "\"clientInfo\":{\"name\":\"try-server\",\"version\":\"1\"}}");
    Json server = ask(&c, "initialize", hello);
    printf("connected to %.*s\n", STR_ARG(json_str(json_path(&server, "serverInfo.name"))));

    Json build = json_obj();
    json_set(a, &build, "source", json_from_str(source));
    Json report = use(&c, "cad_build", build, nullptr);
    printf("  %.*s\n", STR_ARG(json_text(a, json_get(&report, "summary"))));
    if (!file_exists(model)) fatal("cad_build wrote no %.*s", STR_ARG(model));

    Json look = json_const(a, "{\"views\":[\"iso\",\"top\"]}");
    json_set(a, &look, "file", json_from_str(path_join(a, folder, S("plate.step"))));
    bool picture;
    use(&c, "cad_look", look, &picture);
    if (!picture) fatal("cad_look gave no picture");

    if (slice) {
        Json job = json_const(a, "{\"preset_family\":\"elegoo-cc2\",\"material\":\"PLA\",\"quality\":\"standard\"}");
        json_set(a, &job, "model_path", json_from_str(model));
        Json sliced = use(&c, "slice_model", job, nullptr);
        printf("  %.*s\n", STR_ARG(json_text(a, json_get(&sliced, "summary"))));
        uint64_t layers = 0;
        if (!json_u64(json_path(&sliced, "summary.layers"), &layers) || layers < 15 || layers > 25)
            fatal("a plate of 4 mm in layers of 0.2 mm has 20 layers");
    }
    http_client_free(c.http);
    arena_free(a);
    return 0;
}
