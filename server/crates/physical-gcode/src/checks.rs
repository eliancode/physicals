//! The named checks. Each one is about one thing that makes a print fail or damage the printer, and says in its
//! detail what it found, with numbers, so a person can see why without opening the file.

use crate::materials::{self, Material};
use crate::parse::Scan;
use crate::{Check, names};
use physical_types::device::PrinterProfile;

fn check(name: &str, ok: bool, detail: String) -> Check {
    Check {
        name: name.to_owned(),
        ok,
        detail,
    }
}

/// Slack for rounding in the slicer's output, in mm.
const EDGE_TOLERANCE_MM: f64 = 0.5;
/// Below this the printer refuses (or should refuse) to extrude.
const MIN_EXTRUDE_C: f64 = 170.0;
/// A first layer faster than this does not stick, in mm/s.
/// Elegoo's stock CC2 presets print first-layer infill at 105 mm/s, so the limit sits just above that.
const FIRST_LAYER_MAX_FEED: f64 = 110.0;
const MAX_RETRACTION_MM: f64 = 10.0;
const MAX_BLOB_MM: f64 = 5.0;

pub(crate) fn all(s: &Scan, profile: &PrinterProfile, claimed: &str) -> Vec<Check> {
    let mat = materials::lookup(claimed);
    let nozzle = f64::from(profile.nozzle_mm).max(0.1);
    if s.layers.is_empty() {
        return vec![check(
            names::PRINTS_SOMETHING,
            false,
            "The file has no extrusion moves that make a part: nothing would come out of the nozzle.".into(),
        )];
    }
    vec![
        check(
            names::PRINTS_SOMETHING,
            true,
            format!(
                "{} layers of extrusion, {:.0} mm of filament in the part.",
                s.layers.len(),
                s.print_filament_mm
            ),
        ),
        fits_bed(s, profile),
        fits_height(s, profile),
        homes_first(s, profile),
        first_layer(s, nozzle),
        nozzle_temp(s, claimed, mat),
        bed_temp(s, claimed, mat),
        waits_for_heat(s),
        cooling_fan(s, claimed, mat),
        no_skipped_layers(s, nozzle),
        plausible_extrusion(s, nozzle),
        heaters_off(s, profile),
        material_matches_temps(s, claimed, mat),
    ]
}

/// Printers whose stock firmware runs homing before the G-code file and bed shutoff after it
/// (their official OrcaSlicer profiles omit G28 and M140 S0 by design).
fn firmware_wraps_job(profile: &PrinterProfile) -> bool {
    matches!(
        profile.preset_family.as_str(),
        "flashforge-ad5m" | "flashforge-ad5m-pro" | "flashforge-ad5x"
    )
}

fn fits_bed(s: &Scan, p: &PrinterProfile) -> Check {
    let (ox, oy) = (f64::from(p.bed_origin[0]), f64::from(p.bed_origin[1]));
    let (bx, by) = (f64::from(p.bed_mm[0]), f64::from(p.bed_mm[1]));
    let ok = s.min[0] >= ox - EDGE_TOLERANCE_MM
        && s.min[1] >= oy - EDGE_TOLERANCE_MM
        && s.max[0] <= ox + bx + EDGE_TOLERANCE_MM
        && s.max[1] <= oy + by + EDGE_TOLERANCE_MM;
    let bed_desc = if ox == 0.0 && oy == 0.0 {
        format!("{bx:.0} x {by:.0} mm")
    } else {
        format!(
            "{bx:.0} x {by:.0} mm (X {ox:.0}..{:.0}, Y {oy:.0}..{:.0})",
            ox + bx,
            oy + by
        )
    };
    check(
        names::FITS_BED,
        ok,
        format!(
            "The part lies within X {:.1} to {:.1} and Y {:.1} to {:.1} mm ({:.1} x {:.1} mm); the bed is {bed_desc}.{}",
            s.min[0],
            s.max[0],
            s.min[1],
            s.max[1],
            s.max[0] - s.min[0],
            s.max[1] - s.min[1],
            if ok {
                ""
            } else {
                " Part of it would print off the bed."
            }
        ),
    )
}

fn fits_height(s: &Scan, p: &PrinterProfile) -> Check {
    let h = f64::from(p.bed_mm[2]);
    let ok = s.max[2] <= h + 0.01;
    check(
        names::FITS_HEIGHT,
        ok,
        format!(
            "The last layer is at Z {:.2} mm; the printer reaches {h:.0} mm.{}",
            s.max[2],
            if ok {
                ""
            } else {
                " The head would hit the gantry."
            }
        ),
    )
}

