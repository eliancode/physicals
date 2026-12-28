//! The runner: writes a case's inputs, runs the operation from inside the case's folder (so paths in messages are
//! relative) and writes what came back.

use physical_sim_results::{
    Component, Dataset, FieldRequest, Plane, Request, ResultError, SimResult, StreamRequest,
    convert, native, pages,
};
use serde_json::{Map, Value, json};
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

pub struct Golden {
    root: PathBuf,
    seen: BTreeSet<String>,
    pub count: usize,
}

/// A number that keeps NaN and infinity, which JSON cannot hold, as strings.
pub fn num(v: f64) -> Value {
    if v.is_nan() {
        json!("NaN")
    } else if v == f64::INFINITY {
        json!("inf")
    } else if v == f64::NEG_INFINITY {
        json!("-inf")
    } else {
        json!(v)
    }
}

pub fn nums(v: &[f64]) -> Value {
    Value::Array(v.iter().map(|&x| num(x)).collect())
}

pub fn points(v: &[[f64; 3]]) -> Value {
    Value::Array(v.iter().map(|p| nums(p)).collect())
}

pub fn dataset_json(d: &Dataset) -> Value {
    let arrays = |a: &[physical_sim_results::Array]| {
        a.iter()
            .map(|a| json!({"name": a.name, "components": a.components, "values": nums(&a.values)}))
            .collect::<Vec<_>>()
    };
    let mut polyhedra = Map::new();
    for (k, v) in &d.polyhedra {
        polyhedra.insert(k.to_string(), json!(v));
    }
    json!({
        "points": points(&d.points),
        "cell_types": d.cell_types,
        "cell_offsets": d.cell_offsets,
        "connectivity": d.connectivity,
        "polyhedra": polyhedra,
        "steps": d.steps.iter().map(|s| json!({
            "time": num(s.time),
            "point_data": arrays(&s.point_data),
            "cell_data": arrays(&s.cell_data),
        })).collect::<Vec<_>>(),
    })
}

/// Text in a message that comes from a library, so a C implementation cannot be expected to repeat it.
const FOREIGN: &[&str] = &[
    "the XML is broken: ",
    " has a bad attribute: ",
    " has a bad value: ",
    "the base64 is bad: ",
    " does not decompress: ",
    "it is not JSON: ",
];

pub fn error_json(e: &ResultError) -> Value {
    let kind = match e {
        ResultError::Io { .. } => "io",
        ResultError::Format { .. } => "format",
        ResultError::Invalid(_) => "invalid",
        ResultError::Request(_) => "request",
    };
    let message = e.to_string();
    let mut out = json!({"kind": kind, "message": message});
    for f in FOREIGN {
        if let Some(at) = message.find(f) {
            out["stable_prefix"] = json!(&message[..at + f.len()]);
        }
    }
    // serde_json's own messages for the JSON result format end in "at line L column C".
    if out.get("stable_prefix").is_none()
        && message.contains(" at line ")
        && message.contains(" column ")
        && let Some(at) = message.find("could not be read: ")
    {
        out["stable_prefix"] = json!(&message[..at + "could not be read: ".len()]);
    }
    json!({ "error": out })
}

fn component_json(c: Component) -> Value {
    match c {
        Component::Auto => json!("auto"),
        Component::Magnitude => json!("magnitude"),
        Component::Index(i) => json!({ "index": i }),
        Component::VonMises => json!("von_mises"),
        Component::MaxPrincipal => json!("max_principal"),
        Component::MinPrincipal => json!("min_principal"),
    }
}

pub fn request_json(r: &Request) -> Value {
    json!({
        "path": r.path.to_string_lossy(),
        "fields": r.fields.iter().map(|f: &FieldRequest| json!({
            "array": f.array,
            "component": component_json(f.component),
            "label": f.label,
            "unit": f.unit,
            "factor": f.factor,
        })).collect::<Vec<_>>(),
        "deform": r.deform,
        "sections": r.sections.iter().map(|p: &Plane| json!({"origin": nums(&p.origin), "normal": nums(&p.normal)})).collect::<Vec<_>>(),
        "streamlines": r.streamlines.as_ref().map(|s: &StreamRequest| json!({
            "array": s.array, "seeds": points(&s.seeds), "max_steps": s.max_steps,
        })),
        "surface": r.surface,
        "context": r.context.iter().map(|(l, p)| json!([l, p.to_string_lossy()])).collect::<Vec<_>>(),
        "max_steps": r.max_steps,
    })
}

/// A file made from repeated pieces, for inputs too large to store.
pub struct Recipe {
    pub file: &'static str,
    pub parts: Vec<(String, usize)>,
}

impl Recipe {
    fn bytes(&self) -> Vec<u8> {
        let mut out = String::new();
        for (s, n) in &self.parts {
            for _ in 0..*n {
                out.push_str(s);
            }
        }
        out.into_bytes()
    }
}

fn pretty(v: &Value) -> Vec<u8> {
    let mut s = serde_json::to_string(v).unwrap();
    s.push('\n');
    s.into_bytes()
}

impl Golden {
    pub fn new(root: PathBuf) -> Self {
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        Golden {
            root: root.canonicalize().unwrap(),
            seen: BTreeSet::new(),
            count: 0,
        }
    }

