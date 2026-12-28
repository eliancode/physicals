// One pass over the G-code (moves, temperatures, fans and the slicer's own summary comments) and the report made of it.
//
// Reads what OrcaSlicer and PrusaSlicer write. Extrusion before the first layer, and in `;TYPE:Custom` blocks (the
// printer's start and end sequences: the CC2 lays a purge line on a strip in front of the bed), counts as filament but
// not as the part. The order of the floating point operations is that of the Rust server: results match to the last
// bit.
#include "gcode/internal.h"
#include <float.h>
#include <math.h>

#define PI 3.14159265358979323846
#define TAU 6.28318530717958647692
#define MAX_WIDTHS 500000
#define EXCERPT_CHARS 48
// No printer is this large, in mm.
#define BEYOND_ANY_PRINTER_MM 1e6

// ---- the slicer's comments ------------------------------------------------------------------------------------------
// "1d 2h 3m 4s" to seconds.
static OptF64 parse_duration(Str text, Buf *number) {
    double total = 0.0;
    bool found = false;
    number->len = 0;
    const char *p = text.ptr, *end = text.ptr + text.len;
    while (p < end) {
        char c = *p;
        double mult = c == 'd' ? 86400.0 : c == 'h' ? 3600.0 : c == 'm' ? 60.0 : c == 's' ? 1.0 : 0.0;
        size_t space;
        if ((c >= '0' && c <= '9') || c == '.') {
            buf_char(number, c);
        } else if (mult != 0.0) {
            double v;
            if (str_to_f64(buf_view(number), &v)) total += v * mult, found = true;
            number->len = 0;
        } else if ((space = gcode_space(p, end)) > 0) {
            p += space;
            continue;
        } else {
            number->len = 0;
        }
        p++;
    }
    return found ? SOME(OptF64, total) : (OptF64){};
}

static OptF64 first_number(Str text) {
    text = str_trim(text);
    size_t n = 0;
    while (n < text.len && ((text.ptr[n] >= '0' && text.ptr[n] <= '9') || text.ptr[n] == '.' || text.ptr[n] == '-'))
        n++;
    double v;
    return str_to_f64(str_sub(text, 0, n), &v) ? SOME(OptF64, v) : (OptF64){};
}

static void read_meta(Str comment, Meta *meta, Buf *number) {
    // "; key = value" (settings, summary) or "; key: value" (Orca's header block)
    Str key, value;
    if (!str_cut(comment, S(" = "), &key, &value) && !str_cut(comment, S(":"), &key, &value)) return;
    key = str_trim(key);
    value = str_trim(value);
    if (str_eq(key, S("estimated printing time (normal mode)"))) {
        if (!meta->time_s.has) meta->time_s = parse_duration(value, number);
    } else if (str_eq(key, S("filament used [mm]")) || str_eq(key, S("total filament length [mm]"))) {
        meta->filament_mm = first_number(value);
    } else if (str_eq(key, S("filament used [g]")) || str_eq(key, S("total filament weight [g]"))) {
        meta->filament_g = first_number(value);
    } else if (str_eq(key, S("layer_height"))) {
        meta->layer_height = first_number(value);
    } else if (str_eq(key, S("filament_diameter"))) {
        meta->filament_diameter = first_number(value);
    } else {
        // Orca's header: "model printing time: 3m 40s; total estimated time: 4m 12s"
        Str marker = S("total estimated time:");
        ptrdiff_t at = str_find(comment, marker);
        if (at < 0) return;
        Str rest = str_from_pos(comment, (size_t)at + marker.len), total, after;
        str_cut(rest, S(";"), &total, &after);
        OptF64 t = parse_duration(total, number);
        if (t.has) meta->time_s = t;
    }
}

// Whether the slicer says it printed a spiral vase: a line that is one of its two settings.
static bool says_spiral(Str text) {
    Str rest = text;
    for (ptrdiff_t at; (at = str_find(rest, S("; spiral_"))) >= 0;) {
        const char *hit = rest.ptr + at, *end = text.ptr + text.len;
        const char *from = hit;
        while (from > rest.ptr && from[-1] != '\n') from--;
        const char *nl = memchr(hit, '\n', (size_t)(end - hit));
        const char *to = nl ? nl : end;
        Str line = str_trim((Str){from, (size_t)(to - from)});
        if (str_eq(line, S("; spiral_mode = 1")) || str_eq(line, S("; spiral_vase = 1"))) return true;
        rest = (Str){to, (size_t)(end - to)}; // one look per line, however often it says it
    }
    return false;
}

