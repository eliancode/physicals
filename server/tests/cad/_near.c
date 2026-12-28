// The rules of tests/golden/cad/compare.py (`diff`, `walls_diff`, `same_text`) in C.
#include "cad/_near.h"
#include <math.h>
#include <stdio.h>

typedef struct Rule {
    const char *key;
    double absolute, relative;
} Rule;

static const Rule NUMBERS[] = {
    {"volume_mm3", 0.011, 1e-5},
    {"area_mm2", 0.11, 1e-5},
    {"solid_mass_pla_g", 0.011, 1e-5},
    {"mm3", 0.11, 1e-4},
    {"overlap_mm3", 0.011, 1e-4},
    {"bed_contact_mm2", 0.11, 1e-4},
    {"triangles", 4, 0.05},
    {"min", 0.011, 0},
    {"max", 0.011, 0},
    {"size", 0.011, 0},
    {"at", 0.011, 0},
    {"gap_mm", 0.0021, 0},
    {"nearest_mm", 0.0021, 0},
    {"from", 0.0011, 0},
    {"mm", 0.0021, 0},
    {"place", 2e-6, 0},
    {"frames", 2e-6, 0},
};
static const Rule DEFAULT_NUMBER = {"", 1e-9, 1e-9};
static const Rule TEXT_NUMBER = {"", 0.011, 1e-5};
static const char *const UNORDERED[] = {"overhangs",   "solids", "material_added", "material_removed",
                                        "overlaps_at", "gaps",   "at_rest"};

static bool close_to(double a, double b, const Rule *rule) {
    return fabs(a - b) <= fmax(rule->absolute, rule->relative * fmax(fabs(a), fabs(b)));
}

