// A stand-in for sim_activated_env while install.c does not exist; a real definition replaces this weak one.
#include "sims/sims.h"

[[gnu::weak]] bool sim_activated_env(Arena *a, Str prefix, StrMap *out, Err *err) {
    *out = (StrMap){};
    static const char *const inherited[] = {"HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "TERM", "TMPDIR"};
    for (size_t i = 0; i < COUNT_OF(inherited); i++) {
        Str v = env_get(inherited[i]);
        if (str_is_some(v)) strmap_set(a, out, str_from(inherited[i]), v);
    }
    strmap_set(a, out, S("SHELL"), S("/bin/sh"));
    strmap_set(a, out, S("PATH"), str_fmt(a, "%.*s/bin:/usr/local/bin:/usr/bin:/bin", STR_ARG(prefix)));
    strmap_set(a, out, S("CONDA_PREFIX"), prefix);
    strmap_set(a, out, S("CONDA_SHLVL"), S("1"));
    return true;
}
