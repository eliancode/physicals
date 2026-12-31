// The type tables of base/json.h. The types here mirror those of types/types.h, so that base is tested on its own
// against serde's decisions and messages (tests/golden/types/decode_types.jsonl).
#include "test.h"

#include <math.h>

#define STRUCT_AS(rust_name, ctype, fields_)                                                                           \
    {.kind = K_STRUCT, .name = (rust_name), .size = sizeof(ctype), .fields = (fields_)}
#define ENUM_OF(rust_name, names_) {.kind = K_ENUM, .name = (rust_name), .size = sizeof(int), .names = (names_)}
#define OPT_OF(ctype, item_) {.kind = K_OPT, .size = sizeof(ctype), .item = &(item_)}
#define LIST_OF(item_) {.kind = K_LIST, .size = sizeof(StrList), .item = &(item_)}

// ---- the mirrored types ---------------------------------------------------------------------------------------------
typedef struct BlobRef {
    Str sha256;
    uint64_t size;
    Str name, media_type;
} BlobRef;
static const Field blob_fields[] = {FIELD(BlobRef, sha256, T_STR), FIELD(BlobRef, size, T_U64),
                                    FIELD(BlobRef, name, T_OPT_STR), FIELD(BlobRef, media_type, T_OPT_STR), FIELDS_END};
static const Type blob_ref = STRUCT_AS("BlobRef", BlobRef, blob_fields);

typedef struct StreamId {
    int kind;
    Str id;
} StreamId;
static const Variant stream_variants[] = {{0, "server", nullptr},
                                          {1, "print_request", &T_STR},
                                          {2, "device", &T_STR},
                                          {3, "spool", &T_STR},
                                          {0, nullptr, nullptr}};
static const Type stream_id = {.kind = K_UNION,
                               .name = "StreamId",
                               .size = sizeof(StreamId),
                               .tag = "kind",
                               .content = "id",
                               .variants = stream_variants,
                               .union_offset = offsetof(StreamId, id)};

static const EnumName kind_names[] = {{0, "printer", false}, {0, nullptr, false}};
static const Type device_kind = ENUM_OF("DeviceKind", kind_names);
typedef struct DeviceInfo {
    Str id;
    int kind;
    Str driver, name, model;
} DeviceInfo;
static const Field info_fields[] = {FIELD(DeviceInfo, id, T_STR),     FIELD(DeviceInfo, kind, device_kind),
                                    FIELD(DeviceInfo, driver, T_STR), FIELD(DeviceInfo, name, T_STR),
                                    FIELD(DeviceInfo, model, T_STR),  FIELDS_END};
static const Type device_info = STRUCT_AS("DeviceInfo", DeviceInfo, info_fields);

static const EnumName state_names[] = {{0, "offline", false},  {1, "idle", false},   {2, "preparing", false},
                                       {3, "printing", false}, {4, "paused", false}, {5, "finished", false},
                                       {6, "error", false},    {7, "busy", false},   {0, nullptr, false}};
static const Type printer_state = ENUM_OF("PrinterState", state_names);
typedef struct DeviceStatus {
    Str device_id;
    int state;
    int64_t ts;
    OptF32 progress;
    OptU32 layer, total_layers, remaining_s;
    OptF32 nozzle_c, bed_c;
    Str job_file;
    bool job_cancelled;
    Str message;
} DeviceStatus;
static const Field status_fields[] = {FIELD(DeviceStatus, device_id, T_STR),
                                      FIELD(DeviceStatus, state, printer_state),
                                      FIELD(DeviceStatus, ts, T_I64),
                                      FIELD(DeviceStatus, progress, T_OPT_F32),
                                      FIELD(DeviceStatus, layer, T_OPT_U32),
                                      FIELD(DeviceStatus, total_layers, T_OPT_U32),
                                      FIELD(DeviceStatus, remaining_s, T_OPT_U32),
                                      FIELD(DeviceStatus, nozzle_c, T_OPT_F32),
                                      FIELD(DeviceStatus, bed_c, T_OPT_F32),
                                      FIELD(DeviceStatus, job_file, T_OPT_STR),
                                      FIELD_F(DeviceStatus, job_cancelled, T_BOOL, F_DEFAULT | F_SKIP_NONE),
                                      FIELD(DeviceStatus, message, T_OPT_STR),
                                      FIELDS_END};
static const Type device_status = STRUCT_AS("DeviceStatus", DeviceStatus, status_fields);

