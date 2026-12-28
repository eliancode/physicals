//! Writes the lockfiles of the C server: `src/sims/locks/<id>.json`, and `<id>.cuda.json` for the engines that gain
//! from an NVIDIA GPU through conda packages. Each is solved for a stated oldest computer, never for the one this runs
//! on: an x86-64-v3 processor, the oldest glibc that solves, no kernel version, and no GPU, or the oldest CUDA driver
//! that solves. PyPI wheels are picked by the Rust resolver, against the packages of the lock.
//! `cargo run --release -p physical-sims --example lock_pypi [ids…]` from `server/`. It needs the network for the
//! package indexes; no package is downloaded.

use physical_sims::pypi::{self, PypiIndex, PythonEnv};
use physical_sims::{Catalog, Simulator, Store};
use rattler::package_cache::PackageCache;
use rattler_conda_types::{
    Channel, ChannelConfig, GenericVirtualPackage, MatchSpec, PackageName, ParseStrictness,
    RepoDataRecord, Subdir, Version,
};
use rattler_repodata_gateway::Gateway;
use rattler_solve::{ChannelPriority, SolverImpl, SolverTask, resolvo::Solver};
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::str::FromStr;

/// The oldest glibc tried first: 2.28 is what RHEL 8 and Debian 10 ship.
const GLIBC: [&str; 4] = ["2.28", "2.34", "2.35", "2.39"];
const CUDA: [&str; 12] = [
    "11.8", "12.0", "12.1", "12.2", "12.3", "12.4", "12.5", "12.6", "12.8", "12.9", "13.0", "13.1",
];
const ARCHSPEC: &str = "x86_64_v3";

/// The engines that have a second lock for NVIDIA GPUs, each with what makes its solution the CUDA one. Every entry of
/// the catalog that uses a GPU through conda packages must be here; what comes from PyPI brings CUDA in its wheel.
const CUDA_BUILDS: [(&str, &str); 2] = [
    ("genesis", "pytorch * cuda*"),
    ("warp", "warp-lang * cuda*"),
];

fn server_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../..")
        .canonicalize()
        .unwrap()
}

fn spec(text: &str) -> MatchSpec {
    MatchSpec::from_str(text, ParseStrictness::Lenient).unwrap()
}

/// The virtual packages of the computer a lock is made for, as (name, version, build).
fn assumed(glibc: &str, cuda: Option<&str>) -> Vec<(&'static str, String, &'static str)> {
    let mut all = vec![
        ("__unix", "0".to_string(), "0"),
        ("__linux", "0".to_string(), "0"),
        ("__glibc", glibc.to_string(), "0"),
        ("__archspec", "1".to_string(), ARCHSPEC),
    ];
    if let Some(cuda) = cuda {
        all.push(("__cuda", cuda.to_string(), "0"));
    }
    all
}

/// Every package the entry's specs can lead to.
async fn index(
    store: &Store,
    entry: &Simulator,
    specs: Vec<MatchSpec>,
) -> Vec<Vec<RepoDataRecord>> {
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
        .query(channels, [Subdir::Linux64, Subdir::NoArch], specs)
        .recursive(true)
        .execute()
        .await
        .expect("fetching the package index");
    output
        .repodata
        .iter()
        .map(|r| r.iter().cloned().collect())
        .collect()
}

/// As `install.rs` `resolve()` solves, for the given computer. The packages are in the solver's order, which is also
/// the receipt's.
fn solve(
    buckets: &[Vec<RepoDataRecord>],
    specs: &[MatchSpec],
    virtuals: &[(&str, String, &str)],
) -> Option<Vec<RepoDataRecord>> {
    let mut task: SolverTask<_> = SolverTask::from_iter(buckets.iter());
    task.specs = specs.to_vec();
    task.virtual_packages = virtuals
        .iter()
        .map(|(name, version, build)| GenericVirtualPackage {
            name: PackageName::try_from(*name).unwrap(),
            version: Version::from_str(version).unwrap(),
            build_string: build.parse().unwrap(),
        })
        .collect();
    task.channel_priority = ChannelPriority::Strict;
    Solver.solve(task).ok().map(|s| s.records)
}

/// The wheels the Rust resolver picks for this environment, each with its size from PyPI.
async fn wheels(entry: &Simulator, records: &[RepoDataRecord], glibc: &str) -> Vec<Value> {
    let python = records
        .iter()
        .find(|r| r.package_record.name.as_normalized() == "python")
        .expect("an entry with `pypi` has python in its environment");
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
    let site = PathBuf::from(format!("/env/lib/python{}.{}/site-packages", v[0], v[1]));
    let env = PythonEnv {
        version: [v[0], v[1], v[2]],
        purelib: site.clone(),
        platlib: site,
        scripts: "/env/bin".into(),
        include: "/env/include".into(),
        data: "/env".into(),
        glibc: format!("glibc {glibc}"),
        installed,
    };
    let picks = pypi::resolve(&PypiIndex::default(), &env, &entry.pypi)
        .await
        .unwrap();
    let client = rattler_networking::LazyClient::default();
    let mut out = Vec::new();
    for p in picks {
        let url = format!("https://pypi.org/pypi/{}/{}/json", p.name, p.version);
        let text = client.client().get(&url).send().await.unwrap();
        let release: Value = serde_json::from_slice(&text.bytes().await.unwrap()).unwrap();
        let file = release["urls"]
            .as_array()
            .unwrap()
            .iter()
            .find(|f| f["filename"] == p.file.filename.as_str())
            .unwrap_or_else(|| panic!("{url} does not list {}", p.file.filename));
        assert_eq!(file["digests"]["sha256"], p.file.sha256.as_str());
        out.push(
            json!({"name": p.name, "version": p.version.to_string(), "filename": p.file.filename, "url": p.file.url,
                "sha256": p.file.sha256, "size": file["size"]}),
        );
    }
    out
}

