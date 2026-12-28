//! Runs the public functions on one input and writes what they return.

use physical_gcode::preview::{self, PreviewError};
use physical_gcode::{GcodeReport, analyze, filament_by_layer, materials, measure};
use physical_types::device::PrinterProfile;
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fs;
use std::path::PathBuf;

/// Inputs up to this many bytes are written inside the case line.
const INLINE: usize = 700;
/// Preview pages up to this many bytes together are written inside the case line.
const INLINE_PAGES: usize = 1500;

#[derive(Clone)]
pub enum Part {
    Text(String, usize),
    Bytes(Vec<u8>, usize),
}

/// The bytes of an input made of repeated parts.
pub fn assemble(parts: &[Part]) -> Vec<u8> {
    let mut out = Vec::new();
    for p in parts {
        let (b, n) = match p {
            Part::Text(t, n) => (t.as_bytes(), *n),
            Part::Bytes(b, n) => (b.as_slice(), *n),
        };
        for _ in 0..n {
            out.extend_from_slice(b);
        }
    }
    out
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

pub fn fnv1a(b: &[u8]) -> String {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for &x in b {
        h = (h ^ u64::from(x)).wrapping_mul(0x100_0000_01b3);
    }
    format!("{h:016x}")
}

fn js<T: serde::Serialize + ?Sized>(v: &T) -> String {
    serde_json::to_string(v).expect("serializes")
}

/// What to record of a G-code input.
#[derive(Clone, Copy, PartialEq)]
pub enum Want {
    All,
    /// All, with the preview pages always in a file of their own.
    FullPreview,
    /// Only `analyze` (for very large generated inputs).
    Report,
    /// Only the preview pages, as digests.
    Pages,
}

pub struct Recorder {
    dir: PathBuf,
    lines: Vec<String>,
    ids: BTreeSet<String>,
    files: HashMap<Vec<u8>, String>,
    profiles: BTreeMap<String, String>,
    pub thresholds: Vec<String>,
}

impl Recorder {
    pub fn new(dir: PathBuf) -> Self {
        for sub in ["inputs", "pages"] {
            let _ = fs::remove_dir_all(dir.join(sub));
            fs::create_dir_all(dir.join(sub)).expect("create");
        }
        Recorder {
            dir,
            lines: Vec::new(),
            ids: BTreeSet::new(),
            files: HashMap::new(),
            profiles: BTreeMap::new(),
            thresholds: Vec::new(),
        }
    }

    fn claim(&mut self, id: &str) {
        assert!(self.ids.insert(id.to_owned()), "duplicate case id {id}");
    }

    fn input(&mut self, id: &str, bytes: &[u8], ext: &str) -> String {
        if bytes.len() <= INLINE {
            return match std::str::from_utf8(bytes) {
                Ok(t) if ext == "gcode" => format!("{{\"text\":{}}}", js(t)),
                _ => format!("{{\"hex\":\"{}\"}}", hex(bytes)),
            };
        }
        let name = match self.files.get(bytes) {
            Some(n) => n.clone(),
            None => {
                let n = format!("inputs/{id}.{ext}");
                fs::write(self.dir.join(&n), bytes).expect("write input");
                self.files.insert(bytes.to_vec(), n.clone());
                n
            }
        };
        format!("{{\"file\":{}}}", js(&name))
    }

    fn parts(parts: &[Part]) -> String {
        let v: Vec<Value> = parts
            .iter()
            .map(|p| match p {
                Part::Text(t, n) => json!({"text": t, "repeat": n}),
                Part::Bytes(b, n) => json!({"hex": hex(b), "repeat": n}),
            })
            .collect();
        format!("{{\"parts\":{}}}", js(&v))
    }

    fn profile(&mut self, p: &PrinterProfile) -> String {
        let body = js(p);
        if let Some((n, _)) = self.profiles.iter().find(|(_, b)| **b == body) {
            return n.clone();
        }
        let name = format!(
            "{}_{}x{}x{}_at_{}_{}_n{}",
            p.preset_family, p.bed_mm[0], p.bed_mm[1], p.bed_mm[2], p.bed_origin[0], p.bed_origin[1], p.nozzle_mm
        );
        assert!(self.profiles.insert(name.clone(), body).is_none(), "profile name clash {name}");
        name
    }

    fn pages(&self, id: &str, pages: &[Value], want: Want) -> String {
        let texts: Vec<String> = pages.iter().map(js).collect();
        let total: usize = texts.iter().map(String::len).sum();
        let digest: Vec<Value> = pages
            .iter()
            .zip(&texts)
            .map(|(p, t)| {
                let mut d = json!({"bytes": t.len(), "fnv1a64": fnv1a(t.as_bytes())});
                if let Some(l) = p["layers"].as_array() {
                    d["layers"] = json!(l.len());
                }
                if let Some(x) = p["positions"].as_array() {
                    d["positions"] = json!(x.len());
                }
                d
            })
            .collect();
        let full = format!("[{}]", texts.join(","));
        match want {
            Want::Pages => format!("{{\"digest\":{}}}", js(&digest)),
            Want::FullPreview => {
                let name = format!("pages/{id}.json");
                fs::write(self.dir.join(&name), &full).expect("write pages");
                format!("{{\"digest\":{},\"file\":{}}}", js(&digest), js(&name))
            }
            _ if total <= INLINE_PAGES => format!("{{\"pages\":{full}}}"),
            _ => format!("{{\"digest\":{}}}", js(&digest)),
        }
    }

    fn filament(text: &str) -> String {
        let f = filament_by_layer(text);
        // The shares are private; `Debug` prints them exactly.
        let d = format!("{f:?}");
        let list = &d[d.find('[').expect("list") + 1..d.rfind(']').expect("list")];
        let shares: Vec<f64> = list
            .split(", ")
            .filter(|s| !s.is_empty())
            .map(|s| s.parse().expect("a number"))
            .collect();
        let n = shares.len().saturating_sub(1) as u32;
        let mut calls: Vec<(u32, Option<u32>)> = vec![(0, None), (1, None)];
        calls.extend([(n / 2, None), (n, None), (n.saturating_add(1), None), (u32::MAX, None)]);
        for t in [n.saturating_sub(2), n.saturating_sub(1), n, n + 1, n + 2, u32::MAX] {
            calls.push((1, Some(t)));
        }
        calls.dedup();
        let through: Vec<Value> = calls
            .into_iter()
            .map(|(l, t)| {
                let v = f.through(l, t).map(|v| serde_json::from_str::<Value>(&js(&v)).expect("f32"));
                json!([l, t, v])
            })
            .collect();
        format!("{{\"shares\":{},\"through\":{}}}", js(&shares), js(&through))
    }

    /// Record one G-code input. Returns the report.
    pub fn gcode_full(
        &mut self,
        id: &str,
        parts: Option<&[Part]>,
        bytes: &[u8],
        profile: &PrinterProfile,
        material: &str,
        want: Want,
    ) -> GcodeReport {
        self.claim(id);
        let input = match parts {
            Some(p) => Self::parts(p),
            None => self.input(id, bytes, "gcode"),
        };
        // The server reads files this way before it hands them to this crate.
        let text = String::from_utf8_lossy(bytes).into_owned();
        let report = analyze(&text, profile, material);
        let mut line = format!("{{\"id\":{},\"kind\":\"gcode\",\"input\":{input}", js(id));
        if want != Want::Pages {
            let m = measure(&text, material);
            assert_eq!(m, GcodeReport { checks: Vec::new(), ..report.clone() }, "{id}: measure");
            assert_eq!(report.passed(), report.failures().next().is_none());
            let prof = self.profile(profile);
            line += &format!(
                ",\"profile\":{},\"material\":{},\"report\":{},\"passed\":{}",
                js(&prof),
                js(material),
                js(&report),
                report.passed()
            );
        }
        if want == Want::All || want == Want::FullPreview {
            line += &format!(",\"filament\":{}", Self::filament(&text));
        }
        if want != Want::Report {
            let pages = preview::gcode_pages(&text);
            assert_eq!(preview::gcode_page(&text, 0).ok().as_ref(), pages.first());
            let past = preview::gcode_page(&text, pages.len()).expect_err("past the end").to_string();
            line += &format!(
                ",\"preview\":{},\"past_end_error\":{}",
                self.pages(id, &pages, want),
                js(&past)
            );
        }
        line.push('}');
        self.lines.push(line);
        report
    }

    pub fn gcode(&mut self, id: &str, text: &str, profile: &PrinterProfile, material: &str) -> GcodeReport {
        self.gcode_full(id, None, text.as_bytes(), profile, material, Want::All)
    }

    pub fn stl(&mut self, id: &str, parts: Option<&[Part]>, bytes: &[u8]) {
        self.claim(id);
        let input = match parts {
            Some(p) => Self::parts(p),
            None => self.input(id, bytes, "stl"),
        };
        let mut line = format!("{{\"id\":{},\"kind\":\"stl\",\"input\":{input}", js(id));
        match preview::stl_pages(bytes) {
            Ok(pages) => {
                let want = if parts.is_some() { Want::Pages } else { Want::All };
                line += &format!(",\"preview\":{}", self.pages(id, &pages, want));
                let n = pages.len();
                assert_eq!(preview::stl_page(bytes, n - 1).expect("last"), pages[n - 1]);
                let e: PreviewError = preview::stl_page(bytes, n).expect_err("past the end");
                line += &format!(",\"past_end_error\":{}", js(&e.to_string()));
            }
            Err(e) => line += &format!(",\"error\":{}", js(&e.to_string())),
        }
        line.push('}');
        self.lines.push(line);
    }

    pub fn lookup(&mut self, id: &str, name: &str) {
        self.claim(id);
        let m = materials::lookup(name).map(|m| m.name);
        self.lines.push(js(&json!({"id": id, "kind": "lookup", "name": name, "material": m})));
    }

    /// A stored report as an older server wrote it, and what reading it gives.
    pub fn old_report(&mut self, id: &str, stored: &str) {
        self.claim(id);
        let r: GcodeReport = serde_json::from_str(stored).expect("reads");
        self.lines.push(format!(
            "{{\"id\":{},\"kind\":\"old_report\",\"stored\":{},\"report\":{}}}",
            js(id),
            js(stored),
            js(&r)
        ));
    }

    pub fn finish(self) {
        let mut cases = self.lines.join("\n");
        cases.push('\n');
        fs::write(self.dir.join("cases.jsonl"), cases).expect("write");
        let profiles: Vec<String> = self.profiles.iter().map(|(n, b)| format!("{}:{b}", js(n))).collect();
        fs::write(self.dir.join("profiles.json"), format!("{{\n{}\n}}\n", profiles.join(",\n"))).expect("write");
        let mut t = self.thresholds.join("\n");
        t.push('\n');
        fs::write(self.dir.join("thresholds.jsonl"), t).expect("write");
        let mats: Vec<Value> = materials::MATERIALS
            .iter()
            .map(|m| {
                json!({"name": m.name, "nozzle_c": [m.nozzle_c.0, m.nozzle_c.1], "bed_c": [m.bed_c.0, m.bed_c.1],
                    "density": m.density, "needs_fan": m.cooling.needs_fan, "from_layer": m.cooling.from_layer,
                    "max_fan": m.cooling.max_fan})
            })
            .collect();
        let table = json!({
            "filament_diameter_mm": materials::FILAMENT_DIAMETER_MM,
            "default_density": materials::DEFAULT_DENSITY,
            "preview_bed_mm": [preview::BED_MM.0, preview::BED_MM.1],
            "materials": mats,
        });
        fs::write(self.dir.join("materials.json"), serde_json::to_string_pretty(&table).expect("json") + "\n")
            .expect("write");
        println!("{} cases, {} thresholds, {} profiles", self.ids.len(), self.thresholds.len(), self.profiles.len());
    }
}