static const Type float3 = TYPE_FIXED(T_F32, 3, sizeof(float));
static const Type float2 = TYPE_FIXED(T_F32, 2, sizeof(float));
typedef struct PrinterProfile {
    float bed_mm[3], bed_origin[2], nozzle_mm;
    Str preset_family;
    StrList materials;
    bool time_lapse;
} PrinterProfile;
static const Field profile_fields[] = {FIELD(PrinterProfile, bed_mm, float3),
                                       FIELD_F(PrinterProfile, bed_origin, float2, F_DEFAULT | F_SKIP_NONE),
                                       FIELD(PrinterProfile, nozzle_mm, T_F32),
                                       FIELD(PrinterProfile, preset_family, T_STR),
                                       FIELD(PrinterProfile, materials, T_STR_LIST),
                                       FIELD_F(PrinterProfile, time_lapse, T_BOOL, F_DEFAULT),
                                       FIELDS_END};
static const Type printer_profile = STRUCT_AS("PrinterProfile", PrinterProfile, profile_fields);

static const EnumName print_state_names[] = {
    {0, "drafted", false},  {1, "queued", false},    {1, "approved", true}, {1, "awaiting_review", true},
    {2, "armed", false},    {3, "running", false},   {4, "done", false},    {5, "failed", false},
    {6, "declined", false}, {7, "cancelled", false}, {8, "expired", false}, {0, nullptr, false}};
static const Type print_state = ENUM_OF("PrintRequestState", print_state_names);

typedef struct {
    bool has;
    float v[3];
} OptSize;
static const Type opt_size = OPT_OF(OptSize, float3);
typedef struct PrintSummary {
    float weight_g;
    uint32_t time_s, layers;
    Str material;
    float nozzle_c, bed_c;
    Str preset_family;
    StrMap settings;
    OptSize size_mm;
} PrintSummary;
static const Field summary_fields[] = {FIELD(PrintSummary, weight_g, T_F32),
                                       FIELD(PrintSummary, time_s, T_U32),
                                       FIELD(PrintSummary, layers, T_U32),
                                       FIELD(PrintSummary, material, T_STR),
                                       FIELD(PrintSummary, nozzle_c, T_F32),
                                       FIELD(PrintSummary, bed_c, T_F32),
                                       FIELD(PrintSummary, preset_family, T_STR),
                                       FIELD_F(PrintSummary, settings, T_STRMAP, F_DEFAULT),
                                       FIELD_F(PrintSummary, size_mm, opt_size, F_DEFAULT),
                                       FIELDS_END};
static const Type print_summary = STRUCT_AS("PrintSummary", PrintSummary, summary_fields);

static const Type blob_ptr = TYPE_PTR(blob_ref);
typedef struct PrintRequest {
    Str id, device_id, title, file_name, note;
    BlobRef *model;
    BlobRef gcode;
    PrintSummary summary;
    Str spool_id;
    bool time_lapse;
    int state;
    int64_t created, updated;
    Str reason;
} PrintRequest;
static const Field request_fields[] = {FIELD(PrintRequest, id, T_STR),
                                       FIELD(PrintRequest, device_id, T_STR),
                                       FIELD(PrintRequest, title, T_STR),
                                       FIELD_F(PrintRequest, file_name, T_OPT_STR, F_DEFAULT),
                                       FIELD(PrintRequest, note, T_STR),
                                       FIELD(PrintRequest, model, blob_ptr),
                                       FIELD(PrintRequest, gcode, blob_ref),
                                       FIELD(PrintRequest, summary, print_summary),
                                       FIELD(PrintRequest, spool_id, T_OPT_STR),
                                       FIELD_F(PrintRequest, time_lapse, T_BOOL, F_DEFAULT),
                                       FIELD(PrintRequest, state, print_state),
                                       FIELD(PrintRequest, created, T_I64),
                                       FIELD(PrintRequest, updated, T_I64),
                                       FIELD(PrintRequest, reason, T_OPT_STR),
                                       FIELDS_END};
static const Type print_request = STRUCT_AS("PrintRequest", PrintRequest, request_fields);

typedef struct ScheduledStart {
    Str device_id, request_id;
    int64_t at;
    bool level_bed;
} ScheduledStart;
static const Field scheduled_fields[] = {FIELD(ScheduledStart, device_id, T_STR),
                                         FIELD(ScheduledStart, request_id, T_STR), FIELD(ScheduledStart, at, T_I64),
                                         FIELD(ScheduledStart, level_bed, T_BOOL), FIELDS_END};
