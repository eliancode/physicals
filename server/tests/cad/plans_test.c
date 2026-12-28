// Labels and groups through moves, and what the plans record.
#include "_cad.h"

// A box with a lid and two pins, as an agent would write it, with a variable named like a function.
constexpr double LENGTH = 60;
constexpr double WIDTH = 40;
constexpr double HEIGHT = 20;
constexpr double WALL = 2;
constexpr double PIN = 3;

static Shape lid_part, box_part, pin_part, far_pin;

static Shape design(void) {
    Shape box = box(LENGTH, WIDTH, HEIGHT);
    box = hollow(box, faces_facing(faces(box), Z_AXIS), WALL);
    Shape lid = rounded_box(LENGTH, WIDTH, WALL, 1);
    Shape words = extrude(text("LID", 8, nullptr), 1);
    lid = cut(lid, move(words, 0, 0, WALL - 0.6));
    Shape pin = cylinder(PIN / 2, 10);
    box_part = label(box, "box", "#5B8DEF");
    lid_part = move(label(lid, "lid", nullptr), 0, 0, HEIGHT);
    pin_part = move(turn_y(label(pin, "pin", nullptr), 90), -20, WIDTH / 2, HEIGHT);
    far_pin = move(pin_part, 30, 0, 0);
    return group("hinged box", box_part, lid_part, pin_part, far_pin);
}

static void plan(void) {
    motion("Open the lid");
    turns(lid_part, 110, V(0, WIDTH / 2, HEIGHT), X_AXIS);
    during(0, 0.75);
    slides(parts(pin_part, far_pin), V(0, 0, 5));
    Place places[2] = {{{0, 0, 0}, {0, 0, 0}}, {{0, 0, 10}, {90, 0, 0}}};
    follows(every("pin"), places, 2);
    motion("Take it out");
    slides(box_part, V(0, -30, 0));
    step("Set the box down", box_part);
    step_from("Put the lid on", lid_part, V(0, 0, 30));
    step("Let the glue dry", (Shape){0});
    buy("M3 x 10 screw", 4, "for the hinge");
    buy("magnet", 0, nullptr);
    tool("screwdriver");
    print_as("pin", 0, 90, 0);
}

CAD_TEST(labels_and_colors_stay_through_placing) {
    Shape pin = label(cylinder(1, 10), "pin", "#AbCdEf");
    const CadNode *node = cad_node(pin);
    CHECK_STR(node->name, S("pin"));
    CHECK_STR(node->color, S("#abcdef"));
    Shape placed[] = {move(pin, 5, 0, 0),
                      turn_x(pin, 30),
                      turn(pin, V(1, 1, 1), V(1, 2, 3), 45),
                      mirror(pin, V(0, 0, 0), X_AXIS),
                      scale(pin, 2),
                      centered(pin),
                      on_bed(turn_x(pin, 180))};
    for (size_t i = 0; i < COUNT_OF(placed); i++) {
        CHECK_STR(cad_node(placed[i])->name, S("pin"));
        CHECK_STR(cad_node(placed[i])->color, S("#abcdef"));
    }
    // Rigid moves and turns keep one geometry, so copies stay the same part.
    for (size_t i = 0; i < 3; i++) CHECK(occ_partner(cad_node(placed[i])->occ, node->occ));
    CHECK(!occ_partner(cad_node(placed[4])->occ, node->occ));
    CHECK(occ_partner(cad_node(move(pin, 1, 0, 0))->occ, cad_node(move(pin, 2, 0, 0))->occ));
    // Mirrored and scaled copies of one part are copies of each other again.
    CHECK(occ_partner(cad_node(placed[4])->occ, cad_node(scale(move(pin, 3, 0, 0), 2))->occ));
    CHECK(occ_partner(cad_node(placed[3])->occ, cad_node(mirror(move(pin, 0, 3, 0), V(0, 0, 0), X_AXIS))->occ));
    CHECK_BOUNDS(placed[3], -1, -1, 0, 1, 1, 10);
    CHECK_BOUNDS(scale(move(pin, 3, 0, 0), 2), 4, -2, 0, 8, 2, 20);

    CHECK(!str_is_some(cad_node(join(pin, move(pin, 1, 0, 0)))->name));
    CHECK(!str_is_some(cad_node(cut(pin, hole(1, 3)))->name));
    CHECK(!str_is_some(cad_node(fillet(pin, edges(pin), 0.2))->name));
    CHECK(!str_is_some(cad_node(join(pin))->name));
    CHECK_STR(cad_node(label(pin, "other", nullptr))->name, S("other"));
    CHECK(!str_is_some(cad_node(label(pin, "other", nullptr))->color));
    CHECK_STR(cad_node(pin)->name, S("pin"));
}

