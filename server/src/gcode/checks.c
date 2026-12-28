// The named checks. Each one is about one thing that makes a print fail or damage the printer, and says in its detail
// what it found, with numbers, so a person can see why without opening the file.
#include "gcode/internal.h"
#include <float.h>
#include <math.h>

// Slack for rounding in the slicer's output, in mm.
#define EDGE_TOLERANCE_MM 0.5
// Below this the printer refuses (or should refuse) to extrude.
#define MIN_EXTRUDE_C 170.0
// A first layer faster than this does not stick, in mm/s.
// Elegoo's stock CC2 presets print first-layer infill at 105 mm/s, so the limit sits just above that.
#define FIRST_LAYER_MAX_FEED 110.0
#define MAX_RETRACTION_MM 10.0
#define MAX_BLOB_MM 5.0

typedef struct Checker {
    Arena *a, *tmp;
    const Scan *s;
    const PrinterProfile *profile;
    Str claimed;
    const Material *mat; // null when the claimed material is unknown
    double nozzle;       // diameter in mm
    GcodeCheckList *out;
} Checker;

static void add(Checker *c, const char *name, bool ok, Str detail) {
    list_push(c->a, c->out, (GcodeCheck){str_from(name), ok, detail});
}

static void say(Checker *c, const char *name, bool ok, const char *detail) { add(c, name, ok, str_from(detail)); }

// A number with `decimals` places, as Rust's `{:.N}` writes it.
static const char *num(Checker *c, double v, int decimals) {
    if (isnan(v)) return "NaN";
    if (isinf(v)) return v > 0 ? "inf" : "-inf";
    return str_fmt(c->tmp, "%.*f", decimals, v).ptr;
}
#define N0(v) num(c, (v), 0)
#define N1(v) num(c, (v), 1)
#define N2(v) num(c, (v), 2)

#define DETAIL(...) str_fmt(c->a, __VA_ARGS__)

static void append(Buf *b, const char *sep, Str item) {
    if (b->len) buf_str(b, str_from(sep));
    buf_str(b, item);
}

// Printers whose stock firmware runs homing before the G-code file and bed shutoff after it (their official OrcaSlicer
// profiles omit G28 and M140 S0 by design).
static bool firmware_wraps_job(const PrinterProfile *p) {
    return str_eq(p->preset_family, S("flashforge-ad5m")) || str_eq(p->preset_family, S("flashforge-ad5m-pro")) ||
           str_eq(p->preset_family, S("flashforge-ad5x"));
}

static void fits_bed(Checker *c) {
    const Scan *s = c->s;
    const PrinterProfile *p = c->profile;
    double ox = p->bed_origin[0], oy = p->bed_origin[1];
    double bx = p->bed_mm[0], by = p->bed_mm[1];
    bool ok = s->min[0] >= ox - EDGE_TOLERANCE_MM && s->min[1] >= oy - EDGE_TOLERANCE_MM &&
              s->max[0] <= ox + bx + EDGE_TOLERANCE_MM && s->max[1] <= oy + by + EDGE_TOLERANCE_MM;
    Str bed = ox == 0.0 && oy == 0.0 ? str_fmt(c->tmp, "%s x %s mm", N0(bx), N0(by))
                                     : str_fmt(c->tmp, "%s x %s mm (X %s..%s, Y %s..%s)", N0(bx), N0(by), N0(ox),
                                               N0(ox + bx), N0(oy), N0(oy + by));
    add(c, "fits_bed", ok,
        DETAIL("The part lies within X %s to %s and Y %s to %s mm (%s x %s mm); the bed is %.*s.%s", N1(s->min[0]),
               N1(s->max[0]), N1(s->min[1]), N1(s->max[1]), N1(s->max[0] - s->min[0]), N1(s->max[1] - s->min[1]),
               STR_ARG(bed), ok ? "" : " Part of it would print off the bed."));
}

