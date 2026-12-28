// The renderer, the 3MF reader and the picture in the G-code against tests/golden/workers/, and damaged input.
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
static Str project_path(Arena *a, Str project) { return path_join(a, golden(a, "workers/thumbnail"), project); }
static uint32_t number(const Json *v, const char *key) {
    uint64_t n = 0;
    json_u64(json_get(v, key), &n);
    return (uint32_t)n;
}
static Str pixels_of(const Image *i) {
    return (Str){(const char *)i->pixels, (size_t)i->width * i->height * (size_t)i->channels};
}

TEST(drawing) {
    Arena *a = arena_new();
    Json meshes = golden_json(a, "workers/render/meshes.json");
    Json cases = golden_json(a, "workers/render/cases.json");
    CHECK(json_len(&cases) >= 16);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        Str png = text_of(c, "png");
        test_context = str_c(a, png);
        const Json *mesh = json_get_str(&meshes, text_of(c, "mesh"));
        REQUIRE(mesh);
        Triangle *t = NEW_N(a, Triangle, json_len(mesh));
        for (size_t j = 0; j < json_len(mesh); j++)
            for (int k = 0; k < 9; k++) {
                double d = 0;
                REQUIRE(json_f64(json_at(json_at(mesh, j), (size_t)k), &d));
                t[j].v[k / 3][k % 3] = (float)d;
            }
        Image got = render_draw(a, t, json_len(mesh), number(c, "width"), number(c, "height"));
        CHECK_STR(sha256_hex(a, pixels_of(&got)), text_of(c, "rgba_sha256"));
        Image want;
        Err err = {};
        Str file = golden_read(a, str_c(a, str_fmt(a, "workers/render/%.*s", STR_ARG(png))));
        REQUIRE(png_decode(a, file, 1 << 24, &want, &err));
        REQUIRE(want.width == got.width && want.height == got.height && want.channels == 4);
        size_t differing = 0;
        for (size_t p = 0; p < (size_t)got.width * got.height * 4; p++) differing += got.pixels[p] != want.pixels[p];
        CHECK_INT(differing, 0);
    }
    arena_free(a);
}

// Coordinates a hostile mesh may hold must not be undefined behaviour.
TEST(drawing_absurd_coordinates) {
    Arena *a = arena_new();
    Triangle t[] = {
        {{{-3e38f, 0, 0}, {3e38f, 0, 0}, {0, 3e38f, 3e38f}}},
        {{{0, 0, 0}, {1, 0, 0}, {0, 1, 1}}},
        {{{1e30f, -1e30f, 1e30f}, {-1e30f, 1e30f, -1e30f}, {1e-40f, 0, 0}}},
    };
    Image i = render_draw(a, t, COUNT_OF(t), 16, 16);
    CHECK_INT(i.width, 16);
    arena_free(a);
}

// Errors whose tail a library wrote only have to match up to it.
static void check_error(Str got, Str want) {
    static const char *const marks[] = {"unreadable: ", "malformed: ill-formed", "the machine preset: "};
    for (size_t i = 0; i < COUNT_OF(marks); i++) {
        ptrdiff_t at = str_find(want, str_from(marks[i]));
        if (at < 0) continue;
        size_t keep = (size_t)at + strlen(marks[i]) - (i == 1 ? strlen("ill-formed") : 0);
        CHECK_STR(str_sub(got, 0, keep), str_sub(want, 0, keep));
        return;
    }
    CHECK_STR(got, want);
}

TEST(reading_projects) {
    Arena *a = arena_new();
    Json cases = golden_json(a, "workers/thumbnail/read.json");
    CHECK(json_len(&cases) >= 26);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        Str project = text_of(c, "project");
        test_context = str_c(a, project);
        Triangles t = {};
        Err err = {};
        bool ok = project_triangles(a, project_path(a, project), &t, &err);
        Str want = text_of(c, "error");
        CHECK_INT(ok, !str_is_some(want));
        if (!ok) {
            check_error(err.msg, want);
            continue;
        }
        const Json *list = json_get(c, "triangles");
        CHECK_INT(t.len, json_len(list));
        for (size_t j = 0; j < t.len && j < json_len(list); j++)
            for (int k = 0; k < 9; k++) {
                double d = 0;
                json_f64(json_at(json_at(list, j), (size_t)k), &d);
                CHECK(t.items[j].v[k / 3][k % 3] == (float)d);
            }
    }
    arena_free(a);
}

