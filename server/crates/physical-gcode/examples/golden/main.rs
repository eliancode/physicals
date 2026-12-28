//! Writes the golden files of `physical-gcode` to `server/tests/golden/gcode/`: what the Rust code returns for a set
//! of inputs, so the C rewrite can be checked against it. See the README.md there.
//!
//! `cargo run --release -p physical-gcode --example golden` (deterministic; rewrites the whole area but README.md).

mod cases;
mod recorder;

use recorder::Recorder;
use std::path::PathBuf;

fn main() {
    let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/gcode");
    let mut r = Recorder::new(dir);
    cases::all(&mut r);
    r.finish();
}
