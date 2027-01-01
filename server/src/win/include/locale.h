// The C runtime's <locale.h> with POSIX's names for a locale of one's own, as far as reading numbers needs it.
#pragma once
#include_next <locale.h>
#include <stdlib.h>
typedef _locale_t locale_t;
#define LC_ALL_MASK LC_ALL
#define newlocale(mask, name, base) _create_locale(mask, name)
#define freelocale(locale) _free_locale(locale)
#define strtod_l(text, end, locale) ((void)(locale), px_strtod(text, end)) // the locale is always "C"
#define strtof_l(text, end, locale) ((void)(locale), px_strtof(text, end))