// The output with every picture's length and data replaced, as the golden writes it; checks the pixels on the way.
static Str take_pictures(Arena *a, Str text, const Json *pictures) {
    Buf out = {}, data = {};
    Str rest = text, line, size = {};
    uint64_t length = 0;
    size_t found = 0;
    bool inside = false;
    while (str_next_line(&rest, &line)) {
        if (str_starts(line, S("; thumbnail begin "))) {
            Str len;
            CHECK(str_cut(str_from_pos(line, 18), S(" "), &size, &len) && str_to_u64(len, &length));
            buf_fmt(&out, "; thumbnail begin %.*s <LENGTH>\n<DATA>\n", STR_ARG(size));
            inside = true;
            data.len = 0;
            continue;
        }
        if (inside && !str_eq(line, S("; thumbnail end"))) {
            CHECK(str_starts(line, S("; ")) && line.len <= 80);
            buf_str(&data, str_from_pos(line, 2));
            continue;
        }
        if (inside) {
            inside = false;
            CHECK_INT(data.len, length);
            const Json *want = json_at(pictures, found++);
            Str png;
            Image image;
            Err err = {};
            CHECK(base64_decode(a, buf_view(&data), &png) && png_decode(a, png, 1 << 24, &image, &err));
            CHECK_STR(str_fmt(a, "%ux%u", image.width, image.height), text_of(want, "size"));
            CHECK_STR(size, text_of(want, "size"));
            CHECK_STR(sha256_hex(a, pixels_of(&image)), text_of(want, "rgba_sha256"));
        }
        buf_str(&out, line);
        buf_char(&out, '\n');
    }
    CHECK_INT(found, json_len(pictures));
    buf_free(&data);
    Str result = buf_take(&out, a);
    if (!str_ends(text, S("\n")) && result.len) result.len--;
    return result;
}

TEST(the_picture_in_the_gcode) {
    Arena *a = arena_new();
    Json cases = golden_json(a, "workers/thumbnail/embed.json");
    CHECK(json_len(&cases) >= 15);
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        test_context = str_c(a, str_fmt(a, "embed %zu", i));
        Str out;
        Err err = {};
        bool ok = thumbnail_embed(a, text_of(c, "gcode"), project_path(a, text_of(c, "project")), text_of(c, "machine"),
                                  &out, &err);
        Str want = text_of(c, "error");
        CHECK_INT(ok, !str_is_some(want));
        if (ok)
            CHECK_STR(take_pictures(a, out, json_get(c, "pictures")), text_of(c, "out_without_data"));
        else
            check_error(err.msg, want);
    }
    arena_free(a);
}

TEST(oversized_pictures_are_refused) {
    Arena *a = arena_new();
    Str out, project = project_path(a, S("projects/standard.3mf"));
    Err err = {};
    CHECK(!thumbnail_embed(a, S("; HEADER_BLOCK_END\n"), project, S("{\"thumbnails\":\"100000x100000\"}"), &out, &err));
    CHECK_STR(err.msg, S("the machine preset asks for a picture of 100000x100000 pixels"));
    arena_free(a);
}

// ---- damaged files --------------------------------------------------------------------------------------------------
static uint32_t state = 1;
static uint32_t rnd(uint32_t n) {
    state = state * 1103515245 + 12345;
    return (state >> 8) % n;
}

static void try_project(Arena *a, Str path, Str bytes) {
    Err err = {};
    REQUIRE(file_write(a, path, bytes, 0600, &err));
    Triangles t = {};
    if (!project_triangles(a, path, &t, &err)) CHECK(err.msg.len > 0);
}

