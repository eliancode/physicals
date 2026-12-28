// STL files, binary and ASCII: context models and the shapes of bodies.
#include "simres/simres.h"

#include <math.h>

enum { MAX_STL_TRIANGLES = 2000000 };

[[gnu::format(printf, 4, 5)]] static bool bad(Arena *a, Err *err, Str path, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str detail = str_vfmt(a, fmt, args);
    va_end(args);
    return fail(a, err, SIMRES_FORMAT, "`%.*s` could not be read: %.*s", STR_ARG(path), STR_ARG(detail));
}

static uint32_t little_u32(const char *p) {
    const unsigned char *u = (const unsigned char *)p;
    return (uint32_t)u[0] | (uint32_t)u[1] << 8 | (uint32_t)u[2] << 16 | (uint32_t)u[3] << 24;
}

// A binary STL is exactly 84 bytes plus 50 per triangle. ASCII files that start with `solid` but have that length by
// chance are rare enough to read as binary, as other readers do.
static bool is_binary(Str data) {
    return data.len >= 84 && (data.len - 84) % 50 == 0 && (data.len - 84) / 50 == little_u32(data.ptr + 80);
}

static bool read_binary(Arena *a, Str path, Str data, F32List *out, Err *err) {
    size_t count = little_u32(data.ptr + 80);
    if (count > MAX_STL_TRIANGLES) return bad(a, err, path, "%zu triangles; at most %d", count, MAX_STL_TRIANGLES);
    out->len = out->cap = count * 9;
    out->items = NEW_N(a, float, count * 9);
    for (size_t t = 0; t < count; t++) {
        const char *corner = data.ptr + 84 + t * 50 + 12; // after the normal
        for (size_t k = 0; k < 9; k++) {
            uint32_t bits = little_u32(corner + k * 4);
            memcpy(&out->items[t * 9 + k], &bits, sizeof(float));
        }
    }
    return true;
}

static bool read_ascii(Arena *a, Str path, Str data, F32List *out, Err *err) {
    Str rest = utf8_lossy(a, data), line, word;
    while (str_next_line(&rest, &line)) {
        if (!str_next_word(&line, &word) || !str_eq(word, S("vertex"))) continue;
        for (int i = 0; i < 3; i++) {
            float v;
            if (!str_next_word(&line, &word) || !str_to_f32(word, &v))
                return bad(a, err, path, "a vertex line is not three numbers");
            list_push(a, out, v);
        }
    }
    if (out->len == 0 || out->len % 9 != 0) return bad(a, err, path, "not an STL file (no complete triangles)");
    if (out->len / 9 > MAX_STL_TRIANGLES) return bad(a, err, path, "more than %d triangles", MAX_STL_TRIANGLES);
    return true;
}

// Three vertices per triangle (unshared, so hard edges stay hard). The role is `context`; callers change it.
bool simres_read_stl(Arena *a, Str path, Object *out, Err *err) {
    Str data;
    if (!file_read(a, path, SIZE_MAX, &data, err)) {
        if (err) err->kind = SIMRES_IO;
        return false;
    }
    F32List positions = {};
    if (!(is_binary(data) ? read_binary(a, path, data, &positions, err) : read_ascii(a, path, data, &positions, err)))
        return false;
    for (size_t i = 0; i < positions.len; i++)
        if (!isfinite(positions.items[i])) return bad(a, err, path, "a vertex is not a finite number");
    Str stem = path_stem(path);
    *out = (Object){.name = utf8_lossy(a, str_is_some(stem) ? str_dup(a, stem) : S("")),
                    .role = ROLE_CONTEXT,
                    .positions = positions};
    size_t n = positions.len / 3;
    out->triangles = (U32List){.items = NEW_N(a, uint32_t, n), .len = n, .cap = n};
    for (size_t i = 0; i < n; i++) out->triangles.items[i] = (uint32_t)i;
    return true;
}