fn lines(values: &[String]) -> String {
    let lines: Vec<String> = values.iter().map(|v| format!("    {v}")).collect();
    format!("[\n{}\n  ]", lines.join(",\n"))
}

/// Writes one lock and returns its line of the summary.
async fn write(
    path: &Path,
    entry: &Simulator,
    virtuals: &[(&str, String, &str)],
    records: &[RepoDataRecord],
) -> String {
    let glibc = &virtuals.iter().find(|v| v.0 == "__glibc").unwrap().1;
    let cuda = virtuals
        .iter()
        .find(|v| v.0 == "__cuda")
        .map(|v| v.1.as_str());
    let minimum: Vec<Value> = virtuals
        .iter()
        .map(|(name, version, build)| json!({"name": name, "version": version, "build": build}))
        .collect();

    let mut out = String::from("{\n");
    out.push_str(&format!("  \"id\": {},\n", json!(entry.id)));
    out.push_str(&format!("  \"specs\": {},\n", json!(entry.specs)));
    out.push_str(&format!("  \"pypi\": {},\n", json!(entry.pypi)));
    out.push_str(&format!(
        "  \"resolved_at\": {},\n",
        json!(chrono::Utc::now().to_rfc3339_opts(chrono::SecondsFormat::Secs, false))
    ));
    out.push_str(&format!("  \"virtual_packages\": {},\n", json!(minimum)));
    let packages: Vec<String> = records
        .iter()
        .map(|r| serde_json::to_string(r).unwrap())
        .collect();
    out.push_str(&format!("  \"packages\": {}", lines(&packages)));
    let mut bytes: u64 = records
        .iter()
        .map(|r| r.package_record.size.expect("a size"))
        .sum();
    let mut count = records.len();
    if !entry.pypi.is_empty() {
        let wheels = wheels(entry, records, glibc).await;
        bytes += wheels
            .iter()
            .map(|w| w["size"].as_u64().unwrap())
            .sum::<u64>();
        count += wheels.len();
        let wheels: Vec<String> = wheels.iter().map(Value::to_string).collect();
        out.push_str(&format!(",\n  \"wheels\": {}", lines(&wheels)));
    }
    out.push_str("\n}\n");
    std::fs::write(path, out).unwrap();
    format!(
        "{} | {} | glibc {glibc} | {count} packages | {} MB",
        entry.id,
        cuda.map_or("baseline".to_string(), |c| format!("cuda {c}")),
        bytes.div_ceil(1_000_000)
    )
}

#[tokio::main]
async fn main() {
    let only: Vec<String> = std::env::args().skip(1).collect();
    let locks = server_dir().join("src/sims/locks");
    std::fs::create_dir_all(&locks).unwrap();
    let scratch = std::env::temp_dir().join(format!("physical-lock-{}", std::process::id()));
    let store = Store::new(scratch.clone());
    store.ensure_dirs().unwrap();

    let mut summary = Vec::new();
    for entry in Catalog::builtin().unwrap().all() {
        if !only.is_empty() && !only.contains(&entry.id) {
            continue;
        }
        let cuda_build = CUDA_BUILDS.iter().find(|b| b.0 == entry.id).map(|b| b.1);
        assert_eq!(
            cuda_build.is_some(),
            format!("{:?}", entry.gpu) != "None" && entry.pypi.is_empty(),
            "{}: say in CUDA_BUILDS what its CUDA solution must hold",
            entry.id
        );
        let specs: Vec<MatchSpec> = entry.specs.iter().map(|s| spec(s)).collect();
        eprintln!("{}: fetching the index", entry.id);
        let buckets = index(&store, entry, specs.clone()).await;

        let (virtuals, records) = GLIBC
            .iter()
            .find_map(|glibc| {
                let virtuals = assumed(glibc, None);
                solve(&buckets, &specs, &virtuals).map(|r| (virtuals, r))
            })
            .unwrap_or_else(|| panic!("{}: no solution without a GPU", entry.id));
        let path = locks.join(format!("{}.json", entry.id));
        summary.push(write(&path, entry, &virtuals, &records).await);
        eprintln!("{}", summary.last().unwrap());

        let path = locks.join(format!("{}.cuda.json", entry.id));
        let Some(cuda_build) = cuda_build else {
            let _ = std::fs::remove_file(path);
            continue;
        };
        // The extra spec only steers the solve; the lock's specs stay the entry's.
        let mut with_cuda = specs.clone();
        with_cuda.push(spec(cuda_build));
        let (virtuals, records) = CUDA
            .iter()
            .flat_map(|cuda| GLIBC.iter().map(move |glibc| (glibc, cuda)))
            .find_map(|(glibc, cuda)| {
                let virtuals = assumed(glibc, Some(cuda));
                solve(&buckets, &with_cuda, &virtuals).map(|r| (virtuals, r))
            })
            .unwrap_or_else(|| panic!("{}: no CUDA solution", entry.id));
        summary.push(write(&path, entry, &virtuals, &records).await);
        eprintln!("{}", summary.last().unwrap());
    }
    println!("{}", summary.join("\n"));
    let _ = std::fs::remove_dir_all(&scratch);
}
