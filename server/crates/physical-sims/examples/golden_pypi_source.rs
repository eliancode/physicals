//! Records the PyPI half (names, wheel tags, the resolver with a fake index, wheel unpacking) and source builds.
//! `cargo run --release -p physical-sims --example golden_pypi_source` (no network).

mod support;

use physical_sims::pypi::*;
use physical_sims::{Catalog, SimError, Store};
use serde_json::{Value, json};
use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::io::Write;
use std::os::unix::fs::{MetadataExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::str::FromStr;
use support::*;

type Wheels = Vec<(&'static str, Option<&'static str>, bool)>; // file, requires_python, yanked
type FakeIndex = BTreeMap<&'static str, Vec<(&'static str, Wheels, Vec<&'static str>)>>;

struct Fake(FakeIndex);

impl Index for Fake {
    async fn releases(&self, name: &str) -> Result<Vec<Release>, SimError> {
        let list = self
            .0
            .get(name)
            .ok_or_else(|| SimError::Pypi(format!("PyPI has no `{name}`")))?;
        Ok(list
            .iter()
            .map(|(v, wheels, _)| Release {
                version: pep440_rs::Version::from_str(v).unwrap(),
                files: wheels
                    .iter()
                    .map(|(f, rp, yanked)| WheelFile {
                        filename: f.to_string(),
                        url: format!("https://files.invalid/{f}"),
                        sha256: "0".repeat(64),
                        requires_python: rp.map(str::to_string),
                        yanked: *yanked,
                    })
                    .collect(),
            })
            .collect())
    }
    async fn requires(&self, name: &str, version: &str) -> Result<Vec<String>, SimError> {
        Ok(self.0[name]
            .iter()
            .find(|(v, _, _)| *v == version)
            .map(|(_, _, r)| r.iter().map(|s| s.to_string()).collect())
            .unwrap_or_default())
    }
}

fn python_env(prefix: &Path) -> PythonEnv {
    let site = prefix.join("lib/python3.12/site-packages");
    PythonEnv {
        version: [3, 12, 7],
        purelib: site.clone(),
        platlib: site,
        scripts: prefix.join("bin"),
        include: prefix.join("include/python3.12"),
        data: prefix.to_path_buf(),
        glibc: "glibc 2.39".into(),
        installed: BTreeMap::from([
            ("numpy".into(), "2.1.0".into()),
            ("Rich".into(), "13.9.0".into()),
            ("typing_extensions".into(), "4.0".into()),
        ]),
    }
}

fn py_wheel(name: &'static str) -> (&'static str, Option<&'static str>, bool) {
    (name, None, false)
}

async fn resolver() -> Value {
    let w = |f: &'static str| vec![py_wheel(f)];
    let scenarios: Vec<(&str, Vec<&str>, FakeIndex)> = vec![
        (
            "tree_keeps_conda_skips_other_platforms_and_extras",
            vec!["taichi ==1.7.4"],
            BTreeMap::from([
                (
                    "taichi",
                    vec![(
                        "1.7.4",
                        w("taichi-1.7.4-cp312-cp312-manylinux_2_27_x86_64.whl"),
                        vec![
                            "numpy",
                            "rich",
                            "dill",
                            "colorama ; sys_platform == \"win32\"",
                            "pytest ; extra == \"test\"",
                            "typing-extensions ; python_version < \"3.8\"",
                        ],
                    )],
                ),
                (
                    "dill",
                    vec![
                        ("0.3.8", w("dill-0.3.8-py3-none-any.whl"), vec![]),
                        ("0.4.0rc1", w("dill-0.4.0rc1-py3-none-any.whl"), vec![]),
                        ("0.3.9", w("dill-0.3.9.tar.gz"), vec![]),
                    ],
                ),
            ]),
        ),
        (
            "extras_pull_their_dependencies_once",
            vec!["a ==1.0"],
            BTreeMap::from([
                (
                    "a",
                    vec![(
                        "1.0",
                        w("a-1.0-py3-none-any.whl"),
                        vec!["b[fast]", "b[fast]", "b"],
                    )],
                ),
                (
                    "b",
                    vec![(
                        "2.0",
                        w("b-2.0-py3-none-any.whl"),
                        vec!["d", "c ; extra == \"fast\"", "d ; extra == \"fast\""],
                    )],
                ),
                ("c", vec![("3.0", w("c-3.0-py3-none-any.whl"), vec![])]),
                ("d", vec![("1", w("d-1-py3-none-any.whl"), vec![])]),
            ]),
        ),
        (
            "names_are_normalized",
            vec!["Foo_Bar.baz ==1.0"],
            BTreeMap::from([(
                "foo-bar-baz",
                vec![(
                    "1.0",
                    w("Foo_Bar.baz-1.0-py3-none-any.whl"),
                    vec!["Typing.Extensions>=3"],
                )],
            )]),
        ),
        (
            "skips_yanked_wrong_python_and_prefers_specific_wheel",
            vec!["a"],
            BTreeMap::from([(
                "a",
                vec![
                    ("3.0", vec![("a-3.0-py3-none-any.whl", None, true)], vec![]),
                    (
                        "2.0",
                        vec![("a-2.0-py3-none-any.whl", Some(">=3.13"), false)],
                        vec![],
                    ),
                    (
                        "1.0",
                        vec![
                            ("a-1.0-py3-none-any.whl", Some(">=3.8"), false),
                            ("a-1.0-cp312-cp312-manylinux_2_17_x86_64.whl", None, false),
                            ("a-1.0-cp312-abi3-linux_x86_64.whl", None, false),
                        ],
                        vec![],
                    ),
                ],
            )]),
        ),
        (
            "unparsable_requires_python_is_accepted",
            vec!["a"],
            BTreeMap::from([(
                "a",
                vec![(
                    "1.0",
                    vec![("a-1.0-py3-none-any.whl", Some(">=3.*garbage"), false)],
                    vec![],
                )],
            )]),
        ),
        (
            "prerelease_only_when_asked",
            vec!["a >=2.0rc1"],
            BTreeMap::from([(
                "a",
                vec![
                    ("2.0rc2", w("a-2.0rc2-py3-none-any.whl"), vec![]),
                    ("1.0", w("a-1.0-py3-none-any.whl"), vec![]),
                ],
            )]),
        ),
        (
            "conflict",
            vec!["a ==1.0"],
            BTreeMap::from([
                (
                    "a",
                    vec![("1.0", w("a-1.0-py3-none-any.whl"), vec!["c >=2", "b"])],
                ),
                (
                    "b",
                    vec![("1.0", w("b-1.0-py3-none-any.whl"), vec!["c <2"])],
                ),
                (
                    "c",
                    vec![
                        ("2.5", w("c-2.5-py3-none-any.whl"), vec![]),
                        ("1.5", w("c-1.5-py3-none-any.whl"), vec![]),
                    ],
                ),
            ]),
        ),
        ("conflicts_with_conda", vec!["numpy >=3"], BTreeMap::new()),
        (
            "no_wheel",
            vec!["s ==1.0"],
            BTreeMap::from([(
                "s",
                vec![(
                    "1.0",
                    vec![
                        py_wheel("s-1.0.tar.gz"),
                        py_wheel("s-1.0-cp312-cp312-win_amd64.whl"),
                    ],
                    vec![],
                )],
            )]),
        ),
        ("unknown_project", vec!["nothing"], BTreeMap::new()),
        (
            "url_requirement",
            vec!["a @ https://example.invalid/a.whl"],
            BTreeMap::new(),
        ),
    ];
    let env = python_env(Path::new("/env"));
    let mut out = Vec::new();
    for (name, roots, index) in scenarios {
        let index_json: Value = index.iter().map(|(n, rels)| (n.to_string(), json!(rels.iter().map(|(v, files, req)| json!({"version": v,
            "files": files.iter().map(|(f, rp, y)| json!({"filename": f, "requires_python": rp, "yanked": y})).collect::<Vec<_>>(), "requires_dist": req})).collect::<Vec<_>>()))).collect::<serde_json::Map<_, _>>().into();
        let roots: Vec<String> = roots.iter().map(|s| s.to_string()).collect();
        let (picks, error) = match resolve(&Fake(index), &env, &roots).await {
            Ok(p) => (Some(p.iter().map(|p| json!({"name": p.name, "version": p.version.to_string(), "file": p.file.filename})).collect::<Vec<_>>()), None),
            Err(e) => (None, Some(e.to_string())),
        };
        out.push(json!({"name": name, "roots": roots, "index": index_json, "picks": picks, "error": error}));
    }
    json!({"python_env": {"version": env.version, "glibc": env.glibc, "installed": env.installed}, "scenarios": out})
}

fn pure() -> Value {
    let names = [
        "Foo_Bar.baz",
        "foo--bar",
        "_x_",
        "A.-_B",
        "typing_extensions",
        "Ünï_Code",
        "x-",
        "",
    ];
    let tags = supported_tags((3, 12), (2, 17));
    let mut ordered: Vec<(&usize, &(String, String, String))> =
        tags.iter().map(|(k, v)| (v, k)).collect();
    ordered.sort();
    let new = supported_tags((3, 12), (2, 39));
    let files = [
        "taichi-1.7.4-cp312-cp312-manylinux_2_27_x86_64.whl",
        "x-1-cp39-abi3-manylinux2014_x86_64.whl",
        "x-1-cp32-abi3-manylinux1_x86_64.whl",
        "x-1-cp313-abi3-linux_x86_64.whl",
        "rich-13-py3-none-any.whl",
        "x-1-py2.py3-none-any.whl",
        "x-1-1build-cp312-cp312-manylinux1_x86_64.whl",
        "x-1-cp312-cp312-manylinux_2_17_x86_64.manylinux2014_x86_64.whl",
        "x-1-cp311-cp311-manylinux_2_17_x86_64.whl",
        "x-1-cp312-cp312-macosx_11_0_arm64.whl",
        "x-1-cp312-cp312-manylinux_2_40_x86_64.whl",
        "x-1-cp312-cp312-musllinux_1_2_x86_64.whl",
        "x-1-py311-none-any.whl",
        "x-1-py312-none-linux_x86_64.whl",
        "x-1-cp312-none-any.whl",
        "x-1.tar.gz",
        "x-1-none-any.whl",
    ];
    let entry_points = [
        "[console_scripts]\ndemo = demo:main\n# c = d:e\n; f = g:h\nbad/name = a:b\n = a:b\n\n[gui_scripts]\ngui=pkg.mod:App.run [extra]\n[other]\nx = y:z\n",
        "a = b:c\n",
        "  [console_scripts]  \r\n  spaced  =  m : f  \r\n",
    ];
    let targets = [
        "demo:main",
        "pkg.cli:app.run [extra]",
        "pkg.cli",
        "pkg;rm:x",
        "m:",
        ":f",
        "m .x:f",
        " m : f ",
        "é:ü",
        "a..b:c",
    ];
    json!({
        "normalize": names.iter().map(|n| json!([n, normalize(n)])).collect::<Vec<_>>(),
        "supported_tags_py312_glibc217_best_first": ordered.iter().map(|(_, (a, b, c))| format!("{a}-{b}-{c}")).collect::<Vec<_>>(),
        "wheel_rank_py312_glibc239": files.iter().map(|f| json!([f, wheel_rank(f, &new)])).collect::<Vec<_>>(),
        "console_scripts": entry_points.iter().map(|t| json!({"text": t, "scripts": console_scripts(t)})).collect::<Vec<_>>(),
        "entry_point_script_python_/env/bin/python": targets.iter().map(|t| json!([t, entry_point_script(Path::new("/env/bin/python"), t)])).collect::<Vec<_>>(),
    })
}

fn tree(root: &Path) -> Vec<Value> {
    fn walk(root: &Path, dir: &Path, out: &mut Vec<Value>) {
        let mut entries: Vec<PathBuf> = fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().path())
            .collect();
        entries.sort();
        for p in entries {
            let m = fs::symlink_metadata(&p).unwrap();
            let rel = p.strip_prefix(root).unwrap().to_string_lossy().into_owned();
            let mode = format!("{:o}", m.mode() & 0o7777);
            if m.is_symlink() {
                out.push(
                    json!({"path": rel, "type": "symlink", "target": fs::read_link(&p).unwrap()}),
                );
            } else if m.is_dir() {
                out.push(json!({"path": rel, "type": "dir", "mode": mode}));
                walk(root, &p, out);
            } else {
                out.push(json!({"path": rel, "type": "file", "mode": mode, "content": String::from_utf8_lossy(&fs::read(&p).unwrap()).replace(SCRATCH, "{SCRATCH}")}));
            }
        }
    }
    let mut out = Vec::new();
    walk(root, root, &mut out);
    out
}

