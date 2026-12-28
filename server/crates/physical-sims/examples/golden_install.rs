//! (1) Links the hand-made packages of `tests/golden/sims/link/packages` with the installer settings of
//! `install.rs` and records the resulting trees. (2) Does one real install of CalculiX into a temporary store with
//! `physical_sims::install` and records the whole store, then deletes it.
//! `cargo run --release -p physical-sims --example golden_install [link|real]` (`real` needs the network).

mod support;

use physical_sims::*;
use rattler::install::{Installer, LinkOptions};
use rattler::package_cache::PackageCache;
use rattler_conda_types::{RepoDataRecord, Subdir};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use support::*;

fn sha(bytes: &[u8]) -> String {
    hex::encode(Sha256::digest(bytes))
}

fn walk(dir: &Path, f: &mut impl FnMut(&Path, &fs::Metadata)) {
    let mut entries: Vec<PathBuf> = fs::read_dir(dir)
        .unwrap()
        .map(|e| e.unwrap().path())
        .collect();
    entries.sort();
    for p in entries {
        let m = fs::symlink_metadata(&p).unwrap();
        f(&p, &m);
        if m.is_dir() {
            walk(&p, f);
        }
    }
}

/// inode -> path relative to the package cache, to show which environment files are hard links into it.
fn inodes(pkgs: &Path) -> HashMap<(u64, u64), String> {
    let mut out = HashMap::new();
    walk(pkgs, &mut |p, m| {
        if !m.is_dir() {
            out.insert(
                (m.dev(), m.ino()),
                p.strip_prefix(pkgs).unwrap().to_string_lossy().into_owned(),
            );
        }
    });
    out
}

/// Path, mode, size, sha256, link target, and the cache file it is a hard link of.
fn tree(root: &Path, cache: &HashMap<(u64, u64), String>, content: bool) -> Vec<Value> {
    let mut out = Vec::new();
    walk(root, &mut |p, m| {
        let rel = p.strip_prefix(root).unwrap().to_string_lossy().into_owned();
        let mode = format!("{:o}", m.mode() & 0o7777);
        let mut v = if m.is_symlink() {
            json!({"path": rel, "type": "symlink", "target": fs::read_link(p).unwrap()})
        } else if m.is_dir() {
            json!({"path": rel, "type": "dir", "mode": mode})
        } else {
            let bytes = fs::read(p).unwrap();
            let mut v = json!({"path": rel, "type": "file", "mode": mode, "size": m.len(), "sha256": sha(&bytes)});
            if content && !rel.starts_with("conda-meta/") {
                v["content_hex"] = json!(hex::encode(&bytes));
            }
            v
        };
        if !m.is_dir() {
            if let Some(source) = cache.get(&(m.dev(), m.ino())) {
                v["hardlink_of_pkgs"] = json!(source);
            }
            if content {
                // 1600000000 is the fixture's mtime; anything later than the run is "now".
                let t = m.mtime();
                v["mtime"] = if t > 1_700_000_000 {
                    json!("now")
                } else {
                    json!(t)
                };
            }
        }
        out.push(v);
    });
    out
}

/// `conda-meta/*.json` as parsed JSON, keys as written.
fn conda_meta(env: &Path) -> Value {
    let mut out = serde_json::Map::new();
    let Ok(dir) = fs::read_dir(env.join("conda-meta")) else {
        return json!(out);
    };
    let mut files: Vec<PathBuf> = dir.map(|e| e.unwrap().path()).collect();
    files.sort();
    for f in files {
        let name = f.file_name().unwrap().to_string_lossy().into_owned();
        let text = fs::read_to_string(&f).unwrap();
        out.insert(name, serde_json::from_str(&text).unwrap_or(json!(text)));
    }
    json!(out)
}

