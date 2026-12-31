// Wheels, entry points and console scripts against tests/golden/sims/pypi.json, the parts that need no resolver.
#include "_install_support.h"

#include <stdlib.h>
#include <unistd.h>

TEST(entry_point_scripts) {
    Arena *a = arena_new();
    Json g = it_golden_json(a, "sims/pypi.json");
    const Json *cases = json_get(json_get(&g, "pure"), "entry_point_script_python_/env/bin/python");
    REQUIRE(json_len(cases) > 0);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        test_context = str_c(a, json_str(json_at(c, 0)));
        CHECK_STR(console_script_text(a, S("/env/bin/python"), json_str(json_at(c, 0))), json_str(json_at(c, 1)));
    }
    arena_free(a);
}

TEST(console_scripts) {
    Arena *a = arena_new();
    Json g = it_golden_json(a, "sims/pypi.json");
    const Json *cases = json_get(json_get(&g, "pure"), "console_scripts");
    REQUIRE(json_len(cases) > 0);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *want = json_get(json_at(cases, i), "scripts");
        ConsoleScripts got;
        console_scripts(a, json_str(json_get(json_at(cases, i), "text")), &got);
        CHECK_INT(got.len, json_len(want));
        for (size_t k = 0; k < got.len && k < json_len(want); k++) {
            CHECK_STR(got.items[k].name, json_str(json_at(json_at(want, k), 0)));
            CHECK_STR(got.items[k].target, json_str(json_at(json_at(want, k), 1)));
        }
    }
    arena_free(a);
}

// The golden's tree: path, type, mode and the content of files, with the scratch folder written as {SCRATCH}.
static Json wheel_tree(Arena *a, Str root) {
    Json all = it_tree(a, root, nullptr, IT_CONTENT), out = json_arr();
    for (size_t i = 0; i < json_len(&all); i++) {
        const Json *e = json_at(&all, i);
        Json one = json_obj();
        json_set(a, &one, "path", *json_get(e, "path"));
        json_set(a, &one, "type", *json_get(e, "type"));
        if (json_get(e, "mode")) json_set(a, &one, "mode", *json_get(e, "mode"));
        const Json *hex = json_get(e, "content_hex");
        if (hex) {
            Str bytes;
            CHECK(hex_decode(a, hex->s, &bytes));
            json_set(a, &one, "content", json_from_str(str_replace(a, bytes, S(IT_SCRATCH), S("{SCRATCH}"))));
        }
        json_push(a, &out, one);
    }
    return out;
}

static Schemes schemes_of(Arena *a, Str prefix) {
    Str site = path_join(a, prefix, S("lib/python3.12/site-packages"));
    return (Schemes){.purelib = site,
                     .platlib = site,
                     .scripts = path_join(a, prefix, S("bin")),
                     .include = path_join(a, prefix, S("include/python3.12")),
                     .data = prefix};
}

TEST(wheels) {
    Arena *a = arena_new();
    it_fix_env();
    Json g = it_golden_json(a, "sims/pypi.json");
    const Json *cases = json_get(&g, "wheels");
    REQUIRE(json_len(cases) > 0);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        test_context = str_c(a, json_str(json_get(c, "name")));
        Str root = it_scratch(a, "wheel"), prefix = path_join(a, root, S("env"));
        Str wheel = path_join(a, root, S("demo-1.0-py3-none-any.whl"));
        const Json *entries = json_get(c, "zip_entries");
        ItFiles files = {};
        for (size_t k = 0; k < json_len(entries); k++) {
            const Json *e = json_at(entries, k);
            list_push(a, &files,
                      (ItFile){.name = str_c(a, json_str(json_get(e, "name"))),
                               .content = json_str(json_get(e, "content")),
                               .mode = (uint32_t)strtoul(str_c(a, json_str(json_get(e, "mode"))), nullptr, 8)});
        }
        it_write(a, wheel, it_zip(a, files.items, files.len));
        mkdir(str_c(a, prefix), 0755);
        Schemes schemes = schemes_of(a, prefix);
        Err err = {};
        bool ok = wheel_install(a, wheel, json_str(json_get(c, "installed_name")), &schemes, prefix, &err);
        Str want = json_str(json_get(c, "error"));
        CHECK(ok == !str_is_some(want));
        if (!ok) CHECK_STR(err.msg, it_unscrubbed(a, want));
        Json got = wheel_tree(a, prefix);
        it_same_tree(a, test_context, &got, json_get(c, "env_tree"));
        CHECK(!file_exists(path_join(a, root, S("escape.txt"))));
        CHECK(!file_exists(S("/tmp/escape.txt")));
    }
    arena_free(a);
}

