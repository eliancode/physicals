// Prefix replacement, as rattler does it: a package records the folder it was built in (the placeholder), and every
// occurrence becomes the environment's folder, in UTF-8, UTF-16 and UTF-32. Text files change length. In binary
// files each NUL-terminated string keeps its length and is padded, so a longer prefix is an error there. A "#!" line
// that grows too long for the kernel, or gets a space, is rewritten.
#include "sims/parts.h"

#include <ctype.h>

#define MAX_SHEBANG 127
#define ENCODINGS 5

typedef struct Encoded {
    const char *name;
    size_t unit; // bytes of one code unit, which is also the size of the terminator
    Str placeholder, target;
} Encoded;

static Str encode(Arena *a, Str text, size_t unit, bool big) {
    if (unit == 1) return text;
    Buf b = {};
    for (size_t pos = 0; pos < text.len;) {
        uint32_t cp = utf8_next(text, &pos);
        uint32_t units[2] = {cp, 0};
        size_t n = 1;
        if (unit == 2 && cp > 0xffff) {
            units[0] = 0xd800 | (cp - 0x10000) >> 10;
            units[1] = 0xdc00 | ((cp - 0x10000) & 0x3ff);
            n = 2;
        }
        for (size_t u = 0; u < n; u++)
            for (size_t i = 0; i < unit; i++) buf_char(&b, (char)(units[u] >> 8 * (big ? unit - 1 - i : i)));
    }
    return buf_take(&b, a);
}

static void encode_all(Arena *a, Str placeholder, Str target, Encoded out[ENCODINGS]) {
    static const struct {
        const char *name;
        size_t unit;
        bool big;
    } all[ENCODINGS] = {{"utf-8", 1, false},
                        {"utf-16-le", 2, false},
                        {"utf-16-be", 2, true},
                        {"utf-32-le", 4, false},
                        {"utf-32-be", 4, true}};
    for (size_t i = 0; i < ENCODINGS; i++)
        out[i] = (Encoded){all[i].name, all[i].unit, encode(a, placeholder, all[i].unit, all[i].big),
                           encode(a, target, all[i].unit, all[i].big)};
}

static ptrdiff_t find_in(Str data, size_t from, size_t to, Str needle) {
    if (from > to || !needle.len) return -1;
    const char *found = memmem(data.ptr + from, to - from, needle.ptr, needle.len);
    return found ? found - data.ptr : -1;
}

// ---- text -----------------------------------------------------------------------------------------------------------

typedef struct Patch {
    size_t offset;
    const Encoded *as;
    int rank;
} Patch;
typedef LIST(Patch) Patches;

static int by_offset(const void *x, const void *y) {
    const Patch *a = x, *b = y;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    return a->as < b->as ? -1 : a->as > b->as; // the order of the encodings, as a stable sort keeps it
}

// The occurrences in all encodings. Of overlapping ones UTF-8 wins, then the one aligned to its code unit.
static void find_text(Arena *a, Str data, const Encoded as[ENCODINGS], Patches *out) {
    Patches all = {};
    for (size_t i = 0; i < ENCODINGS; i++) {
        ptrdiff_t at;
        for (size_t from = 0; (at = find_in(data, from, data.len, as[i].placeholder)) >= 0;
             from = (size_t)at + as[i].placeholder.len) {
            int rank = as[i].unit == 1 ? 0 : (size_t)at % as[i].unit == 0 ? 1 : 2;
            list_push(a, &all, (Patch){(size_t)at, &as[i], rank});
        }
    }
    if (all.len) qsort(all.items, all.len, sizeof *all.items, by_offset);
    list_for(Patch, p, &all) {
        Patch *last = out->len ? &out->items[out->len - 1] : nullptr;
        if (!last || p->offset >= last->offset + last->as->placeholder.len)
            list_push(a, out, *p);
        else if (p->rank < last->rank)
            *last = *p;
    }
}

