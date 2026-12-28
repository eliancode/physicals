// JSON as a tree, JSON as a stream, and one table per struct that gives reading, writing and copying.
//
// The text written must match what the Rust server's serde_json wrote, byte for byte (tests/golden/types/README.md):
// objects keep insertion order, floats print their shortest digits, NaN and infinities become null.
#pragma once
#include "base/base.h"

// ---- the tree -------------------------------------------------------------------------------------------------------
typedef enum JsonType { J_NULL, J_BOOL, J_INT, J_UINT, J_FLOAT, J_STR, J_ARR, J_OBJ } JsonType;
typedef struct Json Json;
typedef struct JsonField JsonField;
struct Json {
    JsonType type;
    uint32_t end; // when parsed: the byte offset just after this value in the source; 0 when built
    union {
        bool b;
        int64_t i;  // J_INT: every integer that fits
        uint64_t u; // J_UINT: only integers above INT64_MAX
        double f;   // J_FLOAT
        Str s;
        struct {
            Json *items;
            size_t len, cap;
        } arr;
        struct {
            JsonField *fields;
            size_t len, cap;
        } obj;
    };
};
struct JsonField {
    Str key;
    Json value;
};

// Accepts exactly what serde_json accepts (nesting up to 128, last duplicate key wins and keeps its first place) and
// fails with its messages ("expected value at line 1 column 5"). Numbers are read as serde_json reads them without
// `float_roundtrip`, which is not always correctly rounded.
bool json_parse(Arena *a, Str text, Json *out, Err *err);
Str json_text(Arena *a, const Json *v);        // compact
Str json_text_pretty(Arena *a, const Json *v); // two spaces, as serde_json::to_string_pretty
bool json_eq(const Json *a, const Json *b);
Json json_copy(Arena *a, const Json *v);

// Reading. Every getter accepts null and the wrong type, so lookups chain: json_str(json_get(json_get(v, "a"), "b")).
const Json *json_get(const Json *obj, const char *key); // null when absent or not an object
const Json *json_get_str(const Json *obj, Str key);
const Json *json_at(const Json *arr, size_t i);
const Json *json_path(const Json *v, const char *path); // "device.status.0.state"
static inline size_t json_len(const Json *v) {
    return v && v->type == J_ARR ? v->arr.len : v && v->type == J_OBJ ? v->obj.len : 0;
}
static inline bool json_is(const Json *v, JsonType t) { return v && v->type == t; }
Str json_str(const Json *v); // STR_NONE when it is not a string
bool json_bool(const Json *v, bool otherwise);
bool json_f64(const Json *v, double *out);  // any number
bool json_i64(const Json *v, int64_t *out); // integers only
bool json_u64(const Json *v, uint64_t *out);

// Building.
Json json_null(void);
Json json_from_bool(bool b);
Json json_from_i64(int64_t i);
Json json_from_u64(uint64_t u);
Json json_from_f64(double f); // NaN and infinities give null
Json json_from_str(Str s);    // borrows; STR_NONE gives null
Json json_lit(const char *s); // borrows
Json json_obj(void);
Json json_arr(void);
Json *json_set(Arena *a, Json *obj, const char *key,
               Json value); // borrows the key; replaces in place; returns the value
Json *json_set_str(Arena *a, Json *obj, Str key, Json value);
Json *json_push(Arena *a, Json *arr, Json value);
void json_remove(Json *obj, const char *key); // the last field takes its place, as serde_json's Map::remove does
// Parses a literal known at compile time, for schemas and other constants. Ends the process when it is malformed.
Json json_const(Arena *a, const char *text);

