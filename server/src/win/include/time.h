// The C runtime's <time.h>, with UTC conversions that also work before 1970.
#pragma once
#include "win/px.h"
#include_next <time.h>
#ifdef __cplusplus
extern "C" {
#endif
time_t px_timegm(struct tm *tm);
struct tm *px_gmtime_r(const time_t *at, struct tm *out);
#ifdef __cplusplus
}
#endif
#define timegm(tm) px_timegm(tm)
#define gmtime_r(at, out) px_gmtime_r(at, out)
