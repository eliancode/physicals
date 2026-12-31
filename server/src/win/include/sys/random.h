// getrandom() for Windows (src/win/).
#pragma once
#include "win/px.h"
#include <sys/types.h>
ssize_t getrandom(void *out, size_t len, unsigned flags) PX(getrandom);
