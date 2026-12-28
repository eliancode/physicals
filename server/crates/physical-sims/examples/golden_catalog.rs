//! Records the catalog, its validation errors, every `SimError` text, the status rules and the store's JSON shapes.
//! `cargo run --release -p physical-sims --example golden_catalog` (no network).

mod support;

use physical_sims::*;
use serde_json::{Value, json};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use support::*;

const BASE: &str = r#"id = "demo"
name = "Demo"
version = "1.0"
summary = "A demo."
domains = ["fea"]
homepage = "https://example.invalid"
license = "MIT"
gpu = "none"
approx_size_mb = 1
platforms = ["linux-64"]
channels = ["conda-forge"]
specs = ["demo ==1.0"]
programs = ["demo"]

[results]
formats = ["vtu"]
how = "Read it."

[check]
program = "demo"
args = ["-v"]
expect = "1.0"

[usage]
notes = "Notes."
"#;

fn edit(from: &str, to: &str) -> String {
    assert!(BASE.contains(from), "{from}");
    BASE.replacen(from, to, 1)
}

fn with_source(url: &str, sha: &str, build: &str) -> String {
    edit(
        "\n[results]",
        &format!(
            "\n[source]\nurl = \"{url}\"\nsha256 = \"{sha}\"\nbuild = {build}\napprox_build_minutes = 1\n\n[results]"
        ),
    )
}

