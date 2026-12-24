//! One pass over the G-code: moves, temperatures, fans and the slicer's own summary comments.
//!
//! Handles what OrcaSlicer and PrusaSlicer write: G0/G1/G2/G3 (arcs by their I/J centre), G90/G91, M82/M83, G92,
//! M104/M109/M140/M190, M106/M107, Klipper's `SET_HEATER_TEMPERATURE`, `;LAYER_CHANGE`, `;Z:`, `;HEIGHT:` and
//! `;TYPE:`. Extrusion before the first layer, and in `;TYPE:Custom` blocks (the printer's start and end sequences:
//! the CC2 lays a purge line on a strip in front of the bed), counts as filament but not as the part.

use crate::materials::FILAMENT_DIAMETER_MM;

#[derive(Clone, Debug, Default)]
pub(crate) struct Layer {
    pub z: f64,
    pub path_mm: f64,
    pub filament_mm: f64,
    /// Highest part-fan speed (0..=1) while this layer extruded.
    pub fan_max: f64,
    /// Fastest extruding move in mm/s.
    pub max_feed: f64,
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Heat {
    /// Line number the command sits on (0-based), to tell "before" from "after" the print.
    pub line: usize,
    pub nozzle: bool,
    pub target: f64,
}

/// The state at one moment: what is set and what has been waited for.
#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct Thermal {
    pub nozzle_target: f64,
    pub bed_target: f64,
    /// Temperature of the last M109 / M190 (what was waited for).
    pub nozzle_waited: Option<f64>,
    pub bed_waited: Option<f64>,
    pub homed: bool,
    pub macro_start: bool,
}

#[derive(Clone, Debug, Default)]
pub(crate) struct Scan {
    pub layers: Vec<Layer>,
    /// Filament of the part after each layer marker, which is how printers count layers. By `layers` when the file has
    /// no markers.
    pub marked_filament_mm: Vec<f64>,
    /// Spiral vase only: the biggest climb between two moves inside one turn. 0 when every layer is flat.
    pub max_climb: f64,
    pub heat: Vec<Heat>,
    /// State when anything first extruded (purge line included).
    pub at_first_extrusion: Option<Thermal>,
    /// State when the first layer of the part started.
    pub at_first_layer: Option<Thermal>,
    /// Line of the first and last extrusion of the part.
    pub first_print_line: usize,
    pub last_print_line: usize,
    /// Bounds of the part's extrusion: min x, y, z, max x, y, z. Valid when `layers` is not empty.
    pub min: [f64; 3],
    pub max: [f64; 3],
    /// Filament pushed by the part, and by the start and end sequences (purge, prime).
    pub print_filament_mm: f64,
    pub prime_filament_mm: f64,
    /// Filament-per-length implied line widths of the part's extrusion moves longer than 1 mm.
    pub widths: Vec<f64>,
    pub max_retraction_mm: f64,
    pub retractions: u32,
    /// Longest extrusion of the part with no XY movement (a blob), in mm of filament.
    pub max_stationary_mm: f64,
    pub end_macro_after_print: bool,
    pub est_time_s: f64,
    pub meta: Meta,
}

/// What the slicer wrote about itself in comments.
#[derive(Clone, Debug, Default)]
pub(crate) struct Meta {
    pub time_s: Option<f64>,
    pub filament_mm: Option<f64>,
    pub filament_g: Option<f64>,
    pub layer_height: Option<f64>,
    pub filament_diameter: Option<f64>,
}

/// The value of a G-code word such as `X10.5` on the line, if the line has it.
fn word(args: &[&str], letter: u8) -> Option<f64> {
    args.iter().find_map(|w| {
        let b = w.as_bytes();
        (b.first()?.eq_ignore_ascii_case(&letter))
            .then(|| w[1..].parse::<f64>().ok().filter(|v| v.is_finite()))
            .flatten()
    })
}

/// `key=value` words (Klipper macros), case-insensitive keys.
fn kv<'a>(args: &[&'a str], key: &str) -> Option<&'a str> {
    args.iter().find_map(|w| {
        let (k, v) = w.split_once('=')?;
        k.eq_ignore_ascii_case(key).then_some(v)
    })
}

/// "1d 2h 3m 4s" to seconds.
pub(crate) fn parse_duration(text: &str) -> Option<f64> {
    let mut total = 0.0;
    let mut found = false;
    let mut num = String::new();
    for c in text.chars() {
        if c.is_ascii_digit() || c == '.' {
            num.push(c);
        } else if let Some(mult) = match c {
            'd' => Some(86400.0),
            'h' => Some(3600.0),
            'm' => Some(60.0),
            's' => Some(1.0),
            _ => None,
        } {
            if let Ok(v) = num.parse::<f64>() {
                total += v * mult;
                found = true;
            }
            num.clear();
        } else if !c.is_whitespace() {
            num.clear();
        }
    }
    found.then_some(total)
}