static const Type scheduled_start = STRUCT_AS("ScheduledStart", ScheduledStart, scheduled_fields);

typedef struct Spool {
    Str id, material, color, brand;
    float diameter_mm, initial_g, remaining_g;
    Str loaded_in;
} Spool;
static const Field spool_fields[] = {
    FIELD(Spool, id, T_STR),          FIELD(Spool, material, T_STR),      FIELD(Spool, color, T_STR),
    FIELD(Spool, brand, T_OPT_STR),   FIELD(Spool, diameter_mm, T_F32),   FIELD(Spool, initial_g, T_F32),
    FIELD(Spool, remaining_g, T_F32), FIELD(Spool, loaded_in, T_OPT_STR), FIELDS_END};
static const Type spool = STRUCT_AS("Spool", Spool, spool_fields);

typedef struct PrintReach {
    OptU32 layer, total_layers;
    OptF32 progress;
} PrintReach;
static const Field reach_fields[] = {FIELD(PrintReach, layer, T_OPT_U32), FIELD(PrintReach, total_layers, T_OPT_U32),
                                     FIELD(PrintReach, progress, T_OPT_F32), FIELDS_END};
static const Type print_reach = STRUCT_AS("PrintReach", PrintReach, reach_fields);

static const EnumName basis_names[] = {
    {0, "whole_print", false}, {1, "layer", false}, {2, "progress", false}, {3, "unknown", false}, {0, nullptr, false}};
static const Type use_basis = ENUM_OF("UseBasis", basis_names);
typedef struct PrintUse {
    Str request_id, device_id, spool_id;
    PrintReach reach;
    int basis;
    OptF32 grams;
} PrintUse;
static const Field use_fields[] = {FIELD(PrintUse, request_id, T_STR),
                                   FIELD(PrintUse, device_id, T_STR),
                                   FIELD(PrintUse, spool_id, T_OPT_STR),
                                   FIELD(PrintUse, reach, print_reach),
                                   FIELD(PrintUse, basis, use_basis),
                                   FIELD(PrintUse, grams, T_OPT_F32),
                                   FIELDS_END};
static const Type print_use = STRUCT_AS("PrintUse", PrintUse, use_fields);

typedef struct Actor {
    int kind;
} Actor;
static const Variant actor_variants[] = {
    {0, "person", nullptr}, {1, "agent", nullptr}, {2, "system", nullptr}, {0, nullptr, nullptr}};
static const Type actor = {
    .kind = K_UNION, .name = "Actor", .size = sizeof(Actor), .tag = "kind", .variants = actor_variants};

static const EnumName capability_names[] = {
    {0, "read_workspace", false}, {1, "write_workspace", false}, {2, "run_cad", false},
    {3, "slice", false},          {4, "simulate", false},        {5, "read_devices", false},
    {6, "request_print", false},  {7, "manage_filament", false}, {8, "start_print", false},
    {9, "camera", false},         {10, "feedback", false},       {11, "memory", false},
    {0, nullptr, false}};
static const Type capability = ENUM_OF("Capability", capability_names);
static const EnumName mode_names[] = {{0, "ask", false}, {1, "design", false}, {2, "plan", false}, {0, nullptr, false}};
static const Type permission_mode = ENUM_OF("PermissionMode", mode_names);
typedef struct Permissions {
    int mode;
    LIST(int) extra;
} Permissions;
static const Type capability_list = LIST_OF(capability);
static const Field permissions_fields[] = {FIELD(Permissions, mode, permission_mode),
                                           FIELD_F(Permissions, extra, capability_list, F_DEFAULT), FIELDS_END};
static const Type permissions = STRUCT_AS("AutoPermissions", Permissions, permissions_fields);

typedef struct StartPrint {
    bool bed_clear, filament_loaded, level_bed;
} StartPrint;
static const Field start_fields[] = {FIELD(StartPrint, bed_clear, T_BOOL), FIELD(StartPrint, filament_loaded, T_BOOL),
                                     FIELD_F(StartPrint, level_bed, T_BOOL, F_DEFAULT), FIELDS_END};
static const Type start_print = STRUCT_AS("StartPrint", StartPrint, start_fields);

