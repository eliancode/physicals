// Replays the goldens of tests/golden/types that are about types.h: what reads, what it writes back, what is refused.

#include "test.h"
#include "types/types.h"

// ---- bodies that api.jsonl holds and types.h has no struct for ------------------------------------------------------
typedef struct Versions {
    Str server_version;
    StrList supported;
} Versions;
typedef struct DeviceView {
    DeviceInfo info;
    DeviceStatus status;
} DeviceView;
typedef struct Spools {
    SpoolList spools;
} Spools;
typedef struct ApiError {
    Str error, code;
} ApiError;
typedef struct StreamMessage {
    int type;
    union {
        struct {
            StoredEvent event;
        } event;
        struct {
            DeviceStatus status;
        } status;
        struct {
            uint64_t missed;
        } lagged;
    };
} StreamMessage;

static const Field versions_fields[] = {FIELD(Versions, server_version, T_STR), FIELD(Versions, supported, T_STR_LIST),
                                        FIELDS_END};
static const Type t_versions = TYPE_STRUCT(Versions, versions_fields);
static const Field view_fields[] = {FIELD(DeviceView, info, T_DEVICE_INFO), FIELD(DeviceView, status, T_DEVICE_STATUS),
                                    FIELDS_END};
static const Type t_view = TYPE_STRUCT(DeviceView, view_fields);
static const Type t_spool_list = TYPE_LIST(T_SPOOL);
static const Field spools_fields[] = {FIELD(Spools, spools, t_spool_list), FIELDS_END};
static const Type t_spools = TYPE_STRUCT(Spools, spools_fields);
static const Field api_error_fields[] = {FIELD(ApiError, error, T_STR), FIELD(ApiError, code, T_STR), FIELDS_END};
static const Type t_api_error = TYPE_STRUCT(ApiError, api_error_fields);
static const Field message_event_fields[] = {{"event", 0, &T_STORED_EVENT, 0}, FIELDS_END};
static const Field message_status_fields[] = {{"status", 0, &T_DEVICE_STATUS, 0}, FIELDS_END};
static const Field message_lagged_fields[] = {{"missed", 0, &T_U64, 0}, FIELDS_END};
static const Type message_event = {.kind = K_STRUCT, .name = "StreamMessage", .fields = message_event_fields};
static const Type message_status = {.kind = K_STRUCT, .name = "StreamMessage", .fields = message_status_fields};
static const Type message_lagged = {.kind = K_STRUCT, .name = "StreamMessage", .fields = message_lagged_fields};
static const Variant message_variants[] = {{0, "event", &message_event},
                                           {1, "device_status", &message_status},
                                           {2, "lagged", &message_lagged},
                                           {0, nullptr, nullptr}};
static const Type t_message = {.kind = K_UNION,
                               .name = "StreamMessage",
                               .size = sizeof(StreamMessage),
                               .tag = "type",
                               .variants = message_variants,
                               .union_offset = offsetof(StreamMessage, event)};

static const struct {
    const char *name;
    const Type *type;
} types[] = {
    {"VersionsResponse", &t_versions},
    {"Health", &T_HEALTH},
    {"DeviceView", &t_view},
    {"StartPrint", &T_START_PRINT},
    {"AddSpool", &T_ADD_SPOOL},
    {"SetSpoolWeight", &T_SET_SPOOL_WEIGHT},
    {"QueueView", &T_QUEUE_VIEW},
    {"DeviceAvailability", &T_DEVICE_AVAILABILITY},
    {"SpoolList", &t_spools},
    {"StreamMessage", &t_message},
    {"ApiError", &t_api_error},
    {"DeviceStatus", &T_DEVICE_STATUS},
    {"PrintRequestState", &T_PRINT_STATE},
    {"UseBasis", &T_USE_BASIS},
    {"PrintUse", &T_PRINT_USE},
    {"StreamId", &T_STREAM_ID},
    {"Actor", &T_ACTOR},
    {"DeviceInfo", &T_DEVICE_INFO},
    {"BlobRef", &T_BLOB_REF},
    {"PrintSummary", &T_PRINT_SUMMARY},
    {"PrintRequest", &T_PRINT_REQUEST},
    {"Spool", &T_SPOOL},
    {"PrintReach", &T_PRINT_REACH},
    {"PrinterProfile", &T_PRINTER_PROFILE},
    {"SpoolHistory", &T_SPOOL_HISTORY},
    {"ScheduledStart", &T_SCHEDULED_START},
    {"StoredEvent", &T_STORED_EVENT},
    {"AutoPermissions", &T_PERMISSIONS},
    {"Ts", &T_I64},
    {"u32", &T_U32},
    {"f32", &T_F32},
    {"DeviceId", &T_STR},
};