#ifndef _WIN32 // where nothing reads such a line
// `^#![ ]*(/(?:\\ |[^ \n\r\t])*)(.*)$`: the interpreter's path and what follows it.
static bool split_shebang(Str line, Str *path, Str *args) {
    if (!str_starts(line, S("#!"))) return false;
    size_t at = 2;
    while (at < line.len && line.ptr[at] == ' ') at++;
    if (at >= line.len || line.ptr[at] != '/') return false;
    size_t end = at + 1;
    while (end < line.len) {
        if (line.ptr[end] == '\\' && end + 1 < line.len && line.ptr[end + 1] == ' ')
            end += 2;
        else if (!strchr(" \n\r\t", line.ptr[end]) || !line.ptr[end])
            end++;
        else
            break;
    }
    *path = str_sub(line, at, end);
    *args = str_from_pos(line, end);
    return memchr(args->ptr, '\n', args->len) == nullptr;
}

static bool digits(Str s, size_t *at) {
    size_t start = *at;
    while (*at < s.len && isdigit((unsigned char)s.ptr[*at])) (*at)++;
    return *at > start;
}

// python, python3, python3.12
static bool is_python(Str name) {
    if (!str_starts(name, S("python"))) return false;
    size_t at = 6;
    if (at == name.len) return true;
    if (!digits(name, &at)) return false;
    if (at < name.len && name.ptr[at] == '.') {
        at++;
        if (!digits(name, &at)) return false;
    }
    return at == name.len;
}

static Str shebang_to_env(Arena *a, Str line) {
    Str path, args;
    if (!split_shebang(line, &path, &args)) return line;
    Str name = str_from_pos(path, (size_t)(str_rfind_char(path, '/') + 1));
    if (is_python(name))
        return str_fmt(a, "#!/bin/sh\n'''exec' \"%.*s\"%.*s \"$0\" \"$@\" #'''", STR_ARG(path), STR_ARG(args));
    return str_fmt(a, "#!/usr/bin/env %.*s%.*s", STR_ARG(name), STR_ARG(args));
}

static Str replace_shebang(Arena *a, Str line, Str placeholder, Str prefix) {
    if (str_find_char(prefix, ' ') >= 0) {
        if (!str_has(line, placeholder)) return line;
        return str_replace(a, shebang_to_env(a, line), placeholder, prefix);
    }
    Str replaced = str_replace(a, line, placeholder, prefix);
    if (!str_starts(replaced, S("#!")) || replaced.len <= MAX_SHEBANG) return replaced;
    return shebang_to_env(a, replaced);
}
#endif

static void replace_text(Arena *a, Str data, const Encoded as[ENCODINGS], Str placeholder, Str prefix, Buf *out) {
    size_t done = 0;
#ifndef _WIN32
    if (str_starts(data, S("#!"))) {
        ptrdiff_t newline = str_find_char(data, '\n');
        size_t end = newline < 0 ? data.len : (size_t)newline;
        buf_str(out, replace_shebang(a, utf8_lossy(a, str_sub(data, 0, end)), placeholder, prefix));
        done = newline < 0 ? data.len : end + 1;
        if (newline >= 0) buf_char(out, '\n');
    }
#endif
    size_t from = done;
    Patches patches = {};
    find_text(a, data, as, &patches);
    list_for(Patch, p, &patches) {
        if (p->offset < from) continue;
        buf_str(out, str_sub(data, done, p->offset));
        buf_str(out, p->as->target);
        done = p->offset + p->as->placeholder.len;
    }
    buf_str(out, str_from_pos(data, done));
}

// ---- binary ---------------------------------------------------------------------------------------------------------

// One NUL-terminated string that holds the placeholder.
typedef struct CString {
    size_t first, end; // of the first occurrence, and of the string (or of the file)
    LIST(size_t) offsets;
    const Encoded *as;
    int rank;
} CString;
typedef LIST(CString) CStrings;

