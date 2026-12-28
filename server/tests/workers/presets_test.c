// The presets against tests/golden/workers/presets/, and against the files in server/presets/.
#include "base/hash.h"
#include "test.h"
#include "workers/internal.h"

static Json golden_json(Arena *a, const char *path) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &v, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
    return v;
}
static Str text_of(const Json *v, const char *key) { return json_str(json_get(v, key)); }

static SliceRequest request_of(Arena *a, const Json *c, const char *material, Str quality, bool supports) {
    SliceRequest r = {
        .preset_family = text_of(c, "preset_family"), .material = text_of(c, "material"), .supports = supports};
    if (!str_is_some(r.preset_family)) r.preset_family = text_of(c, "family");
    if (material) r.material = str_from(material);
    int q = 0;
    if (!enum_value(&T_QUALITY, quality, &q)) die("quality");
    r.quality = (Quality)q;
    const Json *o = json_get(c, "overrides");
    for (size_t i = 0; i < json_len(o); i++)
        strmap_set(a, &r.overrides, o->obj.fields[i].key, json_str(&o->obj.fields[i].value));
    return r;
}

static SliceRequest simple(Str family, Str material, Quality q, bool supports) {
    return (SliceRequest){.preset_family = family, .material = material, .quality = q, .supports = supports};
}

TEST(the_list_of_families) {
    Arena *a = arena_new();
    PresetFamilyList families;
    preset_families(a, &families);
    Buf out = {};
    JsonWriter w = jw_text_widened(&out);
    jw_arr(&w);
    list_for(PresetFamily, f, &families) type_write(&w, &T_PRESET_FAMILY, f);
    jw_arr_end(&w);
    Json want = golden_json(a, "workers/presets/presets_list.json");
    CHECK_STR(buf_view(&out), json_text(a, &want));
    buf_free(&out);
    arena_free(a);
}

TEST(every_family_file) {
    Arena *a = arena_new();
    Json families = golden_json(a, "workers/presets/families.json");
    CHECK_INT(json_len(&families), 50);
    PresetFamilyList list;
    preset_families(a, &list);
    CHECK_INT(list.len, json_len(&families));
    for (size_t i = 0; i < json_len(&families) && i < list.len; i++) {
        const Json *f = json_at(&families, i);
        Str family = text_of(f, "family");
        test_context = str_c(a, family);
        CHECK_STR(list.items[i].family, family);
        Str first = json_str(json_at(json_get(f, "materials"), 0));
        const Json *process = json_get(f, "process_sha256");
        for (size_t q = 0; q < list.items[i].qualities.len; q++) {
            Quality quality = list.items[i].qualities.items[q];
            for (int supports = 0; supports < 2; supports++) {
                Arena *one = arena_new();
                SliceRequest r = simple(family, first, quality, supports);
                SlicePlan plan;
                Err err = {};
                REQUIRE(slice_plan(one, &r, &plan, &err));
                const Json *by = json_get(process, quality_name(quality));
                CHECK_STR(sha256_hex(one, json_text_pretty(one, &plan.process)),
                          text_of(by, supports ? "supports_true" : "supports_false"));
                CHECK_STR(sha256_hex(one, plan.machine), text_of(f, "machine_sha256"));
                CHECK_STR(json_str(json_get(&plan.process, "curr_bed_type")), text_of(f, "bed_type"));
                uint64_t extruders = 0;
                json_u64(json_get(f, "extruder_count"), &extruders);
                CHECK_INT(plan.extruder_count, extruders);
                list_for(Str, m, &list.items[i].materials) {
                    r.material = *m;
                    REQUIRE(slice_plan(one, &r, &plan, &err));
                    CHECK_STR(sha256_hex(one, json_text_pretty(one, &plan.filament)),
                              json_str(json_get_str(json_get(f, "filament_sha256"), *m)));
                }
                arena_free(one);
            }
        }
    }
    arena_free(a);
}