// ---- the pass -------------------------------------------------------------------------------------------------------
typedef struct Machine {
    Arena *a;
    Scan *s;
    bool has_markers, spiral;
    size_t block, layer_block; // the marker being read, and the one the last layer began after
    double x, y, z, e;         // in the file's coordinates, which G92 renames
    double off[3];             // added to x, y, z this gives where the machine is
    bool homed[3];
    bool known[3]; // whether the machine's position on the axis is certain
    bool abs_xyz, abs_e;
    double feed; // mm/s
    bool custom, in_layers, printing_started;
    OptF64 height;
    double fan;
    Thermal th;
} Machine;

static void set_heater(Machine *m, size_t line, bool nozzle, double t, bool wait, bool macro) {
    if (nozzle) {
        m->th.nozzle_target = t;
        if (wait) m->th.nozzle_waited = SOME(OptF64, t);
    } else {
        m->th.bed_target = t;
        if (wait) m->th.bed_waited = SOME(OptF64, t);
    }
    list_push(m->a, &m->s->heat, (Heat){.line = line, .nozzle = nozzle, .macro = macro, .target = t});
}

typedef struct Box {
    double lo_x, lo_y, hi_x, hi_y;
} Box;

static Box box_of(double x, double y, double nx, double ny) {
    return (Box){fmin(x, nx), fmin(y, ny), fmax(x, nx), fmax(y, ny)};
}

// Length and extreme x/y of a G2/G3 arc from (x, y) to (nx, ny) about the centre at (x + i, y + j). With `turns` the
// head goes around the whole circle first.
static double arc(double x, double y, double nx, double ny, double i, double j, bool clockwise, bool turns, Box *box) {
    double cx = x + i, cy = y + j;
    double r = hypot(i, j);
    double a0 = atan2(y - cy, x - cx);
    double a1 = atan2(ny - cy, nx - cx);
    double sweep = clockwise ? a0 - a1 : a1 - a0;
    sweep = fmod(sweep, TAU);
    if (sweep < 0.0) sweep += TAU;
    if (sweep < 1e-9 && fabs(nx - x) + fabs(ny - y) < 1e-6) sweep = TAU; // a full circle
    double wanted = ceil(sweep / (TAU / 72.0));
    int steps = wanted > 2.0 ? (int)fmin(wanted, 73.0) : 2;
    Box b = box_of(x, y, nx, ny);
    for (int k = 1; k < steps; k++) {
        double a = clockwise ? a0 - sweep * (double)k / (double)steps : a0 + sweep * (double)k / (double)steps;
        double px = cx + r * cos(a), py = cy + r * sin(a);
        b.lo_x = fmin(b.lo_x, px);
        b.hi_x = fmax(b.hi_x, px);
        b.lo_y = fmin(b.lo_y, py);
        b.hi_y = fmax(b.hi_y, py);
    }
    if (turns) {
        b.lo_x = fmin(b.lo_x, cx - r);
        b.hi_x = fmax(b.hi_x, cx + r);
        b.lo_y = fmin(b.lo_y, cy - r);
        b.hi_y = fmax(b.hi_y, cy + r);
    }
    *box = b;
    return r * sweep;
}

// An extrusion of the part that moves in XY: which layer it belongs to and how far the part reaches.
static void part_extrusion(Machine *m, double nz, double path, double de, Box box) {
    Scan *s = m->s;
    bool above = s->layers.len > 0;
    double climb = above ? nz - s->layers.items[s->layers.len - 1].z : 0.0;
    if (above && m->spiral && m->block == m->layer_block && climb > 0.0) {
        s->max_climb = fmax(s->max_climb, climb);
        s->layers.items[s->layers.len - 1].z = nz;
    } else if (!above || fabs(climb) > 1e-4) {
        m->layer_block = m->block;
        list_push(m->a, &s->layers, (Layer){.z = nz});
    }
    double step = s->layers.len == 1 ? nz : nz - s->layers.items[s->layers.len - 2].z;
    size_t layer = m->has_markers ? m->block : s->layers.len;
    while (s->marked_filament_mm.len < layer) list_push(m->a, &s->marked_filament_mm, 0.0);
    s->marked_filament_mm.items[layer - 1] += de;
    Layer *l = &s->layers.items[s->layers.len - 1];
    l->path_mm += path;
    l->filament_mm += de;
    l->fan_max = fmax(l->fan_max, m->fan);
    l->max_feed = fmax(l->max_feed, m->feed);
    const double lo[3] = {box.lo_x, box.lo_y, nz}, hi[3] = {box.hi_x, box.hi_y, nz};
    for (int k = 0; k < 3; k++) {
        s->min[k] = fmin(s->min[k], lo[k]);
        s->max[k] = fmax(s->max[k], hi[k]);
    }
    if (path > 1.0 && s->widths.len < MAX_WIDTHS) {
        // filament volume = bead cross-section (about width x height) x length
        double h = fmax(m->height.has ? m->height.v : step, 0.05);
        double area = PI * FILAMENT_DIAMETER_MM * FILAMENT_DIAMETER_MM / 4.0;
        list_push(m->a, &s->widths, de * area / path / h);
    }
}