static void fits_height(Checker *c) {
    double h = c->profile->bed_mm[2];
    bool ok = c->s->max[2] <= h + 0.01;
    add(c, "fits_height", ok,
        DETAIL("The last layer is at Z %s mm; the printer reaches %s mm.%s", N2(c->s->max[2]), N0(h),
               ok ? "" : " The head would hit the gantry."));
}

static void homes_first(Checker *c) {
    Thermal t = c->s->extruded ? c->s->at_first_extrusion : (Thermal){};
    if (!t.homed && firmware_wraps_job(c->profile)) {
        say(c, "homes_first", true,
            "The printer's firmware homes before running G-code; the file has no G28, so this rests on the printer's firmware.");
        return;
    }
    say(c, "homes_first", t.homed,
        !t.homed
            ? "Nothing homes the axes (no G28) before the first extrusion: the printer would not know where the nozzle is."
        : t.macro_start ? "The start macro (PRINT_START) homes the printer before the first extrusion."
                        : "G28 homes the axes before the first extrusion, so the printer knows where the nozzle is.");
}

static void first_layer(Checker *c) {
    const Layer *l = &c->s->layers.items[0];
    Buf problems = {};
    if (l->z < 0.08) {
        append(&problems, "; ", str_fmt(c->tmp, "%s mm is so low the nozzle would scrape the bed and block", N2(l->z)));
    } else if (l->z > c->nozzle * 0.85) {
        append(&problems, "; ",
               str_fmt(c->tmp, "%s mm is too high to press onto the bed with a %s mm nozzle", N2(l->z), N1(c->nozzle)));
    }
    if (!(l->max_feed <= FIRST_LAYER_MAX_FEED)) {
        append(&problems, "; ",
               str_fmt(c->tmp, "it prints at up to %s mm/s, too fast to stick (at most %s)", N0(l->max_feed),
                       N0(FIRST_LAYER_MAX_FEED)));
    }
    bool ok = problems.len == 0;
    add(c, "first_layer", ok,
        ok ? DETAIL(
                 "The first layer is %s mm above the bed, a normal squish for a %s mm nozzle, printed at up to %s mm/s.",
                 N2(l->z), N1(c->nozzle), N0(l->max_feed))
           : DETAIL("The first layer cannot stick: %.*s.", STR_ARG(buf_view(&problems))));
    buf_free(&problems);
}

// ---- temperatures ---------------------------------------------------------------------------------------------------
typedef struct Range {
    double lo, hi;
} Range;

// The temperatures the part prints at: the one set when it starts, and every target set while it prints.
static Range print_temps(const Checker *c, bool nozzle) {
    const Scan *s = c->s;
    double first = !s->started ? 0.0 : nozzle ? s->at_first_layer.nozzle_target : s->at_first_layer.bed_target;
    Range r = {fmin(DBL_MAX, first), fmax(-DBL_MAX, first)};
    list_for(const Heat, h, &s->heat) {
        if (h->nozzle == nozzle && h->target > 0.0 && h->line > s->first_print_line && h->line < s->last_print_line)
            r = (Range){fmin(r.lo, h->target), fmax(r.hi, h->target)};
    }
    return r;
}

static void debug_string(Buf *b, Str s);

static void unknown(Checker *c, const char *name) {
    Buf b = {};
    buf_str(&b, S("No temperature window is known for the material "));
    debug_string(&b, c->claimed);
    buf_str(&b, S("; known: "));
    for (size_t i = 0; i < MATERIAL_COUNT; i++) {
        if (i) buf_str(&b, S(", "));
        buf_str(&b, str_from(MATERIALS[i].name));
    }
    buf_char(&b, '.');
    add(c, name, false, buf_take(&b, c->a));
}

// A target above the window that the printing range does not cover: a start macro's anywhere, or a command after the
// part. Commands before the first layer are not judged: stock Bambu files flush PLA at 250 to 290 °C there.
static void too_hot_elsewhere(Checker *c, bool nozzle, double hi, bool *ok, Str *detail) {
    list_for(const Heat, h, &c->s->heat) {
        if (!*ok) return;
        if (h->nozzle != nozzle || !(h->target > hi) || !(h->macro || h->line > c->s->last_print_line)) continue;
        *ok = false;
        *detail = DETAIL("Line %zu (%s) heats the %s to %s °C, above %s limit of %s °C: too hot.", h->line + 1,
                         h->macro ? "a start macro" : "after the print", nozzle ? "nozzle" : "bed", N0(h->target),
                         c->mat->name, N0(hi));
    }
}