typedef struct AddSpool {
    Str material, color, brand;
    OptF32 diameter_mm;
    float initial_g;
} AddSpool;
static const Field add_fields[] = {FIELD(AddSpool, material, T_STR),  FIELD(AddSpool, color, T_STR),
                                   FIELD(AddSpool, brand, T_OPT_STR), FIELD(AddSpool, diameter_mm, T_OPT_F32),
                                   FIELD(AddSpool, initial_g, T_F32), FIELDS_END};
static const Type add_spool = STRUCT_AS("AddSpool", AddSpool, add_fields);

typedef struct SetWeight {
    float remaining_g;
    Str note;
} SetWeight;
static const Field weight_fields[] = {FIELD(SetWeight, remaining_g, T_F32),
                                      FIELD_F(SetWeight, note, T_OPT_STR, F_DEFAULT), FIELDS_END};
static const Type set_weight = STRUCT_AS("SetSpoolWeight", SetWeight, weight_fields);

static const struct {
    const char *name;
    const Type *type;
} golden_types[] = {
    {"PrintRequest", &print_request},
    {"DeviceStatus", &device_status},
    {"PrintSummary", &print_summary},
    {"Spool", &spool},
    {"PrintUse", &print_use},
    {"PrinterProfile", &printer_profile},
    {"AddSpool", &add_spool},
    {"DeviceInfo", &device_info},
    {"PrintReach", &print_reach},
    {"StartPrint", &start_print},
    {"BlobRef", &blob_ref},
    {"ScheduledStart", &scheduled_start},
    {"AutoPermissions", &permissions},
    {"StreamId", &stream_id},
    {"PrintRequestState", &print_state},
    {"SetSpoolWeight", &set_weight},
    {"Ts", &T_I64},
    {"u32", &T_U32},
    {"f32", &T_F32},
    {"Actor", &actor},
    {"DeviceId", &T_STR},
};

static const Type *type_named(Str name) {
    for (size_t i = 0; i < COUNT_OF(golden_types); i++)
        if (str_eq(str_from(golden_types[i].name), name)) return golden_types[i].type;
    return nullptr;
}

// A set in Rust: sorted and without repeats. The types component does this, not the table.
static void as_set(const Type *t, void *value) {
    if (t != &permissions) return;
    Permissions *p = value;
    uint32_t bits = 0;
    list_for(int, c, &p->extra) bits |= 1U << *c;
    p->extra.len = 0;
    for (int c = 0; c < 32; c++)
        if (bits & (1U << c)) p->extra.items[p->extra.len++] = c;
}

// ---- goldens --------------------------------------------------------------------------------------------------------
TEST(golden_decode_types) {
    Arena *a = arena_new();
    Json v;
    int rows = 0;
    for (Str rest = golden_read(a, "types/decode_types.jsonl"); golden_line(a, &rest, &v); rows++) {
        Str name = json_str(json_get(&v, "type")), input = json_str(json_get(&v, "input"));
        static char context[200];
        snprintf(context, sizeof(context), "%.*s %.*s", STR_ARG(name), (int)MIN(input.len, 150), input.ptr);
        test_context = context;
        const Type *t = type_named(name);
        REQUIRE(t != nullptr);
        void *value = arena_alloc(a, t->size), *again = arena_alloc(a, t->size);
        Err err = {};
        bool ok = type_parse(a, t, input, value, &err);
        CHECK(ok == json_bool(json_get(&v, "ok"), false));
        if (!ok) {
            CHECK_STR(err.msg, json_str(json_get(&v, "error")));
        } else if (str_is_some(json_str(json_get(&v, "output")))) {
            as_set(t, value);
            Str out = type_to_text(a, t, value);
            CHECK_STR(out, json_str(json_get(&v, "output")));
            // Through a tree, and as a copy, it is the same value. (An infinity is written as null and does not
            // return.)
            Json tree = type_to_json(a, t, value);
            if (!str_eq(out, S("null"))) {
                CHECK(type_read(a, t, &tree, again, &err));
                CHECK(type_eq(t, value, again));
            }
            void *copy = arena_alloc(a, t->size);
            type_copy(a, t, copy, value);
            CHECK(type_eq(t, value, copy));
            CHECK_STR(type_to_text(a, t, copy), out);
        }
        // Reading the tree of the same input decides the same way, unless the tree lost a repeated key.
        Json tree;
        if (json_parse(a, input, &tree, &err) && !str_has(json_str(json_get(&v, "error")), S("duplicate field"))) {
            memset(again, 0, t->size);
            Err tree_err = {};
            bool tree_ok = type_read(a, t, &tree, again, &tree_err);
            test_checks++;
            if (tree_ok != ok) CHECK_FAILED("tree read: %d, text read: %d (%.*s)", tree_ok, ok, STR_ARG(tree_err.msg));
            if (!tree_ok) CHECK(!str_has(tree_err.msg, S(" at line ")));
        }
    }
    CHECK(rows > 300);
    arena_free(a);
}