static bool has_word(const Command *c, char letter) { return c->has & (1u << (letter - 'A')); }
static double word_or(const Command *c, char letter, double otherwise) {
    return has_word(c, letter) ? c->value[letter - 'A'] : otherwise;
}
static double axis_to(const Machine *m, const Command *c, char letter, double from) {
    if (!has_word(c, letter)) return from;
    return m->abs_xyz ? c->value[letter - 'A'] : from + c->value[letter - 'A'];
}

// Where the machine is on an axis when the file says `v`. Untouched without a shift, down to the sign of a zero.
static double on_machine(const Machine *m, int axis, double v) { return m->off[axis] == 0.0 ? v : v + m->off[axis]; }

static void move(Machine *m, const Command *c, size_t line) {
    Scan *s = m->s;
    double x = m->x, y = m->y, z = m->z;
    double nx = axis_to(m, c, 'X', x), ny = axis_to(m, c, 'Y', y), nz = axis_to(m, c, 'Z', z);
    if (has_word(c, 'F')) m->feed = fmax(c->value['F' - 'A'] / 60.0, 0.0);
    double de = 0.0;
    if (has_word(c, 'E')) {
        double v = c->value['E' - 'A'];
        if (m->abs_e)
            de = v - m->e, m->e = v;
        else
            de = v;
    }
    double path;
    Box box;
    double i = c->kind == COMMAND_ARC ? word_or(c, 'I', 0.0) : 0.0;
    double j = c->kind == COMMAND_ARC ? word_or(c, 'J', 0.0) : 0.0;
    if (i == 0.0 && j == 0.0) {
        path = hypot(nx - x, ny - y);
        box = box_of(x, y, nx, ny);
    } else {
        path = arc(x, y, nx, ny, i, j, c->clockwise, word_or(c, 'P', 0.0) >= 1.0, &box);
    }
    box = (Box){on_machine(m, 0, box.lo_x), on_machine(m, 1, box.lo_y), on_machine(m, 0, box.hi_x),
                on_machine(m, 1, box.hi_y)};
    for (int k = 0; k < 3; k++) {
        if (m->abs_xyz && m->homed[k] && has_word(c, (char)('X' + k))) m->known[k] = true;
    }
    double dist3 = hypot(path, nz - z);
    if (dist3 > 1e-6 && m->feed > 0.0) s->est_time_s += dist3 / m->feed;
    if (de > 1e-9) {
        if (!s->extruded) {
            s->extruded = true;
            s->at_first_extrusion = m->th;
        }
        if (!m->in_layers || m->custom) {
            s->prime_filament_mm += de;
        } else {
            if (!m->printing_started) {
                m->printing_started = true;
                s->started = true;
                s->at_first_layer = m->th;
                s->first_print_line = line;
            }
            s->last_print_line = line;
            s->print_filament_mm += de;
            if (path < 1e-4)
                s->max_stationary_mm = fmax(s->max_stationary_mm, de);
            else
                part_extrusion(m, on_machine(m, 2, nz), path, de, box);
        }
    } else if (de < -1e-9) {
        s->retractions += 1;
        s->max_retraction_mm = fmax(s->max_retraction_mm, -de);
    }
    m->x = nx;
    m->y = ny;
    m->z = nz;
}

