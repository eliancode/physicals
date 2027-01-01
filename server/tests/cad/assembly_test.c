// Which parts a design has and where they stand, against what build123d made of the same designs.
#include "cad/cad.h" // first, with its names: occ.h would leave them out

#include "cad/_scene.h"

static void check_pose(Place place, const double want[7]) {
    double got[7];
    pose_of(mat_place(place), got);
    for (int i = 0; i < 7; i++) {
        test_checks++;
        if (fabs(got[i] - want[i]) > 1e-9)
            CHECK_FAILED("turn (%g, %g, %g) [%d]: %.9g, want %.9g", place.turn.x, place.turn.y, place.turn.z, i, got[i],
                         want[i]);
    }
}

TEST(poses_as_gp_Trsf_gives_them) {
    check_pose((Place){.at = {1, 2, 3}}, (double[7]){1, 2, 3, 1, 0, 0, 0});
    check_pose((Place){.turn = {90, 0, 0}}, (double[7]){0, 0, 0, 0.707107, 0.707107, 0, 0});
    check_pose((Place){.turn = {0, 0, 45}}, (double[7]){0, 0, 0, 0.92388, 0, 0, 0.382683});
    check_pose((Place){.turn = {0, 0, 200}}, (double[7]){0, 0, 0, -0.173648, 0, 0, 0.984808});
    check_pose((Place){.turn = {180, 0, 0}}, (double[7]){0, 0, 0, 0, 1, 0, 0});
    check_pose((Place){.turn = {0, 180, 0}}, (double[7]){0, 0, 0, 0, 0, 1, 0});
    check_pose((Place){.turn = {0, 0, 180}}, (double[7]){0, 0, 0, 0, 0, 0, 1});
}

