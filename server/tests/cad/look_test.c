// The pictures of `look` and of the builds in tests/golden/cad/cases, drawn from each case's part.step and compared as
// compare.py does; what `views` and `zoom` accept; and what the drawing itself has to get right.
//
// $LOOK_OUT keeps the pictures that were drawn, as <case>.<run>.png, to look at them.
#include "base/hash.h"
#include "cad/internal.h"
#include "codec/codec.h"
#include "test.h"
#include <math.h>

static Image picture_of(Arena *a, const Json *image) {
    Image img = {};
    Str png = {};
    Err err = {};
    CHECK_STR(json_str(json_get(image, "mime_type")), S("image/png"));
    CHECK(base64_decode(a, json_str(json_get(image, "data")), &png));
    CHECK(png_decode(a, png, 1 << 24, &img, &err));
    return img;
}

// The share of pixels that differ by more than 48 in any channel, in percent; 100 when the sizes differ.
static double apart(const Image *want, const Image *got) {
    if (want->width != got->width || want->height != got->height) return 100;
    size_t pixels = (size_t)want->width * want->height, far = 0;
    for (size_t i = 0; i < pixels; i++) {
        bool is_far = false;
        for (int c = 0; c < 3; c++)
            is_far |= abs(want->pixels[i * (size_t)want->channels + (size_t)c] -
                          got->pixels[i * (size_t)got->channels + (size_t)c]) > 48;
        far += is_far;
    }
    return 100.0 * (double)far / (double)pixels;
}

// ---- the goldens ----------------------------------------------------------------------------------------------------
static const char *CASES = "tests/golden/cad/cases";

static Str filled(Arena *a, Str text, Str folder) {
    return str_replace(a, str_replace(a, text, S("{CASE}"), folder), S("{CORPUS}"), str_from(CASES));
}

typedef struct Tally {
    int pictures, errors;
    double worst;
    Str worst_name;
} Tally;

