// POSIX's <dlfcn.h> for Windows (src/win/).
#pragma once
#include "win/px.h"
enum { RTLD_LAZY = 1, RTLD_NOW = 2, RTLD_LOCAL = 0, RTLD_GLOBAL = 0x100, RTLD_NODELETE = 0x1000 };
void *dlopen(const char *path, int flags) PX(dlopen);
void *dlsym(void *library, const char *name) PX(dlsym);
int dlclose(void *library) PX(dlclose);
char *dlerror(void) PX(dlerror);
