#include "arm.h"

Shape part(void) {
    Shape post = label(arm_post(), "post", "#3366ff");
    Shape arm = arm_bar();
    Shape screw = label(middled(1.5, 8), "M3 x 8 screw", "#b8bcc4");
    Shape lower = group("screws", move(screw, 3, 3, 44), move(screw, 3, -3, 44));
    Shape upper = move(group("top", arm, move(lower, 0, 0, 10)), 0, 0, 40);

    motion("  Lift   and  turn ");
    slides(upper, V(0, 0, 20));
    during(0, 0.5);
    turns(every("arm"), 45, V(0, 0, 40), V(0, 0, 2));
    during(0.5, 1);
    turns(every("M3 x 8 screw"), 180, V(0, 0, 0), V(0, 0, 1));
    slides(every("M3 x 8 screw"), V(0, 0, 5));

    const Place frames[] = {{.at = V(0, 0, 0)}, {.at = V(0, 0, -5), .turn = V(0, 0, 45)}, {.turn = V(0, 0, 200)}};
    motion("Frames");
    follows(every("post"), frames, 3);

    step("Get ready.", (Shape){});
    step("Stand it.", every("post"));
    step_from("Put the top on.", upper, V(0, 0, 30));
    buy("M3 x 8 screw", 0, nullptr);
    buy("Glue", 2, "a   drop");
    tool("2 mm hex key");
    tool("knife");
    print_as("arm", 90, 0, 0);
    return group("thing", post, upper);
}
