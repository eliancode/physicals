//! Slicer tools: list the presets, and slice a model from your project into G-code.

use super::print::{print_time, round2};
use super::{ToolDeps, blob_view, failed, parse_input, stringify_map, viewer};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use bytes::Bytes;
use physical_store::BlobStore;
use physical_types::permissions::Capability;
use physical_workers::{PresetFamily, Quality, SliceRequest, Slicer};
use serde::Deserialize;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::sync::Arc;

const QUALITIES: [&str; 6] = [
    "fine",
    "optimal",
    "standard",
    "strength",
    "draft",
    "extra_draft",
];

fn quality_name(q: Quality) -> String {
    serde_json::to_value(q)
        .ok()
        .and_then(|v| v.as_str().map(String::from))
        .unwrap_or_default()
}

fn families_view(families: &[PresetFamily]) -> Value {
    Value::Array(
        families
            .iter()
            .map(|f| {
                let mut obj = serde_json::Map::new();
                obj.insert("preset_family".into(), json!(f.family));
                if let Some(model) = &f.model {
                    obj.insert("model".into(), json!(model));
                }
                if let Some([x, y, z]) = f.bed_mm {
                    obj.insert("build_volume_mm".into(), json!({"x": x, "y": y, "z": z}));
                }
                if let Some(nozzle) = f.nozzle_mm {
                    obj.insert("nozzle_diameter_mm".into(), json!(nozzle));
                }
                obj.insert("materials".into(), json!(f.materials));
                obj.insert(
                    "qualities".into(),
                    json!(
                        f.qualities
                            .iter()
                            .map(|q| quality_name(*q))
                            .collect::<Vec<_>>()
                    ),
                );
                Value::Object(obj)
            })
            .collect(),
    )
}

#[derive(Deserialize, Default)]
struct ListPresetsInput {
    #[serde(default)]
    query: Option<String>,
}

pub struct ListPresets {
    slicer: Arc<dyn Slicer>,
}

impl ListPresets {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            slicer: deps.slicer.clone(),
        }
    }
}

#[async_trait]
impl Tool for ListPresets {
    fn name(&self) -> &str {
        "list_presets"
    }
    fn description(&self) -> &str {
        "List the slicer presets you can choose from when slicing. Read-only. Returns each `preset_family` \
         (one per printer model; `list_devices` tells you which family a printer uses), its `model`, \
         `build_volume_mm`, `nozzle_diameter_mm`, the `materials` it has profiles for (PLA, PETG, ...), and \
         the `qualities` you can pick. Pass an optional `query` substring (e.g. `bambu`, `prusa`, `voron`) \
         to filter by family or model name. What the qualities mean: `fine` and `optimal` are slow with the \
         best surface; `standard` is the balanced default; `strength` prints stronger parts (more walls and \
         infill, slower); `draft` and `extra_draft` are fast and rough, good for test fits. Choose quality by \
         what the part is for and how fast it is needed. Pass your choices to `slice_model` exactly as spelled here."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Optional case-insensitive substring to filter by preset_family or printer model (e.g. `bambu`, `prusa`, `ender`)."
                }
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadDevices
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: ListPresetsInput = parse_input(self.name(), input)?;
        let mut fams = self.slicer.presets();
        if let Some(q) = input
            .query
            .as_deref()
            .map(str::trim)
            .filter(|s| !s.is_empty())
        {
            let needle = q.to_ascii_lowercase();
            fams.retain(|f| {
                f.family.to_ascii_lowercase().contains(&needle)
                    || f.model
                        .as_deref()
                        .is_some_and(|m| m.to_ascii_lowercase().contains(&needle))
            });
        }
        Ok(json!({"count": fams.len(), "families": families_view(&fams)}))
    }
}

pub struct SliceModel {
    slicer: Arc<dyn Slicer>,
    blobs: Arc<dyn BlobStore>,
}

impl SliceModel {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            slicer: deps.slicer.clone(),
            blobs: deps.blobs.clone(),
        }
    }
}