// G92 renames where the head is, which moves nothing: the difference is kept, so that bounds stay the machine's.
// Returns why the line cannot be followed, or null.
static const char *set_position(Machine *m, const Command *c) {
    double *at[3] = {&m->x, &m->y, &m->z};
    const char *why = c->unread;
    for (int k = 0; !why && k < 3; k++) {
        char letter = (char)('X' + k);
        if (!has_word(c, letter)) continue;
        if (!m->known[k])
            why = "a G92 renames an axis whose position is unknown: it needs G28 and then an absolute move first";
        else if (!(fabs(*at[k] - word_or(c, letter, 0.0)) <= BEYOND_ANY_PRINTER_MM))
            why = "a G92 shifts further than any printer reaches";
    }
    bool any = c->has != 0;
    for (int k = 0; k < 3; k++) {
        char letter = (char)('X' + k);
        if (any && !has_word(c, letter)) continue;
        double to = word_or(c, letter, 0.0);
        if (!why) m->off[k] += *at[k] - to;
        *at[k] = to;
    }
    if (!any || has_word(c, 'E')) m->e = word_or(c, 'E', 0.0);
    return why;
}

// Homing puts the named axes (all when none is named) somewhere only the firmware knows, and ends their shift.
static void home(Machine *m, const Command *c) {
    bool all = c->has == 0;
    for (int k = 0; k < 3; k++) {
        if (!all && !has_word(c, (char)('X' + k))) continue;
        m->homed[k] = true;
        m->known[k] = false;
        m->off[k] = 0.0;
    }
    m->th.homed = true;
}

static void lose_position(Machine *m) { memset(m->known, 0, sizeof(m->known)); }

// Temperatures count wherever the macro stands. One that gives none may still heat, which only its printer knows.
static const char *start_macro(Machine *m, const Command *c, size_t line) {
    if (!m->printing_started) {
        m->th.macro_start = true;
        m->th.homed = true; // such a macro homes and heats; the check names it
    }
    const char *why = c->unread;
    for (int k = 0; k < 3; k++) {
        m->homed[k] = true;
        if (!why && m->off[k] != 0.0) why = "a start macro follows a G92 shift, which it may or may not undo";
    }
    lose_position(m);
    const OptF64 temps[2] = {c->nozzle_c, c->bed_c};
    for (int k = 0; k < 2; k++) {
        if (temps[k].has)
            set_heater(m, line, k == 0, temps[k].v, true, true);
        else
            list_push(m->a, &m->s->heat, (Heat){.line = line, .nozzle = k == 0, .macro = true, .target = NAN});
    }
    return why;
}

// Returns why the line cannot be followed, or null.
static const char *apply(Machine *m, const Command *c, size_t line) {
    switch (c->kind) {
    case COMMAND_NONE: break;
    case COMMAND_OTHER: lose_position(m); break;
    case COMMAND_MOVE:
    case COMMAND_ARC: move(m, c, line); break;
    case COMMAND_HOME: home(m, c); break;
    case COMMAND_ABSOLUTE: m->abs_xyz = m->abs_e = true; break;
    case COMMAND_RELATIVE: m->abs_xyz = m->abs_e = false; break;
    case COMMAND_E_ABSOLUTE: m->abs_e = true; break;
    case COMMAND_E_RELATIVE: m->abs_e = false; break;
    case COMMAND_SET_POSITION: return set_position(m, c);
    case COMMAND_TEMPERATURE:
        if (c->target.has) set_heater(m, line, c->nozzle, c->target.v, c->wait, false);
        break;
    case COMMAND_HEATERS_OFF:
        set_heater(m, line, true, 0.0, false, false);
        set_heater(m, line, false, 0.0, false, false);
        break;
    case COMMAND_FAN:
        if (c->target.has) m->fan = c->target.v;
        break;
    case COMMAND_START_MACRO: return start_macro(m, c, line);
    case COMMAND_END_MACRO:
        lose_position(m);
        if (m->printing_started) {
            m->s->end_macro_after_print = true;
            m->s->end_macro_line = line;
        }
        break;
    }
    return c->unread;
}

static void comment_line(Machine *m, Str c, Buf *number) {
    if (str_eq(c, S("LAYER_CHANGE")) || str_eq(c, S("CHANGE_LAYER"))) {
        m->in_layers = true;
        m->block += 1;
    } else if (str_starts(c, S("TYPE:"))) {
        m->custom = str_eq_nocase(str_trim(str_from_pos(c, 5)), S("custom"));
    } else if (str_starts(c, S("FEATURE:"))) {
        m->custom = str_eq_nocase(str_trim(str_from_pos(c, 8)), S("custom"));
    } else if (str_starts(c, S("HEIGHT:"))) {
        double h;
        if (str_to_f64(str_trim(str_from_pos(c, 7)), &h)) m->height = SOME(OptF64, h);
    } else {
        read_meta(c, &m->s->meta, number);
    }
}

