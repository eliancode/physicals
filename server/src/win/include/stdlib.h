// The C runtime's <stdlib.h> with what POSIX adds.
#pragma once
#include "win/px.h"
#include_next <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif
double px_strtod(const char *text, char **end); // exact, unlike the runtime's; see number.c
float px_strtof(const char *text, char **end);
char *px_realpath(const char *path, char *must_be_null);
int setenv(const char *name, const char *value, int replace) PX(setenv);
int unsetenv(const char *name) PX(unsetenv);
char *mkdtemp(char *template) PX(mkdtemp);
int mkostemp(char *template, int flags) PX(mkostemp);
#ifdef __cplusplus
}
#endif
#define realpath(path, out) px_realpath(path, out)
#define strtod(text, end) px_strtod(text, end)
#define strtof(text, end) px_strtof(text, end)