#[derive(Deserialize)]
struct SliceInput {
    model_path: String,
    preset_family: String,
    material: String,
    quality: Quality,
    #[serde(default)]
    supports: bool,
    #[serde(default)]
    overrides: BTreeMap<String, Value>,
}

/// Match `wanted` against the options case-insensitively and return the options' own spelling.
fn pick<'a>(wanted: &str, options: impl Iterator<Item = &'a String>) -> Option<&'a String> {
    options
        .into_iter()
        .find(|o| o.eq_ignore_ascii_case(wanted.trim()))
}

#[async_trait]
impl Tool for SliceModel {
    fn name(&self) -> &str {
        "slice_model"
    }
    fn description(&self) -> &str {
        "Slice a 3D model into G-code, the instructions a printer follows. The model must be an STL or 3MF \
         file in your project: give its absolute path to the file, such as \
         `/home/me/Repos/bracket/bracket.stl`. Relative paths and files outside the folders this server may \
         use are refused. Choose: `preset_family` and `material` \
         (see `list_presets` and `list_devices`; the family must match the printer you will print on), \
         `quality` (fine, optimal, standard, strength, draft, extra_draft; `standard` is a good default), \
         `supports` (true to add support structures for overhangs; default false) and optionally \
         `overrides`, extra slicer settings as name to value (advanced; leave empty unless you know the \
         setting name). On success the G-code is saved next to the model as `<model name>.gcode` in the \
         same folder, and the result gives its absolute `gcode_path` and its `gcode.sha256`, which you pass to `file_print_request`. \
         `summary` has the estimated print time, the \
         filament weight and the layer count, so you can compare settings before filing anything. `printer_preview` says whether the G-code carries the picture the printer's screen shows. Slicing \
         does NOT print anything and does not ask the printer for anything. Slicing can take a minute or \
         more. If it fails, the error says why (for example the model is not watertight or does not fit the \
         build volume); fix the model or settings and try again."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["model_path", "preset_family", "material", "quality"],
            "properties": {
                "model_path": {
                    "type": "string",
                    "description": "Absolute path to the STL or 3MF file in your project, e.g. `/home/me/Repos/bracket/bracket.stl`."
                },
                "preset_family": {
                    "type": "string",
                    "description": "Slicer preset family from `list_presets`, e.g. `elegoo-cc2`."
                },
                "material": {
                    "type": "string",
                    "description": "Filament material from `list_presets`, e.g. `PLA` or `PETG`."
                },
                "quality": {
                    "type": "string",
                    "enum": QUALITIES,
                    "description": "Print quality versus speed. `standard` is the balanced default."
                },
                "supports": {
                    "type": "boolean",
                    "description": "Add support structures under overhangs. Default false."
                },
                "overrides": {
                    "type": "object",
                    "description": "Advanced: extra slicer settings as name to value, applied last. Usually empty.",
                    "additionalProperties": {"type": ["string", "number", "boolean"]}
                }
            }
        })
    }
    fn capability(&self) -> Capability {
        Capability::Slice
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: SliceInput = parse_input(self.name(), input)?;

        let lower = input.model_path.to_ascii_lowercase();
        let media_type = if lower.ends_with(".stl") {
            "model/stl"
        } else if lower.ends_with(".3mf") {
            "model/3mf"
        } else {
            return Err(ToolError::InvalidInput(format!(
                "`{}` is not an STL or 3MF file. Only .stl and .3mf models can be sliced; export the model \
                 to one of those first.",
                input.model_path
            )));
        };

        // Check the choices against the slicer's presets so the error can list what is valid.
        let families = self.slicer.presets();
        let family = families
            .iter()
            .find(|f| f.family.eq_ignore_ascii_case(input.preset_family.trim()))
            .ok_or_else(|| {
                ToolError::InvalidInput(format!(
                    "Unknown preset_family `{}`. Available: {}. Call `list_presets` for details.",
                    input.preset_family,
                    families
                        .iter()
                        .map(|f| f.family.as_str())
                        .collect::<Vec<_>>()
                        .join(", ")
                ))
            })?;
        let material = if family.materials.is_empty() {
            input.material.trim().to_string()
        } else {
            pick(&input.material, family.materials.iter())
                .cloned()
                .ok_or_else(|| {
                    ToolError::InvalidInput(format!(
                        "Material `{}` has no profile in `{}`. Available: {}.",
                        input.material,
                        family.family,
                        family.materials.join(", ")
                    ))
                })?
        };
        if !family.qualities.is_empty() && !family.qualities.contains(&input.quality) {
            return Err(ToolError::InvalidInput(format!(
                "Quality `{}` is not offered for `{}`. Available: {}.",
                quality_name(input.quality),
                family.family,
                family
                    .qualities
                    .iter()
                    .map(|q| quality_name(*q))
                    .collect::<Vec<_>>()
                    .join(", ")
            )));
        }
        let overrides = stringify_map("overrides", input.overrides)?;

        // Read the model from an allowed folder (never outside them), then keep it in the blob store.
        let model_path = workspace::resolve_existing(&ctx.roots, &input.model_path).await?;
        if let Some(folder) = model_path.parent() {
            workspace::ensure_writable(folder).await?;
        }
        let data = workspace::read_file(&model_path).await?;
        let file_name = model_path
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("model")
            .to_string();
        let model_blob = self
            .blobs
            .put(
                Bytes::from(data),
                Some(file_name),
                Some(media_type.to_string()),
            )
            .await
            .map_err(|e| failed("Could not store the model", e))?;

        let result = self
            .slicer
            .slice(SliceRequest {
                model: model_blob.clone(),
                preset_family: family.family.clone(),
                material: material.clone(),
                quality: input.quality,
                supports: input.supports,
                overrides,
            })
            .await
            .map_err(|e| {
                ToolError::Failed(format!(
                    "Slicing failed: {e}. Nothing was printed. Check the model (is it a closed, watertight \
                     solid that fits the build volume?) and the settings, then try again."
                ))
            })?;

        // Write the G-code next to the model: `<name>.gcode`.
        let gcode = self
            .blobs
            .get(&result.gcode.sha256)
            .await
            .map_err(|e| failed("Could not read the sliced G-code back", e))?;
        let stem = model_path
            .file_stem()
            .and_then(|n| n.to_str())
            .unwrap_or("model");
        let parent = model_path
            .parent()
            .ok_or_else(|| ToolError::Failed("The model has no folder.".into()))?;
        let out_path = parent.join(format!("{stem}.gcode"));
        workspace::write_file_no_follow(&out_path, &gcode).await?;

        let (text, named) = (gcode.clone(), material.clone());
        let measured = tokio::task::spawn_blocking(move || {
            physical_gcode::measure(&String::from_utf8_lossy(&text), &named)
        })
        .await
        .map_err(|e| failed("Reading the sliced G-code did not finish", e))?;

        let mut gcode_blob = result.gcode.clone();
        if gcode_blob.name.is_none() {
            gcode_blob.name = Some(format!("{stem}.gcode"));
        }
        let log_tail: Vec<&str> = result.log.lines().rev().take(15).collect();
        let log_tail: Vec<&str> = log_tail.into_iter().rev().collect();
        let quality = quality_name(input.quality);
        Ok(json!({
            "ok": true,
            "gcode_path": out_path.display().to_string(),
            "gcode": blob_view(&gcode_blob),
            "model": blob_view(&model_blob),
            "preset_family": family.family,
            "material": material,
            "quality": quality,
            "supports": input.supports,
            "time_s": measured.time_s,
            "printer_preview": has_preview(&gcode),
            "viewer": viewer("gcode", &gcode_blob.sha256),
            "summary": {
                "file": format!("{stem}.gcode"),
                "material": material,
                "quality": quality,
                "supports": if input.supports { "yes" } else { "no" },
                "preset_family": family.family,
                "print_time": print_time(measured.time_s),
                "weight_g": round2(measured.filament_g as f64),
                "layers": measured.layers,
                "gcode_bytes": gcode_blob.size,
            },
            "slicer_log_tail": log_tail.join("\n"),
            "next_step": "Nothing has been printed. To ask a person to print this, call `file_print_request` \
                          with this `gcode.sha256` (or its absolute `gcode_path`), the printer's `device_id`, a title and \
                          a note saying what the print is for."
        }))
    }
}