// The design of the case assembly_full, its plans included.
TEST(a_design_with_everything) {
    Arena *a = lib_arena();
    Shape post = label(box(10, 10, 40), "post", "#3366FF");
    Shape arm = label(block(V(0, -3, 0), V(30, 3, 6)), "arm", nullptr);
    Shape screw = label(cylinder(1.5, 8), "M3 x 8 screw", "#b8bcc4");
    Shape lower = group("screws", move(screw, 3, 3, 44), move(screw, 3, -3, 44));
    Shape upper = move(group("top", arm, move(lower, 0, 0, 10)), 0, 0, 40);
    Shape result = group("thing", post, upper);

    motion("  Lift   and  turn ");
    slides(upper, V(0, 0, 20));
    during(0, 0.5);
    turns(every("arm"), 45, V(0, 0, 40), V(0, 0, 2));
    during(0.5, 1);
    turns(every("M3 x 8 screw"), 180, V(0, 0, 0), V(0, 0, 1));
    slides(every("M3 x 8 screw"), V(0, 0, 5));
    motion("Frames");
    Place places[] = {{}, {.at = {0, 0, -5}, .turn = {0, 0, 45}}, {.turn = {0, 0, 200}}};
    follows(post, places, 3);
    step("Get ready.", (Shape){});
    step("Stand it.", post);
    step_from("Put the top on.", upper, V(0, 0, 30));
    buy("M3 x 8 screw", 0, nullptr);
    buy("Glue", 2, "a   drop");
    tool("2 mm hex key");
    tool("knife");

    Scene scene = scene_load(a, "assembly_full");
    Assembly of;
    CheckedPlans plans;
    Err err = {};
    REQUIRE(assembly_of(a, result, S("part"), &of, &err));
    CHECK(of.several);
    REQUIRE(of.kinds.len == scene.of.kinds.len);
    REQUIRE(of.instances.len == scene.of.instances.len);
    for (size_t i = 0; i < of.kinds.len; i++) {
        CHECK_STR(of.kinds.items[i].name, scene.of.kinds.items[i].name);
        CHECK_STR(of.kinds.items[i].color, scene.of.kinds.items[i].color);
        CHECK_INT(of.kinds.items[i].count, scene.of.kinds.items[i].count);
    }
    const Json *recorded = json_get(&scene.root, "instances");
    for (size_t i = 0; i < of.instances.len; i++) {
        CHECK_INT(of.instances.items[i].kind, scene.of.instances.items[i].kind);
        double pose[7];
        pose_of(of.instances.items[i].place, pose);
        for (int k = 0; k < 7; k++)
            CHECK(fabs(pose[k] - number_in(json_at(json_get(json_at(recorded, i), "place"), (size_t)k))) <= 2e-6);
    }

    REQUIRE(plans_check(a, cad_plans(), &of, &plans, &err));
    // In Python one entry both turns and slides; here these are two lines and so two entries, which move alike.
    Json want = json_copy(a, &scene.plans.moves);
    Json *first = (Json *)json_get(json_at(&want, 0), "parts");
    Json turning = json_copy(a, json_at(first, 2)), sliding = json_copy(a, json_at(first, 2));
    json_remove(&turning, "slide");
    json_remove(&sliding, "turn");
    json_remove(&sliding, "at");
    json_remove(&sliding, "axis");
    first->arr.items[2] = turning;
    json_push(a, first, sliding);
    CHECK_NEAR(&want, &plans.moves);
    CHECK_NEAR(&scene.plans.steps, &plans.steps);
    CHECK_NEAR(&scene.plans.buy, &plans.buy);
    CHECK_NEAR(&scene.plans.tools, &plans.tools);
    CHECK_INT(plans.warnings.len, 0);

    Str folder = temp_dir(a, "step"), path = path_join(a, folder, S("part.step"));
    REQUIRE(assembly_write_step(a, result, path, &err));
    Str ours = read_text(a, path), theirs = read_text(a, case_file(a, "assembly_full", "model/part.step"));
    const Str starts[] = {S("= PRODUCT("), S("= COLOUR_RGB(")};
    for (int kind = 0; kind < 2; kind++) {
        StrList found[2] = {};
        const Str texts[] = {ours, theirs};
        for (int i = 0; i < 2; i++) {
            Str rest = texts[i], line;
            while (str_next_line(&rest, &line)) {
                ptrdiff_t at = str_find(line, starts[kind]);
                if (at < 0) continue;
                Str value = str_from_pos(line, (size_t)at);
                value = str_sub(value, 0, (size_t)(str_rfind_char(value, '\'') + 1)); // the name
                list_push(a, &found[i], value);
            }
        }
        CHECK_INT(found[0].len, found[1].len);
        list_for(Str, one, &found[0]) if (found[0].len != found[1].len)
            fprintf(stderr, "  ours: %.*s\n", STR_ARG(*one));
        list_for(Str, one, &found[1]) {
            test_checks++;
            if (!strlist_has(&found[0], *one)) CHECK_FAILED("the STEP file lacks %.*s", STR_ARG(*one));
        }
    }
    remove_tree(a, folder, &err);
}

TEST(the_same_part_twice) {
    Arena *a = lib_arena();
    Assembly of;
    Err err = {};
    Shape built[3];
    for (int i = 0; i < 3; i++) built[i] = move(label(cylinder(2, 10), "peg", nullptr), 10 * i, 0, 0);
    REQUIRE(assembly_of(a, group("pegs", built[0], built[1], built[2]), S("part"), &of, &err));
    CHECK_INT(of.kinds.len, 3); // built three times: three kinds under one label
    CHECK_INT(assembly_labels(a, &of).len, 1);
    Shape peg = label(cylinder(2, 10), "peg", nullptr);
    REQUIRE(assembly_of(a, group("pegs", peg, move(peg, 10, 0, 0), turn_y(peg, 90)), S("part"), &of, &err));
    CHECK_INT(of.kinds.len, 1);
    CHECK_INT(of.kinds.items[0].count, 3);
    CHECK(occ_bounds(of.kinds.items[0].shape, &(Bounds){}));
    Mat none = occ_place(of.kinds.items[0].shape);
    CHECK(none.m[0][3] == 0 && none.m[1][3] == 0 && none.m[2][3] == 0 && none.m[0][0] == 1);
    Bounds whole;
    REQUIRE(occ_bounds(of.whole, &whole));
    CHECK(fabs(whole.max.x - 12) < 0.01 && fabs(whole.max.z - 10) < 0.01);
}