fn record(
    packages: &Path,
    stem: &str,
    ext: &str,
    subdir: &str,
    depends: &[&str],
    noarch: bool,
) -> RepoDataRecord {
    let file = format!("{stem}.{ext}");
    let bytes = fs::read(packages.join(&file)).unwrap();
    let mut parts = stem.rsplitn(3, '-');
    let (build, version, name) = (
        parts.next().unwrap(),
        parts.next().unwrap(),
        parts.next().unwrap(),
    );
    let mut v = json!({"name": name, "version": version, "build": build, "build_number": 0, "subdir": subdir,
        "depends": depends, "sha256": sha(&bytes), "size": bytes.len(), "fn": file,
        "url": format!("file://{}/{file}", packages.display()), "channel": "https://example.invalid/fixture/"});
    if noarch {
        v["noarch"] = json!("python");
    }
    serde_json::from_value(v).unwrap()
}

/// The `Installer` calls of `install_locked`.
async fn link(env: &Path, pkgs: &Path, records: Vec<RepoDataRecord>) -> Result<(), String> {
    Installer::new()
        .with_package_cache(PackageCache::new(pkgs.to_path_buf()))
        .with_target_platform(Subdir::Linux64)
        .with_link_options(LinkOptions {
            allow_symbolic_links: None,
            allow_hard_links: Some(true),
            allow_ref_links: Some(false),
        })
        .install(env, records)
        .await
        .map(|_| ())
        .map_err(|e| {
            let mut text = e.to_string();
            let mut source = std::error::Error::source(&e);
            while let Some(s) = source {
                text.push_str(&format!(" / {s}"));
                source = s.source();
            }
            text
        })
}

async fn link_fixtures() {
    let packages = golden_dir().join("link/packages").canonicalize().unwrap();
    // Copied to the fixed scratch root so `file://` URLs in conda-meta do not depend on the checkout.
    let base = scratch("link");
    let pk = base.join("packages");
    fs::create_dir_all(&pk).unwrap();
    for f in fs::read_dir(&packages).unwrap() {
        let f = f.unwrap();
        fs::copy(f.path(), pk.join(f.file_name())).unwrap();
    }
    let rec = |stem: &str| match stem {
        "fix-legacy-0.1-0" => record(&pk, stem, "tar.bz2", "linux-64", &[], false),
        "fix-noarch-1.0-pyh0_0" => record(&pk, stem, "conda", "noarch", &["python"], true),
        "fix-clash-b-1-0" => record(&pk, stem, "conda", "linux-64", &["fix-clash-a"], false),
        _ => record(&pk, stem, "conda", "linux-64", &[], false),
    };
    let main_set = [
        "fix-base-1.0-h0_0",
        "python-3.12.1-h0_0",
        "fix-noarch-1.0-pyh0_0",
        "fix-legacy-0.1-0",
    ];
    let long = format!("deep-{}", "d".repeat(130));
    let cases: Vec<(&str, String, Vec<&str>)> = vec![
        ("main", "main/env".into(), main_set.to_vec()),
        // The whole prefix is longer than the 127-byte shebang limit.
        (
            "long_prefix",
            format!("{long}/env"),
            vec![
                "fix-base-1.0-h0_0",
                "python-3.12.1-h0_0",
                "fix-noarch-1.0-pyh0_0",
            ],
        ),
        (
            "prefix_with_space",
            "with space/env".into(),
            vec![
                "fix-base-1.0-h0_0",
                "python-3.12.1-h0_0",
                "fix-noarch-1.0-pyh0_0",
            ],
        ),
        (
            "clobber",
            "clobber/env".into(),
            vec!["fix-clash-c-1-0", "fix-clash-b-1-0", "fix-clash-a-1-0"],
        ),
        ("directory_entry", "dir/env".into(), vec!["fix-dir-1-0"]),
        (
            "binary_prefix_grows",
            "grow/env".into(),
            vec!["fix-grow-1-0"],
        ),
        (
            "text_prefix_grows",
            "growtext/env".into(),
            vec!["fix-growtext-1-0"],
        ),
    ];
    for (name, env_rel, set) in cases {
        let case = base.join(name);
        let env = base.join(&env_rel);
        let pkgs = case.join("pkgs");
        fs::create_dir_all(env.parent().unwrap()).unwrap();
        fs::create_dir_all(&case).unwrap();
        let error = link(&env, &pkgs, set.iter().map(|s| rec(s)).collect())
            .await
            .err();
        let cache = inodes(&pkgs);
        let clean = |v: Value| -> Value {
            serde_json::from_str(&v.to_string().replace(SCRATCH, "{SCRATCH}")).unwrap()
        };
        let mut out = json!({"prefix": format!("{{SCRATCH}}/link/{env_rel}"), "packages": set,
            "error": error.map(|e| e.replace(SCRATCH, "{SCRATCH}")),
            // content_hex is the file after installing; the prefix inside it is literally {SCRATCH}=/tmp/physical-golden-sims
            "env": tree(&env, &cache, true)});
        out["conda_meta"] = clean(conda_meta(&env));
        if name == "main" {
            // The extracted cache: what each archive unpacks to, and the lock files beside it.
            let mut listing = tree(&pkgs, &HashMap::new(), false);
            for e in &mut listing {
                if e["path"].as_str().unwrap().ends_with(".lock") {
                    let bytes = fs::read(pkgs.join(e["path"].as_str().unwrap())).unwrap();
                    e["content_hex"] = json!(hex::encode(bytes));
                }
            }
            out["pkgs"] = json!(listing);
            let activated = activated_env(&env).unwrap();
            let mut sorted: Vec<(&String, &String)> = activated.iter().collect();
            sorted.sort();
            out["activated_env"] = clean(json!(
                sorted
                    .into_iter()
                    .collect::<std::collections::BTreeMap<_, _>>()
            ));
            out["activation_script"] = json!(activation_script(&env).replace(SCRATCH, "{SCRATCH}"));
        }
        write_json(&format!("link/{name}.json"), &out);
    }
    fs::remove_dir_all(&base).unwrap();
}

