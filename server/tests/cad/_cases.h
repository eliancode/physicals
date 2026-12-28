// The golden cases of tests/golden/cad, as the tests of `inspect`, `measure` and `compare` read them.
#pragma once
#include "cad/_near.h"
#include "cad/measure.h"
#include "test.h"

typedef struct Run {
    Str name, id;  // the case and the run
    StrList argv;  // placeholders replaced
    Json recorded; // {"exit": n, "answer": ...}, placeholders replaced
} Run;
typedef LIST(Run) RunList;

static inline Str cases_root(Arena *a) {
    Str root = path_real(a, golden(a, "cad/cases"));
    if (!str_is_some(root)) die("no golden CAD cases: run the test from server/");
    return root;
}

static inline Str cases_fill(Arena *a, Str text, Str name) {
    Str root = cases_root(a);
    text = str_replace(a, text, S("{CASE}"), path_join(a, root, name));
    text = str_replace(a, text, S("{CORPUS}"), root);
    return str_replace(a, text, S("{WORK}"), S("/tmp/physical-cad-test/work"));
}

static inline Json cases_json(Arena *a, Str path, Str name) {
    Str text;
    Err err = {};
    Json out;
    if (!file_read(a, path, SIZE_MAX, &text, &err) || !json_parse(a, cases_fill(a, text, name), &out, &err))
        die("golden: %.*s", STR_ARG(err.msg));
    return out;
}

// Every run of every case whose id starts with `prefix` and whose case sorts in shard `shard` of `shards`.
static inline RunList cases_runs(Arena *a, const char *prefix, size_t shard, size_t shards) {
    RunList out = {};
    StrList names = {};
    Err err = {};
    if (!list_dir(a, cases_root(a), &names, &err)) die("golden: %.*s", STR_ARG(err.msg));
    for (size_t i = shard; i < names.len; i += shards) {
        Str name = names.items[i], dir = path_join(a, cases_root(a), name);
        Json spec = cases_json(a, path_join(a, dir, S("case.json")), name);
        const Json *runs = json_get(&spec, "runs");
        for (size_t r = 0; r < json_len(runs); r++) {
            const Json *run = json_at(runs, r);
            Str id = json_str(json_get(run, "id"));
            if (!str_starts(id, str_from(prefix))) continue;
            Run one = {.name = name, .id = id};
            const Json *argv = json_get(run, "argv");
            for (size_t k = 0; k < json_len(argv); k++) list_push(a, &one.argv, json_str(json_at(argv, k)));
            one.recorded = cases_json(a, path_join(a, dir, str_fmt(a, "%.*s.json", STR_ARG(id))), name);
            list_push(a, &out, one);
        }
    }
    return out;
}

// The value after `flag`, and every value of a flag that may repeat.
static inline Str cases_flag(const Run *run, const char *flag) {
    for (size_t i = 0; i + 1 < run->argv.len; i++)
        if (str_eq(run->argv.items[i], str_from(flag))) return run->argv.items[i + 1];
    return STR_NONE;
}
static inline StrList cases_flags(Arena *a, const Run *run, const char *flag) {
    StrList out = {};
    for (size_t i = 0; i + 1 < run->argv.len; i++)
        if (str_eq(run->argv.items[i], str_from(flag))) list_push(a, &out, run->argv.items[i + 1]);
    return out;
}
