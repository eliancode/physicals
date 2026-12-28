//! Every numeric limit: the last accepted and the first refused value, found by bisecting the Rust code down to two
//! neighbouring doubles. The values are written into the G-code with all their digits, so `strtod` gives them back.

use super::*;

/// Doubles in numeric order as integers (both zeros are 0).
fn ord(x: f64) -> i64 {
    let b = x.to_bits() as i64;
    if b < 0 { i64::MIN - b } else { b }
}

fn unord(o: i64) -> f64 {
    f64::from_bits(if o < 0 { (i64::MIN - o) as u64 } else { o as u64 })
}

struct Limit<'a> {
    id: &'a str,
    what: String,
    /// A value that is accepted and one that is refused.
    good: f64,
    bad: f64,
    profile: PrinterProfile,
    material: &'a str,
    want: Want,
}

impl<'a> Limit<'a> {
    fn new(id: &'a str, what: impl Into<String>, good: f64, bad: f64) -> Self {
        Limit { id, what: what.into(), good, bad, profile: cc2(), material: "PLA", want: Want::All }
    }

    fn find(self, r: &mut Recorder, make: impl Fn(f64) -> String, accepted: impl Fn(&str, &PrinterProfile, &str) -> bool) {
        let at = |v: f64| accepted(&make(v), &self.profile, self.material);
        assert!(at(self.good), "{}: {} should be accepted\n{}", self.id, self.good, make(self.good));
        assert!(!at(self.bad), "{}: {} should be refused\n{}", self.id, self.bad, make(self.bad));
        let (mut good, mut bad) = (ord(self.good), ord(self.bad));
        while good.abs_diff(bad) > 1 {
            let mid = ((i128::from(good) + i128::from(bad)) / 2) as i64;
            if at(unord(mid)) { good = mid } else { bad = mid }
        }
        let (last, first) = (unord(good), unord(bad));
        let ids = [format!("limit_{}_last", self.id), format!("limit_{}_first_refused", self.id)];
        for (id, v) in ids.iter().zip([last, first]) {
            r.gcode_full(id, None, make(v).as_bytes(), &self.profile, self.material, self.want);
        }
        // As strings: `serde_json` would write the same digits, but the text is what stands in the G-code.
        r.thresholds.push(
            json!({"limit": self.what, "last_accepted": last.to_string(), "first_refused": first.to_string(), "cases": ids})
                .to_string(),
        );
    }
}

fn check_ok(name: &'static str) -> impl Fn(&str, &PrinterProfile, &str) -> bool {
    move |g, p, m| analyze(g, p, m).checks.iter().find(|c| c.name == name).expect("the check ran").ok
}

fn says(name: &'static str, word: &'static str) -> impl Fn(&str, &PrinterProfile, &str) -> bool {
    move |g, p, m| !analyze(g, p, m).checks.iter().find(|c| c.name == name).expect("the check ran").detail.contains(word)
}

fn layers_are(n: u32) -> impl Fn(&str, &PrinterProfile, &str) -> bool {
    move |g, p, m| analyze(g, p, m).layers == n
}

/// One layer of one 20 mm line per height, and the fan speed it prints with.
pub fn stack(zs: &[f64], fans: &[f64]) -> String {
    let mut s = String::from("G28\nM190 S60\nM109 S210\nM83\n");
    for (i, z) in zs.iter().enumerate() {
        let x = if i % 2 == 0 { 120 } else { 100 };
        write!(s, ";LAYER_CHANGE\n;HEIGHT:0.2\nM106 S{}\nG1 Z{z} F1200\n", fans.get(i).copied().unwrap_or(255.0)).unwrap();
        if i == 0 {
            s.push_str("G1 X100 Y100 F6000\n");
        }
        writeln!(s, "G1 X{x} Y100 E0.7 F3000").unwrap();
    }
    s.push_str(END);
    s
}

fn zs(n: usize) -> Vec<f64> {
    (1..=n).map(|i| i as f64 * 0.2).collect()
}

pub fn all(r: &mut Recorder) {
    bed(r);
    first_layer(r);
    temperatures(r);
    waits(r);
    fan(r);
    layer_steps(r);
    extrusion(r);
    other(r);
    previews(r);
    pages(r);
}

