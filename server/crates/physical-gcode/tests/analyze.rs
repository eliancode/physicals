//! Each check is shown to pass on a realistic OrcaSlicer file for the CC2 and to fail on a copy broken in the one way
//! it is about.

use physical_gcode::{GcodeReport, analyze, filament_by_layer, measure, names};
use physical_types::device::PrinterProfile;

const GOOD: &str = include_str!("fixtures/cube_cc2_pla.gcode");
/// A 6 mm vase (spiral mode, 0.3 mm layers) sliced by OrcaSlicer for the CC2, without its picture and settings.
const VASE: &str = include_str!("fixtures/vase_cc2_pla.gcode");

fn cc2() -> PrinterProfile {
    PrinterProfile {
        bed_mm: [256.0, 256.0, 256.0],
        bed_origin: [0.0, 0.0],
        nozzle_mm: 0.4,
        preset_family: "elegoo-cc2".into(),
        materials: vec!["PLA".into(), "PETG".into(), "ABS".into()],
        time_lapse: false,
    }
}

fn run(text: &str) -> GcodeReport {
    analyze(text, &cc2(), "PLA")
}

fn failed(r: &GcodeReport) -> Vec<&str> {
    r.failures().map(|c| c.name.as_str()).collect()
}

fn detail<'a>(r: &'a GcodeReport, name: &str) -> &'a str {
    &r.checks
        .iter()
        .find(|c| c.name == name)
        .unwrap_or_else(|| panic!("no check {name}"))
        .detail
}

/// Breaks the file in exactly one way and expects exactly that check to fail.
#[track_caller]
fn only_fails(text: &str, name: &str) -> GcodeReport {
    let r = run(text);
    assert_eq!(failed(&r), vec![name], "{:#?}", r.checks);
    r
}

/// The file with the nth (0-based) layer block cut out.
fn without_layer(text: &str, n: usize) -> String {
    let marker = ";LAYER_CHANGE\n";
    let mut parts: Vec<&str> = text.split(marker).collect();
    let mut cut = parts.remove(n + 1);
    // keep what follows the last layer (the end sequence) when the last layer is cut
    if let Some(i) = cut.find(";TYPE:Custom") {
        cut = &cut[i..];
        let mut out = parts.join(marker);
        out.push_str(cut);
        return out;
    }
    parts.join(marker)
}

/// Every extrusion amount on a move multiplied by `k`.
fn scale_extrusion(text: &str, k: f64) -> String {
    text.lines()
        .map(|l| {
            if l.starts_with("G1 X") && l.contains(" Y") && l.contains(" E") {
                l.split(' ')
                    .map(|w| match w.strip_prefix('E') {
                        Some(v) => format!("E{:.5}", v.parse::<f64>().unwrap() * k),
                        None => w.to_owned(),
                    })
                    .collect::<Vec<_>>()
                    .join(" ")
            } else {
                l.to_owned()
            }
        })
        .collect::<Vec<_>>()
        .join("\n")
}

#[test]
fn a_realistic_cc2_file_passes_every_check() {
    let r = run(GOOD);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert_eq!(r.checks.len(), 13);
    assert_eq!(r.layers, 20);
    assert_eq!(r.material, "PLA");
    assert_eq!(r.time_s, 252, "the slicer's own estimate, 4m 12s");
    assert!(!r.time_estimated);
    assert_eq!((r.max_nozzle_c, r.max_bed_c), (210.0, 60.0));
    assert!((r.first_layer_z_mm - 0.2).abs() < 1e-6 && (r.layer_height_mm - 0.2).abs() < 1e-6);
    // the part is the 20 mm square; the purge line at Y -1.2 is not in the bounds
    let [x0, y0, z0, x1, y1, z1] = r.bounds_mm;
    assert!(
        (x0 - 118.0).abs() < 0.01 && (x1 - 138.0).abs() < 0.01,
        "{:?}",
        r.bounds_mm
    );
    assert!(
        (y0 - 118.0).abs() < 0.01 && (y1 - 138.0).abs() < 0.01,
        "{:?}",
        r.bounds_mm
    );
    assert!((z0 - 0.2).abs() < 1e-6 && (z1 - 4.0).abs() < 1e-6);
    // grams from the table's PLA density (1.24) and the slicer's total length
    let expect_g = r.filament_mm * std::f32::consts::PI * 0.875 * 0.875 / 1000.0 * 1.24;
    assert!(
        (r.filament_g - expect_g).abs() < 0.01,
        "{} vs {expect_g}",
        r.filament_g
    );
    assert!(r.slicer_filament_g.is_some());
    // the moves alone push less than the total, which also holds the printer's filament load
    assert!(r.extruded_mm > 100.0 && r.extruded_mm < r.filament_mm);
}

