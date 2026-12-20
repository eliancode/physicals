//! OrcaSlicer with a fake `orca` CLI (a shell script that acts as the CLI does: it writes `plate_1.gcode` from the
//! settings it was given). The model's contents pick its behaviour: `FAIL` exits 3, `HANG` sleeps past the timeout,
//! `STABILITY` warns in result.json, anything else slices.

use async_trait::async_trait;
use bytes::Bytes;
use physical_store::{BlobStore, Result as StoreResult, StoreError};
use physical_types::BlobRef;
use physical_workers::{OrcaConfig, OrcaSlicer, Quality, SliceRequest, Slicer, WorkerError};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap};
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// An in-memory blob store that keeps real files, so `local_path` works for the slicer.
struct MemBlobs {
    dir: tempfile::TempDir,
    map: Mutex<HashMap<String, Bytes>>,
}

impl MemBlobs {
    fn new() -> Self {
        Self {
            dir: tempfile::tempdir().unwrap(),
            map: Mutex::default(),
        }
    }

    fn text(&self, r: &BlobRef) -> String {
        String::from_utf8(self.map.lock().unwrap()[&r.sha256].to_vec()).unwrap()
    }
}

#[async_trait]
impl BlobStore for MemBlobs {
    async fn put(
        &self,
        data: Bytes,
        name: Option<String>,
        media_type: Option<String>,
    ) -> StoreResult<BlobRef> {
        let sha = hex::encode(Sha256::digest(&data));
        std::fs::write(self.dir.path().join(&sha), &data)
            .map_err(|e| StoreError::Other(e.to_string()))?;
        let size = data.len() as u64;
        self.map.lock().unwrap().insert(sha.clone(), data);
        Ok(BlobRef {
            sha256: sha,
            size,
            name,
            media_type,
        })
    }

    async fn get(&self, sha256: &str) -> StoreResult<Bytes> {
        self.map
            .lock()
            .unwrap()
            .get(sha256)
            .cloned()
            .ok_or_else(|| StoreError::NotFound(sha256.into()))
    }

    async fn exists(&self, sha256: &str) -> StoreResult<bool> {
        Ok(self.map.lock().unwrap().contains_key(sha256))
    }

    async fn local_path(&self, sha256: &str) -> StoreResult<PathBuf> {
        let p = self.dir.path().join(sha256);
        if p.is_file() {
            Ok(p)
        } else {
            Err(StoreError::NotFound(sha256.into()))
        }
    }
}

const FAKE_ORCA: &str = r#"#!/bin/sh
# Fake OrcaSlicer CLI. Pass 1 (--assemble) reads the model and settings; pass 2 (--slice) writes plate_1.gcode.
outdir=""; settings=""; filament=""; slice=""; last=""; prev=""
for a in "$@"; do
  case "$prev" in
    --outputdir) outdir="$a";;
    --load-settings) settings="$a";;
    --load-filaments) filament="$a";;
  esac
  [ "$a" = "--slice" ] && slice=1
  prev="$a"; last="$a"
done
if [ -z "$slice" ]; then
  if grep -q FAIL "$last"; then echo "bad model" >&2; exit 3; fi
  if grep -q HANG "$last"; then sleep 30; fi
  machine="${settings%%;*}"; process="${settings#*;}"
  first_fil="${filament%%;*}"
  { cat "$last"; echo; echo "; filaments=$filament"; cat "$outdir/$machine" "$outdir/$process" "$outdir/$first_fil"; } > "$outdir/project.3mf"
  echo "assembled"
  exit 0
fi
if grep -q STABILITY "$outdir/project.3mf"; then
  echo '{"error_string":"","warnings":[{"text":"Some objects are floating"}]}' > "$outdir/result.json"
fi
{ echo "; fake orca gcode"; cat "$outdir/project.3mf"; } > "$outdir/plate_1.gcode"
echo "sliced"
exit 0
"#;