// ---- what the goldens do not reach ----------------------------------------------------------------------------------
typedef struct Body {
    uint32_t n;
    Str note;
} Body;
typedef struct Change {
    int kind;
    union {
        Body counted;
        float weighed;
    };
} Change;
static const Field body_fields[] = {FIELD(Body, n, T_U32), FIELD(Body, note, T_OPT_STR), FIELDS_END};
static const Type counted_body = STRUCT_AS("Change", Body, body_fields);
static const Variant change_variants[] = {{1, "counted", &counted_body}, {2, "gone", nullptr}, {0, nullptr, nullptr}};
static const Type change = {.kind = K_UNION,
                            .name = "Change",
                            .size = sizeof(Change),
                            .tag = "kind",
                            .variants = change_variants,
                            .union_offset = offsetof(Change, counted)};

typedef struct Entry {
    int64_t ts;
    Change change;
    float left;
} Entry;
static const Field entry_fields[] = {FIELD(Entry, ts, T_I64), FIELD_F(Entry, change, change, F_FLATTEN),
                                     FIELD(Entry, left, T_F32), FIELDS_END};
static const Type entry = STRUCT_AS("Entry", Entry, entry_fields);

typedef struct Outer {
    bool flag;
    Body body;
} Outer;
static const Field outer_fields[] = {FIELD(Outer, flag, T_BOOL), FIELD_F(Outer, body, counted_body, F_FLATTEN),
                                     FIELDS_END};
static const Type outer = STRUCT_AS("Outer", Outer, outer_fields);

static const Field strict_fields[] = {FIELD(Body, n, T_U32), FIELD(Body, note, T_OPT_STR), FIELDS_END};
static const Type strict_body = TYPE_STRICT(Body, strict_fields);

typedef struct Holder {
    Json any;
    StrMap map;
    Entry *first;
    OptU64 big;
    double d;
    size_t count;
    int32_t small;
} Holder;
static const Type entry_ptr = TYPE_PTR(entry);
static const Field holder_fields[] = {FIELD(Holder, any, T_JSON),
                                      FIELD_F(Holder, map, T_STRMAP, F_DEFAULT),
                                      FIELD(Holder, first, entry_ptr),
                                      FIELD(Holder, big, T_OPT_U64),
                                      FIELD_F(Holder, d, T_F64, F_DEFAULT),
                                      FIELD_F(Holder, count, T_USIZE, F_DEFAULT),
                                      FIELD_F(Holder, small, T_I32, F_DEFAULT),
                                      FIELDS_END};
static const Type holder = TYPE_STRUCT(Holder, holder_fields);

static void expect(const Type *t, const char *input, const char *want) {
    Arena *a = arena_new();
    void *value = arena_alloc(a, t->size);
    Err err = {};
    test_context = input;
    bool ok = type_parse(a, t, str_from(input), value, &err);
    Str got = ok ? type_to_text(a, t, value) : err.msg;
    CHECK_STR(got, str_from(want));
    arena_free(a);
}

TEST(flattened_union) {
    const char *full = "{\"ts\":1,\"kind\":\"counted\",\"n\":2,\"note\":\"x\",\"left\":3.5}";
    expect(&entry, full, full);
    expect(&entry, "{\"left\":3.5,\"note\":\"x\",\"n\":2,\"kind\":\"counted\",\"extra\":[1],\"ts\":1}", full);
    expect(&entry, "{\"ts\":1,\"kind\":\"gone\",\"left\":0}", "{\"ts\":1,\"kind\":\"gone\",\"left\":0.0}");
    expect(&entry, "{\"ts\":1,\"left\":0}", "missing field `kind` at line 1 column 17");
    expect(&entry, "{\"ts\":1,\"kind\":\"no\",\"left\":0}",
           "unknown variant `no`, expected `counted` or `gone` at line 1 column 29");
    expect(&entry, "{\"ts\":1,\"kind\":\"counted\",\"left\":0}", "missing field `n` at line 1 column 34");
    expect(&entry, "[1,\"gone\",0]", "invalid type: sequence, expected struct Entry at line 1 column 0");
    expect(&entry, "{\"ts\":1,\"ts\":1}", "duplicate field `ts` at line 1 column 12");
}

