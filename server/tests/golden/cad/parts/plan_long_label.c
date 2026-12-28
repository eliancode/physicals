#include "arm.h"

Shape part(void) {
    Shape post = label(box(10, 10, 40), "pppppppppppppppppppppppppppppppppppppppp" "p", nullptr);
    Shape arm = move(arm_bar(), 0, 0, 40);

    return group("COMPOUND", post, arm);
}
