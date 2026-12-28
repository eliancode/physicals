// Every mistake in the plans the goldens record, made the way a part in C can make it, and the JSON of correct ones.
#include "cad/cad.h" // first, with its names: occ.h would leave them out

#include "cad/_scene.h"

typedef struct Arm {
    Shape post, arm, placed, result;
    Assembly of;
} Arm;

// The design all plan_* cases share: a post, and an arm on top of it.
static Arm arm_design(const char *post_label) {
    Arm d = {};
    d.post = label(box(10, 10, 40), post_label, nullptr);
    d.arm = label(block(V(0, -3, 0), V(30, 3, 6)), "arm", nullptr);
    d.placed = move(d.arm, 0, 0, 40);
    d.result = group("thing", d.post, d.placed);
    Err err = {};
    if (!assembly_of(lib_arena(), d.result, S("part"), &d.of, &err)) die("arm: %.*s", STR_ARG(err.msg));
    return d;
}

static const CadAt HERE = {"/work/part.c", 12};

static void add_motion(CadPlans *plans, const char *name) {
    list_push(lib_arena(), &plans->motions, (CadMotion){.name = str_from(name), .line = HERE});
}

static void add_move(CadPlans *plans, CadMove part) {
    part.line = HERE;
    list_push(lib_arena(), &plans->motions.items[plans->motions.len - 1].moves, part);
}

static CadMove sliding(Shape part) { return (CadMove){.kind = CAD_SLIDES, .part = part, .at = {1, 0, 0}}; }

static void add_step(CadPlans *plans, const char *what, Shape part) {
    list_push(lib_arena(), &plans->steps, (CadStep){.text = str_from(what), .part = part, .line = HERE});
}

// The message of checking these plans against the arm, without its place; "" when they pass. `golden`: the case whose
// recorded message holds `shared` too.
static Str refusal(const Arm *d, const CadPlans *plans, const char *golden_case, const char *shared) {
    Arena *a = lib_arena();
    CheckedPlans out;
    Err err = {};
    if (plans_check(a, plans, &d->of, &out, &err)) return S("");
    CHECK(str_starts(err.msg, S("part.c:12: ")));
    if (golden_case) {
        Json answer = case_answer(a, golden_case, "build.json");
        Str recorded = json_str(json_get(&answer, "error"));
        CHECK(str_has(recorded, str_from(shared)));
        CHECK(str_has(err.msg, str_from(shared)));
    }
    return str_from_pos(err.msg, 11);
}

#define NOT_A_PART                                                                                                     \
    "that shape is not a part of the design (one labelled or moved after it was put in the group is another shape). "  \
    "Use the shape that is in the group, or every(\"label\"); the labels are post, arm"

TEST(parts_that_are_not_there) {
    Arm d = arm_design("post");
    CadPlans p = {};
    add_motion(&p, "Go");
    add_move(&p, sliding(every("leg")));
    CHECK_STR(
        refusal(&d, &p, "plan_unknown_label", "'leg'"),
        S("motion \"Go\": every('leg') names no part of the design. Use every(\"label\") with one of its labels (post, arm) or the shape that is in the group"));

    p = (CadPlans){};
    add_step(&p, "Put it on", d.arm); // the arm in the group is the moved one
    CHECK_STR(refusal(&d, &p, "plan_not_a_child", "post, arm"), S("step 1: " NOT_A_PART));
    p = (CadPlans){};
    add_step(&p, "Put it on", label(d.post, "post", nullptr)); // labelled again
    CHECK_STR(refusal(&d, &p, nullptr, nullptr), S("step 1: " NOT_A_PART));
    p = (CadPlans){};
    add_step(&p, "Both", parts(d.post, d.arm)); // one of a list is enough to refuse it
    CHECK_STR(refusal(&d, &p, nullptr, nullptr), S("step 1: " NOT_A_PART));

    p = (CadPlans){};
    add_motion(&p, "Go");
    add_move(&p, sliding((Shape){0}));
    CHECK_STR(refusal(&d, &p, "plan_no_part", "needs"),
              S("motion \"Go\" needs a part: the shape that is in the group, or every(\"label\")"));
}