fn homes_first(s: &Scan, profile: &PrinterProfile) -> Check {
    let t = s.at_first_extrusion.unwrap_or_default();
    if !t.homed && firmware_wraps_job(profile) {
        return check(
            names::HOMES_FIRST,
            true,
            "The printer's firmware homes before running G-code; the file has no G28, so this rests on the printer's firmware.".into(),
        );
    }
    let detail = match (t.homed, t.macro_start) {
        (true, false) => {
            "G28 homes the axes before the first extrusion, so the printer knows where the nozzle is."
        }
        (true, true) => {
            "The start macro (PRINT_START) homes the printer before the first extrusion."
        }
        _ => {
            "Nothing homes the axes (no G28) before the first extrusion: the printer would not know where the nozzle is."
        }
    };
    check(names::HOMES_FIRST, t.homed, detail.into())
}

fn first_layer(s: &Scan, nozzle: f64) -> Check {
    let l = &s.layers[0];
    let slow = l.max_feed <= FIRST_LAYER_MAX_FEED;
    let mut problems = Vec::new();
    if l.z < 0.08 {
        problems.push(format!(
            "{:.2} mm is so low the nozzle would scrape the bed and block",
            l.z
        ));
    } else if l.z > nozzle * 0.85 {
        problems.push(format!(
            "{:.2} mm is too high to press onto the bed with a {nozzle:.1} mm nozzle",
            l.z
        ));
    }
    if !slow {
        problems.push(format!(
            "it prints at up to {:.0} mm/s, too fast to stick (at most {FIRST_LAYER_MAX_FEED:.0})",
            l.max_feed
        ));
    }
    check(
        names::FIRST_LAYER,
        problems.is_empty(),
        if problems.is_empty() {
            format!(
                "The first layer is {:.2} mm above the bed, a normal squish for a {nozzle:.1} mm nozzle, printed at up to {:.0} mm/s.",
                l.z, l.max_feed
            )
        } else {
            format!("The first layer cannot stick: {}.", problems.join("; "))
        },
    )
}

/// Nozzle temperatures the part prints at: the one set when it starts, and every target set while it prints.
fn print_nozzle_temps(s: &Scan) -> Vec<f64> {
    let mut v = vec![s.at_first_layer.map_or(0.0, |t| t.nozzle_target)];
    v.extend(
        s.heat
            .iter()
            .filter(|h| {
                h.nozzle
                    && h.target > 0.0
                    && h.line > s.first_print_line
                    && h.line < s.last_print_line
            })
            .map(|h| h.target),
    );
    v
}

fn print_bed_temps(s: &Scan) -> Vec<f64> {
    let mut v = vec![s.at_first_layer.map_or(0.0, |t| t.bed_target)];
    v.extend(
        s.heat
            .iter()
            .filter(|h| {
                !h.nozzle
                    && h.target > 0.0
                    && h.line > s.first_print_line
                    && h.line < s.last_print_line
            })
            .map(|h| h.target),
    );
    v
}

fn range_of(v: &[f64]) -> (f64, f64) {
    v.iter()
        .fold((f64::MAX, f64::MIN), |(lo, hi), &t| (lo.min(t), hi.max(t)))
}

fn unknown(claimed: &str) -> String {
    format!(
        "No temperature window is known for the material {claimed:?}; known: {}.",
        materials::MATERIALS
            .iter()
            .map(|m| m.name)
            .collect::<Vec<_>>()
            .join(", ")
    )
}

fn nozzle_temp(s: &Scan, claimed: &str, mat: Option<&Material>) -> Check {
    let Some(m) = mat else {
        return check(names::NOZZLE_TEMP, false, unknown(claimed));
    };
    let temps = print_nozzle_temps(s);
    let (lo, hi) = range_of(&temps);
    let (wl, wh) = m.nozzle_c;
    let ok = lo >= wl && hi <= wh;
    let shown = if (lo - hi).abs() < 0.5 {
        format!("{lo:.0} °C")
    } else {
        format!("{lo:.0} to {hi:.0} °C")
    };
    check(
        names::NOZZLE_TEMP,
        ok,
        if ok {
            format!(
                "The nozzle prints at {shown}; {} takes {wl:.0} to {wh:.0} °C.",
                m.name
            )
        } else if lo <= 0.0 {
            format!(
                "No nozzle temperature is set before the first layer: it would extrude cold ({} needs {wl:.0} to {wh:.0} °C).",
                m.name
            )
        } else if lo < wl {
            format!(
                "The nozzle prints at {shown}, below {} range {wl:.0} to {wh:.0} °C: too cold, the layers will not bond.",
                m.name
            )
        } else {
            format!(
                "The nozzle prints at {shown}, above {} range {wl:.0} to {wh:.0} °C: too hot, it strings and degrades.",
                m.name
            )
        },
    )
}