CAD_TEST(groups_move_with_their_parts) {
    Shape a = label(box(2, 2, 2), "a", nullptr), b = label(move(box(2, 2, 2), 10, 0, 0), "b", nullptr);
    Shape none = {};
    Shape pair = group("pair", a, none, b);
    CHECK_INT(cad_node(pair)->kind, CAD_GROUP);
    CHECK_INT(cad_node(pair)->children.len, 2);
    CHECK_STR(cad_node(pair)->name, S("pair"));
    CHECK_NEAR(volume(pair), 16, 1e-9);
    CHECK_INT(bodies(pair), 2);
    CHECK_BOUNDS(pair, -1, -1, 0, 11, 1, 2);

    Shape listed[] = {a, none, b};
    CHECK_INT(cad_node(group_all("pair", listed, 3))->children.len, 2);
    CHECK_INT(cad_node(group_all("pair", listed, 1))->children.items[0].id, a.id);

    Shape moved = move(pair, 0, 5, 0);
    CHECK_INT(cad_node(moved)->children.items[0].id, a.id); // the very same parts
    CHECK_BOUNDS(moved, -1, 4, 0, 11, 6, 2);
    CHECK_BOUNDS(pair, -1, -1, 0, 11, 1, 2);
    CHECK_BOUNDS(turn_z(moved, 90), -6, -1, 0, -4, 11, 2);
    Shape nested = move(group("outer", moved, move(a, 0, 0, 10)), 100, 0, 0);
    CHECK_BOUNDS(nested, 99, -1, 0, 111, 6, 12);
    CHECK_BOUNDS(centered(nested), -6, -3.5, -6, 6, 3.5, 6);
    CHECK_BOUNDS(on_bed(move(nested, 0, 0, -7)), 99, -1, 0, 111, 6, 12);
    CHECK_BOUNDS(mirror(moved, V(0, 0, 0), X_AXIS), -11, 4, 0, 1, 6, 2);
    CHECK_BOUNDS(scale(moved, 2), -2, 8, 0, 22, 12, 4);
    CHECK_INT(cad_node(scale(moved, 2))->kind, CAD_GROUP);
    CHECK_STR(cad_node(cad_node(scale(moved, 2))->children.items[1])->name, S("b"));
    CHECK_STR(cad_node(label(moved, "renamed", nullptr))->name, S("renamed"));
    CHECK_BOUNDS(label(moved, "renamed", nullptr), -1, 4, 0, 11, 6, 2);

    CHECK_NEAR(volume(join(pair)), 16, 1e-9);
    CHECK_NEAR(volume(join(moved, move(box(30, 2, 2), 4, 5, 0))), 120, 1e-6);
    CHECK_NEAR(volume(cut(box(40, 20, 2), moved)), 1600 - 16, 1e-6);
    CHECK_NEAR(distance(moved, a), 3, 1e-9);
    CHECK(contains(moved, V(10, 5, 1)));
}

CAD_TEST(a_design_and_its_plans) {
    Shape result = design();
    CHECK_INT(cad_node(result)->children.len, 4);
    CHECK(occ_partner(cad_node(pin_part)->occ, cad_node(far_pin)->occ));
    CHECK_STR(cad_node(box_part)->color, S("#5b8def"));
    CHECK(volume(result) > 5000);

    plan();
    const CadPlans *plans = cad_plans();
    REQUIRE(plans->motions.len == 2);
    const CadMotion *open = &plans->motions.items[0];
    CHECK_STR(open->name, S("Open the lid"));
    REQUIRE(open->moves.len == 3);
    const CadMove *turned = &open->moves.items[0];
    CHECK_INT(turned->kind, CAD_TURNS);
    CHECK_INT(turned->part.id, lid_part.id);
    CHECK(turned->degrees == 110 && turned->at.y == WIDTH / 2 && turned->axis.x == 1);
    CHECK(turned->has_during && turned->start == 0 && turned->end == 0.75);
    CHECK(turned->line.line > 0);
    CHECK_INT(open->moves.items[1].kind, CAD_SLIDES);
    CHECK(open->moves.items[1].at.z == 5 && !open->moves.items[1].has_during);
    CHECK_INT(cad_node(open->moves.items[1].part)->kind, CAD_PARTS);
    CHECK_INT(cad_node(open->moves.items[1].part)->children.len, 2);
    CHECK_INT(open->moves.items[2].kind, CAD_FOLLOWS);
    CHECK_INT(open->moves.items[2].places.len, 2);
    CHECK(open->moves.items[2].places.items[1].turn.x == 90);
    CHECK_INT(cad_node(open->moves.items[2].part)->kind, CAD_EVERY);
    CHECK_STR(cad_node(open->moves.items[2].part)->name, S("pin"));
    CHECK_INT(plans->motions.items[1].moves.len, 1);

    REQUIRE(plans->steps.len == 3);
    CHECK_STR(plans->steps.items[0].text, S("Set the box down"));
    CHECK_INT(plans->steps.items[0].part.id, box_part.id);
    CHECK(!plans->steps.items[0].has_from);
    CHECK(plans->steps.items[1].has_from && plans->steps.items[1].from.z == 30);
    CHECK_INT(plans->steps.items[2].part.id, 0);
    REQUIRE(plans->buy.len == 2);
    CHECK_STR(plans->buy.items[0].name, S("M3 x 10 screw"));
    CHECK_INT(plans->buy.items[0].count, 4);
    CHECK_STR(plans->buy.items[0].note, S("for the hinge"));
    CHECK_INT(plans->buy.items[1].count, 0);
    CHECK(!str_is_some(plans->buy.items[1].note));
    REQUIRE(plans->tools.len == 1 && plans->print_as.len == 1);
    CHECK_STR(plans->tools.items[0].name, S("screwdriver"));
    CHECK_STR(plans->print_as.items[0].name, S("pin"));
    CHECK(plans->print_as.items[0].turn.y == 90);
}