static void nozzle_temp(Checker *c) {
    const Material *m = c->mat;
    if (!m) {
        unknown(c, "nozzle_temp");
        return;
    }
    Range r = print_temps(c, true);
    double wl = m->nozzle_c[0], wh = m->nozzle_c[1];
    bool ok = r.lo >= wl && r.hi <= wh;
    Str shown = fabs(r.lo - r.hi) < 0.5 ? str_fmt(c->tmp, "%s °C", N0(r.lo))
                                        : str_fmt(c->tmp, "%s to %s °C", N0(r.lo), N0(r.hi));
    Str detail;
    if (ok)
        detail = DETAIL("The nozzle prints at %.*s; %s takes %s to %s °C.", STR_ARG(shown), m->name, N0(wl), N0(wh));
    else if (r.lo <= 0.0)
        detail =
            DETAIL("No nozzle temperature is set before the first layer: it would extrude cold (%s needs %s to %s °C).",
                   m->name, N0(wl), N0(wh));
    else if (r.lo < wl)
        detail = DETAIL("The nozzle prints at %.*s, below %s range %s to %s °C: too cold, the layers will not bond.",
                        STR_ARG(shown), m->name, N0(wl), N0(wh));
    else
        detail = DETAIL("The nozzle prints at %.*s, above %s range %s to %s °C: too hot, it strings and degrades.",
                        STR_ARG(shown), m->name, N0(wl), N0(wh));
    too_hot_elsewhere(c, true, wh, &ok, &detail);
    add(c, "nozzle_temp", ok, detail);
}

static void bed_temp(Checker *c) {
    const Material *m = c->mat;
    if (!m) {
        unknown(c, "bed_temp");
        return;
    }
    Range r = print_temps(c, false);
    double wl = m->bed_c[0], wh = m->bed_c[1];
    bool ok = r.lo >= wl && r.hi <= wh;
    Str shown = fabs(r.lo - r.hi) < 0.5 ? str_fmt(c->tmp, "%s °C", N0(r.lo))
                                        : str_fmt(c->tmp, "%s to %s °C", N0(r.lo), N0(r.hi));
    Str detail;
    if (ok)
        detail = DETAIL("The bed is at %.*s; %s takes %s to %s °C.", STR_ARG(shown), m->name, N0(wl), N0(wh));
    else if (r.lo <= 0.0)
        detail = DETAIL("The bed is never heated before the first layer; %s needs %s to %s °C to hold.", m->name,
                        N0(wl), N0(wh));
    else if (r.lo < wl)
        detail = DETAIL("The bed is at %.*s, below %s range %s to %s °C: the part would not hold.", STR_ARG(shown),
                        m->name, N0(wl), N0(wh));
    else
        detail = DETAIL(
            "The bed is at %.*s, above %s range %s to %s °C: the first layers would deform or fuse to the plate.",
            STR_ARG(shown), m->name, N0(wl), N0(wh));
    too_hot_elsewhere(c, false, wh, &ok, &detail);
    add(c, "bed_temp", ok, detail);
}

