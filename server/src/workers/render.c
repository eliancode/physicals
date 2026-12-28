// Draws the plate on the CPU. OrcaSlicer can render it too, but only with a display, which a background service does
// not have. Same view and colour as Orca's picture.
//
// The pixels are those of the Rust server: all arithmetic is in float, in this order, without fused multiply-add.
#include <float.h>
#include <math.h>

#include "workers/internal.h"

// The picture is drawn this much larger and scaled down, which smooths the edges.
#define OVERSAMPLE 4
// Space around the part, as a share of the picture.
#define MARGIN 0.06f
// Orca's default filament colour, readable on the printer's dark screen whatever filament is loaded.
static const float COLOR[3] = {242.0f, 117.0f, 78.0f};

typedef struct V3 {
    float x, y, z;
} V3;

static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 sub(V3 a, V3 b) { return (V3){a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 cross(V3 a, V3 b) { return (V3){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static V3 normalize(V3 v) {
    float length = fmaxf(sqrtf(dot(v, v)), 1e-12f);
    return (V3){v.x / length, v.y / length, v.z / length};
}

// Twice the signed area of a, b, p in the picture.
static float edge(V3 a, V3 b, V3 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); }

// As Rust's `as u32`: truncates, saturates, and NaN is 0.
static uint32_t to_u32(float v) {
    if (!(v > 0)) return 0;
    return v >= 4294967040.0f ? UINT32_MAX : (uint32_t)v;
}

typedef struct View {
    V3 right, up, toward, light;
    float scale, center_x, center_y; // of the view's coordinates
    float half_w, half_h;
} View;

static V3 corner(const Triangle *t, int i) { return (V3){t->v[i][0], t->v[i][1], t->v[i][2]}; }
static V3 in_view(const View *view, V3 v) { return (V3){dot(v, view->right), dot(v, view->up), dot(v, view->toward)}; }
static V3 to_pixel(const View *view, V3 v) {
    V3 p = in_view(view, v);
    return (V3){view->half_w + (p.x - view->center_x) * view->scale,
                view->half_h - (p.y - view->center_y) * view->scale, p.z};
}

// The camera looks from (-1, -1, 1) with z up: the picture's right, its up, and towards the viewer.
static View view_of(const Triangle *triangles, size_t count, uint32_t w, uint32_t h) {
    View view = {.right = normalize((V3){1, -1, 0}), .toward = normalize((V3){-1, -1, 1})};
    view.up = cross(view.toward, view.right);
    view.light = normalize((V3){-0.35f, -1, 1.6f});
    float low_x = FLT_MAX, low_y = FLT_MAX, high_x = -FLT_MAX, high_y = -FLT_MAX;
    for (size_t i = 0; i < count; i++) {
        for (int k = 0; k < 3; k++) {
            V3 p = in_view(&view, corner(&triangles[i], k));
            low_x = fminf(low_x, p.x);
            high_x = fmaxf(high_x, p.x);
            low_y = fminf(low_y, p.y);
            high_y = fmaxf(high_y, p.y);
        }
    }
    float room = 1.0f - 2.0f * MARGIN;
    view.scale = fminf((float)w * room / fmaxf(high_x - low_x, 1e-3f), (float)h * room / fmaxf(high_y - low_y, 1e-3f));
    view.center_x = (low_x + high_x) / 2.0f;
    view.center_y = (low_y + high_y) / 2.0f;
    view.half_w = (float)w / 2.0f;
    view.half_h = (float)h / 2.0f;
    return view;
}

static void fill(const View *view, const Triangle *t, uint8_t *pixels, float *depth, uint32_t w, uint32_t h) {
    V3 normal = normalize(cross(sub(corner(t, 1), corner(t, 0)), sub(corner(t, 2), corner(t, 0))));
    V3 a = to_pixel(view, corner(t, 0)), b = to_pixel(view, corner(t, 1)), c = to_pixel(view, corner(t, 2));
    float area = edge(a, b, c);
    if (fabsf(area) < 1e-9f) return;
    // Some meshes have flipped faces; light the side that is seen.
    float facing = dot(normal, view->toward) < 0 ? -1.0f : 1.0f;
    float shade = 0.38f + 0.62f * fmaxf(dot(normal, view->light) * facing, 0.0f);
    uint8_t color[4] = {0, 0, 0, 255};
    for (int i = 0; i < 3; i++) color[i] = (uint8_t)MIN(to_u32(COLOR[i] * shade), 255U);

    uint32_t x_from = to_u32(fmaxf(floorf(fminf(fminf(a.x, b.x), c.x)), 0.0f));
    uint32_t x_to = to_u32(fminf(ceilf(fmaxf(fmaxf(a.x, b.x), c.x)), (float)w));
    uint32_t y_from = to_u32(fmaxf(floorf(fminf(fminf(a.y, b.y), c.y)), 0.0f));
    uint32_t y_to = to_u32(fminf(ceilf(fmaxf(fmaxf(a.y, b.y), c.y)), (float)h));
    for (uint32_t y = y_from; y < y_to; y++) {
        for (uint32_t x = x_from; x < x_to; x++) {
            V3 p = {(float)x + 0.5f, (float)y + 0.5f, 0};
            float wa = edge(b, c, p) / area, wb = edge(c, a, p) / area, wc = edge(a, b, p) / area;
            if (wa < 0 || wb < 0 || wc < 0) continue;
            float z = wa * a.z + wb * b.z + wc * c.z;
            size_t at = (size_t)y * w + x;
            if (z > depth[at]) {
                depth[at] = z;
                memcpy(pixels + at * 4, color, 4);
            }
        }
    }
}

// ---- scaling down ---------------------------------------------------------------------------------------------------
// The triangle filter of the `image` crate, without premultiplying alpha: first vertically into floats, then
// horizontally with rounding.
#define MAX_WEIGHTS (2 * OVERSAMPLE + 2)

typedef struct Span {
    uint32_t left, count;
    float weights[MAX_WEIGHTS];
} Span;

// Which of the `in` pixels make up output pixel `o` of `out`, and how much each counts.
static Span span_of(uint32_t o, uint32_t in, uint32_t out) {
    float ratio = (float)in / (float)out;
    float sratio = ratio < 1.0f ? 1.0f : ratio;
    float center = ((float)o + 0.5f) * ratio;
    int64_t left = (int64_t)floorf(center - sratio);
    left = left < 0 ? 0 : MIN(left, (int64_t)in - 1);
    int64_t right = (int64_t)ceilf(center + sratio);
    right = right < left + 1 ? left + 1 : MIN(right, (int64_t)in);
    center -= 0.5f;
    Span span = {.left = (uint32_t)left, .count = (uint32_t)MIN(right - left, (int64_t)MAX_WEIGHTS)};
    float sum = 0;
    for (uint32_t i = 0; i < span.count; i++) {
        float x = fabsf(((float)(span.left + i) - center) / sratio);
        span.weights[i] = x < 1.0f ? 1.0f - x : 0.0f;
        sum += span.weights[i];
    }
    for (uint32_t i = 0; i < span.count; i++) span.weights[i] /= sum;
    return span;
}

static void scale_down(const uint8_t *in, uint32_t in_w, uint32_t in_h, uint8_t *out, uint32_t w, uint32_t h) {
    float *rows = xmalloc((size_t)in_w * h * 4 * sizeof(float));
    for (uint32_t y = 0; y < h; y++) {
        Span span = span_of(y, in_h, h);
        for (uint32_t x = 0; x < in_w; x++) {
            float t[4] = {0, 0, 0, 0};
            for (uint32_t i = 0; i < span.count; i++) {
                const uint8_t *p = in + ((size_t)(span.left + i) * in_w + x) * 4;
                for (int k = 0; k < 4; k++) t[k] += (float)p[k] * span.weights[i];
            }
            memcpy(rows + ((size_t)y * in_w + x) * 4, t, sizeof t);
        }
    }
    for (uint32_t x = 0; x < w; x++) {
        Span span = span_of(x, in_w, w);
        for (uint32_t y = 0; y < h; y++) {
            float t[4] = {0, 0, 0, 0};
            for (uint32_t i = 0; i < span.count; i++) {
                const float *p = rows + ((size_t)y * in_w + span.left + i) * 4;
                for (int k = 0; k < 4; k++) t[k] += p[k] * span.weights[i];
            }
            uint8_t *to = out + ((size_t)y * w + x) * 4;
            for (int k = 0; k < 4; k++) to[k] = (uint8_t)roundf(fminf(fmaxf(t[k], 0.0f), 255.0f));
        }
    }
    free(rows);
}

Image render_draw(Arena *a, const Triangle *triangles, size_t count, uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > RENDER_MAX_SIDE || height > RENDER_MAX_SIDE)
        die("render: a picture of %u x %u pixels", width, height);
    uint32_t w = width * OVERSAMPLE, h = height * OVERSAMPLE;
    View view = view_of(triangles, count, w, h);
    size_t cells = (size_t)w * h;
    uint8_t *large = xmalloc(cells * 4); // zeroed: transparent
    float *depth = xmalloc(cells * sizeof(float));
    for (size_t i = 0; i < cells; i++) depth[i] = -FLT_MAX;
    for (size_t i = 0; i < count; i++) fill(&view, &triangles[i], large, depth, w, h);
    free(depth);

    Image image = {.width = width, .height = height, .channels = 4};
    image.pixels = arena_array(a, (size_t)width * height, 4);
    scale_down(large, w, h, image.pixels, width, height);
    free(large);
    return image;
}