/// A fake `orca` in a directory of its own; returns the path to the script.
fn fake_orca(dir: &Path) -> PathBuf {
    let p = dir.join("orca");
    std::fs::write(&p, FAKE_ORCA).unwrap();
    std::fs::set_permissions(&p, std::fs::Permissions::from_mode(0o755)).unwrap();
    p
}

struct Harness {
    blobs: Arc<MemBlobs>,
    slicer: OrcaSlicer,
    _bin: tempfile::TempDir,
    work: PathBuf,
}

fn harness_with(binary: Option<PathBuf>, timeout: Duration) -> Harness {
    let blobs = Arc::new(MemBlobs::new());
    let bin = tempfile::tempdir().unwrap();
    let work = bin.path().join("work");
    let binary = binary.or_else(|| Some(fake_orca(bin.path())));
    let slicer = OrcaSlicer::new(
        blobs.clone(),
        OrcaConfig {
            binary,
            work_root: work.clone(),
            timeout,
        },
    );
    Harness {
        blobs,
        slicer,
        _bin: bin,
        work,
    }
}

async fn model(blobs: &MemBlobs, body: &str) -> BlobRef {
    blobs
        .put(
            Bytes::from(body.to_owned()),
            Some("part.stl".into()),
            Some("model/stl".into()),
        )
        .await
        .unwrap()
}

fn request(model: BlobRef) -> SliceRequest {
    SliceRequest {
        model,
        preset_family: "elegoo-cc2".into(),
        material: "PLA".into(),
        quality: Quality::Fine,
        supports: false,
        overrides: BTreeMap::new(),
    }
}

#[tokio::test]
async fn a_slice_writes_gcode_back_to_the_blob_store() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "OK solid part").await;
    let out = h.slicer.slice(request(m)).await.unwrap();
    assert_eq!(out.gcode.media_type.as_deref(), Some("text/x.gcode"));
    assert_eq!(out.gcode.name.as_deref(), Some("part.gcode"));
    let text = h.blobs.text(&out.gcode);
    assert!(text.starts_with("; fake orca gcode"), "{text}");
    assert!(text.contains("OK solid part"), "the model went to Orca");
    assert!(out.log.contains("orca pass 2"), "{}", out.log);
    assert!(
        !h.work.exists() || std::fs::read_dir(&h.work).unwrap().next().is_none(),
        "the work directory is cleaned up"
    );
}

#[tokio::test]
async fn the_printers_presets_reach_orca() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "OK").await;
    let text = h
        .blobs
        .text(&h.slicer.slice(request(m)).await.unwrap().gcode);
    assert!(
        text.contains("Elegoo Centauri Carbon 2 0.4 nozzle"),
        "the machine preset is in the file"
    );
    assert!(
        text.contains("\"layer_height\": \"0.12\""),
        "the fine process preset is in the file"
    );
    assert!(
        text.contains("\"outer_wall_speed\": \"60\""),
        "the fine tuning is in the file"
    );
}

#[tokio::test]
async fn overrides_are_applied_last() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "OK").await;
    let mut req = request(m);
    req.overrides
        .insert("outer_wall_speed".into(), "150".into());
    req.overrides
        .insert("nozzle_temperature".into(), "205".into());
    let text = h.blobs.text(&h.slicer.slice(req).await.unwrap().gcode);
    assert!(text.contains("\"outer_wall_speed\": \"150\""), "{text}");
    assert!(
        !text.contains("\"outer_wall_speed\": \"60\""),
        "the tuned value must be replaced"
    );
    assert!(
        text.contains("\"nozzle_temperature\": [\n    \"205\"\n  ]"),
        "{text}"
    );
}

#[tokio::test]
async fn an_unknown_override_is_refused_before_orca_runs() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "OK").await;
    let mut req = request(m);
    req.overrides.insert("no_such_key".into(), "1".into());
    let err = h.slicer.slice(req).await.unwrap_err();
    assert!(
        matches!(err, WorkerError::Reported(ref s) if s.contains("no_such_key")),
        "{err:?}"
    );
}