// A preset added to or removed from server/presets/ must be embedded or dropped in presets_files.h.
TEST(the_embedded_files_are_those_on_disk) {
    Arena *a = arena_new();
    Str root = path_join(a, S(PHYSICAL_ROOT), S("presets"));
    StrList names = {};
    Err err = {};
    REQUIRE(list_dir(a, root, &names, &err));
    PresetFamilyList list;
    preset_families(a, &list);
    size_t at = 0;
    list_for(Str, name, &names) {
        Str dir = path_join(a, root, *name);
        if (!dir_exists(dir)) continue;
        test_context = str_c(a, *name);
        REQUIRE(at < list.len);
        CHECK_STR(list.items[at].family, *name);
        StrList files = {};
        REQUIRE(list_dir(a, dir, &files, &err));
        size_t materials = 0, qualities = 0;
        list_for(Str, file, &files) {
            if (str_starts(*file, S("filament_"))) {
                materials++;
                CHECK(strlist_has(&list.items[at].materials, str_sub(*file, 9, file->len - 5)));
            }
            if (str_starts(*file, S("process_"))) qualities++;
        }
        CHECK_INT(list.items[at].materials.len, materials);
        CHECK_INT(list.items[at].qualities.len, qualities);
        at++;
    }
    CHECK_INT(at, list.len);
    arena_free(a);
}

TEST(full_files) {
    Arena *a = arena_new();
    Json full = golden_json(a, "workers/presets/full.json");
    CHECK_INT(json_len(&full), 5);
    for (size_t i = 0; i < json_len(&full); i++) {
        const Json *c = json_at(&full, i);
        Str dir = text_of(c, "dir");
        test_context = str_c(a, dir);
        SliceRequest r = request_of(a, c, nullptr, text_of(c, "quality"), json_bool(json_get(c, "supports"), false));
        SlicePlan plan;
        Err err = {};
        REQUIRE(slice_plan(a, &r, &plan, &err));
        const char *base = str_c(a, str_fmt(a, "workers/presets/%.*s", STR_ARG(dir)));
        CHECK_STR(plan.machine, golden_read(a, str_c(a, str_fmt(a, "%s/machine.json", base))));
        CHECK_STR(json_text_pretty(a, &plan.process), golden_read(a, str_c(a, str_fmt(a, "%s/process.json", base))));
        CHECK_STR(json_text_pretty(a, &plan.filament), golden_read(a, str_c(a, str_fmt(a, "%s/filament.json", base))));
    }
    arena_free(a);
}

// Keys of `b` that differ from `a`, with their new value.
static Str changes(Arena *arena, const Json *a, const Json *b) {
    Json out = json_obj();
    for (size_t i = 0; i < b->obj.len; i++) {
        const Json *old = json_get_str(a, b->obj.fields[i].key);
        if (!old || !json_eq(old, &b->obj.fields[i].value))
            json_set_str(arena, &out, b->obj.fields[i].key, b->obj.fields[i].value);
    }
    return json_text(arena, &out);
}

TEST(overrides_and_refusals) {
    Arena *a = arena_new();
    Json cases = golden_json(a, "workers/presets/cases.json");
    CHECK(json_len(&cases) > 20);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        test_context = str_c(a, str_fmt(a, "case %zu", i));
        SliceRequest r = request_of(a, c, nullptr, text_of(c, "quality"), json_bool(json_get(c, "supports"), false));
        SlicePlan plan, base;
        Err err = {};
        const Json *result = json_get(c, "result"), *error = json_get(result, "error");
        bool ok = slice_plan(a, &r, &plan, &err);
        CHECK_INT(ok, !error);
        if (!ok) {
            CHECK_STR(err.msg, text_of(error, "text"));
            CHECK_INT(err.kind, WORKER_REPORTED);
            continue;
        }
        if (error) continue;
        CHECK_STR(sha256_hex(a, plan.machine), text_of(result, "machine"));
        CHECK_STR(sha256_hex(a, json_text_pretty(a, &plan.process)), text_of(result, "process"));
        CHECK_STR(sha256_hex(a, json_text_pretty(a, &plan.filament)), text_of(result, "filament"));
        CHECK_STR(json_str(json_get(&plan.process, "name")), text_of(result, "name"));
        r.overrides = (StrMap){};
        REQUIRE(slice_plan(a, &r, &base, &err));
        CHECK_STR(changes(a, &base.process, &plan.process), json_text(a, json_get(c, "process_changes")));
        CHECK_STR(changes(a, &base.filament, &plan.filament), json_text(a, json_get(c, "filament_changes")));
    }
    arena_free(a);
}

TEST(quoting_like_rust) {
    Arena *a = arena_new();
    CHECK_STR(rust_quoted(a, S("a\"b\\c\n\r\t'")), S("\"a\\\"b\\\\c\\n\\r\\t'\""));
    CHECK_STR(rust_quoted(a, S("\x01 \xc3\xa4 \xe2\x80\x8b")), S("\"\\u{1} \xc3\xa4 \\u{200b}\""));
    arena_free(a);
}

TEST_MAIN
