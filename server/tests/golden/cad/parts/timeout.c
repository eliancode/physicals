#include "cad.h"
#include <unistd.h>

Shape part(void) {
    sleep(30);
    return centered(box(1, 1, 1));
}