fn bed(r: &mut Recorder) {
    let line = |x: &str, y: &str| swap("G1 X100 Y100 E0.7 F3000", &format!("G1 X{x} Y{y} E0.7 F3000"));
    for (name, profile, lo, hi) in [("cc2", cc2(), 0.0, 256.0), ("centre_origin", ad5m("flashforge-ad5m"), -110.0, 110.0)] {
        for (side, good, bad) in [("min", lo, lo - 1.0), ("max", hi, hi + 1.0)] {
            for axis in ["x", "y"] {
                let id = format!("bed_{name}_{side}_{axis}");
                let mut l = Limit::new(&id, format!("fits_bed: {side} {axis} of the part on {name}"), good, bad);
                l.profile = profile.clone();
                // On the centre-origin bed the file is moved by -100, to sit on it.
                let centred = lo < 0.0;
                l.find(
                    r,
                    |v| {
                        let v = v.to_string();
                        let at = if centred { "0" } else { "100" };
                        let g = if axis == "x" { line(&v, at) } else { line(at, &v) };
                        if !centred {
                            return g;
                        }
                        g.replace("X100 ", "X0 ").replace("Y100 ", "Y0 ").replace("X120 ", "X20 ")
                    },
                    check_ok(names::FITS_BED),
                );
            }
        }
    }
    for (name, h) in [("h256", 256.0f32), ("h3", 3.0), ("h220_3", 220.3)] {
        let id = format!("height_{name}");
        let mut l = Limit::new(&id, format!("fits_height: highest Z, build height {h}"), 1.0, 300.0);
        l.profile = PrinterProfile { bed_mm: [256.0, 256.0, h], ..cc2() };
        l.find(r, |v| swap("G1 Z0.4 F1200", &format!("G1 Z{v} F1200")), check_ok(names::FITS_HEIGHT));
    }
}

fn first_layer(r: &mut Recorder) {
    let at = |z: f64| swap("G1 Z0.2 F1200", &format!("G1 Z{z} F1200"));
    Limit::new("first_layer_low", "first_layer: lowest first-layer Z (0.08)", 0.2, 0.01)
        .find(r, at, check_ok(names::FIRST_LAYER));
    for n in [0.2f32, 0.4, 0.6, 0.8, 0.1, 0.05, 0.0] {
        let id = format!("first_layer_high_n{n}");
        let mut l = Limit::new(&id, format!("first_layer: highest first-layer Z, nozzle {n} (0.85 x, nozzle at least 0.1)"), 0.082, 2.0);
        l.profile = PrinterProfile { nozzle_mm: n, ..cc2() };
        l.find(r, at, check_ok(names::FIRST_LAYER));
    }
    Limit::new("first_layer_feed", "first_layer: fastest F (mm/min) on layer 1 (110 mm/s)", 3000.0, 9000.0)
        .find(r, |f| swap("E0.7 F3000", &format!("E0.7 F{f}")), check_ok(names::FIRST_LAYER));
    let p = cc2();
    r.gcode("first_layer_low_and_fast", &swap("G1 Z0.2 F1200\nG1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000", "G1 Z0.02 F1200\nG1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F9000"), &p, "PLA");
    r.gcode("first_layer_high_and_fast", &swap("G1 Z0.2 F1200\nG1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000", "G1 Z0.5 F1200\nG1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F9000"), &p, "PLA");
    r.gcode("first_layer_default_feed", &small().replace(" F3000", "").replace(" F6000", "").replace(" F1200", ""), &p, "PLA");
}

fn temps(nozzle: f64, bed: f64, fan: u32) -> String {
    small()
        .replace("M190 S60", &format!("M190 S{bed}"))
        .replace("M109 S210", &format!("M109 S{nozzle}"))
        .replace("M106 S255", &format!("M106 S{fan}"))
}