fn validation() -> Value {
    let sha = "0".repeat(64);
    let url = "https://example.invalid/demo-1.0.tar.gz";
    let ok_build = r#"[["make"]]"#;
    let long = |n: usize| "x".repeat(n);
    let cases: Vec<(&str, &str, String)> = vec![
        ("valid_base", "demo.toml", BASE.to_string()),
        ("file_name_mismatch", "other.toml", BASE.to_string()),
        (
            "id_uppercase",
            "Demo.toml",
            edit("id = \"demo\"", "id = \"Demo\""),
        ),
        (
            "id_underscore",
            "de_mo.toml",
            edit("id = \"demo\"", "id = \"de_mo\""),
        ),
        ("id_empty", ".toml", edit("id = \"demo\"", "id = \"\"")),
        (
            "specs_empty",
            "demo.toml",
            edit("specs = [\"demo ==1.0\"]", "specs = []"),
        ),
        (
            "first_spec_unpinned",
            "demo.toml",
            edit("demo ==1.0", "demo >=1.0"),
        ),
        (
            "first_spec_other_version",
            "demo.toml",
            edit("demo ==1.0", "demo ==1.1"),
        ),
        (
            "pypi_first_unpinned",
            "demo.toml",
            edit("programs =", "pypi = [\"demo >=1\"]\nprograms ="),
        ),
        (
            "pypi_second_unpinned",
            "demo.toml",
            edit(
                "programs =",
                "pypi = [\"demo ==1.0\", \"other\"]\nprograms =",
            ),
        ),
        (
            "source_and_pypi",
            "demo.toml",
            with_source(url, &sha, ok_build).replacen(
                "programs =",
                "pypi = [\"demo ==1.0\"]\nprograms =",
                1,
            ),
        ),
        (
            "source_url_http",
            "demo.toml",
            with_source("http://example.invalid/demo-1.0.tar.gz", &sha, ok_build),
        ),
        (
            "source_url_no_version",
            "demo.toml",
            with_source("https://example.invalid/demo.tar.gz", &sha, ok_build),
        ),
        (
            "source_url_bz2",
            "demo.toml",
            with_source("https://example.invalid/demo-1.0.tar.bz2", &sha, ok_build),
        ),
        (
            "source_sha_short",
            "demo.toml",
            with_source(url, "abc", ok_build),
        ),
        (
            "source_sha_uppercase",
            "demo.toml",
            with_source(url, &"A".repeat(64), ok_build),
        ),
        (
            "source_build_empty",
            "demo.toml",
            with_source(url, &sha, "[]"),
        ),
        (
            "source_build_empty_command",
            "demo.toml",
            with_source(url, &sha, "[[\"make\"], []]"),
        ),
        (
            "unknown_domain",
            "demo.toml",
            edit("[\"fea\"]", "[\"fea\", \"magic\"]"),
        ),
        (
            "domains_empty",
            "demo.toml",
            edit("domains = [\"fea\"]", "domains = []"),
        ),
        (
            "unknown_format",
            "demo.toml",
            edit("[\"vtu\"]", "[\"stl\"]"),
        ),
        (
            "how_blank",
            "demo.toml",
            edit("how = \"Read it.\"", "how = \"  \""),
        ),
        (
            "how_401_chars",
            "demo.toml",
            edit("how = \"Read it.\"", &format!("how = \"{}\"", long(401))),
        ),
        (
            "how_400_non_ascii_chars_ok",
            "demo.toml",
            edit(
                "how = \"Read it.\"",
                &format!("how = \"{}\"", "é".repeat(400)),
            ),
        ),
        (
            "programs_empty",
            "demo.toml",
            edit("programs = [\"demo\"]", "programs = []"),
        ),
        (
            "check_program_not_listed",
            "demo.toml",
            edit("program = \"demo\"", "program = \"else\""),
        ),
        (
            "wildcard_programs_ok",
            "demo.toml",
            edit("programs = [\"demo\"]", "programs = [\"*\"]").replacen(
                "program = \"demo\"",
                "program = \"else\"",
                1,
            ),
        ),
        (
            "wildcard_plus_one",
            "demo.toml",
            edit("programs = [\"demo\"]", "programs = [\"*\", \"a\"]"),
        ),
        (
            "no_linux",
            "demo.toml",
            edit("[\"linux-64\"]", "[\"osx-arm64\"]"),
        ),
        (
            "channels_empty",
            "demo.toml",
            edit("channels = [\"conda-forge\"]", "channels = []"),
        ),
        (
            "notes_blank",
            "demo.toml",
            edit("notes = \"Notes.\"", "notes = \" \""),
        ),
        (
            "notes_1500_chars",
            "demo.toml",
            edit("notes = \"Notes.\"", &format!("notes = \"{}\"", long(1500))),
        ),
        (
            "notes_1499_chars_ok",
            "demo.toml",
            edit("notes = \"Notes.\"", &format!("notes = \"{}\"", long(1499))),
        ),
        (
            "summary_two_lines",
            "demo.toml",
            edit("summary = \"A demo.\"", "summary = \"a\\nb\""),
        ),
        (
            "summary_120_chars",
            "demo.toml",
            edit(
                "summary = \"A demo.\"",
                &format!("summary = \"{}\"", long(120)),
            ),
        ),
        (
            "everything_wrong",
            "wrong.toml",
            edit("demo ==1.0", "demo")
                .replacen("linux-64", "win-64", 1)
                .replacen("[\"fea\"]", "[]", 1)
                .replacen("[\"vtu\"]", "[\"x\"]", 1)
                .replacen("conda-forge\"]", "conda-forge\"]\nextra_is_refused = 1", 1),
        ),
        (
            "everything_wrong_parses",
            "wrong.toml",
            edit("demo ==1.0", "demo")
                .replacen("linux-64", "win-64", 1)
                .replacen("[\"fea\"]", "[]", 1)
                .replacen("[\"vtu\"]", "[\"x\"]", 1)
                .replacen("channels = [\"conda-forge\"]", "channels = []", 1),
        ),
        // TOML and type errors: the message body comes from the Rust `toml` crate.
        (
            "parse_unknown_field",
            "demo.toml",
            edit("gpu = \"none\"", "gpu = \"none\"\nsurprise = 1"),
        ),
        (
            "parse_missing_field",
            "demo.toml",
            edit("license = \"MIT\"\n", ""),
        ),
        (
            "parse_missing_table",
            "demo.toml",
            edit("[usage]\nnotes = \"Notes.\"\n", ""),
        ),
        (
            "parse_bad_gpu",
            "demo.toml",
            edit("gpu = \"none\"", "gpu = \"maybe\""),
        ),
        (
            "parse_wrong_type",
            "demo.toml",
            edit("approx_size_mb = 1", "approx_size_mb = \"big\""),
        ),
        (
            "parse_negative_size",
            "demo.toml",
            edit("approx_size_mb = 1", "approx_size_mb = -1"),
        ),
        (
            "parse_syntax",
            "demo.toml",
            edit("name = \"Demo\"", "name = \"Demo"),
        ),
        (
            "parse_duplicate_key",
            "demo.toml",
            edit("name = \"Demo\"", "name = \"Demo\"\nname = \"Demo\""),
        ),
        (
            "parse_unknown_check_field",
            "demo.toml",
            edit("expect = \"1.0\"", "expect = \"1.0\"\nx = 1"),
        ),
    ];
    let mut out: Vec<Value> = cases
        .iter()
        .map(|(name, file, toml_text)| {
            let result = Catalog::from_sources(&[(file, toml_text)]);
            let (kind, message, parsed) = match result {
                Ok(c) => ("ok", None, c.all().first().map(|s| serde_json::to_value(s).unwrap())),
                Err(e) => {
                    let m = e.to_string();
                    (if m.contains("does not parse") { "parse" } else { "invalid" }, Some(m), None)
                }
            };
            json!({"name": name, "file": file, "toml": toml_text, "result": kind, "message": message, "parsed": parsed})
        })
        .collect();
    let dup = Catalog::from_sources(&[("demo.toml", BASE), ("demo.toml", BASE)]).unwrap_err();
    out.push(json!({"name": "duplicate_id", "file": "demo.toml twice", "toml": BASE, "result": "invalid", "message": dup.to_string()}));
    json!(out)
}