fn zip_of(path: &Path, files: &[(&str, &str, u32)]) {
    let mut z = zip::ZipWriter::new(fs::File::create(path).unwrap());
    for (name, body, mode) in files {
        z.start_file(
            *name,
            zip::write::SimpleFileOptions::default().unix_permissions(*mode),
        )
        .unwrap();
        z.write_all(body.as_bytes()).unwrap();
    }
    z.finish().unwrap();
}

fn wheels() -> Value {
    let cases: Vec<(&str, Vec<(&str, &str, u32)>)> = vec![
        (
            "purelib_with_data_and_scripts",
            vec![
                ("demo/__init__.py", "def main():\n    return 0\n", 0o644),
                ("demo/tool.so", "so", 0o755),
                (
                    "demo-1.0.dist-info/WHEEL",
                    "Wheel-Version: 1.0\nroot-is-purelib: TRUE\n",
                    0o644,
                ),
                ("demo-1.0.dist-info/METADATA", "Name: demo\n", 0o600),
                ("demo-1.0.dist-info/RECORD", "", 0o644),
                (
                    "demo-1.0.dist-info/entry_points.txt",
                    "[console_scripts]\ndemo = demo:main\n\n[other]\nx = y:z\n",
                    0o644,
                ),
                (
                    "demo-1.0.data/scripts/tool",
                    "#!python\nprint('hi')\n",
                    0o644,
                ),
                (
                    "demo-1.0.data/scripts/wtool",
                    "#!pythonw -x\nprint('hi')\n",
                    0o644,
                ),
                ("demo-1.0.data/scripts/sh", "#!/bin/sh\n", 0o644),
                ("demo-1.0.data/data/share/demo/info.txt", "data", 0o644),
                ("demo-1.0.data/headers/demo.h", "h", 0o644),
                ("demo-1.0.data/purelib/pure.py", "p", 0o644),
                ("demo-1.0.data/platlib/plat.py", "q", 0o644),
            ],
        ),
        ("no_wheel_file", vec![("demo/__init__.py", "", 0o644)]),
        (
            "unsafe_path",
            vec![
                ("demo-1.0.dist-info/WHEEL", "Root-Is-Purelib: true\n", 0o644),
                ("../../escape.txt", "x", 0o644),
            ],
        ),
        (
            "unknown_scheme",
            vec![
                ("demo-1.0.dist-info/WHEEL", "Root-Is-Purelib: true\n", 0o644),
                ("demo-1.0.data/other/x", "x", 0o644),
            ],
        ),
        (
            "stray_data_file",
            vec![
                ("demo-1.0.dist-info/WHEEL", "Root-Is-Purelib: true\n", 0o644),
                ("demo-1.0.data/x", "x", 0o644),
            ],
        ),
        (
            "bad_entry_point",
            vec![
                ("demo-1.0.dist-info/WHEEL", "Root-Is-Purelib: true\n", 0o644),
                (
                    "demo-1.0.dist-info/entry_points.txt",
                    "[console_scripts]\nd = demo\n",
                    0o644,
                ),
            ],
        ),
    ];
    let mut out = Vec::new();
    for (name, files) in cases {
        let root = scratch("wheel");
        let prefix = root.join("env");
        fs::create_dir_all(&prefix).unwrap();
        let wheel = root.join("demo-1.0-py3-none-any.whl");
        zip_of(&wheel, &files);
        let error = install_wheel(&python_env(&prefix), &prefix, &wheel, "demo")
            .err()
            .map(|e| e.to_string().replace(SCRATCH, "{SCRATCH}"));
        out.push(json!({"name": name, "zip_entries": files.iter().map(|(n, b, m)| json!({"name": n, "content": b, "mode": format!("{m:o}")})).collect::<Vec<_>>(),
            "installed_name": "demo", "error": error, "env_tree": tree(&prefix)}));
    }
    json!(out)
}