static void waits_for_heat(Checker *c) {
    const Scan *s = c->s;
    Thermal t = s->started ? s->at_first_layer : s->extruded ? s->at_first_extrusion : (Thermal){};
    if (t.macro_start) {
        say(c, "waits_for_heat", true,
            "The start macro heats and waits; the file does not show it, so this rests on the printer's macro.");
        return;
    }
    bool nozzle_ok =
        t.nozzle_target >= MIN_EXTRUDE_C && t.nozzle_waited.has && t.nozzle_waited.v >= t.nozzle_target - 5.0;
    bool bed_ok = t.bed_target <= 0.0 || (t.bed_waited.has && t.bed_waited.v >= t.bed_target - 2.0);
    Buf problems = {};
    if (!nozzle_ok) {
        if (t.nozzle_target < MIN_EXTRUDE_C) {
            append(&problems, "; ",
                   str_fmt(c->tmp, "the nozzle target is %s °C at the first extrusion, too cold to extrude",
                           N0(t.nozzle_target)));
        } else {
            const char *last = t.nozzle_waited.has ? str_fmt(c->tmp, "%s °C", N0(t.nozzle_waited.v)).ptr : "none";
            append(
                &problems, "; ",
                str_fmt(c->tmp,
                        "nothing waits (M109) for the nozzle to reach %s °C before the first extrusion (last wait: %s)",
                        N0(t.nozzle_target), last));
        }
    }
    if (!bed_ok) {
        const char *last = t.bed_waited.has ? str_fmt(c->tmp, "%s °C", N0(t.bed_waited.v)).ptr : "none";
        append(&problems, "; ",
               str_fmt(c->tmp,
                       "nothing waits (M190) for the bed to reach %s °C before the first extrusion (last wait: %s)",
                       N0(t.bed_target), last));
    }
    if (problems.len == 0) {
        Str bed = t.bed_target > 0.0 ? str_fmt(c->tmp, " and M190 for %s °C at the bed", N0(t.bed_target)) : S("");
        add(c, "waits_for_heat", true,
            DETAIL("M109 waits for %s °C at the nozzle%.*s before the first extrusion.", N0(t.nozzle_target),
                   STR_ARG(bed)));
    } else {
        add(c, "waits_for_heat", false,
            DETAIL("It would start extruding before the heat is there: %.*s.", STR_ARG(buf_view(&problems))));
    }
    buf_free(&problems);
}

// ---- the print itself -----------------------------------------------------------------------------------------------
static void cooling_fan(Checker *c) {
    const Material *m = c->mat;
    if (!m) {
        unknown(c, "cooling_fan");
        return;
    }
    const Scan *s = c->s;
    double fan_max = 0.0;
    list_for(const Layer, l, &s->layers) fan_max = fmax(fan_max, l->fan_max);
    if (!m->cooling.needs_fan) {
        bool ok = fan_max <= m->cooling.max_fan;
        add(c, "cooling_fan", ok,
            ok ? DETAIL("%s does not need the part fan; it runs at most %s %%.", m->name, N0(fan_max * 100.0))
               : DETAIL("The part fan runs at %s %%, too much for %s: it cools the part unevenly and splits layers.",
                        N0(fan_max * 100.0), m->name));
        return;
    }
    size_t from = MIN(m->cooling.from_layer - 1, s->layers.len);
    size_t count = s->layers.len - from;
    if (count == 0) {
        add(c, "cooling_fan", true,
            DETAIL("The part has %zu layers, fewer than where %s cooling starts (layer %zu).", s->layers.len, m->name,
                   m->cooling.from_layer));
        return;
    }
    size_t cooled = 0;
    for (size_t i = from; i < s->layers.len; i++) cooled += s->layers.items[i].fan_max > 0.0;
    bool ok = (double)cooled >= (double)count * 0.9;
    Str detail;
    if (ok)
        detail = DETAIL(
            "The part fan runs on %zu of %zu layers from layer %zu (up to %s %%), so overhangs and small layers set.",
            cooled, count, m->cooling.from_layer, N0(fan_max * 100.0));
    else if (fan_max == 0.0)
        detail = DETAIL("The part fan never turns on; %s needs it from layer %zu for overhangs and small layers.",
                        m->name, m->cooling.from_layer);
    else
        detail = DETAIL("The part fan runs on only %zu of %zu layers from layer %zu; %s needs it on all of them.",
                        cooled, count, m->cooling.from_layer, m->name);
    add(c, "cooling_fan", ok, detail);
}