fn errors() -> Value {
    let s = |x: &str| x.to_string();
    let io = || std::io::Error::from_raw_os_error(13);
    let catalog = Catalog::builtin().unwrap();
    let all: Vec<(&str, SimError)> = vec![
        ("unknown_simulator", catalog.require("nastran").unwrap_err()),
        ("not_installed", SimError::not_installed("calculix", 100)),
        (
            "broken",
            SimError::Broken {
                id: s("x"),
                reason: s("REASON"),
            },
        ),
        (
            "busy",
            SimError::Busy {
                id: s("x"),
                what: s("WHAT"),
            },
        ),
        (
            "busy_generic_lock",
            SimError::from(LockError::Busy { id: s("x") }),
        ),
        (
            "not_enough_disk",
            SimError::NotEnoughDisk {
                needed_mb: 200,
                free_mb: 5,
            },
        ),
        (
            "unsupported_platform",
            SimError::UnsupportedPlatform {
                id: s("x"),
                platform: s("unknown"),
                supported: vec![s("linux-64"), s("osx-64")],
            },
        ),
        (
            "already_installed",
            SimError::AlreadyInstalled { id: s("x") },
        ),
        (
            "check_failed",
            SimError::CheckFailed {
                id: s("x"),
                output: s("L1\nL2"),
            },
        ),
        ("solve", SimError::Solve(s("DETAIL"))),
        ("download", SimError::Download(s("DETAIL"))),
        ("pypi", SimError::Pypi(s("DETAIL"))),
        (
            "build",
            SimError::Build {
                id: s("x"),
                step: 2,
                command: s("make -j8"),
                tail: s("T"),
                log: s("/l"),
            },
        ),
        ("invalid_request", SimError::InvalidRequest(s("DETAIL"))),
        (
            "program_not_allowed",
            SimError::ProgramNotAllowed {
                id: s("x"),
                program: s("rm"),
                allowed: vec![s("a"), s("b")],
            },
        ),
        (
            "program_not_found",
            SimError::ProgramNotFound {
                id: s("x"),
                program: s("a"),
                in_bin: vec![s("b"), s("c")],
            },
        ),
        (
            "program_not_found_empty",
            SimError::ProgramNotFound {
                id: s("x"),
                program: s("a"),
                in_bin: vec![],
            },
        ),
        (
            "too_many_runs",
            SimError::TooManyRuns {
                max: 2,
                running: vec![s("run_a"), s("run_b")],
            },
        ),
        ("run_not_found", SimError::RunNotFound { id: s("run_a") }),
        (
            "run_not_running",
            SimError::RunNotRunning {
                id: s("run_a"),
                state: s("failed"),
            },
        ),
        ("catalog", SimError::Catalog(s("DETAIL"))),
        (
            "data",
            SimError::Data {
                what: s("WHAT"),
                detail: s("DETAIL"),
            },
        ),
        ("io", SimError::io("WHAT", io())),
        ("io_at", SimError::io_at(std::path::Path::new("/a/b"), io())),
    ];
    json!(
        all.iter()
            .map(|(n, e)| json!({"variant": n, "message": e.to_string()}))
            .collect::<Vec<_>>()
    )
}

