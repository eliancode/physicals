#include "cad.h"

Shape part(void) {
    Shape my_box = centered(box(5, 6, 7));
    Shape same_box = my_box;
    Shape hidden = centered(box(1, 1, 1));
    (void)hidden;
    return same_box;
}