// ---- the stream -----------------------------------------------------------------------------------------------------
// Writes to a buffer or builds a tree, with the same calls. Commas and colons are automatic.
typedef struct JsonWriter {
    Buf *out;       // text goes here
    Arena *tree;    // or a tree is built here
    bool widen_f32; // text only: print a float as the double it widens to (what the event log holds)
    bool pretty;
    bool need_comma, after_key;
    int depth;
    Json root;
    Json *stack[130];
    Str key;
} JsonWriter;
JsonWriter jw_text(Buf *out);         // floats print as the shortest float, as serde writes a struct
JsonWriter jw_text_widened(Buf *out); // floats are widened first, as serde writes a struct through a Value
JsonWriter jw_tree(Arena *a);         // read `root` when done; floats are widened
void jw_obj(JsonWriter *w);
void jw_obj_end(JsonWriter *w);
void jw_arr(JsonWriter *w);
void jw_arr_end(JsonWriter *w);
void jw_key(JsonWriter *w, Str key);
void jw_str(JsonWriter *w, Str s); // STR_NONE writes null
void jw_bool(JsonWriter *w, bool v);
void jw_i64(JsonWriter *w, int64_t v);
void jw_u64(JsonWriter *w, uint64_t v);
void jw_f64(JsonWriter *w, double v);
void jw_f32(JsonWriter *w, float v);
void jw_null(JsonWriter *w);
void jw_json(JsonWriter *w, const Json *v);

// ---- one table per type (what serde's derive does) ------------------------------------------------------------------
typedef enum Kind {
    K_BOOL,
    K_I32,
    K_U32,
    K_I64,
    K_U64,
    K_USIZE,
    K_F32,
    K_F64,
    K_STR,     // Str, must be present
    K_OPT_STR, // Str, null or absent is STR_NONE
    K_OPT,     // an Opt struct { bool has; T v; } of `item`; `size` must be its sizeof (where `v` is follows from it)
    K_PTR,     // a pointer to `item`, null when absent (Option<Box<T>>)
    K_ENUM,    // an int-sized enum with `names`
    K_STRUCT,
    K_UNION,  // a struct whose first member is an int tag; each variant is a struct at `union_offset`
    K_LIST,   // LIST(item)
    K_FIXED,  // item[count]
    K_STRMAP, // StrMap
    K_JSON,   // Json, kept as it is; absent gives null
} Kind;

typedef struct Type Type;
typedef struct EnumName {
    int value;
    const char *name;
    bool alias; // accepted when reading, never written
} EnumName;
typedef struct Field {
    const char *name;
    size_t offset;
    const Type *type;
    unsigned flags;
} Field;
enum {
    F_DEFAULT = 1, // may be absent when reading: the member keeps what `out` held (call with a prepared struct) or zero
    F_SKIP_NONE = 2, // not written when absent (null, false, zero, empty)
    F_FLATTEN = 4,   // the fields of this struct or union are written into the parent
    F_BY_NAME = 8,   // reserved
};
typedef struct Variant {
    int value;
    const char *name;
    const Type *body; // a K_STRUCT, or null for a variant without fields; with `content`, any type
} Variant;
struct Type {
    Kind kind;
    const char *name; // Rust's type name; used in messages ("struct PrintRequest")
    size_t size;
    const Type *item;
    size_t count;            // K_FIXED
    const EnumName *names;   // K_ENUM: ends with a null name
    const Field *fields;     // K_STRUCT: ends with a null name
    bool deny_unknown;       // K_STRUCT: an unknown field is an error (serde's deny_unknown_fields)
    const char *tag;         // K_UNION: the key of the variant's name
    const char *content;     // K_UNION: the key of its body; null writes the body's fields next to the tag
    const Variant *variants; // K_UNION: ends with a null name
    size_t union_offset;     // K_UNION
};

extern const Type T_BOOL, T_I32, T_U32, T_I64, T_U64, T_USIZE, T_F32, T_F64, T_STR, T_OPT_STR, T_STRMAP, T_JSON;
extern const Type T_OPT_BOOL, T_OPT_I32, T_OPT_U32, T_OPT_I64, T_OPT_U64, T_OPT_F32, T_OPT_F64, T_STR_LIST;