fn bed_temp(s: &Scan, claimed: &str, mat: Option<&Material>) -> Check {
    let Some(m) = mat else {
        return check(names::BED_TEMP, false, unknown(claimed));
    };
    let temps = print_bed_temps(s);
    let (lo, hi) = range_of(&temps);
    let (wl, wh) = m.bed_c;
    let ok = lo >= wl && hi <= wh;
    let shown = if (lo - hi).abs() < 0.5 {
        format!("{lo:.0} °C")
    } else {
        format!("{lo:.0} to {hi:.0} °C")
    };
    check(
        names::BED_TEMP,
        ok,
        if ok {
            format!(
                "The bed is at {shown}; {} takes {wl:.0} to {wh:.0} °C.",
                m.name
            )
        } else if lo <= 0.0 {
            format!(
                "The bed is never heated before the first layer; {} needs {wl:.0} to {wh:.0} °C to hold.",
                m.name
            )
        } else if lo < wl {
            format!(
                "The bed is at {shown}, below {} range {wl:.0} to {wh:.0} °C: the part would not hold.",
                m.name
            )
        } else {
            format!(
                "The bed is at {shown}, above {} range {wl:.0} to {wh:.0} °C: the first layers would deform or fuse to the plate.",
                m.name
            )
        },
    )
}

fn waits_for_heat(s: &Scan) -> Check {
    let t = s
        .at_first_layer
        .or(s.at_first_extrusion)
        .unwrap_or_default();
    if t.macro_start {
        return check(
            names::WAITS_FOR_HEAT,
            true,
            "The start macro heats and waits; the file does not show it, so this rests on the printer's macro.".into(),
        );
    }
    let nozzle_ok = t.nozzle_target >= MIN_EXTRUDE_C
        && t.nozzle_waited.is_some_and(|w| w >= t.nozzle_target - 5.0);
    let bed_ok = t.bed_target <= 0.0 || t.bed_waited.is_some_and(|w| w >= t.bed_target - 2.0);
    let mut problems = Vec::new();
    if !nozzle_ok {
        problems.push(if t.nozzle_target < MIN_EXTRUDE_C {
            format!("the nozzle target is {:.0} °C at the first extrusion, too cold to extrude", t.nozzle_target)
        } else {
            format!(
                "nothing waits (M109) for the nozzle to reach {:.0} °C before the first extrusion (last wait: {})",
                t.nozzle_target,
                t.nozzle_waited.map_or("none".to_owned(), |w| format!("{w:.0} °C"))
            )
        });
    }
    if !bed_ok {
        problems.push(format!(
            "nothing waits (M190) for the bed to reach {:.0} °C before the first extrusion (last wait: {})",
            t.bed_target,
            t.bed_waited.map_or("none".to_owned(), |w| format!("{w:.0} °C"))
        ));
    }
    check(
        names::WAITS_FOR_HEAT,
        problems.is_empty(),
        if problems.is_empty() {
            format!(
                "M109 waits for {:.0} °C at the nozzle{} before the first extrusion.",
                t.nozzle_target,
                if t.bed_target > 0.0 {
                    format!(" and M190 for {:.0} °C at the bed", t.bed_target)
                } else {
                    String::new()
                }
            )
        } else {
            format!(
                "It would start extruding before the heat is there: {}.",
                problems.join("; ")
            )
        },
    )
}