    fn dir(&mut self, name: &str, files: &[(&str, Vec<u8>)]) -> PathBuf {
        assert!(self.seen.insert(name.to_string()), "duplicate case {name}");
        self.count += 1;
        let dir = self.root.join(name);
        std::fs::create_dir_all(&dir).unwrap();
        for (f, b) in files {
            let p = dir.join(f);
            std::fs::create_dir_all(p.parent().unwrap()).unwrap();
            std::fs::write(p, b).unwrap();
        }
        std::env::set_current_dir(&dir).unwrap();
        dir
    }

    /// Runs `f` and writes `expected.json`, recording a panic as such.
    fn finish(dir: &Path, args: Value, f: impl FnOnce() -> Value) {
        std::fs::write(dir.join("args.json"), pretty(&args)).unwrap();
        let out = std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)).unwrap_or_else(|p| {
            let m = p
                .downcast_ref::<String>()
                .cloned()
                .or_else(|| p.downcast_ref::<&str>().map(|s| s.to_string()))
                .unwrap_or_default();
            eprintln!("PANIC in {}: {m}", dir.display());
            json!({ "panic": m })
        });
        std::fs::write(dir.join("expected.json"), pretty(&out)).unwrap();
    }

    /// A custom operation: `args` describes it, `f` runs it.
    pub fn custom(
        &mut self,
        name: &str,
        files: &[(&str, Vec<u8>)],
        args: Value,
        f: impl FnOnce() -> Value,
    ) {
        let dir = self.dir(name, files);
        Self::finish(&dir, args, f);
    }

    /// `convert::read_dataset` of `file`: the reader is chosen by the extension.
    pub fn read(&mut self, name: &str, files: &[(&str, Vec<u8>)], file: &str) {
        let dir = self.dir(name, files);
        Self::finish(&dir, json!({"op": "read", "file": file}), || {
            match physical_sim_results::convert::read_dataset(Path::new(file)) {
                Ok(d) => json!({ "dataset": dataset_json(&d) }),
                Err(e) => error_json(&e),
            }
        });
    }

    pub fn stl(&mut self, name: &str, files: &[(&str, Vec<u8>)], file: &str) {
        let dir = self.dir(name, files);
        Self::finish(
            &dir,
            json!({"op": "read_stl", "file": file}),
            || match native::read_stl(Path::new(file)) {
                Ok(o) => json!({ "object": o }),
                Err(e) => error_json(&e),
            },
        );
    }

    /// `convert`: `expected.json` is the exact bytes the server stores; `pages.jsonl` the pages it serves from them.
    pub fn convert(&mut self, name: &str, files: &[(&str, Vec<u8>)], req: Request) {
        self.converted(name, files, req, None, false);
    }

    /// Like [`Golden::convert`], with the page layout only (which chunks are on which page), for large results.
    pub fn convert_layout(&mut self, name: &str, recipe: Recipe, req: Request) {
        self.converted(name, &[], req, Some(recipe), true);
    }

    pub fn convert_recipe(&mut self, name: &str, recipe: Recipe, req: Request) {
        self.converted(name, &[], req, Some(recipe), false);
    }

    fn converted(
        &mut self,
        name: &str,
        files: &[(&str, Vec<u8>)],
        req: Request,
        recipe: Option<Recipe>,
        layout: bool,
    ) {
        let dir = self.dir(name, files);
        let mut args = json!({"op": "convert", "request": request_json(&req)});
        if let Some(r) = &recipe {
            args["generate"] = json!({"file": r.file, "parts": r.parts});
            std::fs::write(dir.join(r.file), r.bytes()).unwrap();
        }
        std::fs::write(dir.join("args.json"), pretty(&args)).unwrap();
        match convert(&req) {
            Err(e) => std::fs::write(dir.join("expected.json"), pretty(&error_json(&e))).unwrap(),
            Ok(r) => {
                let blob = serde_json::to_vec(&r).unwrap();
                if layout {
                    let out = json!({
                        "summary": {
                            "number_count": r.number_count(),
                            "bbox": r.bbox,
                            "notes": r.notes,
                            "stored_bytes": blob.len(),
                        }
                    });
                    std::fs::write(dir.join("expected.json"), pretty(&out)).unwrap();
                } else {
                    std::fs::write(dir.join("expected.json"), &blob).unwrap();
                }
                write_pages(&dir, &blob, layout);
            }
        }
        if let Some(r) = &recipe {
            std::fs::remove_file(dir.join(r.file)).unwrap();
        }
    }
}

/// The server reads the stored bytes back before it cuts pages, and that can fail.
fn write_pages(dir: &Path, blob: &[u8], layout: bool) {
    let r: SimResult = match serde_json::from_slice(blob) {
        Ok(r) => r,
        Err(e) => {
            std::fs::write(dir.join("pages_error.txt"), format!("{e}\n")).unwrap();
            return;
        }
    };
    let mut out = String::new();
    for mut p in pages(&r) {
        if layout && let Some(chunks) = p.get_mut("chunks").and_then(Value::as_array_mut) {
            for c in chunks {
                let n = c["data"].as_array().map_or(0, Vec::len);
                c["data"] = json!({ "len": n });
            }
        }
        out.push_str(&p.to_string());
        out.push('\n');
    }
    std::fs::write(dir.join("pages.jsonl"), out).unwrap();
}
