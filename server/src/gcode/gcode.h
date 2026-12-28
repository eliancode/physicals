// G-code analysis: a summary and the safety checks a person relies on when starting a print. The server reads the file
// itself and does not take the agent's word for it.
#pragma once
#include "types/types.h"

typedef struct GcodeCheck {
    Str name;
    bool ok;
    Str detail;
} GcodeCheck;
typedef LIST(GcodeCheck) GcodeCheckList;
typedef struct GcodeReport {
    uint32_t layers, time_s;
    float filament_mm, filament_g, max_nozzle_c, max_bed_c;
    float bounds_mm[6]; // min x, y, z, max x, y, z of the part's extrusion
    GcodeCheckList checks;
    Str material;
    float layer_height_mm, first_layer_z_mm, extruded_mm;
    bool time_estimated;
    OptF32 slicer_filament_g;
} GcodeReport;
extern const Type T_GCODE_REPORT;
bool report_passed(const GcodeReport *r);

// `gcode` is text; the caller has replaced invalid UTF-8 (utf8_lossy).
void gcode_analyze(Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out);
void gcode_measure(Arena *a, Str gcode, Str material, GcodeReport *out); // the same numbers without checks

typedef struct FilamentByLayer {
    LIST(double) shares;
} FilamentByLayer;
void gcode_filament_by_layer(Arena *a, Str gcode, FilamentByLayer *out);
OptF32 filament_through(const FilamentByLayer *f, uint32_t layer, OptU32 total_layers); // 0..1

typedef struct Material {
    const char *name;
    double nozzle_c[2], bed_c[2], density;
    struct {
        bool needs_fan;
        size_t from_layer;
        double max_fan;
    } cooling;
} Material;
#define FILAMENT_DIAMETER_MM 1.75
#define DEFAULT_DENSITY 1.24
extern const Material MATERIALS[];
extern const size_t MATERIAL_COUNT;
const Material *material_lookup(Str name); // null when unknown

// ---- the preview the viewer draws -----------------------------------------------------------------------------------
// Pages of JSON for the viewer. The text must match the Rust server's exactly: page breaks depend on it.
typedef LIST(Str) PageList; // compact JSON, one per page
void gcode_pages(Arena *a, Str gcode, PageList *out);
bool gcode_page(Arena *a, Str gcode, size_t page, Str *out, Err *err);
bool stl_pages(Arena *a, Str stl, PageList *out, Err *err);
bool stl_page(Arena *a, Str stl, size_t page, Str *out, Err *err);
// A double as serde_json writes it, `null` when it is not finite. Fast for the rounded coordinates of the pages.
void preview_number(Buf *out, double v);
