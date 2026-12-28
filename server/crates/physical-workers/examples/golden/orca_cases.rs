//! `OrcaSlicer` with the fake CLI: command lines, the files it writes, results and errors.

use crate::{error_json, sha, write, write_json};
use async_trait::async_trait;
use bytes::Bytes;
use physical_store::{BlobStore, Result as StoreResult, StoreError};
use physical_types::BlobRef;
use physical_workers::{OrcaConfig, OrcaSlicer, Quality, SliceRequest, Slicer, find_binary};
use serde_json::{Value, json};
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Duration;

struct Blobs {
    dir: PathBuf,
    last_put: Mutex<Vec<u8>>,
    /// "", "no_local_path", "wrong_local_path" or "put_fails".
    fail: Mutex<String>,
}

#[async_trait]
impl BlobStore for Blobs {
    async fn put(&self, data: Bytes, name: Option<String>, media_type: Option<String>) -> StoreResult<BlobRef> {
        if *self.fail.lock().unwrap() == "put_fails" {
            return Err(StoreError::Other("disk full".into()));
        }
        *self.last_put.lock().unwrap() = data.to_vec();
        Ok(BlobRef { sha256: sha(&data), size: data.len() as u64, name, media_type })
    }
    async fn get(&self, sha256: &str) -> StoreResult<Bytes> {
        Err(StoreError::NotFound(sha256.into()))
    }
    async fn exists(&self, _: &str) -> StoreResult<bool> {
        Ok(false)
    }
    async fn local_path(&self, sha256: &str) -> StoreResult<PathBuf> {
        match self.fail.lock().unwrap().as_str() {
            "no_local_path" => Err(StoreError::NotFound(sha256.into())),
            "wrong_local_path" => Ok(self.dir.join("nowhere")),
            _ => Ok(self.dir.join(sha256)),
        }
    }
}

struct Case {
    name: &'static str,
    model: &'static str,
    model_name: Option<&'static str>,
    media_type: Option<&'static str>,
    family: &'static str,
    material: &'static str,
    quality: Quality,
    supports: bool,
    overrides: &'static [(&'static str, &'static str)],
    timeout_ms: u64,
    /// "fake", "missing", "directory", "not_executable", "bad_interpreter".
    binary: &'static str,
    store: &'static str,
    work_root_is_a_file: bool,
}

const OK: Case = Case {
    name: "ok",
    model: "OK solid part",
    model_name: Some("part.stl"),
    media_type: Some("model/stl"),
    family: "elegoo-cc2",
    material: "PLA",
    quality: Quality::Fine,
    supports: false,
    overrides: &[],
    timeout_ms: 20_000,
    binary: "fake",
    store: "",
    work_root_is_a_file: false,
};