// The tests run in this order, and the plans of the one above are still there.
CAD_TEST(messages) {
    Shape part = label(box(1, 1, 1), "part", nullptr), none = {};
    FAILS(label(none, "x", nullptr), "label: the shape is empty");
    FAILS(label(part, "", nullptr), "label: it needs a name in quotes");
    FAILS(label(part, "  ", nullptr), "label: it needs a name in quotes");
    FAILS(label(part, nullptr, nullptr), "label: it needs a name in quotes");
    FAILS(label(part, "x", "blue"), "label: the color \"blue\" is not like \"#5b8def\"; or give null");
    FAILS(label(part, "x", "#12345g"), "label: the color");
    FAILS(label(every("part"), "x", nullptr), "label: every() and parts() name parts");
    FAILS(group("", part), "group: it needs a name in quotes");
    FAILS(group("g", every("part")), "group: every() and parts() name parts");
    FAILS(every(""), "every: it needs a name");
    FAILS(move(every("part"), 1, 0, 0),
          "move: every() and parts() name parts for motion(), step() and such; they are not a shape");
    FAILS(mirror(parts(part), V(0, 0, 0), X_AXIS), "mirror: every() and parts()");
    FAILS(join(part, every("part")), "join: every() and parts()");
    FAILS(volume(parts(part)), "volume: every() and parts()");
    FAILS(grid(group("g", part), 2, 2, 3, 3),
          "grid: this is a group of parts; put move()d copies of its parts into group() instead");
    FAILS(ring(group("g", part), 3), "ring: this is a group of parts");
    FAILS(grow(group("g", part), 1), "grow: this is a group of parts; grow each part before group()");

    FAILS(motion(""), "motion: it needs a name");
    FAILS(turns(part, NAN, V(0, 0, 0), X_AXIS), "turns: degrees is nan");
    FAILS(turns(part, 90, V(0, 0, 0), V(0, 0, 0)), "turns: axis is (0, 0, 0), which is no direction");
    FAILS(slides(part, V(0, 0, 0)), "slides: the way is (0, 0, 0)");
    FAILS(follows(part, nullptr, 2), "follows: it needs an array of places");
    Place place = {};
    FAILS(follows(part, &place, 0), "follows: it needs an array of places, and how many");
    FAILS(turns((Shape){999}, 90, V(0, 0, 0), X_AXIS), "turns: this is not a shape");
    motion("Another");
    FAILS(during(0, 0.5), "during: it goes after the turns(), slides() or follows() line that it times");
    slides(part, V(1, 0, 0));
    FAILS(during(0.5, 0.5),
          "during: it is the share of the motion the line takes, such as during(0, 0.5), not during(0.5, 0.5)");
    FAILS(during(-0.1, 1), "during: it is the share");
    FAILS(during(0, 1.5), "during: it is the share");
    FAILS(during(NAN, 1), "during: it is the share");
    during(0.25, 1);
    FAILS(during(0, 1), "during: that line already has its during()");
    FAILS(step("", part), "step: say what is done");
    FAILS(step_from(nullptr, part, V(0, 0, 1)), "step_from: say what is done");
    FAILS(step_from("x", part, V(NAN, 0, 0)), "step_from: from is nan");
    FAILS(buy("", 1, nullptr), "buy: it needs a name");
    FAILS(buy("screw", -1, nullptr), "buy: the count is -1; 0 means one for every part with that label");
    FAILS(tool(""), "tool: it needs a name");
    FAILS(print_as("", 0, 0, 0), "print_as: it needs a name");
    FAILS(print_as("pin", 0, 0, 0), "print_as: \"pin\" already has one");
    FAILS(print_as("lid", INFINITY, 0, 0), "print_as: the turn is inf");
}

TEST_MAIN
