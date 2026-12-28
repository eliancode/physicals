//! Shared by the golden recorders. Not an example of its own (no `main`).
#![allow(dead_code)]

use serde_json::Value;
use std::path::{Path, PathBuf};

/// Fixed scratch root, so recorded paths (and the bytes of prefix replacement) are the same on every machine.
pub const SCRATCH: &str = "/tmp/physical-golden-sims";

pub fn golden_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/sims")
}

/// An empty folder `SCRATCH/<name>`.
pub fn scratch(name: &str) -> PathBuf {
    let dir = Path::new(SCRATCH).join(name);
    if dir.exists() {
        std::fs::remove_dir_all(&dir).unwrap();
    }
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

pub fn write_json(name: &str, value: &Value) {
    let path = golden_dir().join(name);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    let mut text = serde_json::to_string_pretty(value).unwrap();
    text.push('\n');
    std::fs::write(&path, text).unwrap();
    println!("wrote {}", path.display());
}

pub fn write_text(name: &str, text: &str) {
    let path = golden_dir().join(name);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(&path, text).unwrap();
    println!("wrote {}", path.display());
}