static void one_run(Arena *a, Str name, Str folder, Str run, const Json *argv, Tally *tally) {
    Str views_text = STR_NONE, zoom_text = S(""), file = path_join(a, folder, S("model/part.step"));
    StrList with = {};
    for (size_t i = 0; i + 1 < json_len(argv); i++) {
        Str option = json_str(json_at(argv, i)), value = json_str(json_at(argv, i + 1));
        if (str_eq(option, S("--views"))) views_text = value;
        if (str_eq(option, S("--zoom"))) zoom_text = value;
        if (str_eq(option, S("--file"))) file = filled(a, value, folder);
        if (str_eq(option, S("--with"))) list_push(a, &with, filled(a, value, folder));
    }
    bool look = str_eq(json_str(json_at(argv, 0)), S("look"));
    if (!str_is_some(views_text)) return;
    Str recorded = {};
    Err err = {};
    Str answer_path = path_join(a, folder, str_fmt(a, "%.*s.json", STR_ARG(run)));
    if (!file_read(a, answer_path, 1 << 24, &recorded, &err)) return;
    Json golden_answer = {};
    REQUIRE(json_parse(a, recorded, &golden_answer, &err));
    const Json *answer = json_get(&golden_answer, "answer");
    Str picture = json_str(json_path(answer, "image.png"));

    test_context = str_c(a, str_fmt(a, "%.*s/%.*s", STR_ARG(name), STR_ARG(run)));
    StrList views = {};
    CadZoom zoom = {};
    if (!views_parse(a, views_text, &views, &err) || !zoom_parse(a, zoom_text, &zoom, &err)) {
        Str recorded_error = json_str(json_get(answer, "error"));
        // The usage line names the program and its source files, which are C now.
        if (str_starts(recorded_error, S("usage: ")))
            CHECK(str_starts(err.msg, S("usage: ")));
        else
            CHECK_STR(err.msg, recorded_error);
        tally->errors++;
        return;
    }
    if (!str_is_some(picture)) return; // a run that failed for another reason

    // A build draws its result, which the recording kept as BREP; `look` reads the STEP file.
    Occ part =
        look ? occ_read_step(str_c(a, file)) : occ_read_brep(str_c(a, path_join(a, folder, S("model/shape.brep"))));
    Occ *others = NEW_N(a, Occ, with.len + 1);
    for (size_t i = 0; i < with.len; i++) others[i] = occ_read_step(str_c(a, with.items[i]));
    if (!part) {
        CHECK_FAILED("cannot read %.*s: %s", STR_ARG(file), occ_error());
        return;
    }
    Json image = {};
    if (!picture_json(a, part, &views, others, (int)with.len, zoom, &image, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return;
    }
    Image got = picture_of(a, &image), want = {};
    Str png = {};
    REQUIRE(file_read(a, path_join(a, folder, picture), 1 << 24, &png, &err));
    REQUIRE(png_decode(a, png, 1 << 24, &want, &err));
    Str keep = env_get("LOOK_OUT");
    if (str_is_some(keep)) {
        Str data = {};
        base64_decode(a, json_str(json_get(&image, "data")), &data);
        Str out = path_join(a, keep, str_fmt(a, "%.*s.%.*s.png", STR_ARG(name), STR_ARG(run)));
        CHECK(file_write(a, out, data, 0644, &err));
    }
    double share = apart(&want, &got);
    test_checks++;
    if (share > 0.5) CHECK_FAILED("%.3f %% of the pixels differ", share);
    tally->pictures++;
    if (share >= tally->worst) tally->worst = share, tally->worst_name = str_from(test_context);
    if (str_is_some(env_get("LOOK_OUT"))) fprintf(stderr, "%-40s %.3f %%\n", test_context, share);
}

// Runs every `look` run, or the picture of every build.
static void goldens(bool looks) {
    Arena *list = arena_new(), *a = arena_new();
    StrList cases = {};
    Err err = {};
    REQUIRE(list_dir(list, str_from(CASES), &cases, &err));
    Tally tally = {};
    char worst[200] = "";
    list_for(Str, name, &cases) {
        arena_reset(a);
        Str folder = path_join(a, str_from(CASES), *name), text = {};
        if (!file_read(a, path_join(a, folder, S("case.json")), 1 << 24, &text, &err)) continue;
        Json spec = {};
        REQUIRE(json_parse(a, text, &spec, &err));
        const Json *runs = json_get(&spec, "runs");
        for (size_t i = 0; i < json_len(runs); i++) {
            const Json *run = json_at(runs, i), *argv = json_get(run, "argv");
            Str first = json_str(json_at(argv, 0));
            bool is_look = str_eq(first, S("look")), is_build = str_starts(first, S("--"));
            if (looks ? !is_look : !is_build) continue;
            Str id = json_str(json_get(run, "id"));
            if (str_eq(id, S("build_plain"))) continue;
            double before = tally.worst;
            one_run(a, *name, folder, id, argv, &tally);
            if (tally.worst != before || !worst[0]) snprintf(worst, sizeof worst, "%s", test_context);
            test_context = "";
        }
    }
    fprintf(stderr, "%d pictures and %d errors; the largest difference is %.3f %% (%s)\n", tally.pictures, tally.errors,
            tally.worst, worst);
    CHECK(tally.pictures >= (looks ? 15 : 20));
    arena_free(a);
    arena_free(list);
}

TEST(the_pictures_of_look) { goldens(true); }
TEST(the_pictures_of_builds) { goldens(false); }

// ---- what is asked for ----------------------------------------------------------------------------------------------
static Str views_error(Arena *a, const char *text) {
    StrList views = {};
    Err err = {};
    return views_parse(a, str_from(text), &views, &err) ? S("") : err.msg;
}

#define UNKNOWN(v)                                                                                                     \
    "unknown view " v ": use front, back, right, left, top, bottom, iso, iso_back, iso_below, or a cut such as "       \
    "`x=10`, `y=0`, `z=2.5`"

TEST(views) {
    Arena *a = arena_new();
    StrList views = {};
    Err err = {};
    REQUIRE(views_parse(a, S("[\"iso\", \"x=-9\", \"z=2.50\", \"iso_below\"]"), &views, &err));
    CHECK_INT(views.len, 4);
    CHECK_STR(views.items[1], S("x=-9"));
    Str usage = S("usage: physical-cad build --source /abs/part.c --out-dir /abs/dir, or inspect, look or compare");
    CHECK_STR(views_error(a, "notjson"), usage);
    CHECK_STR(views_error(a, "[[1]]"), usage);
    CHECK_STR(views_error(a, "[{}]"), usage);
    CHECK_STR(views_error(a, "[]"), S("give 1 to 4 views"));
    CHECK_STR(views_error(a, "\"iso\""), S("give 1 to 4 views"));
    CHECK_STR(views_error(a, "{\"iso\":1}"), S("give 1 to 4 views"));
    CHECK_STR(views_error(a, "[\"iso\",\"iso\",\"iso\",\"iso\",\"iso\"]"), S("give 1 to 4 views"));
    CHECK_STR(views_error(a, "[\"iso\", \"sideways\"]"), S(UNKNOWN("'sideways'")));
    CHECK_STR(views_error(a, "[\"it's\"]"), S(UNKNOWN("\"it's\"")));
    CHECK_STR(views_error(a, "[\"a\\nb\\\\c\\u0001\"]"), S(UNKNOWN("'a\\nb\\\\c\\x01'")));
    CHECK_STR(views_error(a, "[5]"), S(UNKNOWN("5")));
    CHECK_STR(views_error(a, "[1.5]"), S(UNKNOWN("1.5")));
    CHECK_STR(views_error(a, "[2.0]"), S(UNKNOWN("2.0")));
    CHECK_STR(views_error(a, "[-1e-7]"), S(UNKNOWN("-1e-07")));
    CHECK_STR(views_error(a, "[1e20]"), S(UNKNOWN("1e+20")));
    CHECK_STR(views_error(a, "[true]"), S(UNKNOWN("True")));
    CHECK_STR(views_error(a, "[null]"), S(UNKNOWN("None")));
    const char *not_cuts[] = {"[\"w=3\"]",  "[\"x=\"]",    "[\"x=1.\"]", "[\"x=.5\"]", "[\"x=+1\"]",   "[\"x=1e3\"]",
                              "[\"x=1 \"]", "[\"x=--1\"]", "[\"X=1\"]",  "[\"x=-\"]",  "[\"x=1.2.3\"]"};
    for (size_t i = 0; i < COUNT_OF(not_cuts); i++) {
        test_context = not_cuts[i];
        CHECK(str_starts(views_error(a, not_cuts[i]), S("unknown view 'x")) || i == 0 || i == 8);
    }
    test_context = "";
    arena_free(a);
}

TEST(zoom) {
    Arena *a = arena_new();
    CadZoom zoom = {};
    Err err = {};
    const char *none[] = {"", "null", "{}", "false", "0", "[]", "\"\""};
    for (size_t i = 0; i < COUNT_OF(none); i++) {
        test_context = none[i];
        CHECK(zoom_parse(a, str_from(none[i]), &zoom, &err) && !zoom.has);
    }
    test_context = "";
    CHECK(zoom_parse(a, S("{\"at\": [10, 10.5, -1], \"size\": 8}"), &zoom, &err));
    CHECK(zoom.has && zoom.at.x == 10 && zoom.at.y == 10.5 && zoom.at.z == -1 && zoom.size == 8);
    const char *bad[] = {"x",
                         "1",
                         "[1]",
                         "{\"size\": 3}",
                         "{\"at\": [1, 2, 3]}",
                         "{\"at\": [1, 2], \"size\": 3}",
                         "{\"at\": [1, 2, \"a\"], \"size\": 3}",
                         "{\"at\": [1, 2, 3], \"size\": 0}",
                         "{\"at\": [1, 2, 3], \"size\": -2}"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        err = (Err){};
        CHECK(!zoom_parse(a, str_from(bad[i]), &zoom, &err) && err.msg.len > 0);
    }
    test_context = "";
    arena_free(a);
}

// ---- the drawing ----------------------------------------------------------------------------------------------------
static int colour_count(const Image *img, int r, int g, int b) {
    int n = 0;
    for (size_t i = 0; i < (size_t)img->width * img->height; i++) {
        const uint8_t *p = img->pixels + i * (size_t)img->channels;
        n += abs(p[0] - r) <= 3 && abs(p[1] - g) <= 3 && abs(p[2] - b) <= 3;
    }
    return n;
}

static int dark_count(const Image *img) {
    int n = 0;
    for (size_t i = 0; i < (size_t)img->width * img->height; i++) n += img->pixels[i * (size_t)img->channels] < 80;
    return n;
}

static Image drawn(Arena *a, Occ part, const char *views_json, const Occ *others, int other_count,
                   const char *zoom_json) {
    StrList views = {};
    CadZoom zoom = {};
    Json image = {};
    Err err = {};
    CHECK(views_parse(a, str_from(views_json), &views, &err));
    CHECK(zoom_parse(a, str_from(zoom_json), &zoom, &err));
    if (!picture_json(a, part, &views, others, other_count, zoom, &image, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return (Image){};
    }
    return picture_of(a, &image);
}

TEST(sheets_cuts_and_what_stands_around) {
    Arena *a = arena_new();
    Occ box = occ_box((V){0, 0, 0}, (V){20, 10, 5});
    REQUIRE(box);
    Image one = drawn(a, box, "[\"top\"]", nullptr, 0, "");
    CHECK(one.width == 1000 && one.height == 800);
    // Seen from above, lit from the front: one plain colour, 20 x 10 mm across the room for it.
    CHECK(colour_count(&one, 143, 157, 174) > 250000); // the colour of the part, lit by 0.42 + 0.58 * 0.75
    Image three = drawn(a, box, "[\"top\", \"iso\", \"front\"]", nullptr, 0, "");
    CHECK(three.width == 1480 && three.height == 1200);

    Image cut = drawn(a, box, "[\"z=2\"]", nullptr, 0, "");
    CHECK(colour_count(&cut, 214, 84, 72) > 250000);
    CHECK_INT(colour_count(&cut, 143, 157, 174), 0);
    Image gone = drawn(a, box, "[\"x=-5\"]", nullptr, 0, ""); // nothing is left behind the cut
    CHECK_INT(colour_count(&gone, 214, 84, 72), 0);
    CHECK(dark_count(&gone) < 1500);                            // the title and the numbers only
    Image whole = drawn(a, box, "[\"x=999\"]", nullptr, 0, ""); // nothing is cut off
    CHECK_INT(colour_count(&whole, 214, 84, 72), 0);
    CHECK(dark_count(&whole) > dark_count(&gone) + 500); // outlines

    Occ beside = occ_box((V){30, 0, 0}, (V){10, 10, 5});
    Image both = drawn(a, box, "[\"top\", \"z=1\"]", &beside, 1, "");
    CHECK(colour_count(&both, 201, 152, 82) > 10000); // the context, lit like the part
    CHECK(colour_count(&both, 176, 112, 20) > 10000); // and where it is cut

    // A part with no size at all and a zoom far from it: still a picture.
    Image far = drawn(a, box, "[\"iso\", \"front\"]", nullptr, 0, "{\"at\": [1e7, -1e7, 1e7], \"size\": 0.001}");
    CHECK(far.width == 1480);
    Image tiny = drawn(a, box, "[\"top\", \"iso\"]", nullptr, 0, "{\"at\": [1, 1, 5], \"size\": 1e-9}");
    CHECK(tiny.width == 1480);
    arena_free(a);
}

TEST(nothing_to_draw_is_an_error) {
    Arena *a = arena_new();
    StrList views = {};
    Json image = {};
    Err err = {};
    CHECK(!picture_json(a, nullptr, &views, nullptr, 0, (CadZoom){}, &image, &err));
    list_push(a, &views, S("iso"));
    CHECK(!picture_json(a, nullptr, &views, nullptr, 0, (CadZoom){}, &image, &err));
    arena_free(a);
}

int main(int argc, char **argv) {
    cad_arena = arena_new();
    return test_run(argc, argv);
}