static const Type *type_named(Str name) {
    for (size_t i = 0; i < COUNT_OF(types); i++)
        if (str_eq(name, str_from(types[i].name))) return types[i].type;
    die("no table for %.*s", STR_ARG(name));
}

static Str field(const Json *v, const char *key) { return json_str(json_get(v, key)); }

static Str encode(Arena *a, const Type *t, const void *value, bool widened) {
    Buf b = {};
    JsonWriter w = widened ? jw_text_widened(&b) : jw_text(&b);
    type_write(&w, t, value);
    return buf_take(&b, a);
}

// Reads `direct`, writes it both ways. A row with a null where a number must be (NaN was written) cannot be read back.
static void round_trip(const char *file, int want_lines) {
    Arena *a = arena_new();
    int lines = 0, unreadable = 0;
    Json line;
    for (Str rest = golden_read(a, file); golden_line(a, &rest, &line); lines++) {
        Str name = field(&line, "type"), direct = field(&line, "direct");
        char context[128];
        snprintf(context, sizeof context, "%s %.*s %.*s", file, STR_ARG(name), STR_ARG(field(&line, "name")));
        test_context = str_c(a, str_from(context));
        if (!str_is_some(direct)) continue; // an unknown event cannot be written: see unknown_events_are_not_written
        const Type *t = type_named(name);
        Arena *source = arena_new();
        void *read = arena_alloc(source, t->size);
        Err err = {};
        if (!type_parse(source, t, str_dup(source, direct), read, &err)) {
            CHECK(str_has(direct, S("\"grams\":null")));
            unreadable++;
            arena_free(source);
            continue;
        }
        // The copy must not point into what it was read from.
        void *value = arena_alloc(a, t->size);
        type_copy(a, t, value, read);
        CHECK(type_eq(t, value, read));
        arena_free(source);
        CHECK_STR(encode(a, t, value, false), direct);
        CHECK_STR(encode(a, t, value, true), field(&line, "value"));
    }
    CHECK_INT(lines, want_lines);
    printf("     %s: %d lines, %d hold a NaN written as null\n", file, lines, unreadable);
    arena_free(a);
}

TEST(types_jsonl) { round_trip("types/types.jsonl", 51); }
TEST(api_jsonl) { round_trip("types/api.jsonl", 21); }
TEST(stored_events_jsonl) { round_trip("types/stored_events.jsonl", 41); }

TEST(unknown_events_are_not_written) {
    StoredEvent e = {.seq = 1, .stream = {STREAM_SERVER, STR_NONE}};
    e.event = (Event){.type = EVENT_UNKNOWN, .unknown = {S("x"), 1, json_obj()}};
    Buf b = {};
    JsonWriter w = jw_text(&b);
    CHECK(!stored_event_write(&w, &e));
    CHECK_INT(b.len, 0);
    e.event = (Event){.type = EVENT_SERVER_STARTED, .server_started = {S("1")}};
    CHECK(stored_event_write(&w, &e));
    CHECK_STR(buf_view(&b), S("{\"seq\":1,\"ts\":0,\"stream\":{\"kind\":\"server\"},"
                              "\"event\":{\"type\":\"server_started\",\"version\":\"1\"}}"));
    buf_free(&b);
}

// NaN is written as null, so these rows cannot be read back; they are built here and compared with what Rust wrote.
static bool build_nan(Str name, Event *e) {
    if (str_eq(name, S("filament_used/nan"))) {
        *e = (Event){.type = EVENT_FILAMENT_USED,
                     .filament_used = {S("spool_01926f00000070008000000000000003"), 0.0f / 0.0f, STR_NONE}};
        return true;
    }
    return false;
}

static Str direct_text(Arena *a, const Event *e) { return encode(a, &T_EVENT, e, false); }