static void note_unread(Machine *m, Str raw, size_t line, const char *why) {
    Scan *s = m->s;
    if (s->unread_lines++) return;
    s->unread_line = line + 1;
    s->unread_why = why;
    Str text = str_trim(raw);
    Str start = str_chars(text, 0, EXCERPT_CHARS);
    Buf b = {};
    for (size_t i = 0; i < start.len; i++) {
        unsigned char ch = (unsigned char)start.ptr[i];
        buf_char(&b, ch < 0x20 || ch == 0x7f ? '?' : (char)ch);
    }
    if (start.len < text.len) buf_str(&b, S("…"));
    s->unread_text = buf_take(&b, m->a);
}

// Some firmware ends a line at a lone carriage return, and would run what follows it.
static bool hides_a_line(Str raw) {
    const char *cr = memchr(raw.ptr, '\r', raw.len);
    if (!cr) return false;
    const char *end = raw.ptr + raw.len;
    for (const char *p = cr; p < end;) {
        size_t n = gcode_space(p, end);
        if (n == 0) return true;
        p += n;
    }
    return false;
}

void gcode_scan(Arena *a, Str text, Scan *s) {
    *s = (Scan){.min = {DBL_MAX, DBL_MAX, DBL_MAX}, .max = {-DBL_MAX, -DBL_MAX, -DBL_MAX}};
    // With layer markers, everything before the first one is the start sequence. Without them (a slicer that writes
    // none), only `;TYPE:Custom` blocks are.
    bool has_markers = str_has(text, S(";LAYER_CHANGE")) || str_has(text, S("; CHANGE_LAYER"));
    Machine m = {.a = a,
                 .s = s,
                 .has_markers = has_markers,
                 // In spiral vase mode Z climbs with every move, so one layer is one turn: what follows one marker.
                 .spiral = has_markers && says_spiral(text),
                 .abs_xyz = true,
                 .abs_e = true,
                 .feed = 50.0,
                 .in_layers = !has_markers};
    Buf scratch = {}, number = {};
    Command c;
    size_t line = 0;
    for (const char *p = text.ptr, *end = text.ptr + text.len; p < end; line++) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        Str raw = {p, (size_t)((nl ? nl : end) - p)};
        if (nl && raw.len && raw.ptr[raw.len - 1] == '\r') raw.len--;
        p = nl ? nl + 1 : end;

        const char *semi = memchr(raw.ptr, ';', raw.len);
        Str code = {raw.ptr, semi ? (size_t)(semi - raw.ptr) : raw.len};
        if (semi) comment_line(&m, str_trim(str_from_pos(raw, code.len + 1)), &number);
        gcode_read_command(code, &scratch, &c);
        if (hides_a_line(raw)) c.unread = "a carriage return, which the printer may take as the end of a line";
        const char *why = apply(&m, &c, line);
        if (why) note_unread(&m, raw, line, why);
    }
    buf_free(&scratch);
    buf_free(&number);
}

// ---- the report -----------------------------------------------------------------------------------------------------
static uint64_t total_key(double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return bits >> 63 ? ~bits : bits | (UINT64_C(1) << 63);
}

static int total_cmp(const void *a, const void *b) {
    uint64_t x = total_key(*(const double *)a), y = total_key(*(const double *)b);
    return x < y ? -1 : x > y;
}

void gcode_sort_doubles(double *values, size_t count) {
    if (count > 1) qsort(values, count, sizeof(double), total_cmp);
}

// Rust's `as u32`: saturating, NaN is 0.
static uint32_t to_u32(double v) { return !(v > 0.0) ? 0 : v >= 4294967295.0 ? UINT32_MAX : (uint32_t)v; }