fn temperatures(r: &mut Recorder) {
    for m in materials::MATERIALS {
        let fan = if m.cooling.needs_fan { 255 } else { 0 };
        let mid = ((m.nozzle_c.0 + m.nozzle_c.1) / 2.0, (m.bed_c.0 + m.bed_c.1) / 2.0);
        // Four layers, so that materials whose fan starts at layer 4 have one to judge.
        let good = |n: f64, b: f64| {
            stack(&zs(4), &[fan as f64; 4])
                .replace("M190 S60", &format!("M190 S{b}"))
                .replace("M109 S210", &format!("M109 S{n}"))
        };
        let key = m.name.to_ascii_lowercase();
        r.gcode(&format!("material_{key}_good"), &good(mid.0, mid.1), &cc2(), m.name);
        for (which, check, bound, out) in [
            ("nozzle_low", names::NOZZLE_TEMP, m.nozzle_c.0, -5.0),
            ("nozzle_high", names::NOZZLE_TEMP, m.nozzle_c.1, 5.0),
            ("bed_low", names::BED_TEMP, m.bed_c.0, -5.0),
            ("bed_high", names::BED_TEMP, m.bed_c.1, 5.0),
        ] {
            let id = format!("{key}_{which}");
            let mut l = Limit::new(&id, format!("{check}: {which} of {}", m.name), bound, bound + out);
            l.material = m.name;
            l.want = Want::Report;
            let nozzle = which.starts_with("nozzle");
            l.find(r, |v| if nozzle { good(v, mid.1) } else { good(mid.0, v) }, check_ok(check));
            // The same temperatures as seen by material_matches_temps.
            let pair = |v: f64| if nozzle { good(v, mid.1) } else { good(mid.0, v) };
            let matches = |g: &str| analyze(g, &cc2(), m.name).checks.iter().any(|c| c.name == names::MATERIAL_MATCHES_TEMPS && c.ok);
            assert!(matches(&pair(bound)) && !matches(&pair(bound + out)), "{id}");
        }
    }
    let during = |v: f64| swap("M106 S255\n", &format!("M106 S255\nM104 S{v}\n"));
    Limit::new("spike_high", "nozzle_temp: highest M104 set during the print (PLA)", 210.0, 300.0)
        .find(r, during, check_ok(names::NOZZLE_TEMP));
    Limit::new("spike_low", "nozzle_temp: lowest M104 set during the print (PLA)", 210.0, 100.0)
        .find(r, during, check_ok(names::NOZZLE_TEMP));
    Limit::new("shown_as_range", "nozzle_temp: temperatures less than 0.5 apart are shown as one number", 210.0, 212.0)
        .find(r, during, says(names::NOZZLE_TEMP, "210 to "));
    let bed_during = |v: f64| swap("M106 S255\n", &format!("M106 S255\nM140 S{v}\n"));
    Limit::new("bed_spike_high", "bed_temp: highest M140 set during the print (PLA)", 60.0, 100.0)
        .find(r, bed_during, check_ok(names::BED_TEMP));
    Limit::new("bed_shown_as_range", "bed_temp: temperatures less than 0.5 apart are shown as one number", 60.0, 62.0)
        .find(r, bed_during, says(names::BED_TEMP, "60 to "));
    let p = cc2();
    for (id, text) in [
        ("spike_zero_during_ignored", during(0.0)),
        ("spike_negative_during_ignored", during(-50.0)),
        ("spike_before_first_move_ignored", swap("G1 X120 Y100 E0.7", "M104 S300\nM104 S210\nG1 X120 Y100 E0.7")),
        ("spike_after_last_move_ignored", swap(END, "M104 S300\nM140 S120\nM104 S0\nM140 S0\n")),
        ("no_temps_at_all", swap("M190 S60\nM109 S210\n", "")),
        ("cold_bed_only", swap("M190 S60\n", "")),
        ("cold_nozzle_only", swap("M109 S210\n", "")),
        ("pla_and_tpu_window", temps(220.0, 50.0, 255)),
        ("nothing_fits", temps(180.0, 60.0, 255)),
        ("several_fit", temps(235.0, 60.0, 255)),
        ("cold_and_hot_during", swap("M106 S255\n", "M106 S255\nM104 S150\nM104 S300\n")),
    ] {
        r.gcode(&format!("temps_{id}"), &text, &p, "PLA");
    }
}