TEST(moves) {
    Arm d = arm_design("post");
    CadPlans p = {};
    add_motion(&p, "Go");
    CHECK_STR(refusal(&d, &p, "plan_no_turn", "Go"),
              S("motion \"Go\": no part moves in it; say which with turns(), slides() or follows() after it"));

    p = (CadPlans){};
    add_motion(&p, "  ");
    add_move(&p, sliding(d.post));
    CHECK_STR(refusal(&d, &p, "plan_no_name", "needs one line of 1 to 40 characters, not 0"),
              S("motion(): the name needs one line of 1 to 40 characters, not 0"));

    p = (CadPlans){};
    for (int i = 0; i < 9; i++) {
        add_motion(&p, "Go");
        add_move(&p, sliding(d.post));
    }
    CHECK_STR(refusal(&d, &p, "plan_too_many_moves", "at most 8"), S("9 motions: at most 8"));

    p = (CadPlans){};
    add_motion(&p, "Go");
    CadMove late = sliding(d.placed);
    late.has_during = true, late.start = 0.6, late.end = 0.2;
    add_move(&p, late);
    CHECK_STR(
        refusal(&d, &p, "plan_bad_during", "is the share of the move it takes, such as "),
        S("motion \"Go\": during() is the share of the move it takes, such as during(0, 0.5), not during(0.6, 0.2)"));

    p = (CadPlans){};
    add_motion(&p, "Go");
    add_move(&p, (CadMove){.kind = CAD_TURNS, .part = d.placed, .degrees = 9, .axis = {0, 0, 0}});
    CHECK_STR(refusal(&d, &p, "plan_zero_axis", "must not be zero"),
              S("motion \"Go\": the axis of turns() must not be zero"));

    p = (CadPlans){};
    add_motion(&p, "Go");
    add_move(&p, (CadMove){.kind = CAD_TURNS, .part = d.placed, .degrees = NAN, .axis = {0, 0, 1}});
    CHECK_STR(refusal(&d, &p, "plan_bad_turn", "a number of degrees, not "),
              S("motion \"Go\": turns() takes a number of degrees, not nan"));

    p = (CadPlans){};
    add_motion(&p, "Go");
    add_move(&p, (CadMove){.kind = CAD_SLIDES, .part = d.placed, .at = {1, INFINITY, 0}});
    CHECK_STR(refusal(&d, &p, "plan_bad_slide", "needs three numbers (x, y, z), not "),
              S("motion \"Go\": slides() needs three numbers (x, y, z), not (1, inf, 0)"));
}

TEST(passing_through_places) {
    Arm d = arm_design("post");
    CadPlans p = {};
    add_motion(&p, "Go");
    add_move(&p, (CadMove){.kind = CAD_FOLLOWS, .part = parts(d.placed, d.post)});
    CHECK_STR(refusal(&d, &p, "plan_frames_many_parts", "places one part; this names 2"),
              S("motion \"Go\": follows() places one part; this names 2"));

    p = (CadPlans){};
    add_motion(&p, "Go");
    CadMove one = {.kind = CAD_FOLLOWS, .part = d.placed};
    list_push(lib_arena(), &one.places, (Place){});
    add_move(&p, one);
    CHECK_STR(refusal(&d, &p, "plan_frames_one", "needs 2 to 200 "),
              S("motion \"Go\": follows() needs 2 to 200 places"));

    // Where it stands at rest is no movement at all.
    list_push(lib_arena(), &p.motions.items[0].moves.items[0].places, (Place){.at = {0, 0, 40}});
    p.motions.items[0].moves.items[0].places.items[0] = (Place){.at = {0, 0, 45}};
    CheckedPlans out;
    Err err = {};
    REQUIRE(plans_check(lib_arena(), &p, &d.of, &out, &err));
    CHECK_STR(
        json_text(lib_arena(), &out.moves),
        S("[{\"name\":\"Go\",\"parts\":[{\"instances\":[1],\"during\":[0.0,1.0],\"frames\":[[0.0,0.0,5.0,1.0,0.0,0.0,0.0],[0.0,0.0,0.0,1.0,0.0,0.0,0.0]]}]}]"));
}