TEST(damaged_archives) {
    Arena *outer = arena_new();
    Str dir = temp_dir(outer, "physical-3mf-"), path = path_join(outer, dir, S("p.3mf"));
    const char *const names[] = {"standard", "transforms", "nested_components"};
    for (size_t n = 0; n < COUNT_OF(names); n++) {
        Str good = golden_read(outer, str_c(outer, str_fmt(outer, "workers/thumbnail/projects/%s.3mf", names[n])));
        for (size_t len = 0; len < good.len; len += 7) {
            Arena *a = arena_new();
            try_project(a, path, str_sub(good, 0, len));
            arena_free(a);
        }
        for (int i = 0; i < 1500; i++) {
            Arena *a = arena_new();
            char *bad = str_c(a, good);
            for (uint32_t k = 1 + rnd(6); k; k--) bad[rnd((uint32_t)good.len)] = (char)rnd(256);
            try_project(a, path, (Str){bad, good.len});
            arena_free(a);
        }
    }
    Err err = {};
    CHECK(remove_tree(outer, dir, &err));
    arena_free(outer);
}

static Str zipped(Arena *a, Str root) {
    Buf b = {};
    ZipWriter *w = zip_writer(a, &b);
    zip_add(w, S("3D/3dmodel.model"), root, true);
    zip_finish(w);
    return buf_take(&b, a);
}

#define VERTICES "<vertex x='0' y='0' z='0'/><vertex x='9' y='0' z='0'/><vertex x='0' y='9' z='9'/>"
static const char MODEL[] =
    "<model xmlns:p='x'><resources><object id='1' type='model'><mesh><vertices>" VERTICES "</vertices><triangles>"
    "<triangle v1='0' v2='1' v3='2'/></triangles></mesh></object><object id='2'><components>"
    "<component objectid='1' transform='1 0 0 0 1 0 0 0 1 5 0 0'/></components></object></resources>"
    "<build><item objectid='2' printable='1'/></build></model>";

// The XML inside a sound archive, so that the parser and the indexes get the damage.
TEST(damaged_models) {
    Arena *outer = arena_new();
    Str dir = temp_dir(outer, "physical-3mf-"), path = path_join(outer, dir, S("p.3mf"));
    static const char *const bits[] = {"<",
                                       ">",
                                       "/",
                                       "'",
                                       "\"",
                                       "=",
                                       "&",
                                       "9",
                                       "-",
                                       " ",
                                       "object",
                                       "</object>",
                                       "<object id='1'>",
                                       "<component objectid='2'/>",
                                       "4294967295",
                                       "1e39",
                                       "p:path='/x'"};
    Str good = S(MODEL);
    for (int i = 0; i < 4000; i++) {
        Arena *a = arena_new();
        size_t at = rnd((uint32_t)good.len), drop = rnd(12);
        Str piece = str_from(bits[rnd(COUNT_OF(bits))]);
        Str bad = str_fmt(a, "%.*s%.*s%.*s", (int)at, good.ptr, STR_ARG(piece),
                          (int)(good.len - MIN(good.len, at + drop)), good.ptr + MIN(good.len, at + drop));
        try_project(a, path, zipped(a, i % 9 ? bad : str_sub(good, 0, at)));
        arena_free(a);
    }
    Err err = {};
    CHECK(remove_tree(outer, dir, &err));
    arena_free(outer);
}

// Eight levels of objects that each hold many others would take for ever to place.
TEST(too_many_placements_are_refused) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-3mf-"), path = path_join(a, dir, S("p.3mf"));
    Buf xml = {};
    buf_str(&xml, S("<model><resources><object id='1'></object>"));
    for (int level = 2; level <= 8; level++) {
        buf_fmt(&xml, "<object id='%d'><components>", level);
        for (int i = 0; i < 50; i++) buf_fmt(&xml, "<component objectid='%d'/>", level - 1);
        buf_str(&xml, S("</components></object>"));
    }
    buf_str(&xml, S("</resources><build><item objectid='8'/></build></model>"));
    Err err = {};
    REQUIRE(file_write(a, path, zipped(a, buf_view(&xml)), 0600, &err));
    buf_free(&xml);
    Triangles t;
    CHECK(!project_triangles(a, path, &t, &err));
    CHECK_STR(err.msg, S("the project 3MF places too many objects"));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST_MAIN