TEST(events_jsonl) {
    Arena *a = arena_new();
    int lines = 0, built = 0;
    Json line;
    for (Str rest = golden_read(a, "types/events.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, field(&line, "name"));
        Str stored = field(&line, "stored"), direct = field(&line, "direct"), type_name = field(&line, "type_name");
        uint64_t v = 0;
        CHECK(json_u64(json_get(&line, "v"), &v));
        Arena *source = arena_new();
        Event e = {}, copy = {};
        if (build_nan(field(&line, "name"), &e)) {
            built++;
        } else {
            Json data;
            Err err = {};
            REQUIRE(json_parse(source, str_dup(source, stored), &data, &err));
            event_decode(source, type_name, (uint32_t)v, data, &e);
        }
        event_copy(a, &copy, &e);
        arena_free(source);
        CHECK_STR(event_type_name(&copy), type_name);
        CHECK_STR(event_stored_text(a, &copy), stored);
        if (str_is_some(direct)) {
            CHECK(copy.type != EVENT_UNKNOWN);
            CHECK_STR(direct_text(a, &copy), direct);
        } else {
            CHECK_INT(copy.type, EVENT_UNKNOWN);
            CHECK_INT(copy.unknown.v, v);
        }
    }
    CHECK_INT(lines, 41);
    CHECK_INT(built, 1);
    arena_free(a);
}

TEST(decode_events_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/decode_events.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, field(&line, "data"));
        uint64_t v = 0;
        CHECK(json_u64(json_get(&line, "v"), &v));
        Arena *source = arena_new();
        Json data;
        Err err = {};
        REQUIRE(json_parse(source, str_dup(source, field(&line, "data")), &data, &err));
        Event e, copy;
        event_decode(source, str_dup(source, field(&line, "type_name")), (uint32_t)v, data, &e);
        event_copy(a, &copy, &e);
        arena_free(source);
        CHECK_INT(copy.type == EVENT_UNKNOWN, json_bool(json_get(&line, "unknown"), false));
        CHECK_STR(event_type_name(&copy), field(&line, "out_type_name"));
        CHECK_STR(event_stored_text(a, &copy), field(&line, "out_stored"));
        Str direct = field(&line, "out_direct");
        if (str_is_some(direct))
            CHECK_STR(direct_text(a, &copy), direct);
        else
            CHECK_INT(copy.type, EVENT_UNKNOWN);
    }
    CHECK_INT(lines, 79);
    arena_free(a);
}

TEST(decode_types_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/decode_types.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str name = field(&line, "type"), input = field(&line, "input");
        test_context = str_c(a, str_fmt(a, "%.*s %.*s", STR_ARG(name), STR_ARG(input)));
        const Type *t = type_named(name);
        void *value = arena_alloc(a, t->size);
        Err err = {};
        bool ok = type_parse(a, t, input, value, &err);
        CHECK_INT(ok, json_bool(json_get(&line, "ok"), false));
        if (ok != json_bool(json_get(&line, "ok"), false)) continue;
        if (!ok) {
            CHECK_STR(err.msg, field(&line, "error"));
            continue;
        }
        if (t == &T_PERMISSIONS) { // a set in Rust: in the enum's order, each once
            PermissionsBody *body = value;
            *body = permissions_to_body(a, permissions_from_body(body));
        }
        CHECK_STR(encode(a, t, value, false), field(&line, "output"));
    }
    CHECK_INT(lines, 353);
    arena_free(a);
}

TEST(print_schema_is_the_rust_one) {
    Arena *a = arena_new();
    CHECK_STR(print_schema(), golden_read(a, "types/print-schema.json"));
    arena_free(a);
}

TEST(stream_keys_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/stream_keys.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str key = field(&line, "key");
        test_context = str_c(a, key);
        StreamId s = {};
        bool ok = stream_from_key(key, &s);
        CHECK_INT(ok, json_bool(json_get(&line, "ok"), false));
        if (!ok) continue;
        CHECK_STR(encode(a, &T_STREAM_ID, &s, false), field(&line, "stream"));
        CHECK_STR(stream_key(a, s), field(&line, "rekey"));
    }
    CHECK_INT(lines, 27);
    arena_free(a);
}

TEST(permissions_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/permissions.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, json_text(a, &line));
        Str text = field(&line, "permissions");
        if (!str_is_some(text)) {
            PermissionsBody body = permissions_to_body(a, (Permissions){});
            CHECK_STR(encode(a, &T_PERMISSIONS, &body, false), field(&line, "default"));
            continue;
        }
        PermissionsBody body = {};
        Err err = {};
        REQUIRE(type_parse(a, &T_PERMISSIONS, text, &body, &err));
        Permissions p = permissions_from_body(&body);
        body = permissions_to_body(a, p);
        CHECK_STR(encode(a, &T_PERMISSIONS, &body, false), text);
        Json granted = json_arr();
        for (Capability c = 0; c < CAP_COUNT; c++) {
            Str want = json_str(json_get(json_get(&line, "decisions"), capability_name(c)));
            CHECK_STR(permissions_allow(p, c) ? S("allow") : S("ask"), want);
            if (permissions_granted(p) & (1u << c)) json_push(a, &granted, json_lit(capability_name(c)));
            Capability back = CAP_COUNT;
            CHECK(capability_from_name(str_from(capability_name(c)), &back) && back == c);
        }
        CHECK_STR(json_text(a, &granted), field(&line, "granted"));
        CHECK_INT(json_len(json_get(&line, "decisions")), CAP_COUNT);
    }
    CHECK_INT(lines, 46);
    CHECK_STR(str_from(mode_name(MODE_PLAN)), S("plan"));
    arena_free(a);
}