#[test]
fn measuring_gives_the_same_numbers_without_checks() {
    let full = run(GOOD);
    let measured = measure(GOOD, "PLA");
    assert!(measured.checks.is_empty());
    assert_eq!(
        measured,
        GcodeReport {
            checks: Vec::new(),
            ..full
        }
    );
}

#[test]
fn the_report_round_trips_as_json() {
    let r = run(GOOD);
    let back: GcodeReport = serde_json::from_str(&serde_json::to_string(&r).unwrap()).unwrap();
    assert_eq!(r, back);
    // a report stored before the extra fields existed still reads
    let mut v: serde_json::Value = serde_json::to_value(&r).unwrap();
    for k in [
        "material",
        "layer_height_mm",
        "first_layer_z_mm",
        "extruded_mm",
        "time_estimated",
        "slicer_filament_g",
    ] {
        v.as_object_mut().unwrap().remove(k);
    }
    serde_json::from_value::<GcodeReport>(v).unwrap();
}

#[test]
fn an_empty_file_prints_nothing() {
    let r = run("");
    assert_eq!(failed(&r), vec![names::PRINTS_SOMETHING]);
    assert_eq!((r.layers, r.bounds_mm), (0, [0.0; 6]));
    let r = run("G28\nM104 S200\nM109 S200\n");
    assert_eq!(failed(&r), vec![names::PRINTS_SOMETHING]);
}

#[test]
fn off_the_bed_fails() {
    let text = GOOD.replace("X138.000", "X300.000");
    let r = only_fails(&text, names::FITS_BED);
    assert!(detail(&r, names::FITS_BED).contains("off the bed"));
    // the other side of the bed
    only_fails(&GOOD.replace("Y118.000", "Y-20.000"), names::FITS_BED);
}

#[test]
fn a_part_on_a_smaller_bed_fails() {
    let small = PrinterProfile {
        bed_mm: [100.0, 100.0, 256.0],
        ..cc2()
    };
    let r = analyze(GOOD, &small, "PLA");
    assert_eq!(failed(&r), vec![names::FITS_BED]);
}

#[test]
fn too_tall_fails() {
    let low = PrinterProfile {
        bed_mm: [256.0, 256.0, 3.0],
        ..cc2()
    };
    let r = analyze(GOOD, &low, "PLA");
    assert_eq!(failed(&r), vec![names::FITS_HEIGHT]);
    assert!(detail(&r, names::FITS_HEIGHT).contains("4.00"));
}

#[test]
fn not_homing_before_extruding_fails() {
    let r = only_fails(&GOOD.replace("G28\n", ""), names::HOMES_FIRST);
    assert!(detail(&r, names::HOMES_FIRST).contains("G28"));
    // homing after the purge line is too late
    let late = GOOD
        .replace("G28\n", "")
        .replace("M6211 A1", "G28\nM6211 A1");
    assert!(run(&late).passed());
    let too_late = GOOD
        .replace("G28\n", "")
        .replace("G92 E0\nSET_PRINT", "G92 E0\nG28\nSET_PRINT");
    only_fails(&too_late, names::HOMES_FIRST);
}

#[test]
fn a_start_macro_counts_as_homing() {
    let text = GOOD.replace("G28\n", "PRINT_START BED=60 EXTRUDER=210\n");
    let r = run(&text);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert!(detail(&r, names::HOMES_FIRST).contains("macro"));
}

