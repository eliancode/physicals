// A small JSON Schema check run before a tool is called (and before its permission is checked). It covers what the
// tools' own schemas use: `type`, `enum`, `required`, `properties` and `items`. The point is a clear message for a weak
// model instead of a bare reading error; the tools still read their input strictly.
#include "tools/internal.h"

#include <math.h>

static const char *type_name(const Json *v) {
    switch (v->type) {
    case J_NULL: return "null";
    case J_BOOL: return "boolean";
    case J_INT:
    case J_UINT: return "integer";
    case J_FLOAT: return "number";
    case J_STR: return "string";
    case J_ARR: return "array";
    case J_OBJ: return "object";
    }
    return "null";
}

static bool matches_type(Str expected, const Json *v) {
    if (str_eq(expected, S("null"))) return v->type == J_NULL;
    if (str_eq(expected, S("boolean"))) return v->type == J_BOOL;
    if (str_eq(expected, S("integer")))
        return v->type == J_INT || v->type == J_UINT || (v->type == J_FLOAT && isfinite(v->f) && v->f == trunc(v->f));
    if (str_eq(expected, S("number"))) return v->type == J_INT || v->type == J_UINT || v->type == J_FLOAT;
    if (str_eq(expected, S("string"))) return v->type == J_STR;
    if (str_eq(expected, S("array"))) return v->type == J_ARR;
    if (str_eq(expected, S("object"))) return v->type == J_OBJ;
    return true;
}

// False when the schema names types and the value has none of them.
static bool check_type(Arena *a, const Json *type, const Json *v, Str path, StrList *out) {
    StrList allowed = {};
    if (json_is(type, J_STR)) list_push(a, &allowed, type->s);
    if (json_is(type, J_ARR))
        for (size_t i = 0; i < type->arr.len; i++)
            if (type->arr.items[i].type == J_STR) list_push(a, &allowed, type->arr.items[i].s);
    if (!allowed.len) return true;
    list_for(const Str, t, &allowed) if (matches_type(*t, v)) return true;
    Str names = str_join(a, allowed.items, allowed.len, S(" or "));
    list_push(a, out, str_fmt(a, "`%.*s` must be of type %.*s but is %s", STR_ARG(path), STR_ARG(names), type_name(v)));
    return false;
}

static bool check_enum(Arena *a, const Json *options, const Json *v, Str path, StrList *out) {
    if (!json_is(options, J_ARR)) return true;
    Buf list = {};
    for (size_t i = 0; i < options->arr.len; i++) {
        const Json *option = &options->arr.items[i];
        if (json_eq(option, v)) {
            buf_free(&list);
            return true;
        }
        if (i) buf_str(&list, S(", "));
        buf_str(&list, option->type == J_STR ? option->s : json_text(a, option));
    }
    Str names = buf_take(&list, a);
    list_push(a, out, str_fmt(a, "`%.*s` must be one of: %.*s", STR_ARG(path), STR_ARG(names)));
    return false;
}

// The recursion follows the schema, which is ours, so its depth is bounded.
static void check(Arena *a, const Json *schema, const Json *v, Str path, StrList *out) {
    if (!check_type(a, json_get(schema, "type"), v, path, out)) return;
    if (!check_enum(a, json_get(schema, "enum"), v, path, out)) return;
    if (v->type == J_OBJ) {
        const Json *required = json_get(schema, "required");
        for (size_t i = 0; json_is(required, J_ARR) && i < required->arr.len; i++) {
            Str name = json_str(&required->arr.items[i]);
            if (!str_is_some(name)) continue;
            const Json *value = json_get_str(v, name);
            if (!value || value->type == J_NULL)
                list_push(a, out, str_fmt(a, "`%.*s.%.*s` is required but missing", STR_ARG(path), STR_ARG(name)));
        }
        const Json *properties = json_get(schema, "properties");
        for (size_t i = 0; json_is(properties, J_OBJ) && i < properties->obj.len; i++) {
            const JsonField *property = &properties->obj.fields[i];
            const Json *value = json_get_str(v, property->key);
            if (value && value->type != J_NULL)
                check(a, &property->value, value, str_fmt(a, "%.*s.%.*s", STR_ARG(path), STR_ARG(property->key)), out);
        }
    }
    const Json *items = json_get(schema, "items");
    if (items && v->type == J_ARR)
        for (size_t i = 0; i < v->arr.len; i++)
            check(a, items, &v->arr.items[i], str_fmt(a, "%.*s[%zu]", STR_ARG(path), i), out);
}

void schema_problems(Arena *a, const Json *schema, const Json *input, StrList *out) {
    *out = (StrList){};
    check(a, schema, input, S("input"), out);
}
