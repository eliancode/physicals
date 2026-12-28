//! Every input of `tests/analyze.rs` and `tests/preview.rs`, built the way the tests build it.

use super::*;

fn without_layer(text: &str, n: usize) -> String {
    let marker = ";LAYER_CHANGE\n";
    let mut parts: Vec<&str> = text.split(marker).collect();
    let mut cut = parts.remove(n + 1);
    if let Some(i) = cut.find(";TYPE:Custom") {
        cut = &cut[i..];
        let mut out = parts.join(marker);
        out.push_str(cut);
        return out;
    }
    parts.join(marker)
}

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

pub fn all(r: &mut Recorder) {
    let p = cc2();
    r.gcode_full("test_cube", None, GOOD.as_bytes(), &p, "PLA", Want::FullPreview);
    r.gcode_full("test_vase", None, VASE.as_bytes(), &p, "PLA", Want::FullPreview);
    let mut t = |id: &str, text: &str, p: &PrinterProfile, m: &str| {
        r.gcode(&format!("test_{id}"), text, p, m);
    };
    t("empty", "", &p, "PLA");
    t("heat_only", "G28\nM104 S200\nM109 S200\n", &p, "PLA");
    t("off_bed_x", &GOOD.replace("X138.000", "X300.000"), &p, "PLA");
    t("off_bed_y", &GOOD.replace("Y118.000", "Y-20.000"), &p, "PLA");
    t("small_bed", GOOD, &PrinterProfile { bed_mm: [100.0, 100.0, 256.0], ..cc2() }, "PLA");
    t("low_gantry", GOOD, &PrinterProfile { bed_mm: [256.0, 256.0, 3.0], ..cc2() }, "PLA");
    t("no_g28", &GOOD.replace("G28\n", ""), &p, "PLA");
    t("g28_late", &GOOD.replace("G28\n", "").replace("M6211 A1", "G28\nM6211 A1"), &p, "PLA");
    t("g28_too_late", &GOOD.replace("G28\n", "").replace("G92 E0\nSET_PRINT", "G92 E0\nG28\nSET_PRINT"), &p, "PLA");
    t("start_macro", &GOOD.replace("G28\n", "PRINT_START BED=60 EXTRUDER=210\n"), &p, "PLA");
    t("first_high", &GOOD.replacen("G1 Z0.2 F1200", "G1 Z0.5 F1200", 1), &p, "PLA");
    t("first_fast", &GOOD.replace("G1 F3000\n", "G1 F9000\n"), &p, "PLA");
    t("first_scrape", &GOOD.replacen("G1 Z0.2 F1200", "G1 Z0.02 F1200", 1), &p, "PLA");
    t("nozzle_cold", &GOOD.replace("S210", "S170"), &p, "PLA");
    t("nozzle_hot", &GOOD.replace("S210", "S290"), &p, "PLA");
    t("nozzle_spike", &GOOD.replace("M106 S255\n", "M106 S255\nM104 S290\n"), &p, "PLA");
    let none = GOOD
        .replace("M109 S210", "; none")
        .replace("M6211 A1 L200 T0 Q210 R210 S210", "T0")
        .replace("M104 S140\n", "");
    t("no_nozzle_temp", &none, &p, "PLA");
    t("bed_hot", &GOOD.replace("S60", "S110"), &p, "PLA");
    t("bed_none", &GOOD.replace("M140 S60\n", "").replace("M190 S60 A\n", ""), &p, "PLA");
    t("bed_cool_side", &GOOD.replace("S60", "S35"), &p, "PLA");
    t("no_nozzle_wait", &GOOD.replace("M109 S210", "M104 S210"), &p, "PLA");
    t("no_bed_wait", &GOOD.replace("M190 S60 A", "M140 S60"), &p, "PLA");
    let no_fan = GOOD.replace("M106 S255\n", "");
    t("no_fan", &no_fan, &p, "PLA");
    let late = no_fan.replacen(";AFTER_LAYER_CHANGE\n;4.0\n", ";AFTER_LAYER_CHANGE\n;4.0\nM106 S255\n", 1);
    t("fan_late", &late, &p, "PLA");
    t("abs_no_fan", &no_fan.replace("S210", "S250").replace("S60", "S100"), &p, "ABS");
    let abs_text = GOOD.replace("S210", "S250").replace("S60", "S100");
    t("abs_full_fan", &abs_text, &p, "ABS");
    t("skipped_layer", &without_layer(GOOD, 9), &p, "PLA");
    t("last_layer_cut", &without_layer(GOOD, 19), &p, "PLA");
    t("vase_not_spiral", &VASE.replace("; spiral_mode = 1", "; spiral_mode = 0"), &p, "PLA");
    t("vase_spiral_vase_key", &VASE.replace("; spiral_mode = 1", "; spiral_vase = 1"), &p, "PLA");
    t("vase_missing_turn", &without_layer(VASE, 9), &p, "PLA");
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
    t("vase_jump", &format!("{below}{}", lifted.join("\n")), &p, "PLA");
    t("goes_down", &GOOD.replace("G1 Z2.0 F1200\nG1 E.8", "G1 Z0.4 F1200\nG1 E.8"), &p, "PLA");
    t("thin_lines", &scale_extrusion(GOOD, 0.3), &p, "PLA");
    t("fat_lines", &scale_extrusion(GOOD, 4.0), &p, "PLA");
    t("giant_retract", &GOOD.replacen("G1 E-.8 F1800", "G1 E-40 F1800", 1), &p, "PLA");
    t("blob", &GOOD.replacen(";TYPE:Inner wall\n", ";TYPE:Inner wall\nG1 E25 F300\n", 1), &p, "PLA");
    t("bed_left_on", &GOOD.replace("M140 S0 ;Turn-off bed\n", ""), &p, "PLA");
    t("nozzle_left_on", &GOOD.replace("M104 S0\n", ""), &p, "PLA");
    t("both_left_on", &GOOD.replace("M104 S0\n", "").replace("M140 S0 ;Turn-off bed\n", ""), &p, "PLA");
    let before = GOOD
        .replace("M104 S0\n", "")
        .replace("M106 S0\nBED_MESH", "M104 S0\nM104 S140\nM106 S0\nBED_MESH");
    t("off_before_print", &before, &p, "PLA");
    let petg = GOOD.replace("S210", "S250").replace("S60", "S75");
    t("petg_as_pla", &petg, &p, "PLA");
    t("petg", &petg, &p, "petg");
    t("pla_as_abs", GOOD, &p, "ABS");
    t("unknown_material", GOOD, &p, "unobtanium");
    t("pla_plus", GOOD, &p, "pla+");
    t("pla_silk", GOOD, &p, "PLA-silk");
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
    t("no_slicer_comments", &bare, &p, "PLA");
    let arc = "G28\nM190 S60\nM109 S210\nM83\nM106 S255\n;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F30000\n\
        G3 X100 Y100 I10 J0 E5 F3000\nM104 S0\nM140 S0\n";
    t("full_circle", arc, &p, "PLA");
    t("half_circle", &arc.replace("G3 X100 Y100 I10 J0", "G2 X120 Y100 I10 J0"), &p, "PLA");
    let resets = "G28\nM190 S60\nM109 S210\nM82\nG92 E0\n;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X10 Y10 F9000\n\
        G1 X20 Y10 E0.5\nG1 X30 Y10 E1.0\nG92 E0\nG1 X40 Y10 E0.5\nG1 E-0.8\n";
    t("absolute_e_resets", resets, &p, "PLA");
    t("aux_fan_off", &GOOD.replace("M106 S255\n", "M106 S255\nM107 P2\nM107 P3\n"), &p, "PLA");
    t("non_finite", &GOOD.replace("M106 S255\n", "M106 S255\nM104 SNaN\nG1 XNaN Yinf\n"), &p, "PLA");
    let mac = "M140 S0\nM104 S0\nSTART_PRINT EXTRUDER_TEMP=220 BED_TEMP=55\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nTURN_OFF_HEATERS\n";
    t("start_print_temps", mac, &p, "PLA");
    t("start_print_hot", &mac.replace("EXTRUDER_TEMP=220", "EXTRUDER_TEMP=275"), &p, "PLA");
    let g9111 = "G9111 bedTemp=55 extruderTemp=215\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nM140 S0\nM104 S0\n";
    t("g9111", g9111, &p, "PLA");
    let bambu = "G28 X\nM140 S65\nM109 S220\nM83\nG1 E10 F200\nM190 S65\nG28\nM109 S220\nM106 P1 S255\n\
        ; CHANGE_LAYER\nG1 Z0.2 F1200\nG1 X100 Y100 F18000\n\
        G1 X120 Y100 E0.66 F3000\nG1 X120 Y120 E0.66\nM140 S0\nM104 S0\n";
    t("bambu", bambu, &p, "PLA");
    t("bambu_no_bed_wait", &bambu.replace("M190 S65\n", ""), &p, "PLA");
    let ff = "M190 S55\nM109 S220\nG90\nM83\nM106 S255\n\
        ;LAYER_CHANGE\n;Z:0.2\nG1 Z0.2 F1200\nG1 X-10 Y-10 F18000\n\
        G1 X10 Y-10 E0.66 F3000\nG1 X10 Y10 E0.66\nM104 S0\n";
    for family in ["flashforge-ad5m", "flashforge-ad5m-pro", "flashforge-ad5x", "flashforge-ad3", "Flashforge-AD5M"] {
        t(&format!("wrap_{family}"), ff, &ad5m(family), "PLA");
        t(&format!("wrap_{family}_bed_off"), &format!("{ff}M140 S0\n"), &ad5m(family), "PLA");
        t(&format!("wrap_{family}_nozzle_on"), &ff.replace("M104 S0\n", ""), &ad5m(family), "PLA");
        t(&format!("wrap_{family}_nozzle_on_bed_off"), &ff.replace("M104 S0\n", "M140 S0\n"), &ad5m(family), "PLA");
        t(&format!("wrap_{family}_homed"), &format!("G28\n{ff}"), &ad5m(family), "PLA");
    }
    t("wrap_off_bed", &ff.replace("X10 Y10", "X120 Y10"), &ad5m("flashforge-ad5m"), "PLA");

    // tests/preview.rs
    t("preview_relative", ";TYPE:Outer wall\nG90\nM83\nG1 Z0.2 F1200\nG1 X0 Y0 F6000\nG1 X10 Y0 E1\nG1 X20 Y0 E1\nG1 X20 Y20 E1\nG1 X50 Y50\n", &p, "PLA");
    t("preview_absolute", ";TYPE:Outer wall\nG90\nM82\nG92 E0\nG1 Z0.2 F1200\nG1 X0 Y0 F6000\nG1 X10 Y0 E1\nG1 X20 Y0 E2\nG1 X20 Y20 E3\nG1 X50 Y50\n", &p, "PLA");
    t("preview_g92", ";TYPE:Sparse infill\nM82\nG92 E0\nG1 Z0.2\nG1 X10 E5\nG92 E0\nG1 X20 E1\n", &p, "PLA");
    t("preview_decimate", ";TYPE:Outer wall\nM83\nG1 Z0.2\nG1 X0 Y0 F6000\nG1 X0.1 Y0 E0.1\nG1 X0.2 Y0 E0.1\nG1 X0.4 Y0 E0.1\nG1 X0.5 Y0 E0.1\nG1 X1.23456 Y0 E0.1\n", &p, "PLA");
    t("preview_from_z", "G90\nM83\nG1 Z0.2\nG1 X10 E1\nG1 Z0.4\nG1 X20 E1\nG1 X30 E1\n", &p, "PLA");
    t("preview_bom", "\u{FEFF}g90\nm83\nü_unknown\ng1 Z0.2\ng1 X10 Y0 E1\n", &p, "PLA");

    let mut big = String::from(";TYPE:Custom\nG28\nM83\nG92 E0\n");
    let mut e = 0.0;
    // Fewer and shorter layers than the test's 40 x 1500, still several pages.
    for l in 0..8 {
        let z = 0.2 * (l + 1) as f64;
        write!(big, ";LAYER_CHANGE\n;Z:{z:.1}\n;TYPE:Outer wall\nG1 Z{z:.1} F1200\nG1 X1.000 Y1.000 F30000\n").unwrap();
        for i in 0..1500 {
            let x = if i % 2 == 0 { 200.0 } else { 1.0 } + (i as f64) * 0.0001;
            let y = 1.0 + (i as f64) * 0.13;
            e += 0.05;
            writeln!(big, "G1 X{x:.3} Y{y:.3} E{e:.5}").unwrap();
        }
    }
    big.push_str(";EXECUTABLE_BLOCK_END\n");
    r.gcode_full("test_big_pages", None, big.as_bytes(), &p, "PLA", Want::All);

    stl(r);
}