#[test]
fn a_first_layer_too_high_or_too_fast_fails() {
    // the first layer printed at 0.5 mm (and then the next layers step back down)
    let high = GOOD.replacen("G1 Z0.2 F1200", "G1 Z0.5 F1200", 1);
    let r = run(&high);
    assert!(failed(&r).contains(&names::FIRST_LAYER), "{:#?}", r.checks);
    assert!(detail(&r, names::FIRST_LAYER).contains("too high"));
    let fast = GOOD.replace("G1 F3000\n", "G1 F9000\n");
    let r = only_fails(&fast, names::FIRST_LAYER);
    assert!(detail(&r, names::FIRST_LAYER).contains("150 mm/s"));
    let scrape = GOOD.replacen("G1 Z0.2 F1200", "G1 Z0.02 F1200", 1);
    assert!(detail(&run(&scrape), names::FIRST_LAYER).contains("scrape"));
}

#[test]
fn the_wrong_nozzle_temperature_fails() {
    let cold = GOOD.replace("S210", "S170");
    let r = run(&cold);
    assert!(failed(&r).contains(&names::NOZZLE_TEMP), "{:#?}", r.checks);
    assert!(detail(&r, names::NOZZLE_TEMP).contains("too cold"));
    let hot = GOOD.replace("S210", "S290");
    let r = run(&hot);
    assert!(failed(&r).contains(&names::NOZZLE_TEMP));
    assert!(detail(&r, names::NOZZLE_TEMP).contains("too hot"));
    assert_eq!(r.max_nozzle_c, 290.0);
    // a temperature raised during the print counts too
    let spike = GOOD.replace("M106 S255\n", "M106 S255\nM104 S290\n");
    let r = run(&spike);
    assert!(failed(&r).contains(&names::NOZZLE_TEMP), "{:#?}", r.checks);
}

#[test]
fn no_nozzle_temperature_fails() {
    let text = GOOD
        .replace("M109 S210", "; none")
        .replace("M6211 A1 L200 T0 Q210 R210 S210", "T0")
        .replace("M104 S140\n", "");
    let r = run(&text);
    assert!(failed(&r).contains(&names::NOZZLE_TEMP));
    assert!(failed(&r).contains(&names::WAITS_FOR_HEAT));
    assert!(detail(&r, names::NOZZLE_TEMP).contains("cold"));
}

#[test]
fn the_wrong_bed_temperature_fails() {
    let hot = GOOD.replace("S60", "S110");
    let r = run(&hot);
    assert!(failed(&r).contains(&names::BED_TEMP), "{:#?}", r.checks);
    assert!(detail(&r, names::BED_TEMP).contains("above"));
    let none = GOOD.replace("M140 S60\n", "").replace("M190 S60 A\n", "");
    let r = run(&none);
    assert!(failed(&r).contains(&names::BED_TEMP));
    assert!(detail(&r, names::BED_TEMP).contains("never heated"));
    let cool = GOOD.replace("S60", "S35");
    assert!(
        run(&cool).passed(),
        "35 C is the cool plate side, and PLA takes it"
    );
}

#[test]
fn extruding_before_the_heat_is_there_fails() {
    let no_nozzle_wait = GOOD.replace("M109 S210", "M104 S210");
    let r = run(&no_nozzle_wait);
    assert_eq!(failed(&r), vec![names::WAITS_FOR_HEAT], "{:#?}", r.checks);
    assert!(detail(&r, names::WAITS_FOR_HEAT).contains("M109"));
    let no_bed_wait = GOOD.replace("M190 S60 A", "M140 S60");
    let r = only_fails(&no_bed_wait, names::WAITS_FOR_HEAT);
    assert!(detail(&r, names::WAITS_FOR_HEAT).contains("M190"));
}

