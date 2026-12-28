//! Material names, profiles, the preview's own parser and reports stored by older servers.

use super::*;

const NAMES: &[&str] = &[
    "PLA", "pla", " Pla ", "pla+", "PLA++", "PLA +", "+", "", "-", "PLA-silk", "PLA silk", "PLA_Matte", "PLA-CF", "pla cf",
    "pla_cf", "PLA  CF", "PLA-CF+", "PLA-GF", "PETG", "PETG-CF", "PETG HF", "PETG-CF-X", "ABS", "ABS-GF", "ASA", "asa+",
    "TPU", "TPU-95A", "tpu 95a", "TPU-85A", "PA-CF", "PAHT-CF", "paht_cf", "PA12-CF", "PA6-CF", "PA", "PA12", "PAHT", "PC",
    "PET", "PLAX", "XPLA", "\tPLA\n", "\u{a0}PLA\u{3000}", "PLA\tCF", "PL\u{c4}", "pla\u{ad}", "-PLA", "PLA-", "unobtanium",
];

/// Names whose quoting in "No temperature window is known" (Rust's `{:?}`) has to be reproduced.
const QUOTED: &[&str] = &[
    "",
    "unobtanium",
    "a\"b\\c'd",
    "tab\there\nnew\rret\0nul",
    "ctl\u{1}\u{1f}\u{7f}\u{85}",
    "nbsp\u{a0}zwsp\u{200b}bom\u{feff}sep\u{2028}",
    "Gr\u{fc}n \u{1f9f5} \u{7d20}\u{6750}",
    "\u{301}combining first, e\u{301} later",
    "private\u{e000}unassigned\u{378}",
];

pub fn all(r: &mut Recorder) {
    for (i, n) in NAMES.iter().enumerate() {
        r.lookup(&format!("lookup_{i:02}"), n);
    }
    let p = cc2();
    for (i, n) in QUOTED.iter().enumerate() {
        r.gcode_full(&format!("unknown_name_{i}"), None, small().as_bytes(), &p, n, Want::Report);
    }
    for (i, n) in ["pla+", " petg hf ", "PAHT-CF"].iter().enumerate() {
        r.gcode_full(&format!("known_alias_{i}"), None, small().as_bytes(), &p, n, Want::Report);
    }
    // No part: one check, whatever the material.
    r.gcode("nothing_with_unknown_material", "G28\n", &p, "unobtanium");

    for (id, profile) in [
        ("wrap_family_on_cc2_bed", PrinterProfile { preset_family: "flashforge-ad5x".into(), ..cc2() }),
        ("origin_one_axis", PrinterProfile { bed_origin: [0.0, -5.0], ..cc2() }),
        ("origin_minus_zero", PrinterProfile { bed_origin: [-0.0, -0.0], ..cc2() }),
        ("fractional_bed", PrinterProfile { bed_mm: [255.5, 210.5, 220.5], bed_origin: [-0.5, -1.5], ..cc2() }),
    ] {
        r.gcode(&format!("profile_{id}"), &small(), &profile, "PLA");
    }
    r.gcode("profile_no_g28_wrapping", &swap("G28\n", ""), &ad5m("flashforge-ad5x"), "PLA");
    r.gcode("profile_no_g28_not_wrapping", &swap("G28\n", ""), &p, "PLA");

    preview_branches(r);

    let old = serde_json::to_value(analyze(GOOD, &p, "PLA")).expect("json");
    let mut old = old;
    for k in ["material", "layer_height_mm", "first_layer_z_mm", "extruded_mm", "time_estimated", "slicer_filament_g"] {
        old.as_object_mut().expect("object").shift_remove(k);
    }
    old["checks"] = json!([{"name": "fits_bed", "ok": false, "detail": "x"}]);
    r.old_report("old_report_without_new_fields", &old.to_string());
}