fn cube_triangles() -> Vec<[[f32; 3]; 3]> {
    let c = |i: usize| -> [f32; 3] {
        [(i & 1) as f32 * 20.0, ((i >> 1) & 1) as f32 * 20.0, ((i >> 2) & 1) as f32 * 20.0]
    };
    let idx = [
        [0, 2, 1], [1, 2, 3], [4, 5, 6], [5, 7, 6], [0, 1, 5], [0, 5, 4],
        [2, 6, 7], [2, 7, 3], [0, 4, 6], [0, 6, 2], [1, 3, 7], [1, 7, 5],
    ];
    idx.iter().map(|t| [c(t[0]), c(t[1]), c(t[2])]).collect()
}

fn record_of(t: &[[f32; 3]; 3]) -> Vec<u8> {
    let mut out = vec![0u8; 12];
    for v in t {
        for c in v {
            out.extend_from_slice(&c.to_le_bytes());
        }
    }
    out.extend_from_slice(&[0u8; 2]);
    out
}

fn header(name: &[u8], count: u32) -> Vec<u8> {
    let mut out = vec![0u8; 80];
    out[..name.len()].copy_from_slice(name);
    out.extend_from_slice(&count.to_le_bytes());
    out
}

fn binary(tris: &[[[f32; 3]; 3]], name: &[u8]) -> Vec<u8> {
    let mut out = header(name, tris.len() as u32);
    for t in tris {
        out.extend(record_of(t));
    }
    out
}