fn first_number(text: &str) -> Option<f64> {
    let t = text.trim();
    let end = t
        .find(|c: char| !(c.is_ascii_digit() || c == '.' || c == '-'))
        .unwrap_or(t.len());
    t[..end].parse().ok()
}

fn read_meta(comment: &str, meta: &mut Meta) {
    // "; key = value" (settings, summary) or "; key: value" (Orca's header block)
    let Some((key, value)) = comment
        .split_once(" = ")
        .or_else(|| comment.split_once(':'))
    else {
        return;
    };
    let (key, value) = (key.trim(), value.trim());
    match key {
        "estimated printing time (normal mode)" => {
            meta.time_s = meta.time_s.or(parse_duration(value))
        }
        "filament used [mm]" | "total filament length [mm]" => {
            meta.filament_mm = first_number(value)
        }
        "filament used [g]" | "total filament weight [g]" => meta.filament_g = first_number(value),
        "layer_height" => meta.layer_height = first_number(value),
        "filament_diameter" => meta.filament_diameter = first_number(value),
        _ => {
            // Orca's header: "model printing time: 3m 40s; total estimated time: 4m 12s"
            if let Some(i) = comment.find("total estimated time:") {
                let rest = &comment[i + "total estimated time:".len()..];
                meta.time_s =
                    parse_duration(rest.split(';').next().unwrap_or(rest)).or(meta.time_s);
            }
        }
    }
}

/// Length and extreme x/y of a G2/G3 arc from (x, y) to (nx, ny) about the centre at (x + i, y + j).
fn arc(x: f64, y: f64, nx: f64, ny: f64, i: f64, j: f64, clockwise: bool) -> (f64, [f64; 4]) {
    let (cx, cy) = (x + i, y + j);
    let r = i.hypot(j);
    let a0 = (y - cy).atan2(x - cx);
    let a1 = (ny - cy).atan2(nx - cx);
    let tau = std::f64::consts::TAU;
    let mut sweep = if clockwise { a0 - a1 } else { a1 - a0 };
    sweep = sweep.rem_euclid(tau);
    if sweep < 1e-9 && ((nx - x).abs() + (ny - y).abs()) < 1e-6 {
        sweep = tau; // a full circle
    }
    let steps = ((sweep / (tau / 72.0)).ceil() as usize).max(2);
    let (mut lo_x, mut lo_y, mut hi_x, mut hi_y) = (x.min(nx), y.min(ny), x.max(nx), y.max(ny));
    for s in 1..steps {
        let a = if clockwise {
            a0 - sweep * s as f64 / steps as f64
        } else {
            a0 + sweep * s as f64 / steps as f64
        };
        let (px, py) = (cx + r * a.cos(), cy + r * a.sin());
        lo_x = lo_x.min(px);
        hi_x = hi_x.max(px);
        lo_y = lo_y.min(py);
        hi_y = hi_y.max(py);
    }
    (r * sweep, [lo_x, lo_y, hi_x, hi_y])
}