#[tokio::test]
async fn orca_exiting_nonzero_is_reported_with_its_exit_code() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "FAIL please").await;
    let err = h.slicer.slice(request(m)).await.unwrap_err();
    match err {
        WorkerError::Reported(s) => {
            assert!(s.contains("exit 3"), "{s}");
            assert!(
                s.contains("bad model"),
                "the last output is in the message: {s}"
            );
        }
        other => panic!("expected Reported, got {other:?}"),
    }
}

#[tokio::test]
async fn a_pass_that_outlives_the_timeout_is_killed() {
    let h = harness_with(None, Duration::from_millis(400));
    let m = model(&h.blobs, "HANG").await;
    let started = Instant::now();
    let err = h.slicer.slice(request(m)).await.unwrap_err();
    assert!(matches!(err, WorkerError::Timeout(_)), "{err:?}");
    assert!(
        started.elapsed() < Duration::from_secs(10),
        "the 30 s sleep must be killed, not waited for: took {:?}",
        started.elapsed()
    );
}

#[tokio::test]
async fn a_missing_binary_is_unavailable_with_how_to_install_it() {
    let missing = PathBuf::from("/nonexistent/orca-slicer-for-tests");
    let h = harness_with(Some(missing), Duration::from_secs(20));
    let m = model(&h.blobs, "OK").await;
    let err = h.slicer.slice(request(m)).await.unwrap_err();
    match err {
        WorkerError::Unavailable(name, why) => {
            assert_eq!(name, "orca");
            assert!(why.contains("does not exist"), "{why}");
            assert!(
                why.contains("AppImage") && why.contains("slicer.orca_path"),
                "{why}"
            );
        }
        other => panic!("expected Unavailable, got {other:?}"),
    }
}

#[tokio::test]
async fn a_stability_alert_with_supports_off_fails_the_slice() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "STABILITY").await;
    let err = h.slicer.slice(request(m)).await.unwrap_err();
    assert!(
        matches!(err, WorkerError::Reported(ref s) if s.contains("floating")),
        "{err:?}"
    );
    let mut with_supports = request(model(&h.blobs, "STABILITY").await);
    with_supports.supports = true;
    h.slicer
        .slice(with_supports)
        .await
        .expect("with supports the same warning is fine");
}

#[tokio::test]
async fn an_unknown_model_format_is_refused() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = h
        .blobs
        .put(
            Bytes::from_static(b"OK"),
            Some("part.step".into()),
            Some("model/step".into()),
        )
        .await
        .unwrap();
    let err = h.slicer.slice(request(m)).await.unwrap_err();
    assert!(
        matches!(err, WorkerError::Reported(ref s) if s.contains("STL")),
        "{err:?}"
    );
}

#[test]
fn the_presets_list_families_materials_and_qualities() {
    let h = harness_with(None, Duration::from_secs(20));
    let fams = h.slicer.presets();
    assert_eq!(fams.len(), 50);
    let cc2 = fams.iter().find(|f| f.family == "elegoo-cc2").unwrap();
    assert!(cc2.materials.iter().any(|m| m == "PLA-CF"));
    assert_eq!(cc2.qualities.len(), 6);
    assert_eq!(cc2.qualities[0], Quality::Fine);
    assert_eq!(cc2.bed_mm, Some([256.0, 256.0, 256.0]));
    for fam in [
        "bambu-x1c",
        "bambu-a1-mini",
        "prusa-core-one",
        "prusa-mk4s",
        "creality-k2-plus",
        "voron-2.4-350",
        "qidi-plus4",
        "anycubic-kobra-s1",
        "sovol-sv08",
        "flashforge-ad5m",
        "ratrig-vcore4-300",
    ] {
        assert!(fams.iter().any(|f| f.family == fam), "missing {fam}");
    }
}