fn waits(r: &mut Recorder) {
    Limit::new("extrude_min", "waits_for_heat: lowest nozzle target at first extrusion (170)", 200.0, 100.0)
        .find(r, |v| swap("M109 S210", &format!("M109 S{v}")), check_ok(names::WAITS_FOR_HEAT));
    Limit::new("nozzle_wait_slack", "waits_for_heat: lowest M109 wait for a 210 target (target - 5)", 210.0, 100.0)
        .find(r, |v| swap("M109 S210", &format!("M109 S{v}\nM104 S210")), check_ok(names::WAITS_FOR_HEAT));
    Limit::new("bed_wait_slack", "waits_for_heat: lowest M190 wait for a 60 target (target - 2)", 60.0, 30.0)
        .find(r, |v| swap("M190 S60", &format!("M190 S{v}\nM140 S60")), check_ok(names::WAITS_FOR_HEAT));
    Limit::new("bed_off", "waits_for_heat: highest bed target that needs no M190 (0)", -10.0, 10.0)
        .find(r, |v| swap("M190 S60", &format!("M140 S{v}")), check_ok(names::WAITS_FOR_HEAT));
    let p = cc2();
    for (id, text) in [
        ("neither_waits", swap("M190 S60\nM109 S210", "M140 S60\nM104 S210")),
        ("wait_then_higher_target", swap("M109 S210", "M109 S200\nM104 S230")),
        ("no_bed_at_all", swap("M190 S60\n", "")),
        ("heated_after_purge", swap("M190 S60\nM109 S210\nM83\n", "M83\nG1 E5\nM190 S60\nM109 S210\n")),
        ("purge_before_heat_in_custom", swap("M190 S60\nM109 S210\nM83\n", "M83\n;TYPE:Custom\nG1 E5\n;TYPE:Skirt\nM190 S60\nM109 S210\n")),
    ] {
        r.gcode(&format!("waits_{id}"), &text, &p, "PLA");
    }
    // No part at all: only prints_something is reported.
    r.gcode("waits_purge_only_no_part", "G1 E5\n", &p, "PLA");
}

fn fan(r: &mut Recorder) {
    for name in ["ABS", "ASA", "PA-CF"] {
        let key = name.to_ascii_lowercase();
        let id = format!("fan_max_{key}");
        let mut l = Limit::new(&id, format!("cooling_fan: highest M106 S for {name} (0.9 x 255)"), 200.0, 255.0);
        l.material = name;
        let (n, b) = if name == "PA-CF" { (280, 90) } else { (260, 100) };
        l.find(
            r,
            |v| small().replace("M190 S60", &format!("M190 S{b}")).replace("M109 S210", &format!("M109 S{n}")).replace("M106 S255", &format!("M106 S{v}")),
            check_ok(names::COOLING_FAN),
        );
    }
    let p = cc2();
    for (id, fan) in [("zero", 0.0), ("barely_on", 0.001), ("negative", -1.0), ("over_255", 1000.0)] {
        r.gcode(&format!("fan_pla_{id}"), &stack(&zs(2), &[0.0, fan]), &p, "PLA");
    }
    // The share of cooled layers: at least 90 % of those from `from_layer` on.
    for counted in [1usize, 2, 9, 10, 11, 20, 30] {
        let need = (0..=counted).find(|&c| c as f64 >= counted as f64 * 0.9).unwrap();
        let text = |cooled: usize| {
            let mut fans = vec![0.0];
            fans.extend((0..counted).map(|i| if i < cooled { 255.0 } else { 0.0 }));
            stack(&zs(counted + 1), &fans)
        };
        let ids = [format!("fan_{need}_of_{counted}"), format!("fan_{}_of_{counted}", need - 1)];
        let a = r.gcode_full(&ids[0], None, text(need).as_bytes(), &p, "PLA", Want::Report);
        let b = r.gcode_full(&ids[1], None, text(need - 1).as_bytes(), &p, "PLA", Want::Report);
        let ok = |x: &GcodeReport| x.checks.iter().any(|c| c.name == names::COOLING_FAN && c.ok);
        assert!(ok(&a) && !ok(&b));
        r.thresholds.push(json!({"limit": format!("cooling_fan: cooled layers out of {counted} (90 %)"), "last_accepted": need, "first_refused": need - 1, "cases": ids}).to_string());
    }
    // Where cooling starts: layer 2 (PLA) or 4 (PETG).
    for (material, temps) in [("PLA", (210, 60)), ("PETG", (250, 75))] {
        for count in 1..=5usize {
            let text = stack(&zs(count), &vec![0.0; count])
                .replace("M190 S60", &format!("M190 S{}", temps.1))
                .replace("M109 S210", &format!("M109 S{}", temps.0));
            r.gcode_full(&format!("fan_off_{}_{count}_layers", material.to_ascii_lowercase()), None, text.as_bytes(), &p, material, Want::Report);
        }
    }
    r.gcode("fan_on_first_layer_only", &stack(&zs(3), &[255.0, 0.0, 0.0]), &p, "PLA");
    r.gcode("fan_abs_first_layer_counts", &stack(&zs(3), &[255.0, 0.0, 0.0]).replace("S60", "S100").replace("S210", "S250"), &p, "ABS");
    r.gcode("fan_only_while_travelling", &stack(&zs(2), &[0.0, 0.0]).replace("G1 X100 Y100 E0.7 F3000", "M106 S255\nG1 X0 F9000\nM106 S0\nG1 X100 Y100 E0.7 F3000"), &p, "PLA");
}