#[test]
fn a_missing_fan_fails_for_pla_and_is_fine_for_abs() {
    let no_fan = GOOD.replace("M106 S255\n", "");
    let r = only_fails(&no_fan, names::COOLING_FAN);
    assert!(detail(&r, names::COOLING_FAN).contains("never turns on"));
    // switched on only for the last layers
    let late = GOOD.replace("M106 S255\n", "");
    let late = late.replacen(
        ";AFTER_LAYER_CHANGE\n;4.0\n",
        ";AFTER_LAYER_CHANGE\n;4.0\nM106 S255\n",
        1,
    );
    only_fails(&late, names::COOLING_FAN);
    // ABS at the same fan speed is too much; ABS with no fan is right
    let abs = analyze(
        &no_fan.replace("S210", "S250").replace("S60", "S100"),
        &cc2(),
        "ABS",
    );
    assert!(abs.passed(), "{:#?}", abs.failures().collect::<Vec<_>>());
    let abs_full = analyze(
        &GOOD.replace("S210", "S250").replace("S60", "S100"),
        &cc2(),
        "ABS",
    );
    assert_eq!(failed(&abs_full), vec![names::COOLING_FAN]);
}

#[test]
fn a_skipped_layer_fails() {
    let r = only_fails(&without_layer(GOOD, 9), names::NO_SKIPPED_LAYERS);
    assert_eq!(r.layers, 19);
    assert!(
        detail(&r, names::NO_SKIPPED_LAYERS).contains("0.40"),
        "{}",
        detail(&r, names::NO_SKIPPED_LAYERS)
    );
    // dropping the last layer is not a skip
    assert!(run(&without_layer(GOOD, 19)).passed());
}

#[test]
fn a_spiral_vase_passes_and_counts_turns_as_layers() {
    let r = run(VASE);
    assert!(r.passed(), "{:#?}", r.checks);
    assert_eq!(r.layers, 20);
    assert!((r.bounds_mm[5] - 5.9).abs() < 1e-3, "{:?}", r.bounds_mm);
    // The same moves without the spiral setting are judged as flat layers.
    let flat = VASE.replace("; spiral_mode = 1", "; spiral_mode = 0");
    assert!(failed(&run(&flat)).contains(&names::NO_SKIPPED_LAYERS));
}

#[test]
fn a_spiral_with_a_missing_turn_or_a_jump_fails() {
    let r = only_fails(&without_layer(VASE, 9), names::NO_SKIPPED_LAYERS);
    assert!(
        detail(&r, names::NO_SKIPPED_LAYERS).contains("0.60"),
        "{}",
        detail(&r, names::NO_SKIPPED_LAYERS)
    );
    // Everything from the middle of one turn on, 2 mm higher.
    let (below, above) = VASE.split_at(VASE.find("G1 Z3.25").unwrap());
    let lifted: Vec<String> = above
        .lines()
        .map(|l| match l.strip_prefix("G1 Z") {
            Some(rest) => {
                let (z, more) = rest.split_once(' ').unwrap_or((rest, ""));
                format!("G1 Z{:.3} {more}", z.parse::<f64>().unwrap() + 2.0)
            }
            None => l.to_owned(),
        })
        .collect();
    let r = run(&format!("{below}{}", lifted.join("\n")));
    assert!(
        failed(&r).contains(&names::NO_SKIPPED_LAYERS),
        "{:#?}",
        r.checks
    );
}

#[test]
fn layers_going_back_down_fail() {
    let text = GOOD.replace("G1 Z2.0 F1200\nG1 E.8", "G1 Z0.4 F1200\nG1 E.8");
    let r = run(&text);
    assert!(
        failed(&r).contains(&names::NO_SKIPPED_LAYERS),
        "{:#?}",
        r.checks
    );
}

#[test]
fn implausible_extrusion_fails() {
    let thin = scale_extrusion(GOOD, 0.3);
    let r = only_fails(&thin, names::PLAUSIBLE_EXTRUSION);
    assert!(detail(&r, names::PLAUSIBLE_EXTRUSION).contains("under-extrude"));
    let fat = scale_extrusion(GOOD, 4.0);
    let r = only_fails(&fat, names::PLAUSIBLE_EXTRUSION);
    assert!(detail(&r, names::PLAUSIBLE_EXTRUSION).contains("over-extrude"));
}