#[tokio::test]
async fn dual_extruder_printers_pass_one_filament_per_nozzle() {
    let h = harness_with(None, Duration::from_secs(20));
    let m = model(&h.blobs, "OK").await;
    let mut req = request(m);
    req.preset_family = "bambu-h2d".into();
    req.quality = Quality::Standard;
    let text = h.blobs.text(&h.slicer.slice(req).await.unwrap().gcode);
    assert!(
        text.contains("; filaments=filament.json;filament.json"),
        "{text}"
    );
    assert!(text.contains("Bambu Lab H2D 0.4 nozzle"));
}

/// 20x20x10 mm watertight binary STL cube for real OrcaSlicer tests.
fn cube_stl() -> Vec<u8> {
    let v: [[f32; 3]; 8] = [
        [0.0, 0.0, 0.0],
        [20.0, 0.0, 0.0],
        [20.0, 20.0, 0.0],
        [0.0, 20.0, 0.0],
        [0.0, 0.0, 10.0],
        [20.0, 0.0, 10.0],
        [20.0, 20.0, 10.0],
        [0.0, 20.0, 10.0],
    ];
    let faces: [[usize; 3]; 12] = [
        [0, 2, 1],
        [0, 3, 2],
        [4, 5, 6],
        [4, 6, 7],
        [0, 1, 5],
        [0, 5, 4],
        [2, 3, 7],
        [2, 7, 6],
        [0, 4, 7],
        [0, 7, 3],
        [1, 2, 6],
        [1, 6, 5],
    ];
    let mut out = vec![0u8; 80];
    out.extend_from_slice(&(faces.len() as u32).to_le_bytes());
    for [a, b, c] in faces {
        for val in [0.0f32, 0.0, 0.0]
            .into_iter()
            .chain(v[a])
            .chain(v[b])
            .chain(v[c])
        {
            out.extend_from_slice(&val.to_le_bytes());
        }
        out.extend_from_slice(&0u16.to_le_bytes());
    }
    out
}

/// Real OrcaSlicer end-to-end check across all 50 preset families (requires OrcaSlicer installed).
/// Run with: `cargo test -p physical-workers --test orca real_orca_ -- --ignored --nocapture`
#[tokio::test]
#[ignore]
async fn real_orca_slices_every_printer_and_passes_gcode_checks() {
    let blobs = Arc::new(MemBlobs::new());
    let work = tempfile::tempdir().unwrap();
    let slicer = Arc::new(OrcaSlicer::new(
        blobs.clone(),
        OrcaConfig {
            binary: None,
            work_root: work.path().to_path_buf(),
            timeout: Duration::from_secs(120),
        },
    ));
    let cube = blobs
        .put(
            Bytes::from(cube_stl()),
            Some("cube.stl".into()),
            Some("model/stl".into()),
        )
        .await
        .unwrap();

    let fams = slicer.presets();
    assert_eq!(fams.len(), 50);
    let sem = Arc::new(tokio::sync::Semaphore::new(6));
    let mut tasks = Vec::new();

    for fam in fams {
        let sem = sem.clone();
        let slicer = slicer.clone();
        let blobs = blobs.clone();
        let cube = cube.clone();
        tasks.push(tokio::spawn(async move {
            let _permit = sem.acquire().await.unwrap();
            let req = SliceRequest {
                model: cube,
                preset_family: fam.family.clone(),
                material: "PLA".into(),
                quality: Quality::Standard,
                supports: false,
                overrides: BTreeMap::new(),
            };
            match slicer.slice(req).await {
                Err(e) => (fam.family, Err(format!("SLICE ERROR: {e}"))),
                Ok(res) => {
                    let gcode = blobs.text(&res.gcode);
                    let profile = physical_types::device::PrinterProfile {
                        bed_mm: fam.bed_mm.unwrap(),
                        bed_origin: fam.bed_origin.unwrap_or([0.0, 0.0]),
                        nozzle_mm: fam.nozzle_mm.unwrap(),
                        preset_family: fam.family.clone(),
                        materials: fam.materials.clone(),
                        time_lapse: false,
                    };
                    let report = physical_gcode::analyze(&gcode, &profile, "PLA");
                    let fails: Vec<String> = report
                        .failures()
                        .map(|c| format!("{}: {}", c.name, c.detail))
                        .collect();
                    if fails.is_empty() {
                        (
                            fam.family,
                            Ok(format!(
                                "layers={} {:.1}g {}s noz={:.0}C bed={:.0}C bounds={:?}",
                                report.layers,
                                report.filament_g,
                                report.time_s,
                                report.max_nozzle_c,
                                report.max_bed_c,
                                report.bounds_mm
                            )),
                        )
                    } else {
                        (
                            fam.family,
                            Err(format!("GCODE FAIL: {}", fails.join(" | "))),
                        )
                    }
                }
            }
        }));
    }

    let mut failures = Vec::new();
    for t in tasks {
        let (fam, res) = t.await.unwrap();
        match res {
            Ok(info) => println!("PASS {fam:26} {info}"),
            Err(err) => {
                println!("FAIL {fam:26} {err}");
                failures.push(format!("{fam}: {err}"));
            }
        }
    }
    assert!(
        failures.is_empty(),
        "{} of 50 printers failed:\n{}",
        failures.len(),
        failures.join("\n")
    );
}