TEST(steps_buying_and_tools) {
    Arm d = arm_design("post");
    CadPlans p = {};
    add_step(&p, "a", every("arm"));
    add_step(&p, "b", d.placed);
    CHECK_STR(refusal(&d, &p, "plan_added_twice", "'arm' was already added in step 1"),
              S("step 2: 'arm' was already added in step 1"));

    static char long_text[162];
    memset(long_text, 'x', 161);
    p = (CadPlans){};
    add_step(&p, long_text, every("arm"));
    CHECK_STR(refusal(&d, &p, "plan_long_text", "needs one line of 1 to 160 characters, not 161"),
              S("step 1: the text needs one line of 1 to 160 characters, not 161"));

    p = (CadPlans){};
    list_push(lib_arena(), &p.buy, (CadBuy){.name = S("arm"), .count = -1, .line = HERE});
    CHECK_STR(refusal(&d, &p, "plan_buy_count", "and the design uses 1"),
              S("buy(\"arm\"): the count is -1, and the design uses 1"));
    p = (CadPlans){};
    list_push(lib_arena(), &p.buy, (CadBuy){.name = S("washer"), .count = -2, .line = HERE});
    CHECK_STR(refusal(&d, &p, nullptr, nullptr),
              S("buy(\"washer\"): the count is -2, and the design uses at least one"));

    p = (CadPlans){};
    for (int i = 0; i < 41; i++) add_step(&p, "wait", (Shape){0});
    CHECK_STR(refusal(&d, &p, nullptr, nullptr), S("41 steps: at most 40"));
    p = (CadPlans){};
    for (int i = 0; i < 31; i++) list_push(lib_arena(), &p.buy, (CadBuy){.name = S("glue"), .line = HERE});
    CHECK_STR(refusal(&d, &p, nullptr, nullptr), S("31 calls of buy(): at most 30"));
    p = (CadPlans){};
    for (int i = 0; i < 13; i++) list_push(lib_arena(), &p.tools, (CadTool){.name = S("knife"), .line = HERE});
    CHECK_STR(refusal(&d, &p, nullptr, nullptr), S("13 calls of tool(): at most 12"));

    // Lines are collapsed, 0 counts the parts with the label, and what no step adds is named.
    p = (CadPlans){};
    add_step(&p, " Stand \n it  up. ", d.post);
    list_push(lib_arena(), &p.buy, (CadBuy){.name = S("arm"), .note = S(""), .line = HERE});
    list_push(lib_arena(), &p.buy, (CadBuy){.name = S("glue"), .note = S("a   drop"), .line = HERE});
    CheckedPlans out;
    Err err = {};
    REQUIRE(plans_check(lib_arena(), &p, &d.of, &out, &err));
    CHECK_STR(json_text(lib_arena(), &out.steps), S("[{\"text\":\"Stand it up.\",\"instances\":[0]}]"));
    CHECK_STR(json_text(lib_arena(), &out.buy),
              S("[{\"name\":\"arm\",\"count\":1},{\"name\":\"glue\",\"count\":1,\"note\":\"a drop\"}]"));
    REQUIRE(out.warnings.len == 1);
    CHECK_STR(out.warnings.items[0], S("in no step: 1 x arm"));
}

TEST(groups_name_their_parts) {
    Shape peg = label(cylinder(1, 5), "peg", nullptr);
    Shape pair = group("pair", peg, move(peg, 4, 0, 0));
    Shape base = label(box(20, 20, 2), "base", nullptr);
    Shape result = group("thing", base, move(pair, 0, 0, 2), move(pair, 0, 8, 2));
    Assembly of;
    Err err = {};
    REQUIRE(assembly_of(lib_arena(), result, S("part"), &of, &err));
    REQUIRE(of.instances.len == 5);
    CadPlans p = {};
    add_step(&p, "a group that is in the design", of.instances.items[0].node);
    Shape moved_pair = cad_node(result)->children.items[2];
    add_step(&p, "the second pair", moved_pair);
    add_step(&p, "the first", cad_node(result)->children.items[1]);
    CheckedPlans out;
    REQUIRE(plans_check(lib_arena(), &p, &of, &out, &err));
    CHECK_STR(
        json_text(lib_arena(), &out.steps),
        S("[{\"text\":\"a group that is in the design\",\"instances\":[0]},{\"text\":\"the second pair\",\"instances\":[3,4]},{\"text\":\"the first\",\"instances\":[1,2]}]"));
    CHECK_INT(out.warnings.len, 0);
    // A group made only for the plans means what is in it.
    p = (CadPlans){};
    add_step(&p, "all", group("all", base));
    REQUIRE(plans_check(lib_arena(), &p, &of, &out, &err));
    CHECK_STR(json_text(lib_arena(), &out.steps), S("[{\"text\":\"all\",\"instances\":[0]}]"));
}

TEST(print_as) {
    Arm d = arm_design("post");
    CadPlans p = {};
    list_push(lib_arena(), &p.print_as, (CadPrintAs){.name = S("leg"), .turn = {0, 90, 0}, .line = HERE});
    CHECK_STR(refusal(&d, &p, "plan_print_as_label", "(post, arm)"),
              S("print_as(): 'leg' is not a label in the design (post, arm)"));
}

TEST_MAIN
