// The preview picture the printer shows for a file. The printer reads it from comment blocks at the top of the G-code.
// OrcaSlicer's GUI writes those blocks, its CLI does not. This draws the plate in the sizes the machine preset asks for
// (`thumbnails`) and writes the blocks the way the GUI does. A CC2 (fw 02.01.01.13) was seen to return such a picture
// for a file that has the block and an error for one that has not (method 1045, 2026-12-19).
#include "base/hash.h"
#include "workers/internal.h"

// Base64 characters per comment line, as Orca writes them.
#define LINE 78
// The blocks go right after this line.
#define AFTER "; HEADER_BLOCK_END\n"
// Far more than any preset asks for.
#define MAX_PICTURES 16

typedef struct Size {
    uint32_t w, h;
} Size;
typedef LIST(Size) SizeList;

static bool to_side(Str text, uint32_t *out) {
    uint64_t v;
    if (!str_to_u64(text, &v) || v == 0 || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

// `144x144`, or `640x480/PNG`. Other formats (QOI) are skipped.
static void add_size(Arena *a, SizeList *out, Str entry) {
    Str dims, format, w, h;
    bool named = str_cut(str_trim(entry), S("/"), &dims, &format);
    Size size;
    if (named && !str_eq_nocase(format, S("PNG"))) return;
    if (str_cut(dims, S("x"), &w, &h) && to_side(w, &size.w) && to_side(h, &size.h)) list_push(a, out, size);
}

// The PNG `thumbnails` of the machine preset: an array like ["144x144"] or a comma-separated string. Empty when the
// preset asks for none.
static bool sizes_of(Arena *a, Str machine, SizeList *out, Err *err) {
    Json preset;
    Err parsed = {};
    if (!json_parse(a, machine, &preset, &parsed))
        return fail(a, err, WORKER_OTHER, "the machine preset: %.*s", STR_ARG(parsed.msg));
    const Json *v = json_get(&preset, "thumbnails");
    if (json_is(v, J_ARR)) {
        for (size_t i = 0; i < v->arr.len; i++)
            if (v->arr.items[i].type == J_STR) add_size(a, out, v->arr.items[i].s);
    } else if (json_is(v, J_STR)) {
        Str rest = v->s, part;
        while (str_next_split(&rest, ',', &part)) add_size(a, out, part);
    }
    return true;
}

static void add_block(Arena *a, Buf *out, const Image *image) {
    Str data = base64_encode(a, png_encode(a, image));
    buf_fmt(out, "\n; THUMBNAIL_BLOCK_START\n\n;\n; thumbnail begin %ux%u %zu\n", image->width, image->height,
            data.len);
    for (size_t at = 0; at < data.len; at += LINE) {
        buf_str(out, S("; "));
        buf_str(out, str_sub(data, at, at + LINE));
        buf_char(out, '\n');
    }
    buf_str(out, S("; thumbnail end\n; THUMBNAIL_BLOCK_END\n"));
}

static bool embed(Arena *a, Arena *scratch, Str gcode, Str project, Str machine, Str *out, Err *err) {
    SizeList sizes = {};
    if (!sizes_of(scratch, machine, &sizes, err)) return false;
    if (sizes.len == 0) {
        *out = str_dup(a, gcode);
        return true;
    }
    if (sizes.len > MAX_PICTURES)
        return fail(scratch, err, WORKER_OTHER, "the machine preset asks for more than %d pictures", MAX_PICTURES);
    list_for(Size, s, &sizes) {
        if (s->w > RENDER_MAX_SIDE || s->h > RENDER_MAX_SIDE)
            return fail(scratch, err, WORKER_OTHER, "the machine preset asks for a picture of %ux%u pixels", s->w,
                        s->h);
    }
    Triangles triangles;
    if (!project_triangles(scratch, project, &triangles, err)) return false;

    ptrdiff_t found = str_find(gcode, S(AFTER));
    if (found < 0) return fail(scratch, err, WORKER_OTHER, "the G-code has no header block");
    size_t at = (size_t)found + strlen(AFTER);

    Buf b = {};
    buf_str(&b, str_sub(gcode, 0, at));
    list_for(Size, s, &sizes) {
        Arena *picture = arena_new();
        Image image = render_draw(picture, triangles.items, triangles.len, s->w, s->h);
        add_block(picture, &b, &image);
        arena_free(picture);
    }
    buf_str(&b, str_from_pos(gcode, at));
    *out = buf_take(&b, a);
    return true;
}

bool thumbnail_embed(Arena *a, Str gcode, Str project, Str machine, Str *out, Err *err) {
    Arena *scratch = arena_new();
    Err inner = {};
    bool ok = embed(a, scratch, gcode, project, machine, out, &inner);
    if (!ok) fail(a, err, inner.kind, "%.*s", STR_ARG(inner.msg));
    arena_free(scratch);
    return ok;
}