TEST(flattened_struct) {
    expect(&outer, "{\"n\":1,\"flag\":true,\"other\":{}}", "{\"flag\":true,\"n\":1,\"note\":null}");
    expect(&outer, "{\"flag\":true}", "missing field `n` at line 1 column 13");
    expect(&outer, "{\"flag\":true,\"n\":1,\"n\":2}", "duplicate field `n` at line 1 column 25");
}

// What serde had buffered is read a little differently from the text itself.
TEST(buffered_values) {
    expect(&change, "[\"gone\",1,2]", "invalid length 2, expected 0 elements in sequence");
    expect(&change, "[\"counted\",1,null,3]", "invalid length 3, expected 2 elements in sequence");
    expect(&entry, "{\"ts\":1,\"kind\":1,\"left\":0}", "{\"ts\":1,\"kind\":\"gone\",\"left\":0.0}");
    expect(&entry, "{\"ts\":1,\"kind\":9,\"left\":0}",
           "invalid value: integer `9`, expected variant index 0 <= i < 2 at line 1 column 26");
    expect(&entry, "{\"ts\":1,\"kind\":\"no\"}", "missing field `left` at line 1 column 20");
    expect(&T_U32, "\"\\u3000\"", "invalid type: string \"\\u{3000}\", expected u32 at line 1 column 8");
    static const Field any_fields[] = {FIELD(Holder, any, T_JSON), FIELDS_END};
    static const Type any_body = STRUCT_AS("Any", Holder, any_fields);
    static const Variant any_variants[] = {{1, "any", &any_body}, {0, nullptr, nullptr}};
    typedef struct Wrapped {
        int kind;
        Holder body;
    } Wrapped;
    static const Type wrapped = {.kind = K_UNION,
                                 .name = "Wrapped",
                                 .size = sizeof(Wrapped),
                                 .tag = "kind",
                                 .variants = any_variants,
                                 .union_offset = offsetof(Wrapped, body)};
    expect(&wrapped, "{\"kind\":\"any\",\"any\":[{\"a\":1,\"b\":{\"c\":1,\"c\":2},\"a\":3}]}",
           "{\"kind\":\"any\",\"any\":[{\"a\":3,\"b\":{\"c\":2}}]}");
}

TEST(internally_tagged_with_a_body) {
    expect(&change, "{\"n\":5,\"kind\":\"counted\"}", "{\"kind\":\"counted\",\"n\":5,\"note\":null}");
    expect(&change, "[\"counted\",5,\"a\"]", "{\"kind\":\"counted\",\"n\":5,\"note\":\"a\"}");
    expect(&change, "[\"counted\"]", "invalid length 0, expected struct variant Change::Counted with 2 elements");
    expect(&change, "[]", "missing field `kind` at line 1 column 2");
    expect(&change, "{\"kind\":\"counted\",\"n\":\"5\"}", "invalid type: string \"5\", expected u32");
    expect(&change, "{\"kind\":\"gone\",\"kind\":\"gone\"}", "duplicate field `kind` at line 1 column 21");
    expect(&change, "{\"kind\":1}", "invalid type: integer `1`, expected variant identifier at line 1 column 9");
    expect(&change, "{\"kind\":\"counted\",\"n\":1,\"n\":2}", "duplicate field `n`");
    expect(&change, "7", "invalid type: integer `7`, expected internally tagged enum Change at line 1 column 1");
}

TEST(adjacently_tagged) {
    expect(&stream_id, "[\"device\",\"d\"]", "{\"kind\":\"device\",\"id\":\"d\"}");
    expect(&stream_id, "[\"server\",null]", "{\"kind\":\"server\"}");
    expect(&stream_id, "[]", "invalid length 0, expected adjacently tagged enum StreamId at line 1 column 2");
    expect(&stream_id, "[\"device\"]",
           "invalid length 1, expected adjacently tagged enum StreamId at line 1 column 10");
    expect(&stream_id, "{\"id\":\"a\"}", "missing field `kind` at line 1 column 10");
    expect(&stream_id, "{\"id\":\"a\",\"id\":\"b\"}", "duplicate field `id` at line 1 column 14");
    expect(&stream_id, "{\"kind\":\"server\",\"kind\":\"server\"}", "duplicate field `kind` at line 1 column 23");
    expect(&stream_id, "{\"id\":5,\"kind\":\"device\"}",
           "invalid type: integer `5`, expected a string at line 1 column 24");
    expect(&stream_id, "{\"kind\":{\"server\":null},\"x\":[[]]}", "{\"kind\":\"server\"}");
    expect(&stream_id, "{\"kind\":1}", "expected value at line 1 column 9");
}