static void report(Arena *a, Arena *tmp, const Scan *s, Str material, GcodeReport *out) {
    const Material *mat = material_lookup(material);
    const Meta *meta = &s->meta;
    double density = mat ? mat->density : DEFAULT_DENSITY;
    double diameter = FILAMENT_DIAMETER_MM;
    if (meta->filament_diameter.has && meta->filament_diameter.v >= 1.0 && meta->filament_diameter.v <= 3.5)
        diameter = meta->filament_diameter.v;
    double extruded = s->print_filament_mm + s->prime_filament_mm;
    double filament_mm = meta->filament_mm.has && meta->filament_mm.v > 0.0 ? meta->filament_mm.v : extruded;
    double filament_g = filament_mm * PI * diameter * diameter / 4.0 / 1000.0 * density;
    double time_s = meta->time_s.has ? meta->time_s.v : s->est_time_s;
    double nozzle_max = 0.0, bed_max = 0.0;
    list_for(const Heat, h, &s->heat) {
        if (h->nozzle)
            nozzle_max = fmax(nozzle_max, h->target);
        else
            bed_max = fmax(bed_max, h->target);
    }
    OptF64 layer_height = meta->layer_height;
    if (!layer_height.has && s->layers.len > 1) {
        size_t n = s->layers.len - 1;
        double *steps = NEW_N(tmp, double, n);
        for (size_t i = 0; i < n; i++) steps[i] = s->layers.items[i + 1].z - s->layers.items[i].z;
        gcode_sort_doubles(steps, n);
        layer_height = SOME(OptF64, steps[n / 2]);
    }
    bool has_part = s->layers.len > 0;

    *out = (GcodeReport){
        .layers = (uint32_t)s->layers.len,
        .time_s = to_u32(round(time_s)),
        .filament_mm = (float)filament_mm,
        .filament_g = (float)filament_g,
        .max_nozzle_c = (float)nozzle_max,
        .max_bed_c = (float)bed_max,
        .material = str_dup(a, mat                     ? str_from(mat->name)
                               : str_is_some(material) ? material
                                                       : S("")),
        .layer_height_mm = (float)(layer_height.has ? layer_height.v : 0.0),
        .first_layer_z_mm = (float)(has_part ? s->layers.items[0].z : 0.0),
        .extruded_mm = (float)extruded,
        .time_estimated = !meta->time_s.has,
    };
    if (has_part) {
        for (int k = 0; k < 3; k++) {
            out->bounds_mm[k] = (float)s->min[k];
            out->bounds_mm[k + 3] = (float)s->max[k];
        }
    }
    if (meta->filament_g.has) out->slicer_filament_g = SOME(OptF32, (float)meta->filament_g.v);
}

void gcode_analyze(Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out) {
    Arena *tmp = arena_new();
    Scan s;
    gcode_scan(tmp, gcode, &s);
    report(a, tmp, &s, material, out);
    gcode_checks(a, tmp, &s, profile, material, &out->checks);
    arena_free(tmp);
}

void gcode_measure(Arena *a, Str gcode, Str material, GcodeReport *out) {
    Arena *tmp = arena_new();
    Scan s;
    gcode_scan(tmp, gcode, &s);
    report(a, tmp, &s, material, out);
    arena_free(tmp);
}

bool report_passed(const GcodeReport *r) {
    list_for(const GcodeCheck, c, &r->checks) {
        if (!c->ok) return false;
    }
    return true;
}

static const Field CHECK_FIELDS[] = {FIELD(GcodeCheck, name, T_STR), FIELD(GcodeCheck, ok, T_BOOL),
                                     FIELD(GcodeCheck, detail, T_STR), FIELDS_END};
static const Type T_CHECK = {.kind = K_STRUCT, .name = "Check", .size = sizeof(GcodeCheck), .fields = CHECK_FIELDS};
static const Type T_CHECKS = TYPE_LIST(T_CHECK);
static const Type T_BOUNDS = TYPE_FIXED(T_F32, 6, sizeof(float));

static const Field REPORT_FIELDS[] = {FIELD(GcodeReport, layers, T_U32),
                                      FIELD(GcodeReport, time_s, T_U32),
                                      FIELD(GcodeReport, filament_mm, T_F32),
                                      FIELD(GcodeReport, filament_g, T_F32),
                                      FIELD(GcodeReport, max_nozzle_c, T_F32),
                                      FIELD(GcodeReport, max_bed_c, T_F32),
                                      FIELD(GcodeReport, bounds_mm, T_BOUNDS),
                                      FIELD(GcodeReport, checks, T_CHECKS),
                                      FIELD_F(GcodeReport, material, T_STR, F_DEFAULT),
                                      FIELD_F(GcodeReport, layer_height_mm, T_F32, F_DEFAULT),
                                      FIELD_F(GcodeReport, first_layer_z_mm, T_F32, F_DEFAULT),
                                      FIELD_F(GcodeReport, extruded_mm, T_F32, F_DEFAULT),
                                      FIELD_F(GcodeReport, time_estimated, T_BOOL, F_DEFAULT),
                                      FIELD_F(GcodeReport, slicer_filament_g, T_OPT_F32, F_DEFAULT),
                                      FIELDS_END};
const Type T_GCODE_REPORT = {
    .kind = K_STRUCT, .name = "GcodeReport", .size = sizeof(GcodeReport), .fields = REPORT_FIELDS};
