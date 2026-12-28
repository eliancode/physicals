//! The inputs. Those named `test_*` are the G-code of the crate's own tests.

use crate::recorder::{Part, Recorder, Want, assemble};
use physical_gcode::preview::{self, PathType};
use physical_gcode::{GcodeReport, analyze, materials, names};
use physical_types::device::PrinterProfile;
use serde_json::{Value, json};
use std::fmt::Write;

mod from_tests;
mod limits;
mod parser;
mod realistic;
mod surfaces;

pub const GOOD: &str = include_str!("../../tests/fixtures/cube_cc2_pla.gcode");
pub const VASE: &str = include_str!("../../tests/fixtures/vase_cc2_pla.gcode");

pub fn cc2() -> PrinterProfile {
    PrinterProfile {
        bed_mm: [256.0, 256.0, 256.0],
        bed_origin: [0.0, 0.0],
        nozzle_mm: 0.4,
        preset_family: "elegoo-cc2".into(),
        materials: vec!["PLA".into(), "PETG".into(), "ABS".into()],
        time_lapse: false,
    }
}

pub fn ad5m(family: &str) -> PrinterProfile {
    PrinterProfile {
        bed_mm: [220.0, 220.0, 220.0],
        bed_origin: [-110.0, -110.0],
        preset_family: family.into(),
        materials: vec!["PLA".into()],
        ..cc2()
    }
}

/// A small file that passes every check with PLA on the CC2: two layers of one 20 mm line.
pub const START: &str = "G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\nG1 Z0.2 F1200\n\
G1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000\n";
pub const SECOND: &str = ";LAYER_CHANGE\n;Z:0.4\n;HEIGHT:0.2\nM106 S255\nG1 Z0.4 F1200\nG1 X100 Y100 E0.7 F3000\n";
pub const END: &str = "M104 S0\nM140 S0\n";

pub fn small() -> String {
    format!("{START}{SECOND}{END}")
}

/// `small()` with one piece replaced; the piece must be there.
#[track_caller]
pub fn swap(from: &str, to: &str) -> String {
    let s = small();
    assert!(s.contains(from), "{from:?} is not in the small file");
    s.replacen(from, to, 1)
}

pub fn all(r: &mut Recorder) {
    from_tests::all(r);
    parser::all(r);
    limits::all(r);
    surfaces::all(r);
    realistic::all(r);
}