TEST(one_part_or_bodies_without_names) {
    Arena *a = lib_arena();
    Assembly of;
    Err err = {};
    Shape plain = label(box(5, 5, 5), "lid", "#FF0000");
    REQUIRE(assembly_of(a, plain, S("part"), &of, &err));
    CHECK(!of.several);
    CHECK_STR(of.kinds.items[0].name, S("part"));
    CHECK_STR(of.kinds.items[0].color, S("#ff0000"));
    REQUIRE(assembly_of(a, group("g", plain), S("part"), &of, &err));
    CHECK(!of.several);
    CHECK_STR(of.kinds.items[0].color, S("#ff0000"));
    REQUIRE(assembly_of(a, group("g", box(5, 5, 5), move(plain, 20, 0, 0)), S("part"), &of, &err));
    CHECK(!of.several);
    CHECK_INT(of.instances.len, 1);
    CHECK_STR(of.kinds.items[0].color, STR_NONE);
    Occ *solids;
    CHECK_INT(occ_subs(of.whole, OCC_SOLID, &solids), 2);
    // A colour given to a group is its parts'.
    Shape named = group("g", label(box(5, 5, 5), "a", nullptr), move(plain, 20, 0, 0));
    REQUIRE(assembly_of(a, label(named, "both", "#00ff00"), S("part"), &of, &err));
    CHECK(of.several);
    CHECK_STR(of.kinds.items[0].color, S("#00ff00"));
    CHECK_STR(of.kinds.items[1].color, S("#ff0000"));
}

static Str refused(Shape result) {
    Assembly of;
    Err err = {};
    if (assembly_of(lib_arena(), result, S("part"), &of, &err)) return S("");
    CHECK(str_starts(err.msg, S("assembly_test.c:")));
    return str_from_pos(err.msg, (size_t)str_find(err.msg, S(": ")) + 2);
}

TEST(labels_and_limits) {
    Shape post = label(box(10, 10, 40), "arm", nullptr), arm = label(box(30, 6, 6), "arm", nullptr);
    Str two = refused(group("g", post, move(arm, 0, 0, 40)));
    CHECK_STR(
        two,
        S("two different parts are both labelled 'arm': give each its own label, or place copies of one shape with move()"));
    Json answer = case_answer(lib_arena(), "plan_two_labels", "build.json");
    CHECK(str_starts(json_str(json_get(&answer, "error")), str_sub(two, 0, 80)));

    Shape long_one = label(box(10, 10, 40), "ppppppppppppppppppppppppppppppppppppppppp", nullptr);
    CHECK_STR(refused(group("g", long_one, arm)),
              S("the label 'ppppppppppppppppppppppppppppppppppppppppp' is over 40 characters"));

    Shape cube = label(box(1, 1, 1), "cube", nullptr), all[301];
    for (int i = 0; i < 301; i++) all[i] = move(cube, 2 * i, 0, 0);
    CadNode many = {.kind = CAD_GROUP, .place = mat_identity(), .name = S("many"), .at = {"assembly_test.c", 1}};
    for (int i = 0; i < 301; i++) list_push(lib_arena(), &many.children, all[i]);
    CHECK_STR(refused(cad_put(many)), S("301 parts: a design may have 300"));
    many.children.len = 300;
    CHECK_STR(refused(cad_put(many)), S(""));

    // A group of itself, over and over, is refused and not walked to the end.
    Shape twice = group("g", cube);
    for (int i = 0; i < 40; i++) twice = group("g", twice, twice);
    CHECK_STR(refused(twice), S("the groups are nested too deeply or hold too many parts"));
}

TEST_MAIN