TEST(strict_and_enums) {
    expect(&strict_body, "{\"n\":1,\"m\":2}", "unknown field `m`, expected `n` or `note` at line 1 column 10");
    expect(&print_state, "{\"approved\":null}", "\"queued\"");
    expect(&print_state, "{\"queued\":1}", "invalid type: integer `1`, expected unit at line 1 column 11");
    expect(&print_state, "{\"queued\":null", "EOF while parsing an object at line 1 column 14");
    expect(&print_state, "{}", "expected value at line 1 column 2");
    expect(&print_state, "5", "expected value at line 1 column 1");
    expect(&T_STRMAP, "{\"b\":\"1\",\"a\":\"2\",\"b\":\"3\"}", "{\"a\":\"2\",\"b\":\"3\"}");
    expect(&T_STRMAP, "[]", "invalid type: sequence, expected a map at line 1 column 0");
    expect(&T_STR_LIST, "[\"a\",1]", "invalid type: integer `1`, expected a string at line 1 column 6");
    expect(&float2, "[1]", "invalid length 1, expected an array of length 2 at line 1 column 3");
    expect(&float2, "[1,2,3]", "trailing characters at line 1 column 6");
    expect(&T_STR, "\"a\" x", "trailing characters at line 1 column 5");
    expect(&T_U32, "\"a\\t\\\"\\u0001é\"",
           "invalid type: string \"a\\t\\\"\\u{1}é\", expected u32 at line 1 column 15");
    int value = 9;
    CHECK(enum_value(&print_state, S("awaiting_review"), &value) && value == 1);
    CHECK(!enum_value(&print_state, S("Queued"), &value));
    CHECK_STR(str_from(enum_name(&print_state, 1)), S("queued"));
    CHECK(enum_name(&print_state, 99) == nullptr);
}

// An ignored value is checked no further than serde_json checks it.
TEST(ignored_values) {
    expect(&counted_body, "{\"n\":1,\"x\":[1e999999,\"\\udc00\",\"\xff\",{\"a\":-0.5e+9}]}", "{\"n\":1,\"note\":null}");
    Arena *a = arena_new();
    Buf b = {};
    buf_str(&b, S("{\"n\":1,\"x\":"));
    for (int i = 0; i < 100000; i++) buf_char(&b, '[');
    for (int i = 0; i < 100000; i++) buf_char(&b, ']');
    buf_char(&b, '}');
    Body body = {};
    Err err = {};
    CHECK(type_parse(a, &counted_body, buf_view(&b), &body, &err));
    buf_free(&b);
    arena_free(a);
}

TEST(everything_at_once) {
    const char *text =
        "{\"any\":{\"z\":[1,-2,18446744073709551615,0.5]},\"map\":{\"k\":\"v\"},"
        "\"first\":{\"ts\":-5,\"kind\":\"counted\",\"n\":1,\"note\":null,\"left\":1.0},\"big\":7,\"d\":0.1,"
        "\"count\":3,\"small\":-4}";
    expect(&holder, text, text);
    expect(&holder, "{}", "{\"any\":null,\"map\":{},\"first\":null,\"big\":null,\"d\":0.0,\"count\":0,\"small\":0}");
    Arena *a = arena_new(), *b = arena_new();
    Holder value = {}, copy, other = {};
    Err err = {};
    REQUIRE(type_parse(a, &holder, str_from(text), &value, &err));
    type_copy(b, &holder, &copy, &value);
    REQUIRE(type_parse(a, &holder, str_from(text), &other, &err));
    CHECK(type_eq(&holder, &value, &other));
    other.first->change.counted.n = 2;
    CHECK(!type_eq(&holder, &value, &other));
    arena_free(a); // nothing in the copy may point into the original
    CHECK_STR(type_to_text(b, &holder, &copy), str_from(text));
    Json tree = type_to_json(b, &holder, &copy);
    CHECK_STR(json_text(b, &tree), str_from(text));
    arena_free(b);
}

