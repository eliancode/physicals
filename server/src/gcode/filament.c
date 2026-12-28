// How a print's filament is spread over its layers, to say what a print that ended early has used.
#include "gcode/internal.h"
#include <math.h>

// The share of all the filament (0..1) that is off the spool once that many layers are printed. The first entry is what
// the start takes: loading and the purge line. Empty when the part has no filament.
void gcode_filament_by_layer(Arena *a, Str gcode, FilamentByLayer *out) {
    *out = (FilamentByLayer){};
    Arena *tmp = arena_new();
    Scan s;
    gcode_scan(tmp, gcode, &s);
    double part = 0.0;
    list_for(const double, mm, &s.marked_filament_mm) part += *mm;
    if (!(part <= 0.0)) {
        // The slicer's total has filament that no move shows: the printer loads it before the first layer.
        double start = s.meta.filament_mm.has && s.meta.filament_mm.v > 0.0 ? fmax(s.meta.filament_mm.v - part, 0.0)
                                                                            : s.prime_filament_mm;
        double used = start;
        list_push(a, &out->shares, used / (start + part));
        list_for(const double, mm, &s.marked_filament_mm) {
            used += *mm;
            list_push(a, &out->shares, fmin(used / (start + part), 1.0));
        }
    }
    arena_free(tmp);
}

// The share used by a print that ended on `layer` (1 is the first), counting that layer as printed. None when the file
// has no layers, or the printer counts them differently (`total_layers`).
OptF32 filament_through(const FilamentByLayer *f, uint32_t layer, OptU32 total_layers) {
    if (f->shares.len < 2) return (OptF32){};
    size_t layers = f->shares.len - 1;
    // Slicers disagree by one on whether the first layer is number 0.
    if (total_layers.has) {
        size_t total = total_layers.v;
        if ((total > layers ? total - layers : layers - total) > 1) return (OptF32){};
    }
    return SOME(OptF32, (float)f->shares.items[MIN((size_t)layer, layers)]);
}