fn layer_steps(r: &mut Recorder) {
    let step = |base: f64, last: f64| stack(&[0.2, 0.2 + base, 0.2 + 2.0 * base, 0.2 + 2.0 * base + last], &[]);
    for (id, what, base, good, bad) in [
        ("step_thin", "1.6 x typical + 0.01 and 0.8 x nozzle + 0.01 (typical 0.2)", 0.2, 0.2, 0.5),
        ("step_1_6", "1.6 x typical + 0.01 (typical 0.1)", 0.1, 0.1, 0.3),
        ("step_nozzle_cap", "0.8 x nozzle + 0.01 (typical 0.25, nozzle 0.4)", 0.25, 0.25, 0.5),
        ("step_floor", "typical + 0.01 (typical 0.4, nozzle 0.4)", 0.4, 0.4, 0.6),
    ] {
        Limit::new(id, format!("no_skipped_layers: biggest step, {what}"), good, bad)
            .find(r, |v| step(base, v), check_ok(names::NO_SKIPPED_LAYERS));
    }
    let three = |dz: f64| stack(&[0.2, 0.4, 0.6, 0.6 + dz], &[]);
    Limit::new("layer_new_up", "a move is a new layer when Z differs by more than 1e-4 (upwards)", 0.01, 0.00001)
        .find(r, three, layers_are(4));
    Limit::new("layer_new_down", "a move is a new layer when Z differs by more than 1e-4 (downwards)", -0.01, -0.00001)
        .find(r, three, layers_are(4));

    let spiral = |climb: f64| {
        format!(
            "{START};LAYER_CHANGE\nM106 S255\nG1 X100 Z0.4 E0.7\n;LAYER_CHANGE\nG1 X120 Z0.6 E0.7\n;LAYER_CHANGE\nG1 X100 Z0.8 E0.7\nG1 X120 Z{} E0.7\n;LAYER_CHANGE\nG1 X100 Z{} E0.7\n{END}; spiral_mode = 1\n",
            0.8 + climb,
            0.8 + climb + 0.2
        )
    };
    Limit::new("spiral_climb", "no_skipped_layers: biggest climb within one turn of a spiral", 0.05, 1.0)
        .find(r, spiral, check_ok(names::NO_SKIPPED_LAYERS));
    let p = cc2();
    for (id, z) in [
        ("single_layer", vec![0.2]),
        ("two_layers", vec![0.2, 0.4]),
        ("two_layers_far_apart", vec![0.2, 5.0]),
        ("two_layers_descending", vec![0.4, 0.2]),
        ("even_steps_upper_median", vec![0.2, 0.3, 0.6]),
        ("two_equal_jumps", vec![0.2, 0.4, 0.6, 1.4, 1.6, 1.8, 2.6, 2.8]),
        ("mostly_descending", vec![1.0, 0.8, 0.6, 0.4, 0.5]),
        ("sequential_objects", vec![0.2, 0.4, 0.6, 0.2, 0.4, 0.6]),
    ] {
        r.gcode(&format!("layers_{id}"), &stack(&z, &[]), &p, "PLA");
    }
}