TEST(prepared_defaults) {
    Arena *a = arena_new();
    StartPrint start = {.level_bed = true};
    Err err = {};
    REQUIRE(type_parse(a, &start_print, S("{\"bed_clear\":true,\"filament_loaded\":false}"), &start, &err));
    CHECK(start.level_bed);
    arena_free(a);
}

TEST(long_lists) {
    Arena *a = arena_new();
    Buf b = {};
    buf_char(&b, '[');
    for (int i = 0; i < 200000; i++) buf_fmt(&b, "\"%d\",", i);
    buf_str(&b, S("\"\"]"));
    StrList list = {};
    Err err = {};
    size_t before = arena_used(a);
    REQUIRE(type_parse(a, &T_STR_LIST, buf_view(&b), &list, &err));
    CHECK_INT(list.len, 200001);
    CHECK(arena_used(a) - before < 8 * b.len);
    b.len = 0;
    buf_char(&b, '{');
    for (int i = 0; i < 100000; i++) buf_fmt(&b, "\"k%d\":\"%d\",", (i * 7919) % 50000, i);
    buf_str(&b, S("\"z\":\"\"}"));
    StrMap map = {};
    REQUIRE(type_parse(a, &T_STRMAP, buf_view(&b), &map, &err));
    CHECK_INT(map.len, 50001);
    buf_free(&b);
    arena_free(a);
}

// ---- damaged input
// ---------------------------------------------------------------------------------------------------
static uint64_t seed = 88172645463325252ULL;
static uint64_t next_random(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static void try_input(Arena *a, const Type *t, const char *bytes, size_t len) {
    char *exact = xmalloc(len ? len : 1);
    if (len) memcpy(exact, bytes, len);
    void *value = arena_alloc(a, t->size), *again = arena_alloc(a, t->size);
    Err err = {};
    if (type_parse(a, t, (Str){exact, len}, value, &err)) {
        Str text = type_to_text(a, t, value);
        Json tree = type_to_json(a, t, value);
        void *copy = arena_alloc(a, t->size);
        type_copy(a, t, copy, value);
        test_checks++;
        // NaN and infinity are written as null, which a required number does not accept.
        if (!str_has(text, S("null")) && !type_parse(a, t, text, again, &err))
            CHECK_FAILED("own output refused: %.*s: %.*s", STR_ARG(text), STR_ARG(err.msg));
        (void)tree;
    }
    Json v;
    if (json_parse(a, (Str){exact, len}, &v, &err)) (void)type_read(a, t, &v, again, &err);
    free(exact);
}

TEST(damaged_input) {
    Arena *a = arena_new(), *keep = arena_new();
    static const char bytes[] = "{}[],:\"\\ue+-.0123456789tfn kindi\x00\x80\xff";
    const char *extra[] = {
        "{\"ts\":1,\"kind\":\"counted\",\"n\":2,\"note\":\"x\",\"left\":3.5}", "[\"counted\",5,\"a\"]",
        "{\"any\":[{}],\"map\":{\"a\":\"b\"},\"first\":{\"ts\":0,\"kind\":\"gone\",\"left\":1},\"big\":1}",
        "{\"id\":\"a\",\"kind\":\"spool\",\"z\":1}"};
    const Type *extra_types[] = {&entry, &change, &holder, &stream_id};
    Json v;
    size_t n = 0;
    Str rest = golden_read(keep, "types/decode_types.jsonl");
    for (size_t x = 0;;) {
        const Type *t;
        Str input;
        if (x < COUNT_OF(extra)) {
            t = extra_types[x];
            input = str_from(extra[x]);
            x++;
        } else if (golden_line(keep, &rest, &v)) {
            t = type_named(json_str(json_get(&v, "type")));
            input = json_str(json_get(&v, "input"));
        } else
            break;
        if (!t || !input.len) continue;
        n++;
        for (size_t cut = 0; cut <= input.len; cut += 1 + input.len / 60) try_input(a, t, input.ptr, cut);
        for (int round = 0; round < 60; round++) {
            char *m = str_c(a, input);
            for (int k = 0; k <= round % 3; k++)
                m[next_random() % input.len] = bytes[next_random() % (sizeof(bytes) - 1)];
            try_input(a, t, m, input.len);
        }
        arena_reset(a);
    }
    CHECK(n > 300);
    arena_free(a);
    arena_free(keep);
}

TEST_MAIN
