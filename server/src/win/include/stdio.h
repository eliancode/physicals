// The C runtime's <stdio.h>, with a rename() that replaces an existing file, as POSIX has it.
#pragma once
#include "win/px.h"
#include_next <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif
int px_rename(const char *from, const char *to);
int px_renameat(int from_dir, const char *from, int to_dir, const char *to);
#ifdef __cplusplus
}
#endif
#define rename(from, to) px_rename(from, to)
#define renameat(from_dir, from, to_dir, to) px_renameat(from_dir, from, to_dir, to)