// A wheel must not write into the package cache through a hard link, nor out of the environment through a symlink.
TEST(wheel_stays_inside) {
    Arena *a = arena_new();
    it_fix_env();
    Str root = it_scratch(a, "wheel-inside"), prefix = path_join(a, root, S("env"));
    Str site = path_join(a, prefix, S("lib/python3.12/site-packages"));
    Str cache = path_join(a, root, S("cache.py")), outside = path_join(a, root, S("outside"));
    it_write(a, cache, S("cached"));
    Err err = {};
    CHECK(make_dirs(a, site, 0755, &err) && make_dirs(a, outside, 0755, &err));
    CHECK(link(str_c(a, cache), str_c(a, path_join(a, site, S("mod.py")))) == 0);
    CHECK(symlink(str_c(a, outside), str_c(a, path_join(a, site, S("escape")))) == 0);
    Schemes schemes = schemes_of(a, prefix);
    Str wheel = path_join(a, root, S("demo-1.0-py3-none-any.whl")), text;
    ItFile over[] = {{.name = "demo-1.0.dist-info/WHEEL", .content = S("Root-Is-Purelib: true\n"), .mode = 0644},
                     {.name = "mod.py", .content = S("new"), .mode = 0644}};
    it_write(a, wheel, it_zip(a, over, 2));
    CHECK(wheel_install(a, wheel, S("demo"), &schemes, prefix, &err));
    CHECK(file_read(a, cache, 100, &text, &err));
    CHECK_STR(text, S("cached"));
    over[1].name = "escape/x.py";
    it_write(a, wheel, it_zip(a, over, 2));
    CHECK(!wheel_install(a, wheel, S("demo"), &schemes, prefix, &err));
    CHECK(!file_exists(path_join(a, outside, S("x.py"))));
    // Folders that the interpreter names outside the environment are refused.
    over[1].name = "demo-1.0.data/data/x.py";
    it_write(a, wheel, it_zip(a, over, 2));
    schemes.data = outside;
    CHECK(!wheel_install(a, wheel, S("demo"), &schemes, prefix, &err));
    CHECK(str_has(err.msg, S("outside the environment")));
    CHECK(!file_exists(path_join(a, outside, S("x.py"))));
    arena_free(a);
}

// Damaged wheels fail or install, and never crash.
TEST(mutated_wheels) {
    Arena *a = arena_new();
    it_fix_env();
    Str root = it_scratch(a, "wheel-mutated"), prefix = path_join(a, root, S("env"));
    ItFile files[] = {
        {.name = "demo-1.0.dist-info/WHEEL", .content = S("Root-Is-Purelib: true\n"), .mode = 0644},
        {.name = "demo-1.0.data/scripts/s", .content = S("#!python\n"), .mode = 0644},
        {.name = "demo-1.0.dist-info/entry_points.txt", .content = S("[console_scripts]\nd = m:f\n"), .mode = 0644}};
    Str good = it_zip(a, files, 3), wheel = path_join(a, root, S("demo-1.0-py3-none-any.whl"));
    Schemes schemes = schemes_of(a, prefix);
    for (size_t at = 0; at < good.len; at++) {
        Arena *one = arena_new();
        char *bytes = arena_copy(one, good.ptr, good.len);
        bytes[at] = (char)(bytes[at] ^ 0x5a);
        Err err = {};
        it_write(one, wheel, (Str){bytes, good.len});
        wheel_install(one, wheel, S("demo"), &schemes, prefix, &err);
        it_write(one, wheel, str_sub(good, 0, at));
        CHECK(!wheel_install(one, wheel, S("demo"), &schemes, prefix, &err));
        arena_free(one);
    }
    arena_free(a);
}

TEST_MAIN
