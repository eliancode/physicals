#include "tools/_build_replay.h"

Json build_json(Arena *a, const char *text) { return json_const(a, text); }

Json build_call(Kit *k, const ToolRegistry *r, const ToolContext *ctx, const char *name, const Json *input,
                Str *error) {
    Json out = json_null();
    Err err = {};
    *error = STR_NONE;
    if (!tools_invoke(r, ctx, k->a, str_from(name), input, &out, &err)) *error = err.msg;
    return out;
}

static Str rename_all(BuildReplay *p, Str s) {
    Arena *a = p->kit->a;
    list_for(StrPair, pair, &p->renames) s = str_replace(a, s, pair->key, pair->value);
    s = str_replace(a, s, S("<TMP>/project"), p->kit->workspace);
    return str_replace(a, s, S("<TMP>"), p->kit->dir);
}

// The transcripts write floats as "f:1.5" so that they stay floats.
static Json prepare(BuildReplay *p, const Json *v) {
    Arena *a = p->kit->a;
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, prepare(p, &v->arr.items[i]));
        return out;
    }
    if (v->type == J_OBJ) {
        Json out = json_obj();
        for (size_t i = 0; i < v->obj.len; i++)
            json_set_str(a, &out, v->obj.fields[i].key, prepare(p, &v->obj.fields[i].value));
        return out;
    }
    if (v->type != J_STR) return *v;
    double x;
    if (str_starts(v->s, S("f:")) && str_to_f64(str_from_pos(v->s, 2), &x)) return json_from_f64(x);
    Str known = strmap_get(&p->names, v->s);
    if (str_is_some(known)) return json_from_str(known);
    Str s = rename_all(p, v->s);
    // Parts are written in C now.
    if (str_ends(s, S(".py"))) s = str_fmt(a, "%.*sc", (int)s.len - 2, s.ptr);
    return json_from_str(s);
}

static bool has_placeholder(Str s) {
    ptrdiff_t at = str_find_char(s, '<');
    return at >= 0 && str_find_char(str_from_pos(s, (size_t)at), '>') > 1;
}

// Whether `got` is `want`, where placeholders and the values that differ from run to run match anything.
static bool matches(BuildReplay *p, Str key, const Json *want, const Json *got) {
    static const char *const varying[] = {"duration_s", "updated_at", "store", "stdout", "stderr", "freed_bytes"};
    for (size_t i = 0; i < COUNT_OF(varying); i++)
        if (str_eq(key, str_from(varying[i]))) return true;
#ifndef __linux__ // where some simulators do not exist, and the note says so
    ptrdiff_t cut = got->type == J_STR ? str_find(got->s, S("Not available for this computer")) : -1;
    Json shorter;
    if (str_eq(key, S("note")) && cut >= 0) {
        shorter = json_from_str(str_trim(str_sub(got->s, 0, (size_t)cut)));
        got = &shorter;
    }
#endif
    if (want->type == J_STR && got->type == J_STR) {
        if (str_eq(want->s, got->s)) return true;
        if (!has_placeholder(want->s)) return false;
        if (str_find_char(want->s, '<') == 0 && str_find_char(want->s, '>') == (ptrdiff_t)want->s.len - 1)
            if (str_starts(want->s, S("<run-"))) strmap_set(p->kit->a, &p->names, want->s, got->s);
        return true;
    }
    if (want->type != got->type) return false;
    if (want->type == J_ARR) {
        if (want->arr.len != got->arr.len) return false;
        for (size_t i = 0; i < want->arr.len; i++)
            if (!matches(p, key, &want->arr.items[i], &got->arr.items[i])) return false;
        return true;
    }
    if (want->type == J_OBJ) {
        if (want->obj.len != got->obj.len) return false;
        for (size_t i = 0; i < want->obj.len; i++) {
            const Json *other = json_get_str(got, want->obj.fields[i].key);
            if (!other || !matches(p, want->obj.fields[i].key, &want->obj.fields[i].value, other)) return false;
        }
        return true;
    }
    return json_eq(want, got);
}

size_t build_replay(BuildReplay *p, const char *transcript) {
    Arena *a = p->kit->a;
    Json steps;
    Err err = {};
    Str path = str_fmt(a, "server/transcripts/%s.json", transcript);
    Str text = str_replace(a, golden_read(a, str_c(a, path)), S("/etc/hostname"), S(OUTSIDE_FILE));
    text = str_replace(a, str_replace(a, text, S("\"/etc\""), S("\"" OUTSIDE_FOLDER "\"")), S("`/etc`"),
                       S("`" OUTSIDE_FOLDER "`"));
    if (!json_parse(a, text, &steps, &err)) die("%.*s", STR_ARG(err.msg));
    size_t ran = 0;
    for (size_t i = 0; i < steps.arr.len; i++) {
        const Json *step = &steps.arr.items[i];
        const Json *request = json_path(step, "request.body.json");
        if (!request || !str_eq(json_str(json_get(request, "method")), S("tools/call"))) continue;
        Str name = json_str(json_get(step, "step"));
        if (strlist_has(&p->skip, name)) continue;
        if (p->before) p->before(p, name);
        const Json *tool = json_path(request, "params.name");
        const Json *args = json_path(request, "params.arguments");
        const Json *result = json_path(step, "response.body.json.result");
        if (!tool || !result || !tools_get(p->registry, json_str(tool))) continue;
        Json input = args ? prepare(p, args) : json_obj();
        Str error;
        Json got = build_call(p->kit, p->registry, &p->kit->ctx, str_c(a, json_str(tool)), &input, &error);
        ran++;
        test_context = str_c(a, str_fmt(a, "%s: %.*s", transcript, STR_ARG(name)));
        test_checks++;
        if (json_bool(json_get(result, "isError"), false)) {
            Str want = json_str(json_get(json_at(json_get(result, "content"), 0), "text"));
            want = rename_all(p, str_from_pos(want, S("ERROR. ").len));
            list_for(StrPair, pair, &p->names) want = str_replace(a, want, pair->key, pair->value);
            if (!str_is_some(error) || (!str_eq(error, want) && !has_placeholder(want)))
                CHECK_FAILED("want error:\n   %.*s\ngot %s\n   %.*s", STR_ARG(want),
                             str_is_some(error) ? "error" : "result",
                             STR_ARG(str_is_some(error) ? error : json_text(a, &got)));
        } else if (str_is_some(error)) {
            CHECK_FAILED("unexpected error: %.*s", STR_ARG(error));
        } else {
            if (json_get(&got, "image") && json_get(&got, "image")->type != J_NULL)
                json_remove(&got, "image"); // its own MCP block
            Json want = prepare(p, json_get(result, "structuredContent"));
            if (!matches(p, S(""), &want, &got))
                CHECK_FAILED("want\n   %.*s\ngot\n   %.*s", STR_ARG(json_text(a, &want)), STR_ARG(json_text(a, &got)));
        }
    }
    return ran;
}