fn extrusion(r: &mut Recorder) {
    let e = |v: f64| {
        swap("G1 X120 Y100 E0.7 F3000", &format!("G1 X120 Y100 E{v} F3000")).replace("G1 X100 Y100 E0.7 F3000", &format!("G1 X100 Y100 E{v} F3000"))
    };
    for n in [0.4f32, 0.2, 0.8] {
        for (side, good, bad) in [("thin", f64::from(n) * 1.5, 0.01), ("wide", f64::from(n) * 1.5, 20.0)] {
            let id = format!("width_{side}_n{n}");
            let what = format!("plausible_extrusion: E on a 20 mm move 0.2 high, median line not too {side} for nozzle {n}");
            // `good` is an E that gives lines 1.5 nozzles wide.
            let mut l = Limit::new(&id, what, good * 20.0 * 0.2 / 2.405, bad);
            l.profile = PrinterProfile { nozzle_mm: n, ..cc2() };
            l.find(r, e, says(names::PLAUSIBLE_EXTRUSION, if side == "thin" { "under-extrude" } else { "over-extrude" }));
        }
    }
    // `total` moves of which `fat` push more than four nozzle widths.
    let moves = |total: usize, fat: usize, fat_e: f64| {
        let mut s = String::from("G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\n;HEIGHT:0.2\nG1 Z0.2 F1200\n");
        for i in 0..total {
            let x = if i % 2 == 0 { 120 } else { 100 };
            let e = if i < total - fat { 0.7 } else { fat_e };
            writeln!(s, "G1 X{x} E{e} F3000").unwrap();
        }
        s.push_str(END);
        s
    };
    let p = cc2();
    for total in [20usize, 40] {
        let limit = total / 20;
        let ids = [format!("fat_{limit}_of_{total}"), format!("fat_{}_of_{total}", limit + 1)];
        let a = r.gcode_full(&ids[0], None, moves(total, limit, 7.0).as_bytes(), &p, "PLA", Want::Report);
        let b = r.gcode_full(&ids[1], None, moves(total, limit + 1, 7.0).as_bytes(), &p, "PLA", Want::Report);
        assert!(a.passed() && !b.passed(), "{:?}", a.checks);
        r.thresholds.push(json!({"limit": format!("plausible_extrusion: moves over 4 nozzle widths out of {total} (5 %)"), "last_accepted": limit, "first_refused": limit + 1, "cases": ids}).to_string());
    }
    Limit::new("fat_width", "plausible_extrusion: E of a 20 mm move not counted as over 4 nozzle widths (2 of 20 moves)", 0.7, 10.0)
        .find(r, |v| moves(20, 2, v), check_ok(names::PLAUSIBLE_EXTRUSION));
    Limit::new("retraction", "plausible_extrusion: longest retraction (10 mm)", 1.0, 40.0)
        .find(r, |v| swap(END, &format!("G1 E-{v} F1800\nM104 S0\nM140 S0\n")), check_ok(names::PLAUSIBLE_EXTRUSION));
    Limit::new("blob", "plausible_extrusion: longest extrusion with no XY movement (5 mm)", 1.0, 40.0)
        .find(r, |v| swap("M106 S255\n", &format!("M106 S255\nG1 E{v} F300\n")), check_ok(names::PLAUSIBLE_EXTRUSION));
    Limit::new("blob_path", "plausible_extrusion: X after 100 that counts as moving, not a blob (path 1e-4)", 100.01, 100.0)
        .find(r, |v| swap(END, &format!("G1 X{v} E8 F300\nM104 S0\nM140 S0\n")), check_ok(names::PLAUSIBLE_EXTRUSION));
    // The small file's last move ends at X 100. Two fat moves of this length decide the median if they count.
    Limit::new("width_min_path", "plausible_extrusion: X after 100 where a move is still too short to judge its width (1 mm)", 100.5, 103.0)
        .find(r, |v| swap(END, &format!("G1 X{v} E4\nG1 X100 E4\nG1 X{v} E4\nM104 S0\nM140 S0\n")), says(names::PLAUSIBLE_EXTRUSION, "over-extrude"));
    let third = |e: f64| swap(END, &format!(";LAYER_CHANGE\nM106 S255\nG1 Z0.6\nG1 X120 E{e}\nM104 S0\nM140 S0\n"));
    Limit::new("extrudes", "the largest E that is not extrusion (1e-9)", 1e-10, 1e-8).find(r, third, layers_are(2));
    Limit::new("retracts", "the smallest E that is not a retraction (-1e-9)", -1e-10, -1e-8).find(
        r,
        |v| swap(END, &format!("G1 E{v}\nM104 S0\nM140 S0\n")),
        says(names::PLAUSIBLE_EXTRUSION, "retractions"),
    );
    r.gcode("extrusion_no_width_facts", &swap("G1 X120 Y100 E0.7", "G1 X100.5 Y100 E0.02").replace("G1 X100 Y100 E0.7", "G1 X100 Y100 E0.02"), &p, "PLA");
    r.gcode("extrusion_every_problem", &swap(END, "G1 E-20\nG1 E30\nG1 X300 E90\nG1 X0 E90\nM104 S0\nM140 S0\n"), &p, "PLA");

    // Only the first 500000 widths are kept. With half of them wide, the 500000th decides the median.
    let head = "G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\n;HEIGHT:0.2\nG1 Z0.2 F1200\n";
    let (thin, wide) = ("G1 X120 E0.7 F3000\nG1 X100 E0.7\n", "G1 X120 E2\nG1 X100 E2\n");
    for (id, parts) in [
        ("widths_cap_500000th_is_normal", vec![Part::Text(head.into(), 1), Part::Text(thin.into(), 125_000), Part::Text(wide.into(), 124_999), Part::Text("G1 X120 E2\nG1 X100 E0.7\n".into(), 1), Part::Text(END.into(), 1)]),
        ("widths_cap_500001st_ignored", vec![Part::Text(head.into(), 1), Part::Text(thin.into(), 125_000), Part::Text(wide.into(), 125_000), Part::Text("G1 X120 E0.7\n".into(), 1), Part::Text(END.into(), 1)]),
    ] {
        let x = r.gcode_full(id, Some(&parts), &assemble(&parts), &p, "PLA", Want::Report);
        let ok = x.checks.iter().any(|c| c.name == names::PLAUSIBLE_EXTRUSION && c.ok);
        assert_eq!(ok, id.ends_with("normal"), "{id}: {:?}", x.checks);
    }
    r.thresholds.push(json!({"limit": "plausible_extrusion: line widths kept for the median", "last_counted": 500_000, "first_ignored": 500_001, "cases": ["widths_cap_500000th_is_normal", "widths_cap_500001st_ignored"]}).to_string());
}