fn cases() -> Vec<Case> {
    let model = |name: &'static str, model: &'static str| Case { name, model, ..OK };
    let named = |name: &'static str, model_name: Option<&'static str>, media_type: Option<&'static str>| Case {
        name,
        model_name,
        media_type,
        ..OK
    };
    vec![
        OK,
        Case { name: "overrides", overrides: &[("outer_wall_speed", "150"), ("nozzle_temperature", "205")], ..OK },
        Case { name: "unknown_override", overrides: &[("no_such_key", "1")], ..OK },
        Case { name: "dual_extruder", family: "bambu-h2d", quality: Quality::Standard, ..OK },
        Case { name: "supports", supports: true, ..OK },
        Case { name: "exit_3", ..model("exit_3", "FAIL please") },
        model("killed_by_signal", "SIGNAL"),
        model("fails_silently", "SILENT"),
        model("fails_stdout_only", "STDOUTONLY"),
        model("error_string", "ERRORSTRING"),
        model("result_not_json", "BADJSON"),
        model("empty_error_string_long_stderr", "EMPTYERROR"),
        model("slice_pass_fails", "FAILSLICE"),
        model("no_gcode", "NOGCODE"),
        model("stability_floating", "STABILITY"),
        Case { name: "stability_with_supports", model: "STABILITY", supports: true, ..OK },
        model("stability_cantilever", "CANTILEVER"),
        Case { name: "cantilever_with_supports", model: "CANTILEVER", supports: true, ..OK },
        model("warnings", "WARN"),
        model("warning_left_from_pass_1", "WARNFIRST"),
        model("long_output", "LONG"),
        model("preview_picture", "PREVIEW"),
        Case { name: "timeout", model: "HANG", timeout_ms: 400, ..OK },
        named("name_upper_case", Some("Part.STL"), None),
        named("name_3mf", Some("my.part.3mf"), Some("model/stl")),
        named("name_obj", Some("part.obj"), None),
        named("media_type_stl", Some("part"), Some("model/stl")),
        named("media_type_3mf", None, Some("application/vnd.ms-package.3dmanufacturing-3dmodel+3mf")),
        named("name_without_stem", Some(".stl"), Some("model/stl")),
        named("step_is_refused", Some("part.step"), Some("model/step")),
        named("nameless_unknown_is_refused", None, None),
        Case { name: "unknown_family", family: "no-such-printer", ..OK },
        Case { name: "unknown_material", material: "Unobtainium", ..OK },
        Case { name: "unknown_quality", family: "sovol-sv08", quality: Quality::Fine, ..OK },
        Case { name: "no_bed_temperature", overrides: &[("textured_plate_temp", "0")], ..OK },
        Case { name: "binary_missing", binary: "missing", ..OK },
        Case { name: "binary_missing_wins_over_bad_request", binary: "missing", family: "no-such-printer", ..OK },
        Case { name: "binary_is_a_directory", binary: "directory", ..OK },
        Case { name: "binary_not_executable", binary: "not_executable", ..OK },
        Case { name: "binary_bad_interpreter", binary: "bad_interpreter", ..OK },
        Case { name: "model_not_in_store", store: "no_local_path", ..OK },
        Case { name: "model_file_gone", store: "wrong_local_path", ..OK },
        Case { name: "gcode_not_stored", store: "put_fails", ..OK },
        Case { name: "work_root_unusable", work_root_is_a_file: true, ..OK },
    ]
}

fn executable(path: &Path, data: &[u8], mode: u32) {
    write(path, data);
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(mode)).unwrap();
}

/// `root/work/slice-<pid>-<n>-<nanos>` becomes `$WORK`, the rest of `root` becomes `$ROOT`.
fn clean(text: &str, root: &Path) -> String {
    let root = root.display().to_string();
    let prefix = format!("{root}/work/slice-");
    let mut s = text.to_owned();
    while let Some(at) = s.find(&prefix) {
        let rest = &s[at + prefix.len()..];
        let end = rest.find(|c: char| !(c.is_ascii_digit() || c == '-')).unwrap_or(rest.len());
        s.replace_range(at..at + prefix.len() + end, "$WORK");
    }
    s.replace(&root, "$ROOT")
}

fn alive(pid: &str) -> bool {
    std::fs::read_to_string(format!("/proc/{}/stat", pid.trim()))
        .is_ok_and(|s| !s.rsplit(')').next().unwrap().trim_start().starts_with('Z'))
}