#[test]
fn a_giant_retraction_or_a_blob_fails() {
    let retract = GOOD.replacen("G1 E-.8 F1800", "G1 E-40 F1800", 1);
    let r = run(&retract);
    assert!(
        failed(&r).contains(&names::PLAUSIBLE_EXTRUSION),
        "{:#?}",
        r.checks
    );
    assert!(detail(&r, names::PLAUSIBLE_EXTRUSION).contains("retraction"));
    let blob = GOOD.replacen(";TYPE:Inner wall\n", ";TYPE:Inner wall\nG1 E25 F300\n", 1);
    let r = run(&blob);
    assert!(failed(&r).contains(&names::PLAUSIBLE_EXTRUSION));
    assert!(detail(&r, names::PLAUSIBLE_EXTRUSION).contains("blob"));
}

#[test]
fn heaters_left_on_fail() {
    let bed = GOOD.replace("M140 S0 ;Turn-off bed\n", "");
    let r = only_fails(&bed, names::HEATERS_OFF_AT_END);
    assert!(detail(&r, names::HEATERS_OFF_AT_END).contains("bed"));
    let nozzle = GOOD.replace("M104 S0\n", "");
    let r = only_fails(&nozzle, names::HEATERS_OFF_AT_END);
    assert!(detail(&r, names::HEATERS_OFF_AT_END).contains("nozzle"));
    let both = GOOD
        .replace("M104 S0\n", "")
        .replace("M140 S0 ;Turn-off bed\n", "");
    assert!(
        detail(
            &only_fails(&both, names::HEATERS_OFF_AT_END),
            names::HEATERS_OFF_AT_END
        )
        .contains("Neither")
    );
    // an off command before the print does not count
    let before = GOOD
        .replace("M104 S0\n", "")
        .replace("M106 S0\nBED_MESH", "M104 S0\nM104 S140\nM106 S0\nBED_MESH");
    only_fails(&before, names::HEATERS_OFF_AT_END);
}

#[test]
fn the_claimed_material_must_match_the_temperatures() {
    // PETG temperatures claimed as PLA
    let petg = GOOD.replace("S210", "S250").replace("S60", "S75");
    let r = run(&petg);
    assert!(
        failed(&r).contains(&names::MATERIAL_MATCHES_TEMPS),
        "{:#?}",
        r.checks
    );
    assert!(failed(&r).contains(&names::NOZZLE_TEMP));
    assert!(detail(&r, names::MATERIAL_MATCHES_TEMPS).contains("PETG"));
    // and the same file is right for PETG (with its light fan)
    let ok = analyze(&petg, &cc2(), "petg");
    assert!(ok.passed(), "{:#?}", ok.failures().collect::<Vec<_>>());
    // PLA temperatures claimed as ABS
    let r = analyze(GOOD, &cc2(), "ABS");
    assert!(failed(&r).contains(&names::MATERIAL_MATCHES_TEMPS));
    assert!(detail(&r, names::MATERIAL_MATCHES_TEMPS).contains("PLA"));
}

#[test]
fn an_unknown_material_cannot_be_checked() {
    let r = analyze(GOOD, &cc2(), "unobtanium");
    let f = failed(&r);
    for n in [
        names::NOZZLE_TEMP,
        names::BED_TEMP,
        names::COOLING_FAN,
        names::MATERIAL_MATCHES_TEMPS,
    ] {
        assert!(f.contains(&n), "{n} in {f:?}");
    }
    assert!(detail(&r, names::NOZZLE_TEMP).contains("unobtanium"));
    assert_eq!(r.material, "unobtanium");
    // a variant of a known one is known
    assert!(analyze(GOOD, &cc2(), "pla+").passed());
    assert!(analyze(GOOD, &cc2(), "PLA-silk").passed());
}

#[test]
fn grams_come_from_the_materials_density() {
    // the same length of filament weighs differently
    let pla = run(GOOD).filament_g;
    let abs_text = GOOD.replace("S210", "S250").replace("S60", "S100");
    let abs = analyze(&abs_text, &cc2(), "ABS").filament_g;
    assert!((pla / abs - 1.24 / 1.04).abs() < 0.01, "{pla} {abs}");
}

