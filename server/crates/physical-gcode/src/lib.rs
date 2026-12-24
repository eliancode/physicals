//! G-code analysis: a summary and the safety checks a person relies on when starting a print.
//! CONTRACT written by the scaffold (signature fixed, body is a stub the owner of this crate replaces).
//!
//! The server reads the file itself and does not take the agent's word for it ("the G-code checks are the
//! app's own", `notes/print-autonomy.md`): fits the bed and under the gantry, homes first, has a first layer that
//! can stick, right nozzle and bed temperatures, waits for heat, cools layers, skips no layer, extrudes plausible
//! amounts, uses the filament it says, and switches the heaters off at the end.

//!
//! Reads what OrcaSlicer and PrusaSlicer write (see `parse.rs`); the checks are in `checks.rs` and the filament
//! tables in `materials.rs`. A check is `ok` or not: a person starting a print sees the failing ones first, with
//! numbers in the detail.

mod checks;
pub mod materials;
mod parse;
pub mod preview;

use physical_types::device::PrinterProfile;
use serde::{Deserialize, Serialize};

/// The stable names of the checks in a report.
pub mod names {
    pub const PRINTS_SOMETHING: &str = "prints_something";
    pub const FITS_BED: &str = "fits_bed";
    pub const FITS_HEIGHT: &str = "fits_height";
    pub const HOMES_FIRST: &str = "homes_first";
    pub const FIRST_LAYER: &str = "first_layer";
    pub const NOZZLE_TEMP: &str = "nozzle_temp";
    pub const BED_TEMP: &str = "bed_temp";
    pub const WAITS_FOR_HEAT: &str = "waits_for_heat";
    pub const COOLING_FAN: &str = "cooling_fan";
    pub const NO_SKIPPED_LAYERS: &str = "no_skipped_layers";
    pub const PLAUSIBLE_EXTRUSION: &str = "plausible_extrusion";
    pub const HEATERS_OFF_AT_END: &str = "heaters_off_at_end";
    pub const MATERIAL_MATCHES_TEMPS: &str = "material_matches_temps";
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Check {
    pub name: String,
    pub ok: bool,
    pub detail: String,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct GcodeReport {
    pub layers: u32,
    /// Estimated print time in seconds (from the slicer's comment if present, else from moves).
    pub time_s: u32,
    /// Filament off the spool in mm: the slicer's own total when it wrote one (it includes the printer's filament
    /// load, which has no moves), else what the moves push.
    pub filament_mm: f32,
    /// `filament_mm` as grams, from the density of the material the request names (1.75 mm filament).
    pub filament_g: f32,
    pub max_nozzle_c: f32,
    pub max_bed_c: f32,
    /// Bounding box of extruding moves in mm: [min_x, min_y, min_z, max_x, max_y, max_z]. The printer's purge line
    /// in its start sequence is not part of it.
    pub bounds_mm: [f32; 6],
    pub checks: Vec<Check>,
    /// The material the request named, as the table knows it (`PLA`), or as given when it is unknown.
    #[serde(default)]
    pub material: String,
    /// Typical layer height in mm (the median step between layers; the first layer is separate).
    #[serde(default)]
    pub layer_height_mm: f32,
    /// Z of the first layer in mm.
    #[serde(default)]
    pub first_layer_z_mm: f32,
    /// Filament the moves push in mm, the part and the purge line together.
    #[serde(default)]
    pub extruded_mm: f32,
    /// Whether `time_s` came from the moves because the slicer wrote no estimate.
    #[serde(default)]
    pub time_estimated: bool,
    /// The slicer's own grams figure, when it wrote one (its density, not the table's).
    #[serde(default)]
    pub slicer_filament_g: Option<f32>,
}

impl GcodeReport {
    pub fn passed(&self) -> bool {
        self.checks.iter().all(|c| c.ok)
    }

    /// The checks that failed.
    pub fn failures(&self) -> impl Iterator<Item = &Check> {
        self.checks.iter().filter(|c| !c.ok)
    }
}

/// Analyze G-code against a printer's profile. `material` is the filament the request claims.
pub fn analyze(gcode: &str, profile: &PrinterProfile, material: &str) -> GcodeReport {
    let scan = parse::scan(gcode);
    GcodeReport {
        checks: checks::all(&scan, profile, material),
        ..report(&scan, material)
    }
}

/// The same numbers without the checks, for a file that is not meant for one printer yet. `checks` is empty, which
/// says nothing about whether the file is safe to print.
pub fn measure(gcode: &str, material: &str) -> GcodeReport {
    report(&parse::scan(gcode), material)
}

/// How a print's filament is spread over its layers, to say what a print that ended early has used.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct FilamentByLayer {
    /// The share of all the filament (0.0..=1.0) that is off the spool once that many layers are printed. The first
    /// entry is what the start takes: loading and the purge line.
    shares: Vec<f64>,
}

impl FilamentByLayer {
    /// The share used by a print that ended on `layer` (1 is the first), counting that layer as printed. `None` when
    /// the file has no layers, or the printer counts them differently (`total_layers`).
    pub fn through(&self, layer: u32, total_layers: Option<u32>) -> Option<f32> {
        let layers = self.shares.len().checked_sub(1).filter(|n| *n > 0)?;
        // Slicers disagree by one on whether the first layer is number 0.
        if total_layers.is_some_and(|t| (t as usize).abs_diff(layers) > 1) {
            return None;
        }
        Some(self.shares[(layer as usize).min(layers)] as f32)
    }
}

/// Measure how the filament is spread over the layers.
pub fn filament_by_layer(gcode: &str) -> FilamentByLayer {
    let scan = parse::scan(gcode);
    let part: f64 = scan.marked_filament_mm.iter().sum();
    if part <= 0.0 {
        return FilamentByLayer::default();
    }
    // The slicer's total has filament that no move shows: the printer loads it before the first layer.
    let start = match scan.meta.filament_mm.filter(|v| *v > 0.0) {
        Some(total) => (total - part).max(0.0),
        None => scan.prime_filament_mm,
    };
    let mut used = start;
    let mut shares = vec![used / (start + part)];
    for layer in &scan.marked_filament_mm {
        used += layer;
        shares.push((used / (start + part)).min(1.0));
    }
    FilamentByLayer { shares }
}

fn report(scan: &parse::Scan, material: &str) -> GcodeReport {
    let mat = materials::lookup(material);
    let density = mat.map_or(materials::DEFAULT_DENSITY, |m| m.density);
    let diameter = scan
        .meta
        .filament_diameter
        .filter(|d| (1.0..=3.5).contains(d))
        .unwrap_or(materials::FILAMENT_DIAMETER_MM);
    let extruded = scan.print_filament_mm + scan.prime_filament_mm;
    let filament_mm = scan
        .meta
        .filament_mm
        .filter(|v| *v > 0.0)
        .unwrap_or(extruded);
    let filament_g =
        filament_mm * std::f64::consts::PI * diameter * diameter / 4.0 / 1000.0 * density;
    let (time_s, time_estimated) = match scan.meta.time_s {
        Some(t) => (t, false),
        None => (scan.est_time_s, true),
    };
    let nozzle_max = scan
        .heat
        .iter()
        .filter(|h| h.nozzle)
        .map(|h| h.target)
        .fold(0.0, f64::max);
    let bed_max = scan
        .heat
        .iter()
        .filter(|h| !h.nozzle)
        .map(|h| h.target)
        .fold(0.0, f64::max);
    let steps: Vec<f64> = scan.layers.windows(2).map(|w| w[1].z - w[0].z).collect();
    let layer_height = scan.meta.layer_height.or_else(|| {
        let mut s = steps.clone();
        s.sort_by(f64::total_cmp);
        s.get(s.len() / 2).copied()
    });
    let has_part = !scan.layers.is_empty();
    let bounds = if has_part {
        let [a, b, c] = scan.min;
        let [d, e, f] = scan.max;
        [a, b, c, d, e, f].map(|v| v as f32)
    } else {
        [0.0; 6]
    };
    GcodeReport {
        layers: scan.layers.len() as u32,
        time_s: time_s.round() as u32,
        filament_mm: filament_mm as f32,
        filament_g: filament_g as f32,
        max_nozzle_c: nozzle_max as f32,
        max_bed_c: bed_max as f32,
        bounds_mm: bounds,
        checks: Vec::new(),
        material: mat.map_or_else(|| material.to_owned(), |m| m.name.to_owned()),
        layer_height_mm: layer_height.unwrap_or(0.0) as f32,
        first_layer_z_mm: scan.layers.first().map_or(0.0, |l| l.z) as f32,
        extruded_mm: extruded as f32,
        time_estimated,
        slicer_filament_g: scan.meta.filament_g.map(|g| g as f32),
    }
}