/// Each status rule: the files put into an empty store, then what `status` answers.
fn statuses() -> Value {
    let catalog = Catalog::builtin().unwrap();
    let entry = catalog.get("calculix").unwrap().clone();
    let receipt = |id: &str, version: &str, specs: &[&str]| {
        serde_json::to_string_pretty(&Receipt {
            id: id.into(),
            catalog_version: version.into(),
            specs: specs.iter().map(|s| s.to_string()).collect(),
            packages: vec![InstalledPackage {
                name: "calculix".into(),
                version: version.into(),
                build: "h1".into(),
                url: "https://example.invalid/calculix.conda".into(),
                sha256: Some("ab".into()),
            }],
            installed_at: "2026-12-08T10:00:00.123456789+00:00".into(),
            check_output: "CalculiX Version 2.24".into(),
            size_bytes: 42,
            exclusive_bytes: 7,
        })
        .unwrap()
    };
    let progress = serde_json::to_string(&Progress {
        phase: Phase::Downloading,
        packages_total: 3,
        packages_done: 1,
        bytes_total: 100,
        bytes_done: 40,
        started_at: "2026-12-08T10:00:00+00:00".into(),
        updated_at: "2026-12-08T10:00:05+00:00".into(),
        pid: 4242,
    })
    .unwrap();
    const R: &str = "envs/calculix/.physical-sim.json";
    const P: &str = "progress/calculix.json";
    // (name, files (path, content), make the env dir, hold the exclusive lock)
    let cases: Vec<(&str, Vec<(&str, String)>, bool, Option<bool>)> = vec![
        ("nothing", vec![], false, None),
        ("env_without_receipt", vec![], true, None),
        ("receipt_garbage", vec![(R, "{oops".into())], true, None),
        ("receipt_wrong_shape", vec![(R, "{}".into())], true, None),
        (
            "receipt_of_other_id",
            vec![(R, receipt("gmsh", "2.24", &["calculix ==2.24"]))],
            true,
            None,
        ),
        (
            "installed",
            vec![(R, receipt("calculix", "2.24", &["calculix ==2.24"]))],
            true,
            None,
        ),
        (
            "installed_receipt_without_exclusive_bytes",
            vec![(
                R,
                receipt("calculix", "2.24", &["calculix ==2.24"])
                    .replace(",\n  \"exclusive_bytes\": 7", ""),
            )],
            true,
            None,
        ),
        (
            "outdated_version",
            vec![(R, receipt("calculix", "2.23", &["calculix ==2.23"]))],
            true,
            None,
        ),
        (
            "outdated_specs",
            vec![(
                R,
                receipt("calculix", "2.24", &["calculix ==2.24", "numpy"]),
            )],
            true,
            None,
        ),
        ("installing", vec![(P, progress.clone())], false, Some(true)),
        (
            "installing_with_unreadable_progress",
            vec![(P, "{".into())],
            false,
            Some(true),
        ),
        (
            "progress_but_lock_free",
            vec![(P, progress.clone())],
            false,
            Some(false),
        ),
        (
            "progress_without_lock_file",
            vec![(P, progress.clone())],
            false,
            None,
        ),
        ("lock_held_without_progress", vec![], false, Some(true)),
    ];
    let mut out = Vec::new();
    for (name, files, env_dir, lock) in cases {
        let root = scratch("status");
        let store = Store::new(root.clone());
        store.ensure_dirs().unwrap();
        if env_dir {
            fs::create_dir_all(store.env_dir("calculix")).unwrap();
        }
        for (path, body) in &files {
            fs::write(root.join(path), body).unwrap();
        }
        let held = lock.map(|hold| {
            let l = SimLock::exclusive_nonblocking(&store, "calculix").unwrap();
            hold.then_some(l)
        });
        // PATH of this process decides `system_copy`; recorded with an empty one.
        let found = status(&store, &entry);
        let verify_like = serde_json::to_value(&found)
            .unwrap()
            .to_string()
            .replace(SCRATCH, "{SCRATCH}");
        out.push(json!({
            "name": name,
            "env_dir_exists": env_dir,
            "files": files.iter().map(|(p, b)| json!({"path": p, "content": b})).collect::<Vec<_>>(),
            "lock_file": lock.is_some(),
            "exclusive_lock_held": lock == Some(true),
            "status_json": verify_like,
        }));
        drop(held);
    }
    // system_copy: first executable regular file on PATH, programs in order then PATH entries, store skipped.
    {
        let root = scratch("status");
        let store = Store::new(root.join("store"));
        store.ensure_dirs().unwrap();
        for (p, mode) in [
            ("a/ccx", 0o644),
            ("b/ccx", 0o755),
            ("store/envs/calculix/bin/ccx", 0o755),
        ] {
            let path = root.join(p);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(&path, "x").unwrap();
            fs::set_permissions(&path, fs::Permissions::from_mode(mode)).unwrap();
        }
        let path = format!("{0}/store/envs/calculix/bin:{0}/a:{0}/b", root.display());
        // SAFETY: single-threaded recorder.
        unsafe { std::env::set_var("PATH", &path) };
        let found = status(&store, &entry);
        unsafe { std::env::set_var("PATH", "") };
        out.push(json!({
            "name": "system_copy",
            "setup": "PATH = store/envs/calculix/bin : a (ccx mode 644) : b (ccx mode 755)",
            "status_json": serde_json::to_string(&found).unwrap().replace(&root.display().to_string(), "{ROOT}"),
        }));
    }
    json!(out)
}

