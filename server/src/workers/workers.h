// Slicing: OrcaSlicer's command line run as a supervised child, with the printer's presets embedded in this program,
// and the picture of the part that the printer's screen shows.
//
// (The Rust crate also had a pool of JSON-lines workers. Nothing used it, so it was not ported.)
#pragma once
#include "codec/codec.h"
#include "store/store.h"

typedef enum WorkerErr { WORKER_OTHER, WORKER_UNAVAILABLE, WORKER_TIMEOUT, WORKER_CRASHED, WORKER_REPORTED } WorkerErr;
// err->msg is the whole text: "worker orca is not available: ...", "worker reported: ..."

typedef enum Quality {
    QUALITY_FINE,
    QUALITY_OPTIMAL,
    QUALITY_STANDARD,
    QUALITY_STRENGTH,
    QUALITY_DRAFT,
    QUALITY_EXTRA_DRAFT
} Quality;
typedef LIST(Quality) QualityList;
typedef struct SliceRequest {
    BlobRef model; // STL or 3MF
    Str preset_family, material;
    Quality quality;
    bool supports;
    StrMap overrides; // Orca setting -> value, applied last
} SliceRequest;
typedef struct SliceResult {
    BlobRef gcode;
    Str log;
} SliceResult;

typedef struct {
    bool has;
    float v[2];
} OptOrigin;
typedef struct PresetFamily {
    Str family, model; // model optional
    OptSize bed_mm;
    OptOrigin bed_origin;
    OptF32 nozzle_mm;
    StrList materials;
    QualityList qualities;
} PresetFamily;
typedef LIST(PresetFamily) PresetFamilyList;
#define ELEGOO_CC2 "elegoo-cc2"
void preset_families(Arena *a, PresetFamilyList *out);
const char *quality_name(Quality q);

typedef struct SlicePlan {
    Str machine;
    Json process, filament;
    size_t extruder_count;
} SlicePlan;
bool slice_plan(Arena *a, const SliceRequest *r, SlicePlan *out, Err *err); // presets with the overrides applied

typedef struct Orca Orca; // safe to use from many threads; each slice has a folder of its own
typedef struct OrcaConfig {
    Str binary; // optional; else an AppImage in ~/Applications, else `orca-slicer` on PATH
    Str work_root;
    int64_t timeout_ms; // per pass; 0: 10 minutes
} OrcaConfig;
Orca *orca_new(BlobStore *blobs, const OrcaConfig *config);
void orca_free(Orca *o);
bool orca_slice(Orca *o, Arena *a, const SliceRequest *r, Cancel *cancel, SliceResult *out, Err *err);
bool orca_find(Arena *a, const OrcaConfig *config, Str *binary, Err *err);

// Puts the preview pictures that `machine` (a preset, JSON) asks for into `gcode`. `project` is Orca's 3MF.
bool thumbnail_embed(Arena *a, Str gcode, Str project, Str machine, Str *out, Err *err);
extern const Type T_SLICE_REQUEST, T_SLICE_RESULT, T_PRESET_FAMILY, T_QUALITY;