fn cooling_fan(s: &Scan, claimed: &str, mat: Option<&Material>) -> Check {
    let Some(m) = mat else {
        return check(names::COOLING_FAN, false, unknown(claimed));
    };
    let c = m.cooling;
    let fan_max = s.layers.iter().map(|l| l.fan_max).fold(0.0, f64::max);
    if !c.needs_fan {
        let ok = fan_max <= c.max_fan;
        return check(
            names::COOLING_FAN,
            ok,
            if ok {
                format!(
                    "{} does not need the part fan; it runs at most {:.0} %.",
                    m.name,
                    fan_max * 100.0
                )
            } else {
                format!(
                    "The part fan runs at {:.0} %, too much for {}: it cools the part unevenly and splits layers.",
                    fan_max * 100.0,
                    m.name
                )
            },
        );
    }
    let layers = &s.layers[(c.from_layer - 1).min(s.layers.len())..];
    if layers.is_empty() {
        return check(
            names::COOLING_FAN,
            true,
            format!(
                "The part has {} layers, fewer than where {} cooling starts (layer {}).",
                s.layers.len(),
                m.name,
                c.from_layer
            ),
        );
    }
    let cooled = layers.iter().filter(|l| l.fan_max > 0.0).count();
    let ok = cooled as f64 >= layers.len() as f64 * 0.9;
    check(
        names::COOLING_FAN,
        ok,
        if ok {
            format!(
                "The part fan runs on {cooled} of {} layers from layer {} (up to {:.0} %), so overhangs and small layers set.",
                layers.len(),
                c.from_layer,
                fan_max * 100.0
            )
        } else if fan_max == 0.0 {
            format!(
                "The part fan never turns on; {} needs it from layer {} for overhangs and small layers.",
                m.name, c.from_layer
            )
        } else {
            format!(
                "The part fan runs on only {cooled} of {} layers from layer {}; {} needs it on all of them.",
                layers.len(),
                c.from_layer,
                m.name
            )
        },
    )
}

fn median(v: &mut [f64]) -> f64 {
    v.sort_by(f64::total_cmp);
    v.get(v.len() / 2).copied().unwrap_or(0.0)
}

fn no_skipped_layers(s: &Scan, nozzle: f64) -> Check {
    let zs: Vec<f64> = s.layers.iter().map(|l| l.z).collect();
    if zs.len() < 2 {
        return check(
            names::NO_SKIPPED_LAYERS,
            true,
            format!("A single layer at Z {:.2} mm.", zs[0]),
        );
    }
    let steps: Vec<f64> = zs.windows(2).map(|w| w[1] - w[0]).collect();
    let typical = median(&mut steps.clone());
    let biggest = steps.iter().copied().fold(f64::MIN, f64::max);
    let smallest = steps.iter().copied().fold(f64::MAX, f64::min);
    let max_allowed = (typical * 1.6 + 0.01)
        .min(nozzle * 0.8 + 0.01)
        .max(typical + 0.01);
    // A spiral climbs within a turn too. It must not jump there either.
    let climbs = s.max_climb <= max_allowed;
    let ok = smallest > 0.0 && biggest <= max_allowed && climbs;
    check(
        names::NO_SKIPPED_LAYERS,
        ok,
        if ok {
            format!(
                "{} layers from Z {:.2} to {:.2} mm; the biggest step between two is {biggest:.2} mm (typical {typical:.2} mm).",
                zs.len(),
                zs[0],
                zs[zs.len() - 1]
            )
        } else if smallest <= 0.0 {
            "The layers do not rise: Z goes back down between layers, so the part would be printed out of order.".to_owned()
        } else if !climbs {
            format!(
                "The spiral jumps up {:.2} mm within one turn (at most {max_allowed:.2} mm), so the wall above would hang in the air.",
                s.max_climb
            )
        } else {
            let at = steps
                .iter()
                .position(|&d| d == biggest)
                .map_or(0, |i| i + 1);
            format!(
                "A layer is skipped: Z jumps {biggest:.2} mm at layer {} (typical step {typical:.2} mm, at most {max_allowed:.2} mm), so that layer would hang in the air.",
                at + 1
            )
        },
    )
}

