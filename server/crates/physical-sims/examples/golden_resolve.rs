//! Resolves every catalog entry exactly as `install.rs` `resolve()` does, without installing anything, and for PyPI
//! entries picks the wheels. `cargo run --release -p physical-sims --example golden_resolve [ids…]` (network).

mod support;

use physical_sims::pypi::{self, Index, PypiIndex, PythonEnv, Release};
use physical_sims::{Catalog, SimError, Simulator, Store};
use rattler::package_cache::PackageCache;
use rattler_conda_types::{
    Channel, ChannelConfig, GenericVirtualPackage, MatchSpec, RepoDataRecord, Subdir,
};
use rattler_repodata_gateway::Gateway;
use rattler_solve::{ChannelPriority, SolverImpl, SolverTask, resolvo::Solver};
use rattler_virtual_packages::{VirtualPackage, VirtualPackageOverrides};
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::sync::Mutex;
use support::*;

fn virtual_packages() -> Vec<GenericVirtualPackage> {
    VirtualPackage::detect(&VirtualPackageOverrides::default(), None)
        .unwrap()
        .into_iter()
        .map(GenericVirtualPackage::from)
        .collect()
}

/// The body of `install::resolve`, which is private.
async fn resolve(store: &Store, entry: &Simulator) -> Result<Vec<RepoDataRecord>, String> {
    let specs: Vec<MatchSpec> = entry
        .specs
        .iter()
        .map(|s| MatchSpec::from_str(s, rattler_conda_types::ParseStrictness::Lenient).unwrap())
        .collect();
    let config = ChannelConfig::default_with_root_dir(store.root().to_path_buf());
    let gateway = Gateway::builder()
        .with_cache_dir(store.repodata_dir())
        .with_package_cache(PackageCache::new(store.pkgs_dir()))
        .finish();
    let channels: Vec<Channel> = entry
        .channels
        .iter()
        .map(|n| Channel::from_str(n, &config).unwrap())
        .collect();
    let output = gateway
        .query(channels, [Subdir::Linux64, Subdir::NoArch], specs.clone())
        .recursive(true)
        .execute()
        .await
        .map_err(|e| e.to_string())?;
    let buckets: Vec<Vec<RepoDataRecord>> = output
        .repodata
        .iter()
        .map(|r| r.iter().cloned().collect())
        .collect();
    let mut task: SolverTask<_> = SolverTask::from_iter(buckets.iter());
    task.specs = specs;
    task.virtual_packages = virtual_packages();
    task.channel_priority = ChannelPriority::Strict;
    Ok(Solver.solve(task).map_err(|e| e.to_string())?.records)
}

fn package(r: &RepoDataRecord) -> Value {
    let p = &r.package_record;
    json!({
        "name": p.name.as_normalized(), "version": p.version.to_string(), "build": p.build.to_string(),
        "build_number": p.build_number, "subdir": p.subdir, "url": r.url.to_string(),
        "sha256": p.sha256.map(hex::encode), "md5": p.md5.map(hex::encode), "size": p.size,
        "noarch_python": p.noarch.is_python(), "depends": p.depends,
    })
}

/// PyPI's answers as the resolver saw them, so a C test can replay the resolution offline.
struct Recording(PypiIndex, Mutex<BTreeMap<String, Value>>);

impl Index for Recording {
    async fn releases(&self, name: &str) -> Result<Vec<Release>, SimError> {
        let all = self.0.releases(name).await?;
        let newest: Vec<Value> = all
            .iter()
            .filter(|r| r.version.to_string() == "1.7.4" || r.version.to_string() == "1.7.3")
            .map(|r| json!({"version": r.version.to_string(), "files": r.files.iter().map(|f| json!({
                "filename": f.filename, "url": f.url, "sha256": f.sha256, "requires_python": f.requires_python, "yanked": f.yanked})).collect::<Vec<_>>()}))
            .collect();
        self.1.lock().unwrap().insert(
            format!("releases {name} (trimmed to 1.7.3 and 1.7.4)"),
            json!(newest),
        );
        Ok(all)
    }
    async fn requires(&self, name: &str, version: &str) -> Result<Vec<String>, SimError> {
        let r = self.0.requires(name, version).await?;
        self.1
            .lock()
            .unwrap()
            .insert(format!("requires_dist {name} {version}"), json!(r));
        Ok(r)
    }
}