fn other(r: &mut Recorder) {
    let p = cc2();
    for (id, s) in [("plus_zero", "0"), ("minus_zero", "-0"), ("tiny", "0.000001"), ("negative", "-1")] {
        r.gcode(&format!("off_target_{id}"), &swap(END, &format!("M104 S{s}\nM140 S{s}\n")), &p, "PLA");
    }
    r.gcode("off_on_the_last_extrusion_line", &swap(END, "M104 S0\nM140 S0\nG1 X120 E0.7\n"), &p, "PLA");
    let grams = |d: f64| format!("; filament used [mm] = 1000\n; filament_diameter = {d}\n{}", small());
    let default = analyze(&format!("; filament used [mm] = 1000\n{}", small()), &p, "PLA").filament_g;
    let used = move |g: &str, p: &PrinterProfile, m: &str| analyze(g, p, m).filament_g != default;
    Limit::new("diameter_low", "report: smallest filament_diameter believed (1.0)", 1.5, 0.5).find(r, grams, used);
    Limit::new("diameter_high", "report: largest filament_diameter believed (3.5)", 2.85, 4.0).find(r, grams, used);
    for (id, m) in [("rounds_half_up", "; estimated printing time (normal mode) = 2.5s\n"), ("rounds_down", "; estimated printing time (normal mode) = 2.4999999s\n")] {
        r.gcode(&format!("time_{id}"), &format!("{m}{}", small()), &p, "PLA");
    }
    r.gcode("report_overflows", &format!("; estimated printing time (normal mode) = 99999999999d\n; filament used [mm] = 1{z}\n; filament used [g] = 1{z}\n; layer_height = 1{z}\n{}", small(), z = "0".repeat(60)), &p, "PLA");
}

fn previews(r: &mut Recorder) {
    let pts = |g: &str| preview::parse_gcode_layers(g)[0].paths[0].pts.len();
    let head = "M83\n;LAYER_CHANGE\nG1 Z0.2\n;TYPE:Outer wall\n";
    Limit::new("preview_gap", "preview: smallest X step from the kept point that is kept (0.3 mm)", 1.0, 0.1)
        .find(r, |v| format!("{head}G1 X{v} E1\nG1 X5 E1\n"), move |g, _, _| pts(g) == 3);
    Limit::new("preview_moves", "preview: largest X change that is not a movement (1e-9)", 0.0, 1e-6)
        .find(r, |v| format!("{head}G1 X{v} E1\n"), |g, _, _| preview::parse_gcode_layers(g).is_empty() || preview::parse_gcode_layers(g)[0].paths.is_empty());
    Limit::new("preview_extrudes", "preview: largest E that draws travel, not extrusion (0)", -1.0, 1.0)
        .find(r, |v| format!("{head}G1 X5 E1\nG1 X9 E{v}\n"), |g, _, _| preview::parse_gcode_layers(g)[0].paths.iter().any(|p| p.t == PathType::Travel));
    Limit::new("preview_same_z", "preview without layer comments: Z difference that is the same layer (< 1e-6)", 0.2, 0.21)
        .find(r, |v| format!("M83\nG1 Z0.2\nG1 X5 E1\nG1 Z{v}\nG1 X9 E1\n"), |g, _, _| preview::parse_gcode_layers(g).len() == 1);
}