#[test]
fn without_slicer_comments_the_moves_give_time_and_filament() {
    let bare: String = GOOD
        .lines()
        .filter(|l| {
            !l.contains("estimated")
                && !l.contains("printing time")
                && !l.contains("filament used")
                && !l.contains("total filament")
        })
        .collect::<Vec<_>>()
        .join("\n");
    let r = run(&bare);
    assert!(r.time_estimated);
    assert!(r.time_s > 10 && r.time_s < 1200, "{}", r.time_s);
    assert!((r.filament_mm - r.extruded_mm).abs() < 1e-3);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
}

#[test]
fn arcs_count_by_their_curve_and_relative_extrusion_is_read() {
    let arc = "G28\nM190 S60\nM109 S210\nM83\nM106 S255\n;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F30000\n\
        G3 X100 Y100 I10 J0 E5 F3000\nM104 S0\nM140 S0\n";
    let r = run(arc);
    assert_eq!(r.layers, 1);
    let [x0, y0, _, x1, y1, _] = r.bounds_mm;
    assert!(
        (x0 - 100.0).abs() < 0.05 && (x1 - 120.0).abs() < 0.05,
        "{:?}",
        r.bounds_mm
    );
    assert!(
        (y0 - 90.0).abs() < 0.05 && (y1 - 110.0).abs() < 0.05,
        "{:?}",
        r.bounds_mm
    );
    assert!((r.extruded_mm - 5.0).abs() < 1e-3);
    // a half circle clockwise from (100,100) about (110,100) reaches y 110, not 90
    let half = arc.replace("G3 X100 Y100 I10 J0", "G2 X120 Y100 I10 J0");
    let [_, y0, _, _, y1, _] = run(&half).bounds_mm;
    assert!(
        (y1 - 110.0).abs() < 0.05 && (y0 - 100.0).abs() < 0.05,
        "{y0} {y1}"
    );
}

#[test]
fn absolute_extrusion_with_resets_is_read() {
    let text = "G28\nM190 S60\nM109 S210\nM82\nG92 E0\n;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X10 Y10 F9000\n\
        G1 X20 Y10 E0.5\nG1 X30 Y10 E1.0\nG92 E0\nG1 X40 Y10 E0.5\nG1 E-0.8\n";
    let r = run(text);
    assert!((r.extruded_mm - 1.5).abs() < 1e-3, "{}", r.extruded_mm);
    assert!((r.bounds_mm[3] - 40.0).abs() < 1e-3);
}

#[test]
fn m107_for_auxiliary_fan_does_not_turn_off_part_fan() {
    let text = GOOD.replace("M106 S255\n", "M106 S255\nM107 P2\nM107 P3\n");
    let r = run(&text);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
}

#[test]
fn non_finite_gcode_words_are_ignored() {
    let text = GOOD.replace("M106 S255\n", "M106 S255\nM104 SNaN\nG1 XNaN Yinf\n");
    let r = run(&text);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert!(r.bounds_mm.iter().all(|v| v.is_finite()));
}

#[test]
fn start_print_macro_temperatures_and_turn_off_heaters_are_read() {
    let gcode = "M140 S0\nM104 S0\nSTART_PRINT EXTRUDER_TEMP=220 BED_TEMP=55\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nTURN_OFF_HEATERS\n";
    let r = run(gcode);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert_eq!((r.max_nozzle_c, r.max_bed_c), (220.0, 55.0));

    // Wrong temperatures inside START_PRINT still fail the thermal and material checks.
    let bad = gcode.replace("EXTRUDER_TEMP=220", "EXTRUDER_TEMP=275");
    let r = run(&bad);
    assert!(failed(&r).contains(&names::NOZZLE_TEMP));
    assert!(failed(&r).contains(&names::MATERIAL_MATCHES_TEMPS));
}