TEST(transitions_jsonl) {
    Arena *a = arena_new();
    int lines = 0, allowed = 0;
    Json line;
    for (Str rest = golden_read(a, "types/transitions.jsonl"); golden_line(a, &rest, &line); lines++) {
        int from = -1;
        REQUIRE(enum_value(&T_PRINT_STATE, field(&line, "state"), &from));
        test_context = print_state_name((PrintState)from);
        CHECK_STR(str_from(print_state_name((PrintState)from)), field(&line, "state"));
        CHECK_INT(print_state_terminal((PrintState)from), json_bool(json_get(&line, "terminal"), false));
        const Json *can = json_get(&line, "can_become");
        for (int to = PRINT_DRAFTED; to <= PRINT_EXPIRED; to++) {
            bool want = false;
            for (size_t i = 0; i < json_len(can); i++)
                want = want || str_eq(json_str(json_at(can, i)), str_from(print_state_name((PrintState)to)));
            CHECK_INT(print_state_can_become((PrintState)from, (PrintState)to), want);
            allowed += want;
        }
    }
    CHECK_INT(lines, 9);
    CHECK_INT(allowed, 11);
    arena_free(a);
}

TEST(file_names_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/file_names.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str name = field(&line, "name"), problem = STR_NONE;
        test_context = str_c(a, name);
        bool ok = check_file_name(a, name, &problem);
        CHECK_INT(ok, json_bool(json_get(&line, "ok"), false));
        if (!ok) CHECK_STR(problem, field(&line, "error"));
    }
    CHECK_INT(lines, 39);
    arena_free(a);
}

TEST(printer_file_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/printer_file.jsonl"); golden_line(a, &rest, &line); lines++) {
        PrintRequest r = {
            .id = field(&line, "id"), .title = field(&line, "title"), .file_name = field(&line, "file_name")};
        test_context = str_c(a, r.title);
        CHECK_STR(printer_file(a, &r), field(&line, "printer_file"));
    }
    CHECK_INT(lines, 88);
    arena_free(a);
}

static float float_from_hex(const Json *v) {
    Str hex = json_str(v);
    uint32_t bits = 0;
    for (size_t i = 0; i < hex.len; i++)
        bits = bits * 16 + (uint32_t)(hex.ptr[i] <= '9' ? hex.ptr[i] - '0' : hex.ptr[i] - 'a' + 10);
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static PrintReach reach_of(Arena *a, const Json *v) {
    PrintReach r = {};
    Err err = {};
    if (!type_parse(a, &T_PRINT_REACH, json_str(v), &r, &err)) die("reach: %.*s", STR_ARG(err.msg));
    return r;
}

TEST(functions_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/functions.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, json_text(a, &line));
        Str fn = field(&line, "fn");
        if (str_eq(fn, S("accepts_job"))) {
            int state = -1;
            REQUIRE(enum_value(&T_PRINTER_STATE, field(&line, "state"), &state));
            DeviceStatus s = {.state = (PrinterState)state};
            CHECK_INT(status_accepts_job(&s), json_bool(json_get(&line, "result"), false));
        } else if (str_eq(fn, S("offline"))) {
            clock_set_for_test(true, 1790000000000);
            DeviceStatus s = status_offline(S("dev_01926f00000070008000000000000001"));
            clock_set_for_test(false, 0);
            CHECK_STR(encode(a, &T_DEVICE_STATUS, &s, false), field(&line, "result"));
        } else if (str_eq(fn, S("has_enough_for"))) {
            Spool s = {.remaining_g = float_from_hex(json_get(&line, "remaining_bits"))};
            CHECK_INT(spool_has_enough(&s, float_from_hex(json_get(&line, "grams_bits"))),
                      json_bool(json_get(&line, "result"), false));
        } else if (str_eq(fn, S("share"))) {
            OptF32 got = reach_share(reach_of(a, json_get(&line, "reach")));
            const Json *want = json_get(&line, "result_bits");
            CHECK_INT(got.has, json_is(want, J_STR));
            if (got.has && json_is(want, J_STR)) {
                float expected = float_from_hex(want);
                CHECK(memcmp(&got.v, &expected, sizeof expected) == 0);
            }
        } else if (str_eq(fn, S("further"))) {
            PrintReach got = reach_further(reach_of(a, json_get(&line, "self")), reach_of(a, json_get(&line, "other")));
            CHECK_STR(encode(a, &T_PRINT_REACH, &got, false), field(&line, "result"));
        } else {
            CHECK_FAILED("unknown function");
        }
    }
    CHECK_INT(lines, 250);
    arena_free(a);
}