fn pages(r: &mut Recorder) {
    let size = |g: &str| -> usize {
        preview::gcode_pages(g)
            .iter()
            .flat_map(|p| p["layers"].as_array().expect("layers").clone())
            .map(|l: Value| serde_json::to_string(&l).expect("json").len() + 1)
            .sum()
    };
    let block = format!("M83\n;LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1\n{}G1 X2 Y2 E1\n", "G1 X10 Y10\nG1 X1 Y1\n".repeat(60));
    let fillers = (1..200)
        .take_while(|&n| size(&block.repeat(n)) < 178_500)
        .last()
        .expect("fillers");
    // The last layer: travels whose coordinates are written one byte longer where needed.
    let tail = |k: usize, longer: usize, fx: usize, fy: usize| {
        let mut left = longer;
        let mut s = String::from("M83\n;LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1\nG1 X2 Y2 E1\n");
        for i in 0..k {
            let mut coord = |d: u32| {
                if left > 0 {
                    left -= 1;
                    10 + d
                } else {
                    d
                }
            };
            let d = if i % 2 == 0 { 3 } else { 4 };
            let (x, y) = (coord(d), coord(d));
            writeln!(s, "G1 X{x} Y{y}").unwrap();
        }
        let n = ["5", "15", "105", "105.25"];
        writeln!(s, "G1 X{} Y{}", n[fx], n[fy]).unwrap();
        s
    };
    let find = |target: usize| -> Vec<Part> {
        let base = size(&block.repeat(fillers));
        for k in 0..200 {
            let parts = |longer, fx, fy| vec![Part::Text(block.clone(), fillers), Part::Text(tail(k, longer, fx, fy), 1)];
            let s = size(&String::from_utf8(assemble(&parts(0, 0, 0))).unwrap());
            assert!(s > base);
            if s > target {
                break;
            }
            let delta = target - s;
            let longer = delta.saturating_sub(6).div_ceil(2);
            if longer > 2 * k {
                continue;
            }
            let rest = delta - 2 * longer;
            let p = parts(longer, rest.min(3), rest - rest.min(3));
            if size(&String::from_utf8(assemble(&p)).unwrap()) == target {
                return p;
            }
        }
        panic!("no file of {target} bytes of layers, base {base}");
    };
    let mut ids = Vec::new();
    for (target, pages) in [(180_000, 1), (180_001, 2)] {
        let parts = find(target);
        let bytes = assemble(&parts);
        assert_eq!(preview::gcode_pages(std::str::from_utf8(&bytes).unwrap()).len(), pages, "{target}");
        let id = format!("page_budget_{target}");
        r.gcode_full(&id, Some(&parts), &bytes, &cc2(), "PLA", Want::Pages);
        ids.push(id);
    }
    r.thresholds.push(json!({"limit": "preview: sum of (layer JSON bytes + 1) on one page", "last_accepted": 180_000, "first_on_next_page": 180_001, "cases": ids}).to_string());
    // A layer bigger than the budget goes alone.
    let small_layer = "M83\n;LAYER_CHANGE\n;Z:0.2\nG1 X1 Y1\nG1 X2 Y2 E1\n";
    let parts = vec![
        Part::Text(small_layer.into(), 1),
        Part::Text(";LAYER_CHANGE\n;Z:0.4\nG1 X1 Y1\nG1 X2 Y2 E1\n".into(), 1),
        Part::Text("G1 X100 Y100\nG1 X1 Y1\n".into(), 3000),
        Part::Text(small_layer.into(), 1),
    ];
    r.gcode_full("page_oversized_layer_alone", Some(&parts), &assemble(&parts), &cc2(), "PLA", Want::Pages);
    let first_huge = parts[1..].to_vec();
    r.gcode_full("page_oversized_first_layer", Some(&first_huge), &assemble(&first_huge), &cc2(), "PLA", Want::Pages);
}