/// The server is a background service without a display, and Orca renders no picture then.
/// Set `PREVIEW_STL` to draw another model and `PREVIEW_OUT` to keep the picture.
#[tokio::test]
#[ignore]
async fn real_orca_gcode_has_a_preview_picture() {
    let blobs = Arc::new(MemBlobs::new());
    let work = tempfile::tempdir().unwrap();
    let slicer = OrcaSlicer::new(
        blobs.clone(),
        OrcaConfig {
            work_root: work.path().to_path_buf(),
            ..OrcaConfig::default()
        },
    );
    let stl = std::env::var_os("PREVIEW_STL").map_or_else(cube_stl, |p| std::fs::read(p).unwrap());
    let model = blobs
        .put(Bytes::from(stl), Some("part.stl".into()), None)
        .await
        .unwrap();
    let result = slicer
        .slice(SliceRequest {
            model,
            preset_family: "elegoo-cc2".into(),
            material: "PLA".into(),
            quality: Quality::Standard,
            supports: true,
            overrides: BTreeMap::new(),
        })
        .await
        .unwrap();
    let gcode = blobs.text(&result.gcode);
    let (_, rest) = gcode
        .split_once("; thumbnail begin 144x144 ")
        .unwrap_or_else(|| panic!("{}", result.log));
    let (block, _) = rest.split_once("; thumbnail end").unwrap();
    let data: String = block
        .lines()
        .skip(1)
        .map(|l| l.trim_start_matches("; "))
        .collect();
    use base64::Engine;
    let png = base64::engine::general_purpose::STANDARD
        .decode(data)
        .unwrap();
    assert!(png.starts_with(b"\x89PNG"));
    if let Some(out) = std::env::var_os("PREVIEW_OUT") {
        std::fs::write(out, png).unwrap();
    }
}