fn stl(r: &mut Recorder) {
    let tris = cube_triangles();
    let cube = binary(&tris, b"binary header");
    r.stl("stl_cube", None, &cube);
    r.stl("stl_solid_header_binary", None, &binary(&tris, b"solid exported by a CAD tool"));
    let mut ascii = String::from("solid cube\n");
    for t in &tris {
        ascii.push_str("  facet normal 0 0 0\n    outer loop\n");
        for v in t {
            writeln!(ascii, "      vertex {} {} {}", v[0], v[1], v[2]).unwrap();
        }
        ascii.push_str("    endloop\n  endfacet\n");
    }
    ascii.push_str("endsolid cube\n");
    r.stl("stl_ascii_cube", None, ascii.as_bytes());
    r.stl("stl_short", None, b"short");
    r.stl("stl_empty", None, b"");
    r.stl("stl_83_bytes", None, &[0u8; 83]);
    r.stl("stl_84_bytes_no_triangles", None, &[0u8; 84]);
    r.stl("stl_truncated", None, &cube[..cube.len() - 3]);
    let mut long = cube.clone();
    long.push(0);
    r.stl("stl_one_byte_long", None, &long);
    r.stl("stl_count_huge", None, &header(b"x", u32::MAX));
    let ascii_cases: [(&str, &[u8]); 14] = [
        ("ends_in_vertex", b"solid x\n vertex 1 2\nendsolid\n"),
        ("truly_ends_in_vertex", b"solid ---------------------------------------------------------------------------------\n vertex 1 2"),
        ("two_vertices", b"solid x\nvertex 1 2 3\nvertex 4 5 6\nendsolid ------------------------------------------\n"),
        ("no_vertex", b"solid nothing at all, padded to be longer than a binary header ----------------------------\n"),
        ("nan", b"solid x\nvertex nan 0 0\nvertex 1 0 0\nvertex 0 1 0\nendsolid ------------------------------\n"),
        ("inf", b"solid x\nvertex 0 inf 0\nvertex 1 0 0\nvertex 0 1 0\nendsolid ------------------------------\n"),
        ("overflow", b"solid x\nvertex 0 0 1e999\nvertex 1 0 0\nvertex 0 1 0\nendsolid ---------------------------\n"),
        ("quote_in_number", b"solid x\nvertex 0 0 \"a\\b\"\nvertex 1 0 0\nvertex 0 1 0\nendsolid ----------------------\n"),
        ("unicode_bad", "solid x\nvertex 0 0 ü\u{7f}\u{a0}\u{301}\nvertex 1 0 0\nvertex 0 1 0\nendsolid ---------------\n".as_bytes()),
        ("not_utf8", b"solid \xff\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nendsolid ------------------------------\n"),
        ("number_forms", b"solid x\r\nvertex +1 .5 5.\r\nvertex 1e1 -2.5E-1 -0.0\r\nvertex 0.005 -0.005 0.0149999\r\nendsolid ----\r\n"),
        ("uppercase_vertex_ignored", b"solid x\nVERTEX 1 2 3\nendsolid ------------------------------------------------------\n"),
        ("vertical_tab_is_not_space", b"solid x\nvertex\x0b1 2 3\nendsolid ----------------------------------------------------\n"),
        ("no_solid_prefix", b" solid x\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nendsolid -----------------------------\n"),
    ];
    for (id, b) in ascii_cases {
        let mut b = b.to_vec();
        // Under 84 bytes the header is missed before the text is read; one test input is left that way.
        if id != "ends_in_vertex" {
            b.resize(b.len().max(100), b' ');
        }
        r.stl(&format!("stl_ascii_{id}"), None, &b);
    }
    for (id, v) in [("nan", f32::NAN), ("inf", f32::INFINITY), ("neg_inf", f32::NEG_INFINITY)] {
        let mut t = tris.clone();
        t[3][2][1] = v;
        r.stl(&format!("stl_binary_{id}"), None, &binary(&t, b""));
    }
    let mut nan_normal = cube.clone();
    nan_normal[84..88].copy_from_slice(&f32::NAN.to_le_bytes());
    r.stl("stl_binary_nan_normal_ignored", None, &nan_normal);
    let odd = [[[0.005f32, -0.005, -0.0], [0.125, -0.125, 1.0 / 3.0], [3.4e38, -3.4e38, 1e-45]]];
    r.stl("stl_binary_rounding_and_extremes", None, &binary(&odd, b""));
    for n in [2500u32, 2501, 5000, 20_000] {
        let parts = [Part::Bytes(header(b"", n), 1), Part::Bytes(record_of(&tris[0]), n as usize)];
        r.stl(&format!("stl_{n}_triangles"), Some(&parts), &assemble(&parts));
    }
    r.thresholds.push(
        json!({"limit": "triangles on one STL page", "last_on_one_page": 2500, "first_on_two_pages": 2501,
            "cases": ["stl_2500_triangles", "stl_2501_triangles"]})
        .to_string(),
    );
    r.thresholds.push(
        json!({"limit": "STL header bytes", "last_refused": 83, "first_accepted": 84,
            "cases": ["stl_83_bytes", "stl_84_bytes_no_triangles"]})
        .to_string(),
    );
}