static const Rule *rule_for(Str key) {
    for (size_t i = 0; i < COUNT_OF(NUMBERS); i++)
        if (str_eq(key, str_from(NUMBERS[i].key))) return &NUMBERS[i];
    return &DEFAULT_NUMBER;
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

// The length of a match of -?\d+(?:\.\d+)?(?:e-?\d+)? at `at`, or 0.
static size_t number_at(Str s, size_t at) {
    size_t i = at;
    if (i < s.len && s.ptr[i] == '-') i++;
    if (i >= s.len || !digit(s.ptr[i])) return 0;
    while (i < s.len && digit(s.ptr[i])) i++;
    if (i + 1 < s.len && s.ptr[i] == '.' && digit(s.ptr[i + 1])) {
        i++;
        while (i < s.len && digit(s.ptr[i])) i++;
    }
    if (i + 1 < s.len && s.ptr[i] == 'e') {
        size_t j = i + 1;
        if (s.ptr[j] == '-') j++;
        if (j < s.len && digit(s.ptr[j])) {
            while (j < s.len && digit(s.ptr[j])) j++;
            i = j;
        }
    }
    return i - at;
}

static bool same_text(Str a, Str b) {
    if (str_eq(a, b)) return true;
    size_t i = 0, j = 0;
    while (i < a.len && j < b.len) {
        size_t n = number_at(a, i), m = number_at(b, j);
        if (n && m) {
            char x[64] = {}, y[64] = {};
            memcpy(x, a.ptr + i, MIN(n, sizeof x - 1));
            memcpy(y, b.ptr + j, MIN(m, sizeof y - 1));
            if (!close_to(strtod(x, nullptr), strtod(y, nullptr), &TEXT_NUMBER)) return false;
            i += n;
            j += m;
        } else if (n || m || a.ptr[i] != b.ptr[j]) {
            return false;
        } else {
            i++;
            j++;
        }
    }
    return i == a.len && j == b.len;
}

static bool number(const Json *v) { return v->type == J_INT || v->type == J_UINT || v->type == J_FLOAT; }

static void say(Buf *why, Str path, const char *what, const Json *want, const Json *got) {
    if (!why) return;
    Arena *a = arena_new();
    Str w = want ? json_text(a, want) : S("-"), g = got ? json_text(a, got) : S("-");
    buf_fmt(why, "%.*s: %s: want %.*s, got %.*s\n", STR_ARG(path), what, (int)MIN(w.len, 200), w.ptr,
            (int)MIN(g.len, 200), g.ptr);
    arena_free(a);
}

static bool diff(const Json *want, const Json *got, Str path, Str key, Buf *why);

static Str under(Arena *a, Str path, Str key) { return str_fmt(a, "%.*s.%.*s", STR_ARG(path), STR_ARG(key)); }

static Str last_line(Str text) {
    Str rest = text, line = {"", 0}, last = {"", 0};
    while (str_next_line(&rest, &line)) last = line;
    return last;
}

// The thicknesses named in a thin-wall warning: every "([\d.]+) mm at" after ": " or "; ".
static Str thicknesses(Arena *a, Str text) {
    Buf out = {};
    for (size_t i = 0; i + 2 < text.len; i++) {
        if (!((text.ptr[i] == ':' || text.ptr[i] == ';') && text.ptr[i + 1] == ' ')) continue;
        size_t from = i + 2, to = from;
        while (to < text.len && (digit(text.ptr[to]) || text.ptr[to] == '.')) to++;
        if (to > from && str_starts(str_from_pos(text, to), S(" mm at"))) {
            buf_str(&out, str_sub(text, from, to));
            buf_char(&out, ' ');
        }
    }
    return buf_take(&out, a);
}

// Thicknesses in order; a place is compared only where no other listed wall is as thick.
static bool walls_diff(const Json *want, const Json *got, Str path, Buf *why) {
    if (!json_is(got, J_ARR) || !json_is(want, J_ARR) || want->arr.len != got->arr.len) {
        say(why, path, "another number of walls", want, got);
        return false;
    }
    bool ok = true;
    const Rule *mm = rule_for(S("mm"));
    for (size_t i = 0; i < want->arr.len; i++) {
        double w = 0, g = 0, last = 0;
        const Json *wall = &want->arr.items[i], *other = &got->arr.items[i];
        json_f64(json_get(wall, "mm"), &w);
        json_f64(
            json_get(want->arr.items[want->arr.len - 1].type == J_OBJ ? &want->arr.items[want->arr.len - 1] : nullptr,
                     "mm"),
            &last);
        if (!json_f64(json_get(other, "mm"), &g) || !close_to(w, g, mm)) {
            say(why, path, "another thickness", wall, other);
            ok = false;
            continue;
        }
        int alike = 0;
        for (size_t j = 0; j < want->arr.len; j++) {
            double o = 0;
            json_f64(json_get(&want->arr.items[j], "mm"), &o);
            alike += close_to(w, o, mm);
        }
        if (alike == 1 && w != last) {
            const Json *x = json_get(wall, "at"), *y = json_get(other, "at");
            if (!x || !y) {
                say(why, path, "no place", wall, other);
                ok = false;
            } else {
                ok &= diff(x, y, path, S("at"), why);
            }
        }
    }
    return ok;
}

static bool object_diff(Arena *a, const Json *want, const Json *got, Str path, Buf *why) {
    bool ok = true;
    for (size_t i = 0; i < got->obj.len; i++) {
        Str k = got->obj.fields[i].key;
        if (!json_get_str(want, k)) {
            say(why, under(a, path, k), "not expected", nullptr, &got->obj.fields[i].value);
            ok = false;
        }
    }
    for (size_t i = 0; i < want->obj.len; i++) {
        Str k = want->obj.fields[i].key;
        const Json *w = &want->obj.fields[i].value, *g = json_get_str(got, k);
        Str here = under(a, path, k);
        if (!g) {
            say(why, here, "missing", w, nullptr);
            ok = false;
        } else if (str_eq(k, S("traceback_tail")) && w->type == J_STR && g->type == J_STR) {
            if (!same_text(last_line(w->s), last_line(g->s))) {
                say(why, here, "another last line", w, g);
                ok = false;
            }
        } else if (str_eq(k, S("output"))) {
            if (!json_eq(w, g)) {
                say(why, here, "differs", w, g);
                ok = false;
            }
        } else if (str_eq(k, S("thinnest_walls"))) {
            ok &= walls_diff(w, g, here, why);
        } else {
            ok &= diff(w, g, here, k, why);
        }
    }
    return ok;
}

static bool list_diff(Arena *a, const Json *want, const Json *got, Str path, Str key, Buf *why) {
    if (want->arr.len != got->arr.len) {
        say(why, path, "another length", want, got);
        return false;
    }
    bool any_order = false;
    for (size_t i = 0; i < COUNT_OF(UNORDERED); i++) any_order |= str_eq(key, str_from(UNORDERED[i]));
    bool ok = true;
    bool *used = NEW_N(a, bool, got->arr.len + 1);
    for (size_t i = 0; i < want->arr.len; i++) {
        if (!any_order) {
            ok &= diff(&want->arr.items[i], &got->arr.items[i], str_fmt(a, "%.*s[%zu]", STR_ARG(path), i), key, why);
            continue;
        }
        size_t j = 0;
        while (j < got->arr.len && (used[j] || !diff(&want->arr.items[i], &got->arr.items[j], S(""), key, nullptr)))
            j++;
        if (j == got->arr.len) {
            say(why, str_fmt(a, "%.*s[%zu]", STR_ARG(path), i), "nothing matches", &want->arr.items[i], got);
            ok = false;
        } else {
            used[j] = true;
        }
    }
    return ok;
}

static bool diff(const Json *want, const Json *got, Str path, Str key, Buf *why) {
    if (number(want) && number(got)) {
        double w = 0, g = 0;
        json_f64(want, &w);
        json_f64(got, &g);
        if (str_eq(key, S("size")) && str_starts(path, S(".sizes"))) key = S("");
        if (close_to(w, g, rule_for(key))) return true;
        say(why, path, "another number", want, got);
        return false;
    }
    if (want->type != got->type) {
        say(why, path, "another type", want, got);
        return false;
    }
    bool ok = true;
    if (want->type == J_OBJ || want->type == J_ARR) {
        Arena *a = arena_new();
        ok = want->type == J_OBJ ? object_diff(a, want, got, path, why) : list_diff(a, want, got, path, key, why);
        arena_free(a);
    } else if (want->type == J_STR) {
        if (str_starts(want->s, S("walls a "))) {
            Arena *a = arena_new();
            ok = str_starts(got->s, S("walls a ")) && str_eq(thicknesses(a, want->s), thicknesses(a, got->s));
            arena_free(a);
        } else {
            ok = same_text(want->s, got->s);
        }
        if (!ok) say(why, path, "another text", want, got);
    } else if (!json_eq(want, got)) {
        say(why, path, "differs", want, got);
        ok = false;
    }
    return ok;
}

bool json_near(const Json *want, const Json *got, Buf *why) { return diff(want, got, S(""), S(""), why); }
