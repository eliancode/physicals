use crate::presets::{self, FAMILIES, SlicePlan};
use crate::{Quality, SliceRequest, error_json, sha, write, write_json};
use serde_json::{Map, Value, json};
use std::collections::BTreeMap;
use std::path::Path;

pub fn request(family: &str, material: &str, quality: Quality, supports: bool, overrides: &[(&str, &str)]) -> SliceRequest {
    SliceRequest {
        model: physical_types::BlobRef { sha256: "0".repeat(64), size: 0, name: Some("part.stl".into()), media_type: None },
        preset_family: family.into(),
        material: material.into(),
        quality,
        supports,
        overrides: overrides.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect::<BTreeMap<_, _>>(),
    }
}

/// The three files exactly as `write_settings` puts them in the work directory.
fn files(p: &SlicePlan) -> [(&'static str, String); 3] {
    let pretty = |v: &Value| serde_json::to_string_pretty(v).unwrap();
    [("machine.json", p.machine.clone()), ("process.json", pretty(&p.process)), ("filament.json", pretty(&p.filament))]
}

fn summary(r: Result<SlicePlan, crate::WorkerError>) -> Value {
    match r {
        Ok(p) => {
            let [m, pr, f] = files(&p);
            json!({"machine": sha(m.1.as_bytes()), "process": sha(pr.1.as_bytes()), "filament": sha(f.1.as_bytes()),
                   "name": p.process["name"], "extruder_count": p.extruder_count})
        }
        Err(e) => json!({"error": error_json(&e)}),
    }
}

/// Keys of `b` that differ from `a`, with their new value; inserted keys are listed too.
fn changes(a: &Value, b: &Value) -> Value {
    let empty = Map::new();
    let a = a.as_object().unwrap_or(&empty);
    Value::Object(b.as_object().unwrap().iter().filter(|(k, v)| a.get(*k) != Some(*v)).map(|(k, v)| (k.clone(), v.clone())).collect())
}

pub fn run(dir: &Path) {
    write_json(&dir.join("presets_list.json"), &serde_json::to_value(presets::families()).unwrap());

    let mut families = Vec::new();
    for spec in FAMILIES {
        let mut process = Map::new();
        for q in spec.qualities {
            let mut by_support = Map::new();
            for supports in [false, true] {
                let p = presets::plan(&request(spec.family, spec.materials[0], *q, supports, &[])).unwrap();
                by_support.insert(format!("supports_{supports}"), json!(sha(files(&p)[1].1.as_bytes())));
            }
            process.insert(presets::quality_name(*q).into(), Value::Object(by_support));
        }
        let mut filament = Map::new();
        for m in spec.materials {
            let mut hashes = Vec::new();
            for q in spec.qualities {
                for supports in [false, true] {
                    let p = presets::plan(&request(spec.family, m, *q, supports, &[])).unwrap();
                    hashes.push(sha(files(&p)[2].1.as_bytes()));
                }
            }
            hashes.dedup();
            assert_eq!(hashes.len(), 1, "the filament file does not depend on quality or supports");
            filament.insert((*m).into(), json!(hashes[0]));
        }
        let machine = presets::file(spec.family, "machine.json").unwrap();
        families.push(json!({
            "family": spec.family, "model": spec.model, "bed_mm": spec.bed_mm, "bed_origin": spec.bed_origin,
            "nozzle_mm": spec.nozzle_mm, "extruder_count": spec.extruder_count, "bed_type": spec.bed_type,
            "materials": spec.materials,
            "qualities": spec.qualities.iter().map(|q| presets::quality_name(*q)).collect::<Vec<_>>(),
            "machine_sha256": sha(machine.as_bytes()), "process_sha256": process, "filament_sha256": filament,
        }));
    }
    assert_eq!(families.len(), 50);
    write_json(&dir.join("families.json"), &json!(families));

    use Quality::*;
    let full = [
        ("elegoo-cc2", "PLA", Fine, true),
        ("bambu-h2d", "PLA", Standard, false),
        ("bambu-p2s", "PETG", Optimal, true),
        ("prusa-core-one", "PETG", Standard, false),
        ("voron-2.4-350", "PLA-CF", Draft, false),
    ];
    let mut index = Vec::new();
    for (i, (family, material, quality, supports)) in full.into_iter().enumerate() {
        let p = presets::plan(&request(family, material, quality, supports, &[])).unwrap();
        let name = format!("full/{}_{family}", i + 1);
        for (file, text) in files(&p) {
            write(&dir.join(&name).join(file), text);
        }
        index.push(json!({"dir": name, "preset_family": family, "material": material,
            "quality": presets::quality_name(quality), "supports": supports, "extruder_count": p.extruder_count}));
    }
    write_json(&dir.join("full.json"), &json!(index));

    type Case = (&'static str, &'static str, Quality, bool, &'static [(&'static str, &'static str)]);
    let cases: &[Case] = &[
        ("elegoo-cc2", "PLA", Fine, false, &[]),
        ("  ELEGOO-CC2 ", " pla-cf ", Standard, false, &[]),
        ("elegoo-cc2", "PETG", Fine, true, &[("outer_wall_speed", "150"), ("support_type", "tree(auto)"), ("nozzle_temperature", "205")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("filament_id", "X1"), ("enable_support", "1"), ("name", "mine"), ("from", "nobody")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("enable_pressure_advance", "1"), ("layer_height", "0.3")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("support_type", "tree(auto)")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("brim_type", "no_brim"), ("textured_plate_temp", "70")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("outer_wall_speed", "a \"quoted\"\nvalue \u{e4}\u{1} \\ /")]),
        ("bambu-p2s", "PLA", Standard, false, &[("nozzle_temperature", "215"), ("outer_wall_speed", "90")]),
        ("bambu-h2d", "PLA", Standard, false, &[("outer_wall_speed", "90")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("textured_plate_temp", "0")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("textured_plate_temp", "hot")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "Engineering Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "Cool Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "High Temp Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "Smooth PEI Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "Supertack Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("curr_bed_type", "Some Other Plate")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("not_a_setting", "1")]),
        ("elegoo-cc2", "PLA", Standard, false, &[("zz_unknown", "1"), ("aa_unknown", "1")]),
        ("no-such-printer", "PLA", Fine, false, &[]),
        ("elegoo-cc2", "Unobtainium", Fine, false, &[]),
        ("sovol-sv08", "PLA", Fine, false, &[]),
        ("sovol-sv08", "Wood \"x\"", Fine, false, &[]),
    ];
    let mut out = Vec::new();
    for (family, material, quality, supports, overrides) in cases {
        let r = presets::plan(&request(family, material, *quality, *supports, overrides));
        let base = presets::plan(&request(family, material, *quality, *supports, &[]));
        let mut entry = json!({"preset_family": family, "material": material,
            "quality": presets::quality_name(*quality), "supports": supports,
            "overrides": request(family, material, *quality, *supports, overrides).overrides});
        if let (Ok(a), Ok(b)) = (&base, &r) {
            entry["process_changes"] = changes(&a.process, &b.process);
            entry["filament_changes"] = changes(&a.filament, &b.filament);
        }
        entry["result"] = summary(r);
        out.push(entry);
    }
    write_json(&dir.join("cases.json"), &json!(out));
}