#define TYPE_STRUCT(ctype, fields_) {.kind = K_STRUCT, .name = #ctype, .size = sizeof(ctype), .fields = (fields_)}
#define TYPE_STRICT(ctype, fields_)                                                                                    \
    {.kind = K_STRUCT, .name = #ctype, .size = sizeof(ctype), .fields = (fields_), .deny_unknown = true}
#define TYPE_ENUM(ctype, names_) {.kind = K_ENUM, .name = #ctype, .size = sizeof(ctype), .names = (names_)}
#define TYPE_LIST(item_) {.kind = K_LIST, .size = sizeof(StrList), .item = &(item_)}
#define TYPE_PTR(item_) {.kind = K_PTR, .size = sizeof(void *), .item = &(item_)}
#define TYPE_FIXED(item_, n_, itemsize_) {.kind = K_FIXED, .size = (n_) * (itemsize_), .item = &(item_), .count = (n_)}
#define FIELD(ctype, member, type_) {#member, offsetof(ctype, member), &(type_), 0}
#define FIELD_F(ctype, member, type_, flags_) {#member, offsetof(ctype, member), &(type_), (flags_)}
#define FIELD_AS(ctype, json_name, member, type_, flags_) {json_name, offsetof(ctype, member), &(type_), (flags_)}
#define FIELDS_END {nullptr, 0, nullptr, 0}

void type_write(JsonWriter *w, const Type *t, const void *value);
// Reads from a tree. Messages are serde's: "missing field `x`", "invalid type: string \"a\", expected u32",
// "unknown variant `x`, expected one of `a`, `b`", "unknown field `x`, expected ...".
// Strings and lists of `out` point into the arena; strings may point into the tree.
bool type_read(Arena *a, const Type *t, const Json *v, void *out, Err *err);
// The same from text, with serde's " at line L column C" at the end of a message.
bool type_parse(Arena *a, const Type *t, Str text, void *out, Err *err);
void type_copy(Arena *a, const Type *t, void *out, const void *value); // deep: nothing points into the original
bool type_eq(const Type *t, const void *a, const void *b);
Json type_to_json(Arena *a, const Type *t, const void *value);
Str type_to_text(Arena *a, const Type *t, const void *value); // compact, shortest floats
const char *enum_name(const Type *t, int value);              // null when there is none
bool enum_value(const Type *t, Str name, int *out);

// ---- the parser, one step at a time (for types_table.c, which reads types straight from text) -----------------------
typedef struct JsonParser {
    const char *src;
    size_t len, pos;   // pos: the next byte
    Arena *arena;      // gets values and strings
    char *copy;        // the text once more; strings are decoded into it
    int depth;         // how many more arrays and objects may be opened, plus one
    bool keep_dups;    // objects keep every key, as serde's buffered content does
    Buf stack;         // the items of open arrays and objects
    const char *error; // set when a jp_ function returns false, without the position
    size_t error_at;
} JsonParser;
void jp_init(JsonParser *p, Arena *a, Str text);
void jp_free(JsonParser *p);
int jp_peek(JsonParser *p);                        // skips white space; -1 at the end
bool jp_fail_here(JsonParser *p, const char *msg); // fails at the byte that jp_peek saw
bool jp_value(JsonParser *p, Json *out);           // any value
bool jp_ignore(JsonParser *p);                     // skips a value, checking as little as serde_json's IgnoredAny
bool jp_number(JsonParser *p, Json *out);          // at '-' or a digit
bool jp_string(JsonParser *p, Str *out);           // at '"'; NUL-terminated
bool jp_ident(JsonParser *p, const char *word);    // null, true, false
bool jp_enter(JsonParser *p);                      // at '[' or '{': checks the nesting limit and consumes it
bool jp_seq_next(JsonParser *p, bool *first, bool *more);
bool jp_map_next(JsonParser *p, bool *first, bool *more); // when more: at the key's '"'
bool jp_colon(JsonParser *p);
bool jp_end_seq(JsonParser *p); // consumes ']' and leaves the level, or fails
bool jp_end_map(JsonParser *p);
void jp_position(const JsonParser *p, size_t at, size_t *line, size_t *column);
// Removes repeated keys: a key keeps its first place and gets its last value. Returns the new count.
size_t json_dedupe(JsonField *fields, size_t count);