static void no_skipped_layers(Checker *c) {
    const Layer *l = c->s->layers.items;
    size_t layers = c->s->layers.len;
    if (layers < 2) {
        add(c, "no_skipped_layers", true, DETAIL("A single layer at Z %s mm.", N2(l[0].z)));
        return;
    }
    size_t n = layers - 1;
    double *steps = NEW_N(c->tmp, double, n), *sorted = NEW_N(c->tmp, double, n);
    double biggest = -DBL_MAX, smallest = DBL_MAX;
    for (size_t i = 0; i < n; i++) {
        steps[i] = sorted[i] = l[i + 1].z - l[i].z;
        biggest = fmax(biggest, steps[i]);
        smallest = fmin(smallest, steps[i]);
    }
    gcode_sort_doubles(sorted, n);
    double typical = sorted[n / 2];
    double max_allowed = fmax(fmin(typical * 1.6 + 0.01, c->nozzle * 0.8 + 0.01), typical + 0.01);
    // A spiral climbs within a turn too. It must not jump there either.
    bool climbs = c->s->max_climb <= max_allowed;
    bool ok = smallest > 0.0 && biggest <= max_allowed && climbs;
    Str detail;
    if (ok) {
        detail = DETAIL("%zu layers from Z %s to %s mm; the biggest step between two is %s mm (typical %s mm).", layers,
                        N2(l[0].z), N2(l[n].z), N2(biggest), N2(typical));
    } else if (smallest <= 0.0) {
        detail = str_from(
            "The layers do not rise: Z goes back down between layers, so the part would be printed out of order.");
    } else if (!climbs) {
        detail = DETAIL(
            "The spiral jumps up %s mm within one turn (at most %s mm), so the wall above would hang in the air.",
            N2(c->s->max_climb), N2(max_allowed));
    } else {
        size_t at = 0;
        for (size_t i = 0; i < n; i++) {
            if (steps[i] == biggest) {
                at = i + 1;
                break;
            }
        }
        detail = DETAIL(
            "A layer is skipped: Z jumps %s mm at layer %zu (typical step %s mm, at most %s mm), so that layer would hang in the air.",
            N2(biggest), at + 1, N2(typical), N2(max_allowed));
    }
    add(c, "no_skipped_layers", ok, detail);
}

static void plausible_extrusion(Checker *c) {
    const Scan *s = c->s;
    double nozzle = c->nozzle;
    Buf problems = {}, facts = {};
    size_t n = s->widths.len;
    if (n) {
        double *w = arena_copy(c->tmp, s->widths.items, n * sizeof(double));
        gcode_sort_doubles(w, n);
        double m = w[n / 2];
        double lo = nozzle * 0.7, hi = nozzle * 2.2;
        append(&facts, ", ", str_fmt(c->tmp, "lines about %s mm wide (median)", N2(m)));
        if (m < lo) {
            append(
                &problems, "; ",
                str_fmt(
                    c->tmp,
                    "the extrusion amounts make lines %s mm wide, too thin for a %s mm nozzle: it would under-extrude",
                    N2(m), N1(nozzle)));
        } else if (m > hi) {
            append(
                &problems, "; ",
                str_fmt(
                    c->tmp,
                    "the extrusion amounts make lines %s mm wide, too wide for a %s mm nozzle: it would over-extrude and blob",
                    N2(m), N1(nozzle)));
        }
        size_t fat = 0;
        for (size_t i = 0; i < n; i++) fat += w[i] > nozzle * 4.0;
        if ((double)fat > (double)n * 0.05) {
            append(&problems, "; ",
                   str_fmt(c->tmp, "%zu of %zu moves push more than four nozzle widths of plastic", fat, n));
        }
    }
    if (s->max_retraction_mm > MAX_RETRACTION_MM) {
        append(&problems, "; ",
               str_fmt(c->tmp, "a retraction pulls %s mm of filament back (at most %s mm)", N1(s->max_retraction_mm),
                       N0(MAX_RETRACTION_MM)));
    } else if (s->retractions > 0) {
        append(&facts, ", ",
               str_fmt(c->tmp, "%u retractions, the longest %s mm", s->retractions, N1(s->max_retraction_mm)));
    }
    if (s->max_stationary_mm > MAX_BLOB_MM) {
        append(&problems, "; ",
               str_fmt(c->tmp, "the nozzle stands still while pushing %s mm of filament (a blob)",
                       N1(s->max_stationary_mm)));
    }
    bool ok = problems.len == 0;
    add(c, "plausible_extrusion", ok,
        ok ? DETAIL("The extrusion is plausible for a %s mm nozzle: %.*s.", N1(nozzle), STR_ARG(buf_view(&facts)))
           : DETAIL("The extrusion is implausible: %.*s.", STR_ARG(buf_view(&problems))));
    buf_free(&problems);
    buf_free(&facts);
}

