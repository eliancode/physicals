//! Writes the golden files in `server/tests/golden/sim-results/`: input files and what this crate returns for them.
//!
//! `cargo run --release -p physical-sim-results --example golden`

#[path = "golden_support/mod.rs"]
mod support;

#[path = "golden_support/cases_vtk.rs"]
mod cases_vtk;

#[path = "golden_support/cases_other.rs"]
mod cases_other;

#[path = "golden_support/cases_geometry.rs"]
mod cases_geometry;

fn main() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../tests/golden/sim-results/cases");
    let mut g = support::Golden::new(root);
    cases_vtk::all(&mut g);
    cases_other::all(&mut g);
    cases_geometry::all(&mut g);
    println!("{} cases", g.count);
}