#[test]
fn anycubic_g9111_start_macro_is_read() {
    let gcode = "G9111 bedTemp=55 extruderTemp=215\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nM140 S0\nM104 S0\n";
    let r = run(gcode);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert_eq!((r.max_nozzle_c, r.max_bed_c), (215.0, 55.0));
}

#[test]
fn change_layer_marker_and_pre_layer_flush_work_for_bambu_start_sequences() {
    // Bambu A1/H2 start sequences flush filament before M190, then wait for both bed and nozzle before `; CHANGE_LAYER`.
    let gcode = "G28 X\nM140 S65\nM109 S220\nM83\nG1 E10 F200\nM190 S65\nG28\nM109 S220\nM106 P1 S255\n\
        ; CHANGE_LAYER\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nM140 S0\nM104 S0\n";
    let r = run(gcode);
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());

    // Dropping M190 before `; CHANGE_LAYER` still fails waits_for_heat.
    let no_bed_wait = gcode.replace("M190 S65\n", "");
    assert_eq!(failed(&run(&no_bed_wait)), vec![names::WAITS_FOR_HEAT]);
}

#[test]
fn center_origin_beds_and_flashforge_firmware_wrapping_are_checked() {
    let ad5m = PrinterProfile {
        bed_mm: [220.0, 220.0, 220.0],
        bed_origin: [-110.0, -110.0],
        nozzle_mm: 0.4,
        preset_family: "flashforge-ad5m".into(),
        materials: vec!["PLA".into()],
        time_lapse: false,
    };
    let gcode = "M190 S55\nM109 S220\nG90\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X-10 Y-10 F18000\n\
        G1 X10 Y-10 E0.66 F3000\nG1 X10 Y10 E0.66\nM104 S0\n";
    let r = analyze(gcode, &ad5m, "PLA");
    assert!(r.passed(), "{:#?}", r.failures().collect::<Vec<_>>());
    assert!(detail(&r, names::HOMES_FIRST).contains("firmware"));
    assert!(detail(&r, names::HEATERS_OFF_AT_END).contains("firmware"));

    // Off the centered bed still fails fits_bed.
    let off_bed = gcode.replace("X10 Y10", "X120 Y10");
    assert_eq!(
        failed(&analyze(&off_bed, &ad5m, "PLA")),
        vec![names::FITS_BED]
    );

    // Missing M104 S0 still fails heaters_off_at_end even on Flashforge.
    let no_nozzle_off = gcode.replace("M104 S0\n", "");
    assert_eq!(
        failed(&analyze(&no_nozzle_off, &ad5m, "PLA")),
        vec![names::HEATERS_OFF_AT_END]
    );
}

#[test]
fn filament_is_spread_over_the_layers_the_printer_counts() {
    let cube = filament_by_layer(GOOD);
    let at = |l| cube.through(l, Some(20)).unwrap();
    // What no layer explains (loading and the purge line) is used before the first one.
    assert!(at(0) > 0.0 && at(0) < at(1), "{} {}", at(0), at(1));
    assert!((1..=20).all(|l| at(l) > at(l - 1)));
    assert!((at(20) - 1.0).abs() < 1e-6);
    assert_eq!(at(99), at(20));
    // Every layer of the cube is the same, so the layers in between are a straight line.
    let half = (at(1) + at(20)) / 2.0;
    assert!((at(10) + at(11) - 2.0 * half).abs() < 0.02);

    // The slicer tells the printer 20 layers but marks 21. The solid floor takes most of the filament: neither the layer
    // number nor the slicer's own progress (57% before the first layer) says so. Counted by hand from the file.
    let vase = filament_by_layer(VASE);
    for (layer, share) in [(0, 0.21), (3, 0.72), (10, 0.83), (20, 0.99)] {
        let got = vase.through(layer, Some(20)).unwrap();
        assert!((got - share).abs() < 0.01, "{layer}: {got}");
    }
    // A printer that counts something else is not believed.
    assert_eq!(vase.through(10, Some(300)), None);
    assert_eq!(filament_by_layer("G28\n").through(1, None), None);
}