async fn wheels(entry: &Simulator, records: &[RepoDataRecord]) -> Value {
    let python = records
        .iter()
        .find(|r| r.package_record.name.as_normalized() == "python")
        .unwrap();
    let v: Vec<u32> = python
        .package_record
        .version
        .to_string()
        .split('.')
        .map(|p| p.parse().unwrap())
        .collect();
    // What the environment's own Python would report as installed, taken from the conda records.
    let installed: BTreeMap<String, String> = records
        .iter()
        .filter(|r| {
            r.package_record.noarch.is_python()
                || r.package_record
                    .depends
                    .iter()
                    .any(|d| d.starts_with("python_abi"))
        })
        .map(|r| {
            (
                r.package_record.name.as_normalized().to_string(),
                r.package_record.version.to_string(),
            )
        })
        .collect();
    let libc = virtual_packages()
        .into_iter()
        .find(|p| p.name.as_normalized() == "__glibc")
        .unwrap();
    let site = std::path::PathBuf::from(format!(
        "{{prefix}}/lib/python{}.{}/site-packages",
        v[0], v[1]
    ));
    let env = PythonEnv {
        version: [v[0], v[1], v[2]],
        purelib: site.clone(),
        platlib: site,
        scripts: "{prefix}/bin".into(),
        include: "{prefix}/include".into(),
        data: "{prefix}".into(),
        glibc: format!("glibc {}", libc.version),
        installed,
    };
    let index = Recording(PypiIndex::default(), Mutex::new(BTreeMap::new()));
    let picks = pypi::resolve(&index, &env, &entry.pypi).await.unwrap();
    json!({
        "requirements": entry.pypi,
        "python_env": {"version": env.version, "glibc": env.glibc, "installed_assumed_from_conda": env.installed},
        "wheels": picks.iter().map(|p| {
            let parts: Vec<&str> = p.file.filename.trim_end_matches(".whl").split('-').collect();
            let n = parts.len();
            json!({"name": p.name, "version": p.version.to_string(), "filename": p.file.filename, "url": p.file.url,
                "sha256": p.file.sha256, "tags": {"python": parts[n-3], "abi": parts[n-2], "platform": parts[n-1]},
                "rank": pypi::wheel_rank(&p.file.filename, &pypi::supported_tags((v[0], v[1]), {
                    let g: Vec<u32> = libc.version.to_string().split('.').map(|x| x.parse().unwrap()).collect(); (g[0], g[1]) }))})
        }).collect::<Vec<_>>(),
        "index_responses": index.1.into_inner().unwrap(),
    })
}

/// One package per line: small in size and readable in a diff.
fn render(head: &Value, packages: &[Value], tail: Option<&Value>) -> String {
    let mut out = String::from("{\n");
    for (k, v) in head.as_object().unwrap() {
        out.push_str(&format!("  {}: {},\n", json!(k), v));
    }
    out.push_str("  \"packages\": [\n");
    let lines: Vec<String> = packages.iter().map(|p| format!("    {p}")).collect();
    out.push_str(&lines.join(",\n"));
    out.push_str("\n  ]");
    if let Some(t) = tail {
        out.push_str(&format!(",\n  \"pypi\": {t}"));
    }
    out.push_str("\n}\n");
    out
}

#[tokio::main]
async fn main() {
    let only: Vec<String> = std::env::args().skip(1).collect();
    let root = scratch("resolve");
    let store = Store::new(root.clone());
    store.ensure_dirs().unwrap();
    let catalog = Catalog::builtin().unwrap();
    let date = chrono::Utc::now().to_rfc3339();
    let virtuals: Vec<Value> = virtual_packages()
        .iter()
        .map(|p| json!({"name": p.name.as_normalized(), "version": p.version.to_string(), "build": p.build_string}))
        .collect();
    write_json(
        "virtual-packages.json",
        &json!({"detected_at": date, "virtual_packages": virtuals}),
    );
    for entry in catalog.all() {
        if !only.is_empty() && !only.contains(&entry.id) {
            continue;
        }
        let started = std::time::Instant::now();
        let records = match resolve(&store, entry).await {
            Ok(r) => r,
            Err(e) => {
                println!("{}: FAILED: {e}", entry.id);
                continue;
            }
        };
        let packages: Vec<Value> = records.iter().map(package).collect();
        let total: u64 = records
            .iter()
            .map(|r| r.package_record.size.unwrap_or(0))
            .sum();
        let pypi = if entry.pypi.is_empty() {
            None
        } else {
            Some(wheels(entry, &records).await)
        };
        let head = json!({"id": entry.id, "resolved_at": chrono::Utc::now().to_rfc3339(), "specs": entry.specs,
            "channels": entry.channels, "channel_priority": "strict", "count": records.len(), "download_bytes": total});
        write_text(
            &format!("resolved/{}.json", entry.id),
            &render(&head, &packages, pypi.as_ref()),
        );
        println!(
            "{}: {} packages, {} MB, {:.1}s",
            entry.id,
            records.len(),
            total / 1_000_000,
            started.elapsed().as_secs_f64()
        );
    }
    let du = std::process::Command::new("du")
        .args(["-sh", root.to_str().unwrap()])
        .output()
        .unwrap();
    println!(
        "temporary repodata: {}",
        String::from_utf8_lossy(&du.stdout)
    );
    std::fs::remove_dir_all(&root).unwrap();
}