static size_t terminator(Str data, size_t from, size_t unit, bool *found) {
    for (size_t pos = from; pos + unit <= data.len; pos += unit) {
        size_t i = 0;
        while (i < unit && !data.ptr[pos + i]) i++;
        if (i == unit) {
            *found = true;
            return pos;
        }
    }
    *found = false;
    return data.len;
}

static void find_strings(Arena *a, Str data, const Encoded *as, CStrings *out) {
    size_t covered[4] = {};
    Str needle = as->placeholder;
    ptrdiff_t at;
    for (size_t from = 0; (at = find_in(data, from, data.len, needle)) >= 0;) {
        size_t first = (size_t)at, after = first + needle.len, align = first % as->unit;
        from = after;
        if (first < covered[align]) continue;
        bool terminated;
        CString c = {.first = first, .end = terminator(data, after, as->unit, &terminated), .as = as};
        list_push(a, &c.offsets, first);
        ptrdiff_t more;
        for (size_t next = after; (more = find_in(data, next, c.end, needle)) >= 0; next = (size_t)more + needle.len)
            list_push(a, &c.offsets, (size_t)more);
        covered[align] = c.end;
        c.rank = as->unit == 1 ? 0 : align == 0 ? (terminated ? 1 : 2) : (terminated ? 3 : 4);
        list_push(a, out, c);
    }
}

static int by_rank(const void *x, const void *y) {
    const CString *a = x, *b = y;
    if (a->rank != b->rank) return a->rank - b->rank;
    if (a->first != b->first) return a->first < b->first ? -1 : 1;
    return a->as < b->as ? -1 : a->as > b->as;
}

static int by_first(const void *x, const void *y) {
    const CString *a = x, *b = y;
    return a->first < b->first ? -1 : a->first > b->first;
}

static bool replace_binary(Arena *a, Str data, const Encoded as[ENCODINGS], Buf *out, Err *err) {
    CStrings all = {}, kept = {};
    for (size_t i = 0; i < ENCODINGS; i++) find_strings(a, data, &as[i], &all);
    if (all.len) qsort(all.items, all.len, sizeof *all.items, by_rank);
    // Keep each string that overlaps none kept before it. `taken` marks the bytes already spoken for.
    uint8_t *taken = arena_alloc(a, data.len / 8 + 1);
    list_for(CString, c, &all) {
        size_t i = c->first;
        while (i < c->end && !(taken[i / 8] & 1 << i % 8)) i++;
        if (i < c->end) continue;
        for (i = c->first; i < c->end; i++) taken[i / 8] |= (uint8_t)(1 << i % 8);
        list_push(a, &kept, *c);
    }
    if (kept.len) qsort(kept.items, kept.len, sizeof *kept.items, by_first);
    list_for(CString, c, &kept) if (c->as->target.len > c->as->placeholder.len) return fail(
        a, err, SIM_DOWNLOAD, "target prefix cannot be longer than the placeholder prefix (encoding '%s')",
        c->as->name);
    size_t done = 0;
    list_for(CString, c, &kept) {
        list_for(size_t, offset, &c->offsets) {
            buf_str(out, str_sub(data, done, *offset));
            buf_str(out, c->as->target);
            done = *offset + c->as->placeholder.len;
        }
        buf_str(out, str_sub(data, done, c->end));
        for (size_t i = c->offsets.len * (c->as->placeholder.len - c->as->target.len); i; i--) buf_char(out, 0);
        done = c->end;
    }
    buf_str(out, str_from_pos(data, done));
    return true;
}

bool prefix_replace(Arena *a, Str data, bool binary, Str placeholder, Str prefix, Buf *out, Err *err) {
    Encoded as[ENCODINGS];
    encode_all(a, placeholder, prefix, as);
    if (binary) return replace_binary(a, data, as, out, err);
    replace_text(a, data, as, placeholder, prefix, out);
    return true;
}