pub async fn run(dir: &Path, scratch: &Path) {
    let script = std::fs::read(dir.join("fake-orca.sh")).unwrap();
    let preview = std::fs::read(dir.join("preview-project.3mf")).unwrap();
    let mut out = Vec::new();
    for c in cases() {
        let root = scratch.join("orca");
        let _ = std::fs::remove_dir_all(&root);
        let record = root.join("record");
        std::fs::create_dir_all(&record).unwrap();
        let fake = root.join("orca-slicer");
        executable(&fake, &script, 0o755);
        write(&root.join("preview-project.3mf"), &preview);
        let binary = match c.binary {
            "missing" => root.join("no-such-orca"),
            "directory" => root.clone(),
            "not_executable" => {
                let p = root.join("plain");
                executable(&p, &script, 0o644);
                p
            }
            "bad_interpreter" => {
                let p = root.join("broken");
                executable(&p, b"#!/nonexistent/sh\n", 0o755);
                p
            }
            _ => fake,
        };
        let blob_dir = root.join("blobs");
        write(&blob_dir.join(sha(c.model.as_bytes())), c.model);
        let blobs = Arc::new(Blobs { dir: blob_dir, last_put: Mutex::default(), fail: Mutex::new(c.store.into()) });
        let work = root.join("work");
        if c.work_root_is_a_file {
            write(&work, "a file");
        }
        let slicer = OrcaSlicer::new(
            blobs.clone(),
            OrcaConfig { binary: Some(binary), work_root: work.clone(), timeout: Duration::from_millis(c.timeout_ms) },
        );
        let overrides: std::collections::BTreeMap<String, String> =
            c.overrides.iter().map(|(k, v)| (k.to_string(), v.to_string())).collect();
        let request = SliceRequest {
            model: BlobRef {
                sha256: sha(c.model.as_bytes()),
                size: c.model.len() as u64,
                name: c.model_name.map(str::to_owned),
                media_type: c.media_type.map(str::to_owned),
            },
            preset_family: c.family.into(),
            material: c.material.into(),
            quality: c.quality,
            supports: c.supports,
            overrides,
        };
        let mut entry = json!({
            "name": c.name, "model_text": c.model, "request": request, "timeout_ms": c.timeout_ms,
            "binary": c.binary, "store": c.store, "work_root_is_a_file": c.work_root_is_a_file,
        });
        match slicer.slice(request).await {
            Ok(r) => {
                let gcode = blobs.last_put.lock().unwrap().clone();
                let mut ok = json!({"gcode": r.gcode});
                if c.model == "PREVIEW" {
                    // The PNG bytes depend on the encoder; see thumbnail/embed.json for the pixels.
                    let text = String::from_utf8(gcode).unwrap();
                    assert!(text.contains("; thumbnail begin "));
                    ok["gcode"]["sha256"] = Value::Null;
                    ok["gcode"]["size"] = Value::Null;
                    ok["picture_sizes"] = json!(
                        text.lines()
                            .filter_map(|l| l.strip_prefix("; thumbnail begin "))
                            .map(|l| l.split(' ').next().unwrap().to_owned())
                            .collect::<Vec<_>>()
                    );
                }
                entry["result"] = json!({"ok": ok});
                entry["log"] = json!(clean(&r.log, &root));
            }
            Err(e) => {
                let mut err = error_json(&e);
                err["text"] = json!(clean(err["text"].as_str().unwrap(), &root));
                entry["result"] = json!({"error": err});
            }
        }
        let mut calls = Vec::new();
        for n in [1, 2] {
            let read = |ext: &str| std::fs::read_to_string(record.join(format!("pass{n}.{ext}")));
            let Ok(argv) = read("argv") else { continue };
            calls.push(json!({
                "argv": argv.lines().map(|a| clean(a, &root)).collect::<Vec<_>>(),
                "cwd": clean(read("cwd").unwrap().trim_end(), &root),
                "APPIMAGE_EXTRACT_AND_RUN": read("env").unwrap(),
                "work_dir_holds": read("ls").unwrap().lines().collect::<Vec<_>>(),
            }));
        }
        entry["calls"] = json!(calls);
        let mut files = serde_json::Map::new();
        for name in ["machine.json", "process.json", "filament.json"] {
            if let Ok(data) = std::fs::read(record.join(name)) {
                let file = format!("files/{}.json", &sha(&data)[..16]);
                write(&dir.join(&file), &data);
                files.insert(name.into(), json!(file));
            }
        }
        if !files.is_empty() {
            entry["files"] = Value::Object(files);
        }
        if !c.work_root_is_a_file {
            entry["work_dirs_left"] = json!(std::fs::read_dir(&work).map_or(0, |d| d.count()));
        }
        if let Ok(pid) = std::fs::read_to_string(record.join("sleep.pid")) {
            tokio::time::sleep(Duration::from_millis(100)).await;
            entry["grandchild_alive_after"] = json!(alive(&pid));
        }
        out.push(entry);
    }
    write_json(&dir.join("cases.json"), &json!(out));
}