/// Byte-exact examples of every JSON file the store writes (pretty = 2-space indent, no trailing newline).
fn shapes() -> Value {
    let phases = [
        Phase::Resolving,
        Phase::Downloading,
        Phase::Linking,
        Phase::Pypi,
        Phase::Building,
        Phase::Checking,
    ];
    let progress = Progress {
        phase: Phase::Resolving,
        packages_total: 0,
        packages_done: 0,
        bytes_total: 0,
        bytes_done: 0,
        started_at: "T".into(),
        updated_at: "T".into(),
        pid: 1,
    };
    let record = LastInstall {
        started_at: "T".into(),
        ended_at: "U".into(),
        outcome: InstallOutcome::Failed,
        error: Some("E \"q\" \n é \u{1b}".into()),
        pid: 7,
    };
    let ok = LastInstall {
        outcome: InstallOutcome::Installed,
        error: None,
        ..record.clone()
    };
    let receipt = Receipt {
        id: "x".into(),
        catalog_version: "1".into(),
        specs: vec![],
        packages: vec![InstalledPackage {
            name: "n".into(),
            version: "1".into(),
            build: "pypi".into(),
            url: "u".into(),
            sha256: None,
        }],
        installed_at: "T".into(),
        check_output: "o".into(),
        size_bytes: 1,
        exclusive_bytes: 0,
    };
    json!({
        "phases": phases.iter().map(|p| serde_json::to_value(p).unwrap()).collect::<Vec<_>>(),
        "progress_file_compact": serde_json::to_string(&progress).unwrap(),
        "install_record_failed_pretty": serde_json::to_string_pretty(&record).unwrap(),
        "install_record_installed_pretty": serde_json::to_string_pretty(&ok).unwrap(),
        "receipt_pretty": serde_json::to_string_pretty(&receipt).unwrap(),
        "check_output_limit_chars": physical_sims::store::MAX_CHECK_OUTPUT_CHARS,
    })
}

fn main() {
    // SAFETY: single-threaded recorder.
    unsafe { std::env::set_var("PATH", "") };
    let catalog = Catalog::builtin().unwrap();
    write_json(
        "catalog.json",
        &json!({
            "ids": catalog.ids(),
            "domains": DOMAINS,
            "result_formats": RESULT_FORMATS,
            "max_notes_chars": physical_sims::catalog::MAX_NOTES_CHARS,
            "simulators": catalog.all(),
        }),
    );
    write_json("validation.json", &validation());
    write_json("errors.json", &errors());
    write_json("status.json", &statuses());
    write_json("store-shapes.json", &shapes());
    let _ = fs::remove_dir_all(format!("{SCRATCH}/status"));
}