/// Real OrcaSlicer end-to-end check across all 8 materials and multiple qualities on representative printers.
#[tokio::test]
#[ignore]
async fn real_orca_slices_every_material_and_quality_across_brands() {
    let blobs = Arc::new(MemBlobs::new());
    let work = tempfile::tempdir().unwrap();
    let slicer = Arc::new(OrcaSlicer::new(
        blobs.clone(),
        OrcaConfig {
            binary: None,
            work_root: work.path().to_path_buf(),
            timeout: Duration::from_secs(120),
        },
    ));
    let cube = blobs
        .put(
            Bytes::from(cube_stl()),
            Some("cube.stl".into()),
            Some("model/stl".into()),
        )
        .await
        .unwrap();

    let fams: HashMap<String, _> = slicer
        .presets()
        .into_iter()
        .map(|f| (f.family.clone(), f))
        .collect();
    let matrix: &[(&str, &str, Quality)] = &[
        ("bambu-x1c", "PETG", Quality::Fine),
        ("bambu-x1c", "ABS", Quality::Standard),
        ("bambu-x1c", "PA-CF", Quality::Strength),
        ("bambu-a1-mini", "TPU", Quality::Draft),
        ("bambu-h2d", "ASA", Quality::Optimal),
        ("prusa-core-one", "PETG", Quality::Fine),
        ("prusa-core-one", "ASA", Quality::Strength),
        ("prusa-mk4s", "TPU", Quality::Optimal),
        ("creality-k2-plus", "PA-CF", Quality::Standard),
        ("creality-ender3-v3-se", "PETG", Quality::Draft),
        ("elegoo-cc", "PETG-CF", Quality::Standard),
        ("elegoo-neptune3-pro", "ASA", Quality::Standard),
        ("voron-2.4-350", "ABS", Quality::Draft),
        ("voron-2.4-350", "PLA-CF", Quality::Fine),
        ("qidi-plus4", "PETG-CF", Quality::Standard),
        ("qidi-xmax3", "PETG-CF", Quality::Standard),
        ("anycubic-kobra-s1", "ABS", Quality::Standard),
        ("sovol-sv08", "ABS", Quality::Optimal),
        ("flashforge-ad5m", "ASA", Quality::Fine),
        ("flashforge-ad5m", "PA-CF", Quality::Standard),
        ("ratrig-vcore4-300", "ABS", Quality::Draft),
    ];

    let sem = Arc::new(tokio::sync::Semaphore::new(6));
    let mut tasks = Vec::new();
    for &(fam_name, mat, qual) in matrix {
        let fam = fams[fam_name].clone();
        let sem = sem.clone();
        let slicer = slicer.clone();
        let blobs = blobs.clone();
        let cube = cube.clone();
        tasks.push(tokio::spawn(async move {
            let _permit = sem.acquire().await.unwrap();
            let req = SliceRequest {
                model: cube,
                preset_family: fam.family.clone(),
                material: mat.into(),
                quality: qual,
                supports: false,
                overrides: BTreeMap::new(),
            };
            let label = format!("{}/{mat}/{qual:?}", fam.family);
            match slicer.slice(req).await {
                Err(e) => (label, Err(format!("SLICE ERROR: {e}"))),
                Ok(res) => {
                    let gcode = blobs.text(&res.gcode);
                    let profile = physical_types::device::PrinterProfile {
                        bed_mm: fam.bed_mm.unwrap(),
                        bed_origin: fam.bed_origin.unwrap_or([0.0, 0.0]),
                        nozzle_mm: fam.nozzle_mm.unwrap(),
                        preset_family: fam.family.clone(),
                        materials: fam.materials.clone(),
                        time_lapse: false,
                    };
                    let report = physical_gcode::analyze(&gcode, &profile, mat);
                    let fails: Vec<String> = report
                        .failures()
                        .map(|c| format!("{}: {}", c.name, c.detail))
                        .collect();
                    if fails.is_empty() {
                        (
                            label,
                            Ok(format!(
                                "layers={} noz={:.0}C bed={:.0}C",
                                report.layers, report.max_nozzle_c, report.max_bed_c
                            )),
                        )
                    } else {
                        (label, Err(format!("GCODE FAIL: {}", fails.join(" | "))))
                    }
                }
            }
        }));
    }

    let mut failures = Vec::new();
    for t in tasks {
        let (label, res) = t.await.unwrap();
        match res {
            Ok(info) => println!("PASS {label:38} {info}"),
            Err(err) => {
                println!("FAIL {label:38} {err}");
                failures.push(format!("{label}: {err}"));
            }
        }
    }
    assert!(
        failures.is_empty(),
        "{} cases failed:\n{}",
        failures.len(),
        failures.join("\n")
    );
}
