// How one line of a plugin's stdout is read (protocol_lines.json), also for mutated and cut lines, and the driver's
// config checks and error texts (config.json; its TOML cases belong to whoever reads server.toml).
#include "support.h"

static Json parsed(Arena *a, Str line) {
    PluginLine l;
    plugin_parse_line(a, line, &l);
    if (l.kind == LINE_IGNORED) return json_lit("ignored");
    if (l.kind == LINE_BAD) return json_lit("not protocol (logged, ignored)");
    Json out = json_obj();
    if (l.kind == LINE_STATUS) {
        l.status.device_id = S("dev_p");
        json_set(a, &out, "status_event", status_golden(a, &l.status));
        return out;
    }
    json_set(a, &out, "response", json_from_str(str_fmt(a, "%llu", (unsigned long long)l.id)));
    if (l.ok) {
        json_set(a, &out, "result", l.result);
    } else {
        Err err = {(int)l.error_kind, l.error_message};
        Json e = outcome_golden(a, false, &err);
        json_set(a, &out, "error", *json_get(&e, "error"));
    }
    return out;
}

TEST(lines) {
    Arena *a = arena_new();
    Json cases;
    parse_golden(a, "device/protocol_lines.json", &cases);
    CHECK(json_len(&cases) >= 37);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        Str line = json_str(json_get(c, "line"));
        static char context[256];
        snprintf(context, sizeof context, "%.*s", (int)MIN(line.len, 200), line.ptr);
        test_context = context;
        Json got = parsed(a, line);
        CHECK_JSON(&got, json_get(c, "parsed"));
    }
    arena_free(a);
}

TEST(mutated_lines) {
    Arena *a = arena_new(), *scratch = arena_new();
    Json cases;
    parse_golden(a, "device/protocol_lines.json", &cases);
    static const char bytes[] = "{}[]\",:\\0123456789-.eE ntfux\x01\x7f\xc3\xff";
    uint64_t seed = 1;
    size_t lines = 0;
    for (size_t i = 0; i < json_len(&cases); i++) {
        Str line = json_str(json_get(json_at(&cases, i), "line"));
        for (size_t cut = 0; cut <= line.len; cut++, lines++) {
            PluginLine l;
            plugin_parse_line(scratch, str_sub(line, 0, cut), &l);
            arena_reset(scratch);
        }
        for (int round = 0; round < 300; round++, lines++) {
            char *copy = str_c(scratch, line);
            for (int edit = 0; edit < 1 + round % 4 && line.len; edit++) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                copy[(seed >> 33) % line.len] = bytes[(seed >> 20) % (sizeof bytes - 1)];
            }
            PluginLine l;
            plugin_parse_line(scratch, (Str){copy, line.len}, &l);
            arena_reset(scratch);
        }
    }
    CHECK(lines > 10000);
    arena_free(scratch);
    arena_free(a);
}

TEST(plugin_config_checks) {
    Arena *a = arena_new();
    Json golden_json;
    parse_golden(a, "device/config.json", &golden_json);
    const Json *cases = json_get(&golden_json, "plugin_driver_new");
    CHECK_INT(json_len(cases), 6);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        PluginConfig config = plugin_config_default();
        config.id = json_str(json_get(c, "id"));
        const Json *command = json_get(c, "command");
        for (size_t k = 0; k < json_len(command); k++) list_push(a, &config.command, json_str(json_at(command, k)));
        Err err = {};
        Json got = outcome_golden(a, plugin_config_check(a, &config, &err), &err);
        CHECK_JSON(&got, json_get(c, "result"));
    }
    PluginConfig d = plugin_config_default();
    const Json *shown = json_path(&golden_json, "toml.0.plugins.0");
    const struct {
        const char *name;
        uint64_t value;
    } defaults[] = {{"call_timeout_ms", d.call_timeout_ms},
                    {"upload_timeout_ms", d.upload_timeout_ms},
                    {"restart_backoff_ms", d.restart_backoff_ms},
                    {"restart_backoff_max_ms", d.restart_backoff_max_ms},
                    {"inline_upload_max_bytes", d.inline_upload_max_bytes}};
    for (size_t i = 0; i < COUNT_OF(defaults); i++) {
        uint64_t want = 0;
        CHECK(json_u64(json_get(shown, defaults[i].name), &want));
        CHECK_INT(defaults[i].value, want);
    }
    const Json *errors = json_get(&golden_json, "device_error_display");
    static const int kinds[] = {DEVICE_UNREACHABLE, DEVICE_REFUSED, DEVICE_UNSUPPORTED, DEVICE_OTHER};
    for (size_t i = 0; i < COUNT_OF(kinds); i++) {
        Err err = {kinds[i], S("X")};
        Json got = outcome_golden(a, false, &err);
        CHECK_JSON(&got, json_at(errors, i));
    }
    arena_free(a);
}

TEST_MAIN