pub(crate) fn scan(text: &str) -> Scan {
    let mut s = Scan {
        min: [f64::MAX; 3],
        max: [f64::MIN; 3],
        ..Default::default()
    };
    // With layer markers, everything before the first one is the start sequence. Without them (a slicer that
    // writes none), only `;TYPE:Custom` blocks are.
    let has_markers = text.contains(";LAYER_CHANGE") || text.contains("; CHANGE_LAYER");
    // In spiral vase mode Z climbs with every move, so one layer is one turn: what follows one marker. The file only
    // says it is a spiral; the climb within a turn and from turn to turn is still measured and checked.
    let spiral = has_markers
        && text
            .lines()
            .any(|l| matches!(l.trim(), "; spiral_mode = 1" | "; spiral_vase = 1"));
    // The marker being read, and the one the last layer began after.
    let (mut block, mut layer_block) = (0usize, 0usize);
    let (mut x, mut y, mut z, mut e) = (0.0f64, 0.0f64, 0.0f64, 0.0f64);
    let (mut abs_xyz, mut abs_e) = (true, true);
    let mut feed = 50.0f64; // mm/s
    let mut custom = false;
    let mut in_layers = !has_markers;
    let mut height: Option<f64> = None;
    let mut fan = 0.0f64;
    let mut th = Thermal::default();
    let fil_d = FILAMENT_DIAMETER_MM;
    let fil_area = std::f64::consts::PI * fil_d * fil_d / 4.0;
    let mut printing_started = false;

    for (n, raw) in text.lines().enumerate() {
        let (code, comment) = match raw.find(';') {
            Some(i) => (&raw[..i], Some(raw[i + 1..].trim())),
            None => (raw, None),
        };
        if let Some(c) = comment {
            if c == "LAYER_CHANGE" || c == "CHANGE_LAYER" {
                in_layers = true;
                block += 1;
            } else if let Some(t) = c
                .strip_prefix("TYPE:")
                .or_else(|| c.strip_prefix("FEATURE:"))
            {
                custom = t.trim().eq_ignore_ascii_case("custom");
            } else if let Some(h) = c.strip_prefix("HEIGHT:") {
                height = h.trim().parse().ok().or(height);
            } else {
                read_meta(c, &mut s.meta);
            }
        }
        let code = code.trim();
        if code.is_empty() {
            continue;
        }
        let mut parts = code.split_whitespace();
        let cmd = parts.next().unwrap_or("").to_ascii_uppercase();
        let args: Vec<&str> = parts.collect();
        match cmd.as_str() {
            "G0" | "G1" | "G2" | "G3" => {
                let nx = word(&args, b'X').map_or(x, |v| if abs_xyz { v } else { x + v });
                let ny = word(&args, b'Y').map_or(y, |v| if abs_xyz { v } else { y + v });
                let nz = word(&args, b'Z').map_or(z, |v| if abs_xyz { v } else { z + v });
                if let Some(f) = word(&args, b'F') {
                    feed = (f / 60.0).max(0.0);
                }
                let de = match word(&args, b'E') {
                    Some(v) if abs_e => {
                        let d = v - e;
                        e = v;
                        d
                    }
                    Some(v) => v,
                    None => 0.0,
                };
                let (path, bbox) = if matches!(cmd.as_str(), "G2" | "G3") {
                    let (i, j) = (
                        word(&args, b'I').unwrap_or(0.0),
                        word(&args, b'J').unwrap_or(0.0),
                    );
                    if i == 0.0 && j == 0.0 {
                        (
                            (nx - x).hypot(ny - y),
                            [x.min(nx), y.min(ny), x.max(nx), y.max(ny)],
                        )
                    } else {
                        arc(x, y, nx, ny, i, j, cmd == "G2")
                    }
                } else {
                    (
                        (nx - x).hypot(ny - y),
                        [x.min(nx), y.min(ny), x.max(nx), y.max(ny)],
                    )
                };
                let dist3 = path.hypot(nz - z);
                if dist3 > 1e-6 && feed > 0.0 {
                    s.est_time_s += dist3 / feed;
                }
                if de > 1e-9 {
                    if s.at_first_extrusion.is_none() {
                        s.at_first_extrusion = Some(th);
                    }
                    let part = in_layers && !custom;
                    if !part {
                        s.prime_filament_mm += de;
                    } else {
                        if !printing_started {
                            printing_started = true;
                            s.at_first_layer = Some(th);
                            s.first_print_line = n;
                        }
                        s.last_print_line = n;
                        s.print_filament_mm += de;
                        if path < 1e-4 {
                            s.max_stationary_mm = s.max_stationary_mm.max(de);
                        } else {
                            let above = s.layers.last().map(|l| nz - l.z);
                            if let Some(climb) = above
                                && spiral
                                && block == layer_block
                                && climb > 0.0
                            {
                                s.max_climb = s.max_climb.max(climb);
                                s.layers.last_mut().expect("there is a last layer").z = nz;
                            } else if above.is_none_or(|d| d.abs() > 1e-4) {
                                layer_block = block;
                                s.layers.push(Layer {
                                    z: nz,
                                    ..Default::default()
                                });
                            }
                            let step = match s.layers.len() {
                                1 => nz,
                                k => nz - s.layers[k - 2].z,
                            };
                            let layer = if has_markers { block } else { s.layers.len() };
                            if s.marked_filament_mm.len() < layer {
                                s.marked_filament_mm.resize(layer, 0.0);
                            }
                            s.marked_filament_mm[layer - 1] += de;
                            let l = s.layers.last_mut().expect("a layer was just pushed");
                            l.path_mm += path;
                            l.filament_mm += de;
                            l.fan_max = l.fan_max.max(fan);
                            l.max_feed = l.max_feed.max(feed);
                            for (k, (lo, hi)) in [(bbox[0], bbox[2]), (bbox[1], bbox[3]), (nz, nz)]
                                .into_iter()
                                .enumerate()
                            {
                                s.min[k] = s.min[k].min(lo);
                                s.max[k] = s.max[k].max(hi);
                            }
                            if path > 1.0 && s.widths.len() < 500_000 {
                                // filament volume = bead cross-section (about width x height) x length
                                let h = height.unwrap_or(step).max(0.05);
                                s.widths.push(de * fil_area / path / h);
                            }
                        }
                    }
                } else if de < -1e-9 {
                    s.retractions += 1;
                    s.max_retraction_mm = s.max_retraction_mm.max(-de);
                }
                (x, y, z) = (nx, ny, nz);
            }
            "G28" => th.homed = true,
            "G90" => (abs_xyz, abs_e) = (true, true),
            "G91" => (abs_xyz, abs_e) = (false, false),
            "M82" => abs_e = true,
            "M83" => abs_e = false,
            "G92" => {
                let (vx, vy, vz, ve) = (
                    word(&args, b'X'),
                    word(&args, b'Y'),
                    word(&args, b'Z'),
                    word(&args, b'E'),
                );
                let any = vx.is_some() || vy.is_some() || vz.is_some() || ve.is_some();
                if !any || vx.is_some() {
                    x = vx.unwrap_or(0.0);
                }
                if !any || vy.is_some() {
                    y = vy.unwrap_or(0.0);
                }
                if !any || vz.is_some() {
                    z = vz.unwrap_or(0.0);
                }
                if !any || ve.is_some() {
                    e = ve.unwrap_or(0.0);
                }
            }
            "M104" | "M109" | "M140" | "M190" => {
                if let Some(t) = word(&args, b'S').or_else(|| word(&args, b'R')) {
                    let nozzle = cmd == "M104" || cmd == "M109";
                    let wait = cmd == "M109" || cmd == "M190";
                    set_heater(&mut th, &mut s, n, nozzle, t, wait);
                }
            }
            "SET_HEATER_TEMPERATURE" => {
                if let (Some(h), Some(t)) = (
                    kv(&args, "HEATER"),
                    kv(&args, "TARGET")
                        .and_then(|t| t.parse::<f64>().ok())
                        .filter(|t| t.is_finite()),
                ) {
                    match h.to_ascii_lowercase().as_str() {
                        "extruder" => set_heater(&mut th, &mut s, n, true, t, false),
                        "heater_bed" => set_heater(&mut th, &mut s, n, false, t, false),
                        _ => {}
                    }
                }
            }
            "M106" => {
                // P is the fan index: absent or 1 is the part fan; others are auxiliary or chamber fans
                if word(&args, b'P').is_none_or(|p| p == 0.0 || p == 1.0) {
                    fan = (word(&args, b'S').unwrap_or(255.0) / 255.0).clamp(0.0, 1.0);
                }
            }
            "M107" => {
                if word(&args, b'P').is_none_or(|p| p == 0.0 || p == 1.0) {
                    fan = 0.0;
                }
            }
            "TURN_OFF_HEATERS" => {
                set_heater(&mut th, &mut s, n, true, 0.0, false);
                set_heater(&mut th, &mut s, n, false, 0.0, false);
            }
            c if c.starts_with("PRINT_START") || c.starts_with("START_PRINT") || c == "G9111" => {
                if !printing_started {
                    th.macro_start = true;
                    th.homed = true; // such a macro homes and heats; the check names it
                    if let Some(t) = macro_temp(
                        &args,
                        &[
                            "EXTRUDER_TEMP",
                            "EXTRUDER",
                            "HOTEND",
                            "NOZZLE_TEMP",
                            "EXTRUDERTEMP",
                        ],
                    ) {
                        set_heater(&mut th, &mut s, n, true, t, true);
                    }
                    if let Some(t) = macro_temp(&args, &["BED_TEMP", "BED", "BEDTEMP"]) {
                        set_heater(&mut th, &mut s, n, false, t, true);
                    }
                }
            }
            c if (c.starts_with("PRINT_END") || c.starts_with("END_PRINT")) && printing_started => {
                s.end_macro_after_print = true;
            }
            _ => {}
        }
    }
    s
}

fn macro_temp(args: &[&str], keys: &[&str]) -> Option<f64> {
    keys.iter().find_map(|k| {
        kv(args, k)
            .and_then(|v| v.parse::<f64>().ok())
            .filter(|t| t.is_finite())
    })
}

fn set_heater(th: &mut Thermal, s: &mut Scan, line: usize, nozzle: bool, t: f64, wait: bool) {
    if nozzle {
        th.nozzle_target = t;
        if wait {
            th.nozzle_waited = Some(t);
        }
    } else {
        th.bed_target = t;
        if wait {
            th.bed_waited = Some(t);
        }
    }
    s.heat.push(Heat {
        line,
        nozzle,
        target: t,
    });
}
