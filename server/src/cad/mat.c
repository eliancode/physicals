// Small geometry, and the numbers as the answers show them. The text forms are those of cad_build.py.
#include "cad/internal.h"
#include <math.h>
#include <stdio.h>

Mat mat_identity(void) { return (Mat){{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}; }

Mat mat_mul(Mat a, Mat b) {
    Mat out;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            double sum = j == 3 ? a.m[i][3] : 0;
            for (int k = 0; k < 3; k++) sum += a.m[i][k] * b.m[k][j];
            out.m[i][j] = sum;
        }
    }
    return out;
}

Mat mat_move(V by) { return (Mat){{{1, 0, 0, by.x}, {0, 1, 0, by.y}, {0, 0, 1, by.z}}}; }

// Quarter turns come out exact, so a part turned by 90 degrees does not stand 6e-17 off its neighbour.
static void sin_cos(double degrees, double *s, double *c) {
    double quarters = degrees / 90;
    if (quarters == floor(quarters) && fabs(quarters) < 1e15) {
        static const double sines[4] = {0, 1, 0, -1};
        int q = (int)fmod(quarters, 4);
        if (q < 0) q += 4;
        *s = sines[q];
        *c = sines[(q + 1) % 4];
        return;
    }
    double radians = degrees * (M_PI / 180);
    *s = sin(radians);
    *c = cos(radians);
}

// About a line through the origin.
static Mat rotation(V axis, double degrees) {
    V u = v_unit(axis);
    double s, c;
    sin_cos(degrees, &s, &c);
    double k = 1 - c;
    return (Mat){{{c + u.x * u.x * k, u.x * u.y * k - u.z * s, u.x * u.z * k + u.y * s, 0},
                  {u.y * u.x * k + u.z * s, c + u.y * u.y * k, u.y * u.z * k - u.x * s, 0},
                  {u.z * u.x * k - u.y * s, u.z * u.y * k + u.x * s, c + u.z * u.z * k, 0}}};
}

Mat mat_turn(V at, V axis, double degrees) {
    return mat_mul(mat_move(at), mat_mul(rotation(axis, degrees), mat_move(v_scale(at, -1))));
}

// Turned about X, then its own Y, then its own Z (intrinsic), then moved.
Mat mat_place(Place p) {
    Mat turned = mat_mul(rotation((V){1, 0, 0}, p.turn.x),
                         mat_mul(rotation((V){0, 1, 0}, p.turn.y), rotation((V){0, 0, 1}, p.turn.z)));
    return mat_mul(mat_move(p.at), turned);
}

Mat mat_inverse(Mat m) {
    Mat out;
    for (int i = 0; i < 3; i++) {
        out.m[i][3] = 0;
        for (int j = 0; j < 3; j++) {
            out.m[i][j] = m.m[j][i];
            out.m[i][3] -= m.m[j][i] * m.m[j][3];
        }
    }
    return out;
}

V mat_direction(Mat m, V d) {
    return (V){m.m[0][0] * d.x + m.m[0][1] * d.y + m.m[0][2] * d.z, m.m[1][0] * d.x + m.m[1][1] * d.y + m.m[1][2] * d.z,
               m.m[2][0] * d.x + m.m[2][1] * d.y + m.m[2][2] * d.z};
}

V mat_point(Mat m, V p) { return v_add(mat_direction(m, p), (V){m.m[0][3], m.m[1][3], m.m[2][3]}); }

V v_add(V a, V b) { return (V){a.x + b.x, a.y + b.y, a.z + b.z}; }
V v_sub(V a, V b) { return (V){a.x - b.x, a.y - b.y, a.z - b.z}; }
V v_scale(V a, double k) { return (V){a.x * k, a.y * k, a.z * k}; }
double v_dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V v_cross(V a, V b) { return (V){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double v_length(V a) { return hypot(hypot(a.x, a.y), a.z); }

// A zero vector stays zero: the caller has to refuse it where a direction is needed.
V v_unit(V a) {
    double length = v_length(a);
    return length > 0 ? (V){a.x / length, a.y / length, a.z / length} : a;
}

// printf rounds the exact binary value, ties to even, which is what Python's round() does.
double round_to(double x, int digits) {
    if (!isfinite(x)) return x;
    char text[400];
    snprintf(text, sizeof text, "%.*f", MAX(0, MIN(digits, 40)), x);
    return strtod(text, nullptr) + 0.0;
}

Str num_text(Arena *a, double x, int digits) {
    char text[400];
    if (isnan(x))
        snprintf(text, sizeof text, "nan");
    else if (isinf(x))
        snprintf(text, sizeof text, x > 0 ? "inf" : "-inf");
    else
        snprintf(text, sizeof text, "%.*f", MAX(0, MIN(digits, 40)), x);
    // As Python's text.rstrip("0").rstrip("."), also where there is no point.
    size_t len = strlen(text);
    while (len && text[len - 1] == '0') len--;
    while (len && text[len - 1] == '.') len--;
    if (len == 0 || (len == 2 && memcmp(text, "-0", 2) == 0)) return S("0");
    return str_dup(a, (Str){text, len});
}

Json point_json(Arena *a, V p, int digits) {
    Json out = json_arr();
    json_push(a, &out, json_from_f64(round_to(p.x, digits)));
    json_push(a, &out, json_from_f64(round_to(p.y, digits)));
    json_push(a, &out, json_from_f64(round_to(p.z, digits)));
    return out;
}

Str at_text(Arena *a, V p) {
    return str_fmt(a, "(%.*s, %.*s, %.*s)", STR_ARG(num_text(a, p.x, 2)), STR_ARG(num_text(a, p.y, 2)),
                   STR_ARG(num_text(a, p.z, 2)));
}

Str axis_name(Arena *a, V axis) {
    if (fabs(axis.x) > 0.99999) return S("X");
    if (fabs(axis.y) > 0.99999) return S("Y");
    if (fabs(axis.z) > 0.99999) return S("Z");
    return at_text(a, axis);
}
