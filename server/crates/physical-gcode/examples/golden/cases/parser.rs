//! One input per branch of the parser.

use super::*;

pub fn all(r: &mut Recorder) {
    let p = cc2();
    let s = small();
    let mut t = |id: &str, text: &str| {
        r.gcode(&format!("parse_{id}"), text, &p, "PLA");
    };
    t("small_good", &s);
    t("crlf", &s.replace('\n', "\r\n"));
    t("cr_only", &s.replace('\n', "\r"));
    t("no_trailing_newline", s.trim_end());
    t("trailing_cr_no_newline", &format!("{}\r", s.trim_end()));
    t("blank_and_space_lines", &s.replace('\n', "\n\n   \t\n"));
    t("indented", &s.lines().map(|l| format!("  \t{l}  \n")).collect::<String>());
    t("lowercase", &s.lines().map(|l| if l.starts_with(';') { format!("{l}\n") } else { format!("{}\n", l.to_ascii_lowercase()) }).collect::<String>());
    t("inline_comments", &s.lines().map(|l| if l.starts_with(';') { format!("{l}\n") } else { format!("{l} ; note ; more\n") }).collect::<String>());
    t("paren_comment", &swap("G28\n", "G28 (home)\nG1 (x) X5\n"));
    let numbered: String = s
        .lines()
        .enumerate()
        .map(|(i, l)| if l.starts_with(';') { format!("{l}\n") } else { format!("N{i} {l}*57\n") })
        .collect();
    t("line_numbers_and_checksums", &numbered);
    t("checksum_on_word", &swap("G1 X120 Y100 E0.7 F3000", "G1 X120 Y100 E0.7 F3000*12"));
    t("checksum_on_command", &swap("G28\n", "G28*18\n"));
    t("no_spaces", &swap("G1 X120 Y100 E0.7 F3000", "G1X120Y100E0.7F3000"));
    t("g00_g01_not_recognised", &s.replace("G1 ", "G01 "));
    t("g1_point_0", &s.replace("G1 ", "G1.0 "));
    t("g0_extrudes", &s.replace("G1 X", "G0 X"));
    // Moves the analysis does not see, although firmware would run them: 700 mm off the bed, and it passes.
    for (i, hidden) in ["G01 X999 Y100 E5", "G1X999Y100E5", "N7 G1 X999 Y100 E5", "G1 X999*33 Y100 E5", "G1 X=999 E5"].iter().enumerate() {
        t(&format!("unseen_move_{i}"), &swap(END, &format!("{hidden}\n{END}")));
    }
    t("number_forms", &swap("G1 X120 Y100 E0.7 F3000", "G1 X+1.2e2 Y100. E.7 F3E3"));
    t("hex_and_commas", &swap("G1 X120 Y100 E0.7 F3000", "G1 X0x78 Y1,00 E0.7 F3000"));
    t("nan_tokens", &swap("G1 X120 Y100 E0.7 F3000", "G1 XNaN Y-inf Einfinity F+Inf\nG1 X120 Y100 E0.7 F3000\nM104 SNaN\nM109 SInfinity\nM140 S1e999\nM106 SNaN\nG92 XNaN"));
    t("duplicate_word", &swap("G1 X120 Y100 E0.7 F3000", "G1 X300 X120 Y100 E0.7 F3000"));
    t("bad_then_good_word", &swap("G1 X120 Y100 E0.7 F3000", "G1 Xabc X120 Y100 E0.7 F3000"));
    t("missing_value", &swap("G1 X120 Y100 E0.7 F3000", "G1 X Y E F\nG1 X120 Y100 E0.7 F3000\nM104 S\nM109\nM106 S"));
    t("zero_and_negative_feed", &swap("G1 X120 Y100 E0.7 F3000", "G1 X120 Y100 E0.7 F0\nG1 X130 F-100\nG1 X140 F6000"));
    t("unicode_spaces", &swap("G1 X120 Y100 E0.7 F3000", "G1\u{a0}X120\u{3000}Y100\u{2003}E0.7\u{b}F3000"));
    t("control_1c_not_space", &swap("G1 X120 Y100 E0.7 F3000", "G1\u{1c}X120 Y100 E0.7 F3000"));
    t("multibyte_words", &swap("G28\n", "G28 ü€ Ä=1 =\nü X1\nG1 ü5\n"));
    t("bom_first_line", &format!("\u{feff}{s}"));
    t("nul_bytes", &swap("G28\n", "\u{0}\nG28\u{0}\n"));
    t("relative_xyz", &swap("G1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000\n", "G91\nG1 X100 Y100 F6000\nG1 X20 E0.7 F3000\nG1 Z0 \nG90\nM83\n"));
    t("g90_resets_e_absolute", &swap("G1 X120 Y100 E0.7 F3000\n", "G90\nG1 X120 Y100 E0.7 F3000\nG1 X130 E1.4\n"));
    t("g91_sets_e_relative", &swap("M83\n", "M82\nG91\nG1 X1 E0.1\nG90\n"));
    t("g91_then_m82", &swap("G1 X120 Y100 E0.7 F3000\n", "G91\nM82\nG1 X20 E0.7\nG1 X-5 E1.4\nG90\nM83\n"));
    t("absolute_e_default", &s.replace("M83\n", ""));
    t("g92_all", &swap("G1 X120 Y100 E0.7 F3000\n", "G92\nG1 X120 Y100 E0.7 F3000\n"));
    t("g92_each_axis", &swap("G1 X120 Y100 E0.7 F3000\n", "M82\nG92 E5\nG92 X90\nG92 Y90\nG92 Z0.2\nG1 X120 E5.7 F3000\nM83\n"));
    t("g92_unparsable_means_all", &swap("G1 X120 Y100 E0.7 F3000\n", "G92 Q1 Xfoo\nG1 X120 Y100 E0.7 F3000\n"));
    t("unit_change_g20_ignored", &format!("G20\n{s}G21\n"));
    t("m104_r_word", &swap("M109 S210", "M109 R210"));
    t("s_beats_r", &swap("M109 S210", "M109 R100 S210"));
    t("klipper_heaters", &swap("M190 S60\nM109 S210\n", "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=60\nset_heater_temperature heater=EXTRUDER target=210\nM190 S60\nM109 S210\n"));
    t("klipper_off", &swap(END, "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0\nSET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0\n"));
    t("klipper_other_heater", &swap(END, "SET_HEATER_TEMPERATURE HEATER=chamber TARGET=0\nSET_HEATER_TEMPERATURE HEATER=extruder TARGET=nan\nSET_HEATER_TEMPERATURE TARGET=0\nSET_HEATER_TEMPERATURE HEATER=extruder\n"));
    t("klipper_macro_end", &swap(END, "PRINT_END\n"));
    t("end_print_macro_lower", &swap(END, "end_print_v2 X=1\n"));
    t("end_macro_before_print", &format!("PRINT_END\n{START}{SECOND}"));
    t("start_macro_after_print", &format!("{s}PRINT_START EXTRUDER=300 BED=100\n"));
    for (i, key) in ["EXTRUDER_TEMP", "EXTRUDER", "HOTEND", "NOZZLE_TEMP", "EXTRUDERTEMP", "extruder_temp"].iter().enumerate() {
        t(&format!("macro_nozzle_key_{i}"), &format!("START_PRINT {key}=210 BEDTEMP=60\nM83\n;LAYER_CHANGE\nG1 Z0.2\nG1 X120 E3 F3000\nTURN_OFF_HEATERS\n"));
    }
    t("macro_key_priority", "PRINT_START_X HOTEND=300 EXTRUDER=210 BED=60 BED_TEMP=50\nM83\n;LAYER_CHANGE\nG1 Z0.2\nG1 X20 E0.7 F3000\n");
    t("macro_bad_value", "PRINT_START EXTRUDER=hot EXTRUDER=999 HOTEND=210 BED=nan\nM83\n;LAYER_CHANGE\nG1 Z0.2\nG1 X20 E0.7 F3000\n");
    t("macro_no_temps", "PRINT_START\nM83\n;LAYER_CHANGE\nG1 Z0.2\nG1 X20 E0.7 F3000\n");
    t("turn_off_heaters", &swap(END, "TURN_OFF_HEATERS\n"));
    t("heaters_back_on", &swap(END, "M104 S0\nM140 S0\nM104 S200\n"));
    t("off_between_last_extrusions", &swap(SECOND, &format!("M104 S0\nM140 S0\n{SECOND}")));
    t("m106_variants", &swap("M106 S255\n", "M106\nM107\nM106 P0 S128\nM107 P1\nM106 P1 S999\nM106 P2 S0\nM106 P1.5 S0\nM107 P2\n"));
    t("m106_negative", &swap("M106 S255", "M106 S-5"));
    t("m106_bad_p", &swap("M106 S255", "M106 Pabc S255"));
    t("tool_changes", &swap(SECOND, &format!("T1\nM104 T1 S220\nM109 T1 S220\nT0\n{SECOND}T1\nM104 S210 T0\n")));
    t("prime_tower_custom", &swap(SECOND, &format!(";TYPE:Custom\nG1 X300 Y300 E5\n; FEATURE: Outer wall\nG1 X110 Y110 E0.5\n;TYPE: CUSTOM \nG1 X400 E3\n;TYPE:Prime tower\n{SECOND}")));
    t("feature_custom", &swap(SECOND, &format!("; FEATURE: Custom\nG1 X300 E5\n; FEATURE: Wall\n{SECOND}")));
    t("height_comment", &swap(";HEIGHT:0.2", ";HEIGHT: 0.1\n;HEIGHT:abc"));
    t("height_tiny", &swap(";HEIGHT:0.2", ";HEIGHT:0.001"));
    t("height_nan", &swap(";HEIGHT:0.2", ";HEIGHT:nan"));
    t("height_inf", &swap(";HEIGHT:0.2", ";HEIGHT:inf"));
    t("height_negative", &swap(";HEIGHT:0.2", ";HEIGHT:-1"));
    t("no_height", &s.replace(";HEIGHT:0.2\n", ""));
    t("no_markers", &s.replace(";LAYER_CHANGE\n", ""));
    t("no_markers_custom_purge", &format!("G28\nM190 S60\nM109 S210\nM83\n;TYPE:Custom\nG1 Z0.3\nG1 X50 E5\n;TYPE:Outer wall\n{}", swap("G28\nM190 S60\nM109 S210\nM83\n", "").replace(";LAYER_CHANGE\n", "")));
    t("spaced_marker_only", &s.replace(";LAYER_CHANGE", "; LAYER_CHANGE"));
    t("marker_substring_only", &s.replacen(";LAYER_CHANGE\n", ";LAYER_CHANGE_NOT\n", 2));
    t("marker_substring_then_marker", &swap(";LAYER_CHANGE\n", ";LAYER_CHANGE_NOT\n"));
    t("marker_after_code", &swap(";LAYER_CHANGE\n", "M117 hi ;LAYER_CHANGE\n"));
    t("empty_marker_layers", &swap(SECOND, &format!(";LAYER_CHANGE\n;LAYER_CHANGE\n{SECOND};LAYER_CHANGE\n")));
    t("same_z_twice_after_marker", &swap(";Z:0.4\n;HEIGHT:0.2\nM106 S255\nG1 Z0.4 F1200\n", ";Z:0.4\nM106 S255\n"));
    t("z_hop_extrude", &swap(END, "G1 Z0.6\nG1 Z0.4\nG1 X120 E0.7\nM104 S0\nM140 S0\n"));
    t("z_move_while_extruding", &swap(END, "G1 X120 Z0.6 E0.7\nM104 S0\nM140 S0\n"));
    t("arc_cw_ccw", &swap(END, "G2 X120 Y100 I10 J0 E1.1\nG3 X100 Y100 I-10 J0 E1.1\nM104 S0\nM140 S0\n"));
    t("arc_no_ij", &swap(END, "G2 X120 Y110 R10 E0.7\nM104 S0\nM140 S0\n"));
    t("arc_only_j", &swap(END, "G3 X100 Y120 J10 E1.1\nM104 S0\nM140 S0\n"));
    t("arc_relative", &swap(END, "G91\nG2 X10 Y10 I10 J0 E0.6\nG90\nM83\nM104 S0\nM140 S0\n"));
    t("arc_travel", &swap(END, "G2 X100 Y100 I50 J0\nM104 S0\nM140 S0\n"));
    t("arc_full_circle_no_xy", &swap(END, "G2 I5 J5 E1\nM104 S0\nM140 S0\n"));
    t("arc_tiny_move", &swap(END, "G3 X100.0000001 Y100 I5 J0 E1\nM104 S0\nM140 S0\n"));
    t("arc_bad_radius", &swap(END, "G3 X120 Y120 I3 J0 E1\nM104 S0\nM140 S0\n"));
    t("arc_huge", &swap(END, "G2 X120 Y100 I1e300 J1e300 E1\nM104 S0\nM140 S0\n"));
    t("huge_coordinates", &swap("G1 X120 Y100 E0.7", "G1 X1e308 Y-1e308 E0.7"));
    t("huge_relative_overflow", &swap(END, "G91\nG1 X1e308 E1\nG1 X1e308 E1\nG1 X-1e308 E1\nG1 Z1e308 E1\nG1 Z1e308 X1 E1\n"));
    t("huge_e", &swap("E0.7 F3000", "E1e300 F3000"));
    t("huge_temps", &swap("M109 S210", "M109 S1e300"));
    t("negative_temps", &swap("M109 S210", "M109 S-210"));
    t("retract_and_unretract", &swap(END, "G1 E-0.8 F1800\nG1 X10\nG1 E0.8\nG1 E-0.000000001\nG1 E0.000000001\nM104 S0\nM140 S0\n"));
    t("travel_only", "G28\n;LAYER_CHANGE\nG1 Z0.2\nG1 X10 Y10\n");
    t("purge_only", &format!("G28\nM83\nG1 E10 F200\n{END}"));
    t("stationary_in_part_only", &swap("G1 X120 Y100 E0.7 F3000\n", "G1 E3 F300\n"));
    let settings = [
        ("eq_and_colon", "; estimated printing time (normal mode) = 1d 2h 3m 4s\n; filament used [mm] = 1234.5\n; filament used [g] = 3.5\n; layer_height = 0.25\n; filament_diameter = 2.85\n"),
        ("orca_header", "; model printing time: 3m 40s; total estimated time: 4m 12s\n; total filament length [mm] : 369.06\n; total filament weight [g] : 1.11\n; filament_diameter: 1.75\n"),
        ("time_first_wins", "; estimated printing time (normal mode) = 1m\n; estimated printing time (normal mode) = 2m\n"),
        ("total_time_overrides", "; estimated printing time (normal mode) = 1m\n; x; total estimated time: 2m; more 9h\n"),
        ("header_then_summary", "; model printing time: 1m; total estimated time: 2m\n; estimated printing time (normal mode) = 3m\n"),
        ("bad_total_keeps", "; estimated printing time (normal mode) = 1m\n; y; total estimated time: soon\n"),
        ("last_value_wins", "; filament used [mm] = 100\n; filament used [mm] = 200\n; layer_height = 0.1\n; layer_height = 0.3\n"),
        ("later_bad_value_clears", "; filament used [mm] = 100\n; filament used [mm] = 1.2.3\n; filament used [g] = 4\n; filament used [g] = x\n; layer_height = 0.1\n; layer_height = .\n"),
        ("list_values", "; filament used [mm] = 100.5, 200\n; filament used [g] = 2.5,1\n; filament_diameter = 1.75;1.75\n; filament_diameter: 1.75,2.85\n"),
        ("zero_and_negative_totals", "; filament used [mm] = 0\n; filament used [g] = -1\n; layer_height = -0.2\n"),
        ("negative_total_mm", "; filament used [mm] = -5\n"),
        ("duration_odd", "; estimated printing time (normal mode) = about 1.5h , 2 m x 30s 7\n"),
        ("duration_split_number", "; estimated printing time (normal mode) = 1 0m 3x4s 1..2h\n"),
        ("duration_huge", "; estimated printing time (normal mode) = 999999999999d\n"),
        ("duration_half", "; estimated printing time (normal mode) = 2.5s\n"),
        ("duration_zero", "; estimated printing time (normal mode) = 0s\n"),
        ("duration_none", "; estimated printing time (normal mode) = unknown\n"),
        ("eq_takes_precedence", "; note: filament used [mm] = 5\n; layer_height:0.3 = 1\n"),
        ("layer_height_huge", "; layer_height = 999999999999999999999999999999999999999999\n"),
    ];
    for (id, c) in settings {
        t(&format!("meta_{id}"), &format!("{c}{s}"));
    }
    t("orca_blocks_and_thumbnail", &format!(
        "; HEADER_BLOCK_START\n; generated by OrcaSlicer 2.5.2\n; total layer number: 2\n; HEADER_BLOCK_END\n\n; THUMBNAIL_BLOCK_START\n; thumbnail begin 48x48 64\n; iVBORw0KGgoAAAANSUhEUgAAADAAAAAwCAYAAABXAvmHAAAA==\n; G1 X999 E5 ;LAYER = 1\n; thumbnail end\n; THUMBNAIL_BLOCK_END\n; EXECUTABLE_BLOCK_START\n{s}; EXECUTABLE_BLOCK_END\n\n; CONFIG_BLOCK_START\n; layer_height = 0.2\n; spiral_mode = 0\n; filament_type = PLA\n; change_filament_gcode = ;LAYER_CHANGE\\nG1 X999 E5\n; CONFIG_BLOCK_END\n"));
    t("moves_after_executable_end", &format!("{s};EXECUTABLE_BLOCK_END\nG1 X300 Y300 E5\n"));
    t("spiral_without_markers", &format!("; spiral_mode = 1\n{}", s.replace(";LAYER_CHANGE\n", "")));
    let spiral = format!("{START};LAYER_CHANGE\nM106 S255\nG1 X100 Z0.3 E0.7\nG1 X120 Z0.4 E0.7\n;LAYER_CHANGE\nG1 X100 Z0.5 E0.7\nG1 X120 Z0.6 E0.7\n{END}; spiral_mode = 1\n");
    t("spiral_two_turns", &spiral);
    t("spiral_indented_key", &spiral.replace("; spiral_mode = 1", "   ; spiral_mode = 1  "));
    t("spiral_key_no_space", &spiral.replace("; spiral_mode = 1", ";spiral_mode = 1"));
    t("spiral_dips", &spiral.replace("G1 X120 Z0.4 E0.7", "G1 X120 Z0.25 E0.7"));
    t("spiral_same_z_new_block", &spiral.replace("G1 X100 Z0.5 E0.7", "G1 X100 Z0.4 E0.7"));

    // Bytes that are not UTF-8: the server replaces them before this crate sees the text.
    let mut bad = |id: &str, from: &str, with: &[u8]| {
        let at = s.find(from).expect("present");
        let mut b = s.as_bytes()[..at].to_vec();
        b.extend_from_slice(with);
        b.extend_from_slice(&s.as_bytes()[at + from.len()..]);
        r.gcode_full(&format!("parse_bytes_{id}"), None, &b, &p, "PLA", Want::All);
    };
    bad("in_comment", "G28\n", b"G28 ; \xff\xfe caf\xe9\n");
    bad("in_word", "X120 Y100", b"X12\xff0 Y100");
    bad("as_command", "G28\n", b"\xc3\x28\nG28\n");
    bad("latin1_nbsp", "G28\n", b"G28\nG1\xa0X5\n");
    bad("truncated_at_end", "M140 S0\n", b"M140 S0\xe2\x82");
}
