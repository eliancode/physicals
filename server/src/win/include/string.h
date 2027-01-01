// The C runtime's <string.h> with what the server uses of POSIX's and GNU's.
#pragma once
#include "win/px.h"
#include_next <string.h>
#ifdef __cplusplus
extern "C" {
#endif
void *memmem(const void *data, size_t len, const void *what, size_t what_len) PX(memmem);
void *memrchr(const void *data, int c, size_t len) PX(memrchr);
#ifdef __cplusplus
}
#endif