/// Whether the G-code carries the picture a printer shows on its screen (near its start, so only that is searched).
fn has_preview(gcode: &[u8]) -> bool {
    const MARK: &[u8] = b"; thumbnail begin ";
    let head = &gcode[..gcode.len().min(64 * 1024)];
    head.windows(MARK.len()).any(|w| w == MARK)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::PermissionMode;

    async fn run(f: &Fixture, input: Value) -> Result<Value, ToolError> {
        let tool = SliceModel::new(&f.deps());
        tool.call(&f.ctx(PermissionMode::Design), input).await
    }

    /// The absolute path an agent would send for `rel` in the fixture's project.
    fn at(f: &Fixture, rel: &str) -> String {
        f.workspace.join(rel).display().to_string()
    }

    fn input(path: &str) -> Value {
        json!({"model_path": path, "preset_family": "elegoo-cc2", "material": "pla", "quality": "standard", "supports": true,
               "overrides": {"sparse_infill_density": 15, "wall_loops": "3"}})
    }

    #[tokio::test]
    async fn slices_stores_blobs_and_writes_the_gcode_next_to_the_model() {
        let f = Fixture::new();
        std::fs::create_dir_all(f.workspace.join("sub")).unwrap();
        std::fs::write(f.workspace.join("sub/arm.stl"), b"solid arm").unwrap();
        let out = run(&f, input(&at(&f, "sub/arm.stl"))).await.unwrap();

        assert!(
            out["gcode_path"]
                .as_str()
                .unwrap()
                .ends_with("sub/arm.gcode"),
            "{out}"
        );
        let on_disk = std::fs::read(f.workspace.join("sub/arm.gcode")).unwrap();
        assert!(String::from_utf8(on_disk).unwrap().contains("sliced PLA"));
        let gcode_sha = out["gcode"]["sha256"].as_str().unwrap();
        assert_eq!(out["viewer"], viewer("gcode", gcode_sha));
        assert_eq!(out["summary"]["material"], "PLA");
        assert_eq!(out["summary"]["supports"], "yes");
        assert_eq!(out["summary"]["file"], "arm.gcode");
        assert_eq!(out["summary"]["print_time"], "1 h 2 min");
        assert_eq!(out["summary"]["weight_g"], 4.47);
        assert_eq!(out["summary"]["layers"], 2);
        let model_sha = out["model"]["sha256"].as_str().unwrap();
        assert!(f.blobs.exists(gcode_sha).await.unwrap());
        assert!(f.blobs.exists(model_sha).await.unwrap());

        let seen = f.slicer.seen.lock().unwrap();
        assert_eq!(
            seen[0].material, "PLA",
            "material uses the preset's spelling"
        );
        assert!(seen[0].supports);
        assert_eq!(seen[0].overrides["sparse_infill_density"], "15");
        assert_eq!(seen[0].overrides["wall_loops"], "3");
    }

    #[tokio::test]
    async fn rejects_paths_outside_the_project_folders() {
        let f = Fixture::new();
        std::fs::write(f.dir.path().join("secret.stl"), b"solid").unwrap();
        let outside = f.dir.path().join("secret.stl").display().to_string();
        for bad in [
            outside.as_str(),
            &format!("{}/../secret.stl", f.workspace.display()),
        ] {
            let err = run(&f, input(bad)).await.unwrap_err();
            assert!(
                matches!(&err, ToolError::InvalidInput(m) if m.contains("outside the folders")),
                "{bad}: {err:?}"
            );
        }
        assert!(
            f.slicer.seen.lock().unwrap().is_empty(),
            "nothing reached the slicer"
        );
        assert!(!f.dir.path().join("secret.gcode").exists());
    }

    #[tokio::test]
    async fn rejects_relative_paths_and_says_to_use_absolute_ones() {
        let f = Fixture::new();
        let err = run(&f, input("part.stl")).await.unwrap_err();
        assert!(
            matches!(&err, ToolError::InvalidInput(m) if m.contains("ABSOLUTE")),
            "{err:?}"
        );
        assert!(f.slicer.seen.lock().unwrap().is_empty());
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn rejects_symlink_escapes() {
        let f = Fixture::new();
        std::fs::write(f.dir.path().join("secret.stl"), b"solid").unwrap();
        std::os::unix::fs::symlink(
            f.dir.path().join("secret.stl"),
            f.workspace.join("link.stl"),
        )
        .unwrap();
        let err = run(&f, input(&at(&f, "link.stl"))).await.unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("outside")));
    }

    #[tokio::test]
    async fn rejects_other_file_types_and_unknown_presets() {
        let f = Fixture::new();
        std::fs::write(f.workspace.join("notes.txt"), b"hi").unwrap();
        assert!(matches!(
            run(&f, input(&at(&f, "notes.txt"))).await.unwrap_err(),
            ToolError::InvalidInput(m) if m.contains("STL or 3MF")
        ));
        let mut bad = input(&at(&f, "part.stl"));
        bad["preset_family"] = json!("prusa");
        assert!(matches!(
            run(&f, bad).await.unwrap_err(),
            ToolError::InvalidInput(m) if m.contains("elegoo-cc2")
        ));
        let mut bad = input(&at(&f, "part.stl"));
        bad["material"] = json!("unobtanium");
        assert!(matches!(
            run(&f, bad).await.unwrap_err(),
            ToolError::InvalidInput(m) if m.contains("PLA, PETG, ABS")
        ));
        let mut bad = input(&at(&f, "part.stl"));
        bad["quality"] = json!("extra_draft");
        assert!(run(&f, bad).await.is_err(), "not offered by this family");
    }

    #[tokio::test]
    async fn a_slicer_failure_is_reported_plainly() {
        let f = Fixture::new();
        *f.slicer.fail.lock().unwrap() = Some("mesh is not manifold".into());
        let err = run(&f, input(&at(&f, "part.stl"))).await.unwrap_err();
        assert!(
            matches!(err, ToolError::Failed(m) if m.contains("not manifold") && m.contains("Nothing was printed"))
        );
        assert!(!f.workspace.join("part.gcode.bak").exists());
    }

    #[tokio::test]
    async fn list_presets_returns_metadata_and_filters_by_query() {
        let f = Fixture::new();
        let tool = ListPresets::new(&f.deps());
        let all = tool
            .call(&f.ctx(PermissionMode::Ask), json!({}))
            .await
            .unwrap();
        assert_eq!(all["count"], 1);
        assert_eq!(all["families"][0]["preset_family"], "elegoo-cc2");
        assert_eq!(all["families"][0]["model"], "Elegoo Centauri Carbon 2");
        assert_eq!(all["families"][0]["build_volume_mm"]["x"], 256.0);
        assert!((all["families"][0]["nozzle_diameter_mm"].as_f64().unwrap() - 0.4).abs() < 1e-6);

        let hit = tool
            .call(&f.ctx(PermissionMode::Ask), json!({"query": "Centauri"}))
            .await
            .unwrap();
        assert_eq!(hit["count"], 1);

        let miss = tool
            .call(&f.ctx(PermissionMode::Ask), json!({"query": "nonexistent"}))
            .await
            .unwrap();
        assert_eq!(miss["count"], 0);
        assert_eq!(miss["families"], json!([]));
    }
}