static void heaters_off(Checker *c) {
    const Scan *s = c->s;
    // An end macro covers what came before it, when it follows the part.
    bool ended = s->end_macro_after_print && s->end_macro_line > s->last_print_line;
    size_t from = ended ? s->end_macro_line : s->last_print_line;
    // The last target of each heater set after that.
    const Heat *n = nullptr, *b = nullptr;
    list_for(const Heat, h, &s->heat) {
        if (h->line > from) *(h->nozzle ? &n : &b) = h;
    }
    bool n_off = n && n->target == 0.0, b_off = b && b->target == 0.0;
    const Heat *again = n && !n_off ? n : b && !b_off ? b : nullptr;
    if (ended && !again) {
        say(c, "heaters_off_at_end", true, "The end macro (PRINT_END) switches the heaters off.");
        return;
    }
    if (again && (ended || again->macro)) {
        add(c, "heaters_off_at_end", false,
            DETAIL("Line %zu (%s) switches a heater on again after the print ended: the printer stays hot.",
                   again->line + 1, again->macro ? "a start macro" : "after PRINT_END"));
        return;
    }
    if (n_off && !b_off && firmware_wraps_job(c->profile)) {
        say(c, "heaters_off_at_end", true,
            "The nozzle (M104 S0) is switched off after the last layer; the printer's firmware switches the bed off at job end.");
        return;
    }
    say(c, "heaters_off_at_end", n_off && b_off,
        n_off && b_off ? "The nozzle (M104 S0) and the bed (M140 S0) are switched off after the last layer."
        : n_off
            ? "The nozzle is switched off at the end, but the bed (no M140 S0) stays hot until someone turns it off."
        : b_off
            ? "The bed is switched off at the end, but the nozzle (no M104 S0) stays hot."
            : "Neither heater is switched off after the last layer (no M104 S0, no M140 S0): the printer stays hot.");
}

static void material_matches_temps(Checker *c) {
    const Material *m = c->mat;
    if (!m) {
        unknown(c, "material_matches_temps");
        return;
    }
    double nozzle = c->s->started ? c->s->at_first_layer.nozzle_target : 0.0;
    double bed = c->s->started ? c->s->at_first_layer.bed_target : 0.0;
    Buf fits = {};
    bool ok = false;
    for (size_t i = 0; i < MATERIAL_COUNT; i++) {
        const Material *x = &MATERIALS[i];
        if (nozzle >= x->nozzle_c[0] && nozzle <= x->nozzle_c[1] && bed >= x->bed_c[0] && bed <= x->bed_c[1]) {
            append(&fits, " or ", str_from(x->name));
            if (x == m) ok = true;
        }
    }
    Str detail;
    if (ok)
        detail = DETAIL("The first layer's %s °C nozzle and %s °C bed fit %s, the material the request names.",
                        N0(nozzle), N0(bed), m->name);
    else if (fits.len == 0)
        detail = DETAIL("The first layer's %s °C nozzle and %s °C bed fit no known material; the request says %s.",
                        N0(nozzle), N0(bed), m->name);
    else
        detail =
            DETAIL("The first layer's %s °C nozzle and %s °C bed are for %.*s, not %s, the material the request names.",
                   N0(nozzle), N0(bed), STR_ARG(buf_view(&fits)), m->name);
    add(c, "material_matches_temps", ok, detail);
    buf_free(&fits);
}