TEST(ids_json) {
    Arena *a = arena_new();
    Json ids;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "types/ids.json"), &ids, &err));
    CHECK_STR(str_fmt(a, "%.*s_", STR_ARG(json_str(json_path(&ids, "prefixes.DeviceId")))), S(DEVICE_PREFIX));
    CHECK_STR(str_fmt(a, "%.*s_", STR_ARG(json_str(json_path(&ids, "prefixes.PrintRequestId")))),
              S(PRINT_REQUEST_PREFIX));
    CHECK_STR(str_fmt(a, "%.*s_", STR_ARG(json_str(json_path(&ids, "prefixes.SpoolId")))), S(SPOOL_PREFIX));
    // What the pattern says, by hand: Windows has no regular expressions.
    CHECK_STR(json_str(json_get(&ids, "new_id_regex")),
              S("^(dev|preq|spool)_[0-9a-f]{12}7[0-9a-f]{3}[89ab][0-9a-f]{15}$"));
    const char *const prefixes[] = {DEVICE_PREFIX, PRINT_REQUEST_PREFIX, SPOOL_PREFIX};
    for (size_t i = 0; i < 300; i++) {
        Str id = id_new(a, prefixes[i % 3]);
        REQUIRE(str_starts(id, str_from(prefixes[i % 3])));
        id = str_from_pos(id, strlen(prefixes[i % 3]));
        REQUIRE(id.len == 32);
        for (size_t k = 0; k < id.len; k++) CHECK(strchr("0123456789abcdef", id.ptr[k]));
        CHECK(id.ptr[12] == '7' && strchr("89ab", id.ptr[16]));
    }
    arena_free(a);
}

// Truncated and damaged bodies: whatever reads must write something that reads the same again; nothing may crash.
TEST(damaged_input) {
    Arena *a = arena_new();
    uint64_t seed = 0x9e3779b97f4a7c15u;
    int tried = 0, accepted = 0;
    static const char bytes[] = "{}[]\",:0123456789eE.+-\\untrfals \n\x00\x01\x7f\x80\xc3\xff";
    const char *const files[] = {"types/types.jsonl", "types/api.jsonl", "types/stored_events.jsonl"};
    Arena *work = arena_new();
    for (size_t f = 0; f < COUNT_OF(files); f++) {
        Json line;
        for (Str rest = golden_read(a, files[f]); golden_line(a, &rest, &line);) {
            Str direct = field(&line, "direct");
            if (!str_is_some(direct)) continue;
            const Type *t = type_named(field(&line, "type"));
            for (int round = 0; round < 200; round++) {
                arena_reset(work);
                size_t len = direct.len;
                char *text = arena_alloc(work, len + 1);
                memcpy(text, direct.ptr, len);
                seed = seed * 6364136223846793005u + 1442695040888963407u;
                if (round % 4 == 0) {
                    len = (seed >> 33) % (len + 1);
                } else {
                    for (int k = 0; k < 1 + round % 3; k++) {
                        seed = seed * 6364136223846793005u + 1442695040888963407u;
                        text[(seed >> 33) % len] = bytes[(seed >> 17) % (sizeof bytes - 1)];
                    }
                }
                Str damaged = {str_c(work, (Str){text, len}), len};
                void *value = arena_alloc(work, t->size);
                Err err = {};
                tried++;
                if (type_parse(work, t, damaged, value, &err)) {
                    accepted++;
                    Str once = encode(work, t, value, true);
                    void *again = arena_alloc(work, t->size);
                    if (type_parse(work, t, once, again, &err)) CHECK_STR(encode(work, t, again, true), once);
                } else {
                    CHECK(err.msg.len > 0);
                }
                Json data;
                if (json_parse(work, damaged, &data, &err)) {
                    Event e, copy;
                    event_decode(work, S("x"), 1, data, &e);
                    event_copy(work, &copy, &e);
                    CHECK(event_stored_text(work, &copy).len > 0);
                }
            }
        }
    }
    printf("     %d damaged inputs, %d still read\n", tried, accepted);
    arena_free(work);
    arena_free(a);
}

TEST_MAIN