fn preview_branches(r: &mut Recorder) {
    let p = cc2();
    let mut t = |id: &str, text: &str| {
        r.gcode(&format!("preview_{id}"), text, &p, "PLA");
    };
    let mut types = String::from("M83\n;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2\n");
    for (i, name) in [
        "Outer wall", "Inner wall", "Overhang wall", "Bridge", "Internal Bridge", "Sparse infill", "Internal solid infill",
        "Top surface", "Bottom surface", "Gap infill", "Support", "Support interface", "Skirt", "Brim", "Prime tower",
        "Custom", "Ironing", "", "SUPPORT WALL", "Support surface",
    ]
    .iter()
    .enumerate()
    {
        write!(types, ";TYPE:{name}\nG1 X{} Y{i} E1\n", 10 + i % 2 * 10).unwrap();
    }
    t("every_type", &types);
    t("feature_comment_ignored", "M83\n;LAYER_CHANGE\n; FEATURE: Outer wall\nG1 X10 E1\n;TYPE: Support \nG1 X20 E1\n");
    t("z_comment", "M83\n;Z:9\n;LAYER_CHANGE\nG1 Z0.2\n;Z: 0.25 \nG1 X10 E1\n;LAYER_CHANGE\n;Z:abc\n;Z:nan\n;Z:inf\nG1 X20 E1\n;LAYER_CHANGE\n;Z:1.23456\nG1 X30 E1\n");
    t("layer_change_prefix", "M83\n;LAYER_CHANGE extra\nG1 X10 E1\n;  LAYER_CHANGE_2\nG1 X20 E1\n");
    t("spaced_layer_change_only", "M83\n; LAYER_CHANGE\nG1 Z0.2\nG1 X10 E1\n");
    t("bambu_marker", "M83\n; CHANGE_LAYER\nG1 Z0.2\nG1 X10 E1\nG1 Z0.4\nG1 X20 E1\n");
    t("trailing_travel_layers", "M83\n;LAYER_CHANGE\nG1 X10 E1\n;LAYER_CHANGE\nG1 X20\n;LAYER_CHANGE\nG1 X30\n");
    t("leading_and_middle_travel_layers", "M83\n;LAYER_CHANGE\nG1 X5\n;LAYER_CHANGE\nG1 X10 E1\n;LAYER_CHANGE\n;LAYER_CHANGE\nG1 X20 E1\n;LAYER_CHANGE\n");
    t("no_extrusion", "M83\n;LAYER_CHANGE\nG1 X5\n");
    t("end_marker", "M83\n;LAYER_CHANGE\nG1 X10 E1\n  ;  EXECUTABLE_BLOCK_END of file\nG1 X20 E1\n");
    t("end_marker_inline_ignored", "M83\n;LAYER_CHANGE\nG1 X10 E1 ; EXECUTABLE_BLOCK_END\nG1 X20 E1\n");
    t("inline_type_ignored", "M83\n;LAYER_CHANGE\nG1 X10 E1 ;TYPE:Support\nG1 X20 E1\n");
    t("command_numbers", "M83\n;LAYER_CHANGE\nG01 X10 E1\ng+1 X20 E1\nG1.0 X30 E1\nG002 X40 E1\nG3 X50 E1 I5\nG4 X60 E1\nG X70 E1\nG-1 X80 E1\nG4294967297 X90 E1\n");
    t("zero_padded_modes", "G091\nM083\n;LAYER_CHANGE\nG1 X10 E1\nG1 X10 E1\nG090\nM082\nG92 E5\nG1 X40 E6\n");
    t("relative_keeps_e_mode", "M82\n;LAYER_CHANGE\nG91\nG1 X10 E1\nG1 X10 E2\nG1 X10 E2\n");
    t("g92", "M82\n;LAYER_CHANGE\nG1 X10 E5\nG92\nG1 X10 E1\nG92 X0 Y3\nG1 X10 E2\nG92 Z7\nG92 E9\nG1 X20 E8\nG92 Fxx\nG1 X5 E1\n");
    t("words", "M83\n;LAYER_CHANGE\nG1 X10 X12 Y5 e1\nG1 xnan Yinf E1\nG1 X20 E1e999\nG1X30 E1\nG1 X40E1\nG1\u{a0}X50 E1\nG1\u{b}X60 E1\nG1\tX70\u{c}E1\n");
    t("arc_drawn_as_chord", "M83\n;LAYER_CHANGE\nG1 X10 Y10\nG3 X10 Y10 I5 E1\nG2 X20 Y10 I5 E1\n");
    t("retract_draws_travel", "M83\n;LAYER_CHANGE\nG1 X10 E1\nG1 X20 E-1\nG1 E1\nG1 X30 E1\nG1 E-1\nG1 X40 E1\n");
    t("decimate_long_path", "M83\n;LAYER_CHANGE\nG1 X0.1 E1\nG1 X0.2 E1\nG1 X0.3 E1\nG1 X0.45 E1\nG1 X0.5 E1\nG1 X0.51 E1\n");
    t("rounding", "M83\n;LAYER_CHANGE\nG1 Z0.0005\nG1 X-0.001 Y0.005 E1\nG1 X-0.005 Y1.005\nG1 X2.675 Y-2.675 E1\nG1 X0.125 Y-0.125 E1\n");
    t("huge", "M83\n;LAYER_CHANGE\nG1 Z1e300\nG1 X1e308 Y-1e308 E1\nG1 X1e16 Y1e-7 E1\nG1 X1e21 Y1e15 E1\n");
    t("relative_overflow", "G91\nM83\n;LAYER_CHANGE\nG1 X1e308 E1\nG1 X1e308 E1\n");
    t("bom_before_comment", "\u{feff};LAYER_CHANGE\nM83\nG1 X10 E1\n");
    t("bom_later_line", "M83\n;LAYER_CHANGE\n\u{feff}G1 X10 E1\n  \u{feff}\u{feff}G1 X20 E1\n");
    t("from_z_custom_purge", "M83\n;TYPE:Custom\nG1 Z0.3\nG1 X50 E5\n;TYPE:Outer wall\nG1 Z0.2\nG1 X60 E1\nG1 Z0.6\nG1 X70\nG1 Z0.2\nG1 X80 E1\n");
}