// Not one of the Rust server's checks: it skipped such lines, so a file could drive the head anywhere and pass.
static void every_line_read(Checker *c) {
    const Scan *s = c->s;
    if (!s->unread_lines) return;
    Str more = s->unread_lines == 1 ? S("") : str_fmt(c->tmp, " Lines like this in the file: %zu.", s->unread_lines);
    add(c, "every_line_read", false,
        DETAIL("Line %zu cannot be read for certain (%s): `%.*s`. What the printer would do there is unknown.%.*s",
               s->unread_line, s->unread_why, STR_ARG(s->unread_text), STR_ARG(more)));
}

void gcode_checks(Arena *a, Arena *tmp, const Scan *s, const PrinterProfile *profile, Str material,
                  GcodeCheckList *out) {
    Checker c = {.a = a,
                 .tmp = tmp,
                 .s = s,
                 .profile = profile,
                 .claimed = material,
                 .mat = material_lookup(material),
                 .nozzle = fmax(profile->nozzle_mm, 0.1),
                 .out = out};
    *out = (GcodeCheckList){};
    if (s->layers.len == 0) {
        say(&c, "prints_something", false,
            "The file has no extrusion moves that make a part: nothing would come out of the nozzle.");
        every_line_read(&c);
        return;
    }
    add(&c, "prints_something", true,
        str_fmt(a, "%zu layers of extrusion, %s mm of filament in the part.", s->layers.len,
                num(&c, s->print_filament_mm, 0)));
    fits_bed(&c);
    fits_height(&c);
    homes_first(&c);
    first_layer(&c);
    nozzle_temp(&c);
    bed_temp(&c);
    waits_for_heat(&c);
    cooling_fan(&c);
    no_skipped_layers(&c);
    plausible_extrusion(&c);
    heaters_off(&c);
    material_matches_temps(&c);
    every_line_read(&c);
}

// ---- a material name, quoted ----------------------------------------------------------------------------------------
// As Rust's `{:?}` writes a string. Which characters it takes as unprintable is approximated by the common ranges.
static bool printable(uint32_t c) {
    static const uint32_t HIDDEN[][2] = {
        {0x7f, 0xa0},     {0xad, 0xad},     {0x300, 0x36f},   {0x378, 0x379},     {0x380, 0x383},     {0x38b, 0x38b},
        {0x38d, 0x38d},   {0x3a2, 0x3a2},   {0x483, 0x489},   {0x591, 0x5bd},     {0x610, 0x61a},     {0x64b, 0x65f},
        {0x1680, 0x1680}, {0x1ab0, 0x1aff}, {0x1dc0, 0x1dff}, {0x2000, 0x200f},   {0x2028, 0x202f},   {0x205f, 0x206f},
        {0x20d0, 0x20f0}, {0x3000, 0x3000}, {0x3099, 0x309a}, {0xd800, 0xf8ff},   {0xfe00, 0xfe0f},   {0xfe20, 0xfe2f},
        {0xfeff, 0xfeff}, {0xfff0, 0xfffb}, {0xfffe, 0xffff}, {0xe0000, 0xe0fff}, {0xf0000, 0x10ffff}};
    if (c < 0x20) return false;
    for (size_t i = 0; i < COUNT_OF(HIDDEN); i++) {
        if (c >= HIDDEN[i][0] && c <= HIDDEN[i][1]) return false;
    }
    return true;
}

static void debug_string(Buf *b, Str s) {
    buf_char(b, '"');
    for (size_t pos = 0; pos < s.len;) {
        size_t from = pos;
        uint32_t c = utf8_next(s, &pos);
        if (c == '"')
            buf_str(b, S("\\\""));
        else if (c == '\\')
            buf_str(b, S("\\\\"));
        else if (c == '\t')
            buf_str(b, S("\\t"));
        else if (c == '\r')
            buf_str(b, S("\\r"));
        else if (c == '\n')
            buf_str(b, S("\\n"));
        else if (c == 0)
            buf_str(b, S("\\0"));
        else if (printable(c))
            buf_add(b, s.ptr + from, pos - from);
        else
            buf_fmt(b, "\\u{%x}", (unsigned)c);
    }
    buf_char(b, '"');
}