/// Where the binary is looked for. Changes HOME and PATH, so it runs while nothing else does.
pub fn find(dir: &Path, scratch: &Path) {
    let root = scratch.join("find");
    let (home, path) = (std::env::var_os("HOME"), std::env::var_os("PATH"));
    // (name, files, directories, configured path, PATH entries); HOME is `home`.
    type Case = (&'static str, &'static [&'static str], &'static [&'static str], Option<&'static str>, &'static [&'static str]);
    let cases: &[Case] = &[
        ("configured", &["x/orca", "home/Applications/OrcaSlicer_9.AppImage"], &[], Some("x/orca"), &["bin"]),
        ("configured_missing_no_fallback", &["home/Applications/OrcaSlicer_9.AppImage", "bin/orca-slicer"], &[], Some("x/orca"), &["bin"]),
        ("configured_is_a_directory", &[], &["x/orca"], Some("x/orca"), &[]),
        ("last_appimage_by_name", &["home/Applications/OrcaSlicer_2.10.AppImage", "home/Applications/OrcaSlicer_2.5.AppImage",
            "home/Applications/OrcaSlicer.txt", "home/Applications/orcaslicer_z.AppImage", "bin/orca-slicer"],
            &["home/Applications/OrcaSlicer_z.AppImage"], None, &["bin"]),
        ("path_name_order", &["b/orca-slicer", "a/orcaslicer", "a/OrcaSlicer"], &[], None, &["a", "b"]),
        ("path_second_name", &["b/orcaslicer", "a/OrcaSlicer"], &[], None, &["a", "b"]),
        ("path_third_name", &["a/OrcaSlicer"], &[], None, &["a", "b"]),
        ("path_first_directory", &["a/orca-slicer", "b/orca-slicer"], &[], None, &["b", "a"]),
        ("none", &["bin/other"], &["bin/orca-slicer"], None, &["bin"]),
    ];
    let mut out = Vec::new();
    for (name, files, dirs, configured, path_dirs) in cases {
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        for d in *dirs {
            std::fs::create_dir_all(root.join(d)).unwrap();
        }
        for f in *files {
            write(&root.join(f), "x");
        }
        let joined = std::env::join_paths(path_dirs.iter().map(|d| root.join(d))).unwrap();
        // SAFETY: no other thread runs here.
        unsafe {
            std::env::set_var("HOME", root.join("home"));
            std::env::set_var("PATH", joined);
        }
        let result = find_binary(&OrcaConfig {
            binary: configured.map(|c| root.join(c)),
            ..OrcaConfig::default()
        });
        let result = match result {
            Ok(p) => json!({"ok": clean(&p.display().to_string(), &root)}),
            Err(e) => {
                let mut err = error_json(&e);
                err["text"] = json!(clean(err["text"].as_str().unwrap(), &root));
                json!({"error": err})
            }
        };
        out.push(json!({"name": name, "files": files, "directories": dirs, "configured": configured,
                        "PATH": path_dirs, "HOME": "home", "result": result}));
    }
    // SAFETY: as above.
    unsafe {
        if let Some(h) = home {
            std::env::set_var("HOME", h);
        }
        if let Some(p) = path {
            std::env::set_var("PATH", p);
        }
    }
    write_json(&dir.join("find_binary.json"), &json!(out));
}
