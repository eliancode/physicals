//! Records the behaviour of the workers crate as golden files in `server/tests/golden/workers/`.
//!
//! `cargo run --release -p physical-workers --example golden`

// The private modules, compiled from the same source files, so their functions can be called directly.
#[allow(dead_code)]
#[path = "../../src/presets.rs"]
mod presets;
#[allow(dead_code)]
#[path = "../../src/render.rs"]
mod render;
#[allow(dead_code)]
#[path = "../../src/thumbnail.rs"]
mod thumbnail;

mod orca_cases;
mod picture_cases;
mod pool_cases;
mod preset_cases;

pub use physical_workers::{PresetFamily, Quality, SliceRequest, WorkerError};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

pub fn sha(data: &[u8]) -> String {
    hex::encode(Sha256::digest(data))
}

pub fn write(path: &Path, data: impl AsRef<[u8]>) {
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(path, data).unwrap();
}

pub fn write_json(path: &Path, v: &Value) {
    write(path, serde_json::to_string_pretty(v).unwrap() + "\n");
}

pub fn error_json(e: &WorkerError) -> Value {
    let kind = match e {
        WorkerError::Unavailable(..) => "unavailable",
        WorkerError::Timeout(_) => "timeout",
        WorkerError::Crashed(_) => "crashed",
        WorkerError::Reported(_) => "reported",
    };
    json!({"kind": kind, "text": e.to_string()})
}

fn main() {
    let golden: PathBuf = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/workers");
    let golden = golden.canonicalize().unwrap();
    // A fixed scratch directory, so that nothing random reaches the output.
    let scratch = std::env::temp_dir().join("physical-golden-workers");
    let _ = std::fs::remove_dir_all(&scratch);
    std::fs::create_dir_all(&scratch).unwrap();
    for d in ["presets", "render", "thumbnail"] {
        let _ = std::fs::remove_dir_all(golden.join(d));
    }
    let _ = std::fs::remove_dir_all(golden.join("orca/files"));

    preset_cases::run(&golden.join("presets"));
    picture_cases::run(&golden, &scratch);
    let rt = || tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    rt().block_on(orca_cases::run(&golden.join("orca"), &scratch));
    orca_cases::find(&golden.join("orca"), &scratch);
    rt().block_on(pool_cases::run(&golden.join("pool"), &scratch));
    let _ = std::fs::remove_dir_all(&scratch);
}