async fn source() -> Value {
    let base = Catalog::builtin().unwrap().get("elmer").unwrap().clone();
    let real_steps = base.source.clone().unwrap().build;
    let mut out = Vec::new();
    let sh = |s: &str| vec!["sh".to_string(), "-c".to_string(), s.to_string()];
    let cases: Vec<(&str, &str, Vec<Vec<String>>)> = vec![
        (
            "succeeds_tar_gz_single_top_folder",
            "demo-1.0.tar.gz",
            vec![
                vec![
                    "cp".into(),
                    "{src}/hello.sh".into(),
                    "{prefix}/bin/hello".into(),
                ],
                sh("echo jobs={jobs} build={build} src={src}; echo to-stderr >&2; pwd"),
                vec!["mytool".into(), "from-env-bin".into()],
            ],
        ),
        ("succeeds_zip", "demo-1.0.zip", vec![sh("ls {src}")]),
        (
            "step_fails",
            "demo-1.0.tar.gz",
            vec![
                sh("echo one"),
                sh("seq 1 50; echo broken >&2; exit 3"),
                sh("echo never"),
            ],
        ),
        (
            "program_missing",
            "demo-1.0.tar.gz",
            vec![vec!["no-such-program-xyz".into()]],
        ),
    ];
    for (name, archive, build) in cases {
        let root = scratch("source");
        let store = Store::new(root.join("store"));
        store.ensure_dirs().unwrap();
        let prefix = store.env_dir("demo");
        fs::create_dir_all(prefix.join("bin")).unwrap();
        fs::write(prefix.join("bin/mytool"), "#!/bin/sh\necho mytool $@\n").unwrap();
        fs::set_permissions(prefix.join("bin/mytool"), fs::Permissions::from_mode(0o755)).unwrap();
        let tmp = root.join(archive);
        let files = [
            ("demo-1.0/hello.sh", "echo hi\n", 0o755u32),
            ("demo-1.0/README", "x", 0o644),
        ];
        if archive.ends_with(".zip") {
            zip_of(&tmp, &files);
        } else {
            let gz = flate2::write::GzEncoder::new(
                fs::File::create(&tmp).unwrap(),
                flate2::Compression::fast(),
            );
            let mut t = tar::Builder::new(gz);
            for (n, b, mode) in files {
                let mut h = tar::Header::new_gnu();
                h.set_size(b.len() as u64);
                h.set_mode(mode);
                h.set_cksum();
                t.append_data(&mut h, n, b.as_bytes()).unwrap();
            }
            t.into_inner().unwrap().finish().unwrap();
        }
        let sha = {
            use sha2::Digest;
            hex::encode(sha2::Sha256::digest(fs::read(&tmp).unwrap()))
        };
        // Put the archive in the cache under its cache name, so nothing is downloaded.
        let cached = store
            .pkgs_dir()
            .join("source")
            .join(format!("{}-{archive}", &sha[..12]));
        fs::create_dir_all(cached.parent().unwrap()).unwrap();
        fs::rename(&tmp, &cached).unwrap();
        let mut entry = base.clone();
        entry.id = "demo".into();
        entry.version = "1.0".into();
        let src = physical_sims::catalog::Source {
            url: format!("https://example.invalid/{archive}"),
            sha256: sha.clone(),
            build: build.clone(),
            approx_build_minutes: 1,
        };
        let env = HashMap::from([("PATH".to_string(), "/usr/bin:/bin".to_string())]);
        let result = physical_sims::source::build(&store, &entry, &src, &prefix, &env).await;
        let jobs = std::thread::available_parallelism().unwrap().get();
        let clean = |s: String| {
            s.replace(SCRATCH, "{SCRATCH}")
                .replace(&format!("jobs={jobs}"), "jobs={JOBS}")
                .replace(&sha, "{SHA256}")
                .replace(&sha[..12], "{SHA256_12}")
        };
        let log =
            fs::read_to_string(physical_sims::source::build_log_path(&store, "demo")).unwrap();
        out.push(json!({"name": name, "archive": archive, "build": build,
            "receipt_package": result.as_ref().ok().map(|p| json!({"name": p.name, "version": p.version, "build": p.build, "url": p.url})),
            "error": result.err().map(|e| clean(e.to_string())),
            "build_log_path": "installs/demo.build.log",
            "build_log": clean(log),
            "build_dir_left": store.root().join("build/demo").exists(),
            "store_build_folder_left": store.root().join("build").exists()}));
    }
    json!({"elmer_steps_unexpanded": real_steps, "cases": out})
}

#[tokio::main]
async fn main() {
    let mut pypi = json!({"pure": pure(), "resolver": resolver().await, "wheels": wheels()});
    pypi["index_url"] = json!("https://pypi.org/pypi/{name}/json and /{name}/{version}/json");
    write_json("pypi.json", &pypi);
    write_json("source-build.json", &source().await);
    for d in ["wheel", "source"] {
        let _ = fs::remove_dir_all(format!("{SCRATCH}/{d}"));
    }
}