/// The bash script rattler_shell writes and runs to detect the activation's variables.
fn activation_script(env: &Path) -> String {
    use rattler_shell::activation::{ActivationVariables, Activator, PathModificationBehavior};
    let activator =
        Activator::from_path(env, rattler_shell::shell::Bash::default(), Subdir::Linux64).unwrap();
    let vars = ActivationVariables {
        current_env: base_env(),
        path_modification_behavior: PathModificationBehavior::Prepend,
        ..Default::default()
    };
    activator
        .activation(vars)
        .unwrap()
        .script
        .contents()
        .unwrap()
}

async fn real_install() {
    let base = scratch("real");
    let store = Store::new(base.join("sims"));
    let entry = Catalog::builtin().unwrap().get("calculix").unwrap().clone();
    let seen: Arc<Mutex<Vec<(Progress, bool, String)>>> = Arc::default();
    let (s, st) = (seen.clone(), store.clone());
    let receipt = install(&store, &entry, InstallOpts::default(), move |p| {
        // The callback runs under the tracker's lock: read files only.
        let file = fs::read_to_string(st.progress_path("calculix")).unwrap_or_default();
        s.lock()
            .unwrap()
            .push((p.clone(), st.lock_path("calculix").exists(), file));
    })
    .await
    .expect("install");
    let sims = store.root().to_path_buf();
    let env = store.env_dir("calculix");
    let cache = inodes(&store.pkgs_dir());
    let clean = |s: String| s.replace(SCRATCH, "{SCRATCH}");
    let cleanv = |v: Value| -> Value {
        serde_json::from_str(&v.to_string().replace(SCRATCH, "{SCRATCH}")).unwrap()
    };

    let jsonl = |rows: Vec<Value>| {
        rows.iter()
            .map(|r| r.to_string() + "\n")
            .collect::<String>()
    };
    write_text(
        "real-calculix/env-tree.jsonl",
        &clean(jsonl(tree(&env, &cache, false))),
    );
    write_text(
        "real-calculix/pkgs-tree.jsonl",
        &jsonl(tree(&store.pkgs_dir(), &HashMap::new(), false)),
    );
    let mut top = Vec::new();
    let mut entries: Vec<PathBuf> = fs::read_dir(&sims)
        .unwrap()
        .map(|e| e.unwrap().path())
        .collect();
    entries.sort();
    for d in &entries {
        let mut names: Vec<String> = fs::read_dir(d)
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        names.sort();
        top.push(json!({"dir": d.file_name().unwrap().to_string_lossy(), "entries": names}));
    }
    let mut repodata = Vec::new();
    walk(&store.repodata_dir(), &mut |p, m| {
        if !m.is_dir() {
            repodata.push(
                p.strip_prefix(&sims)
                    .unwrap()
                    .to_string_lossy()
                    .into_owned(),
            );
        }
    });
    let shards = repodata
        .iter()
        .filter(|f| f.contains("/shards-v1/"))
        .count();
    repodata.retain(|f| !f.contains("/shards-v1/"));
    repodata.push(format!(
        "repodata/shards-v1/<sha256>.msgpack ({shards} files)"
    ));
    let meta = cleanv(conda_meta(&env));
    write_text("real-calculix/conda-meta.json", &(meta.to_string() + "\n"));
    let receipt_text = fs::read_to_string(store.receipt_path("calculix")).unwrap();
    let record_text = fs::read_to_string(store.install_record_path("calculix")).unwrap();
    let activated: std::collections::BTreeMap<String, String> =
        activated_env(&env).unwrap().into_iter().collect();
    let progress: Vec<Value> = seen
        .lock()
        .unwrap()
        .iter()
        .map(|(p, _, _)| serde_json::to_value(p).unwrap())
        .collect();
    let progress_file_matches = seen
        .lock()
        .unwrap()
        .iter()
        .all(|(p, _, f)| f == &serde_json::to_string(p).unwrap());
    let check_again = verify(&store, &entry).await.unwrap();
    let status_installed = serde_json::to_value(status(&store, &entry)).unwrap();
    let again = install(&store, &entry, InstallOpts::default(), |_| {})
        .await
        .unwrap_err()
        .to_string();
    let usage = disk_usage(&store);
    let would_free = uninstall_frees(&store, "calculix");
    let gc_freed_while_installed = gc(&store).unwrap();
    let frees_after_gc = uninstall_frees(&store, "calculix");
    let freed = uninstall(&store, &entry).unwrap();
    let after: Vec<String> = {
        let mut v = Vec::new();
        walk(&sims, &mut |p, m| {
            if !p.starts_with(store.pkgs_dir()) || m.is_dir() && p == store.pkgs_dir() {
                v.push(
                    p.strip_prefix(&sims)
                        .unwrap()
                        .to_string_lossy()
                        .into_owned(),
                );
            }
        });
        v
    };
    write_json(
        "real-calculix/install.json",
        &json!({
            "store_top_level": top,
            "repodata_files": repodata,
            "receipt_text": clean(receipt_text),
            "install_record_text": record_text,
            "progress_snapshots": progress,
            "progress_file_equals_compact_json_of_callback": progress_file_matches,
            "activated_env": cleanv(json!(activated)),
            "check_output": receipt.check_output,
            "verify_output_equals_check_output": check_again == receipt.check_output,
            "status_json": status_installed,
            "install_again_error": again,
            "size_bytes": receipt.size_bytes,
            "exclusive_bytes": receipt.exclusive_bytes,
            "disk_usage": usage,
            "uninstall_frees": would_free,
            "gc_freed_while_installed": gc_freed_while_installed,
            "uninstall_frees_after_gc": frees_after_gc,
            "uninstall_returned": freed,
            "store_after_gc_and_uninstall": after,
        }),
    );
    fs::remove_dir_all(&base).unwrap();
}

#[tokio::main]
async fn main() {
    // A fixed host environment, so activation gives the same result everywhere.
    // SAFETY: before any other thread does work.
    unsafe {
        for (k, _) in std::env::vars_os() {
            std::env::remove_var(k);
        }
        std::env::set_var("PATH", "/usr/bin:/bin");
        std::env::set_var("HOME", "/home/golden");
        std::env::set_var("LANG", "C.UTF-8");
        std::env::set_var("TERM", "dumb");
    }
    let what = std::env::args().nth(1).unwrap_or_default();
    if what != "real" {
        link_fixtures().await;
    }
    if what != "link" {
        real_install().await;
    }
}