fn plausible_extrusion(s: &Scan, nozzle: f64) -> Check {
    let mut problems = Vec::new();
    let mut facts = Vec::new();
    if !s.widths.is_empty() {
        let mut w = s.widths.clone();
        let m = median(&mut w);
        let (lo, hi) = (nozzle * 0.7, nozzle * 2.2);
        facts.push(format!("lines about {m:.2} mm wide (median)"));
        if m < lo {
            problems.push(format!("the extrusion amounts make lines {m:.2} mm wide, too thin for a {nozzle:.1} mm nozzle: it would under-extrude"));
        } else if m > hi {
            problems.push(format!("the extrusion amounts make lines {m:.2} mm wide, too wide for a {nozzle:.1} mm nozzle: it would over-extrude and blob"));
        }
        let fat = w.iter().filter(|&&x| x > nozzle * 4.0).count();
        if fat as f64 > w.len() as f64 * 0.05 {
            problems.push(format!(
                "{fat} of {} moves push more than four nozzle widths of plastic",
                w.len()
            ));
        }
    }
    if s.max_retraction_mm > MAX_RETRACTION_MM {
        problems.push(format!(
            "a retraction pulls {:.1} mm of filament back (at most {MAX_RETRACTION_MM:.0} mm)",
            s.max_retraction_mm
        ));
    } else if s.retractions > 0 {
        facts.push(format!(
            "{} retractions, the longest {:.1} mm",
            s.retractions, s.max_retraction_mm
        ));
    }
    if s.max_stationary_mm > MAX_BLOB_MM {
        problems.push(format!(
            "the nozzle stands still while pushing {:.1} mm of filament (a blob)",
            s.max_stationary_mm
        ));
    }
    check(
        names::PLAUSIBLE_EXTRUSION,
        problems.is_empty(),
        if problems.is_empty() {
            format!(
                "The extrusion is plausible for a {nozzle:.1} mm nozzle: {}.",
                facts.join(", ")
            )
        } else {
            format!("The extrusion is implausible: {}.", problems.join("; "))
        },
    )
}

fn heaters_off(s: &Scan, profile: &PrinterProfile) -> Check {
    if s.end_macro_after_print {
        return check(
            names::HEATERS_OFF_AT_END,
            true,
            "The end macro (PRINT_END) switches the heaters off.".into(),
        );
    }
    let last = |nozzle: bool| {
        s.heat
            .iter()
            .rev()
            .find(|h| h.nozzle == nozzle && h.line > s.last_print_line)
    };
    let (n, b) = (last(true), last(false));
    let (n_off, b_off) = (
        n.is_some_and(|h| h.target == 0.0),
        b.is_some_and(|h| h.target == 0.0),
    );
    if n_off && !b_off && firmware_wraps_job(profile) {
        return check(
            names::HEATERS_OFF_AT_END,
            true,
            "The nozzle (M104 S0) is switched off after the last layer; the printer's firmware switches the bed off at job end.".into(),
        );
    }
    check(
        names::HEATERS_OFF_AT_END,
        n_off && b_off,
        match (n_off, b_off) {
            (true, true) => "The nozzle (M104 S0) and the bed (M140 S0) are switched off after the last layer.".into(),
            (true, false) => "The nozzle is switched off at the end, but the bed (no M140 S0) stays hot until someone turns it off.".into(),
            (false, true) => "The bed is switched off at the end, but the nozzle (no M104 S0) stays hot.".into(),
            (false, false) => "Neither heater is switched off after the last layer (no M104 S0, no M140 S0): the printer stays hot.".into(),
        },
    )
}

fn material_matches_temps(s: &Scan, claimed: &str, mat: Option<&Material>) -> Check {
    let Some(m) = mat else {
        return check(names::MATERIAL_MATCHES_TEMPS, false, unknown(claimed));
    };
    let nozzle = s.at_first_layer.map_or(0.0, |t| t.nozzle_target);
    let bed = s.at_first_layer.map_or(0.0, |t| t.bed_target);
    let fits: Vec<&str> = materials::MATERIALS
        .iter()
        .filter(|x| {
            (x.nozzle_c.0..=x.nozzle_c.1).contains(&nozzle)
                && (x.bed_c.0..=x.bed_c.1).contains(&bed)
        })
        .map(|x| x.name)
        .collect();
    let ok = fits.contains(&m.name);
    check(
        names::MATERIAL_MATCHES_TEMPS,
        ok,
        if ok {
            format!(
                "The first layer's {nozzle:.0} °C nozzle and {bed:.0} °C bed fit {}, the material the request names.",
                m.name
            )
        } else if fits.is_empty() {
            format!(
                "The first layer's {nozzle:.0} °C nozzle and {bed:.0} °C bed fit no known material; the request says {}.",
                m.name
            )
        } else {
            format!(
                "The first layer's {nozzle:.0} °C nozzle and {bed:.0} °C bed are for {}, not {}, the material the request names.",
                fits.join(" or "),
                m.name
            )
        },
    )
}
