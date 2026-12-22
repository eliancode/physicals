//! Environment checks shared by `physical-server doctor` and the warnings `GET /health` reports.

use crate::config::Config;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{Duration, SystemTime};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Level {
    Ok,
    /// Works, but something is missing a client should hear about.
    Warn,
    /// The server cannot do its job.
    Fail,
}

#[derive(Clone, Debug)]
pub struct Check {
    pub level: Level,
    pub name: &'static str,
    pub detail: String,
}

impl Check {
    fn new(level: Level, name: &'static str, detail: impl Into<String>) -> Self {
        Self {
            level,
            name,
            detail: detail.into(),
        }
    }
}

/// An executable file at `p`.
pub fn is_executable(p: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    std::fs::metadata(p).is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0)
}

/// The first executable called `name` on `PATH`.
pub fn find_on_path(name: &str) -> Option<PathBuf> {
    let path = std::env::var_os("PATH")?;
    std::env::split_paths(&path)
        .map(|dir| dir.join(name))
        .find(|p| is_executable(p))
}

/// The configured path if set (it must exist), else the first of `names` on `PATH`.
fn locate(configured: Option<&Path>, names: &[&str]) -> Result<PathBuf, String> {
    match configured {
        Some(p) if is_executable(p) => Ok(p.to_path_buf()),
        Some(p) => Err(format!(
            "configured path {} is not an executable",
            p.display()
        )),
        None => names
            .iter()
            .find_map(|n| find_on_path(n))
            .ok_or_else(|| format!("{} not found on PATH", names.join(" / "))),
    }
}

/// Create the data directory if needed and prove a file can be written in it.
pub fn data_dir_writable(dir: &Path) -> Result<(), String> {
    std::fs::create_dir_all(dir).map_err(|e| format!("cannot create {}: {e}", dir.display()))?;
    let probe = dir.join(format!(".physical-write-test-{}", std::process::id()));
    std::fs::write(&probe, b"ok").map_err(|e| format!("cannot write in {}: {e}", dir.display()))?;
    let _ = std::fs::remove_file(&probe);
    Ok(())
}

/// The machine's tailnet IPv4 address, from `tailscale ip -4`.
pub fn tailscale_ipv4() -> Result<std::net::Ipv4Addr, String> {
    let out = Command::new("tailscale")
        .args(["ip", "-4"])
        .output()
        .map_err(|e| format!("cannot run `tailscale ip -4`: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "`tailscale ip -4` failed: {}",
            String::from_utf8_lossy(&out.stderr).trim()
        ));
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let first = text.lines().next().unwrap_or("").trim();
    let ip: std::net::Ipv4Addr = first
        .parse()
        .map_err(|_| format!("`tailscale ip -4` printed {first:?}, not an IPv4 address"))?;
    if ip.is_unspecified() {
        return Err("`tailscale ip -4` printed 0.0.0.0; refusing to bind every interface".into());
    }
    Ok(ip)
}

/// Tools the server shells out to. Missing ones are warnings: the server runs, the features that need them do not.
pub fn tools(config: &Config) -> Vec<Check> {
    let mut out = vec![orca(config)];
    let mut tool = |name: &'static str, configured: Option<&Path>, names: &[&str], what: &str| {
        out.push(match locate(configured, names) {
            Ok(p) => Check::new(Level::Ok, name, p.display().to_string()),
            Err(e) => Check::new(Level::Warn, name, format!("{e} ({what})")),
        });
    };
    tool("python3", None, &["python3"], "Python workers unavailable");
    out.push(roots(config));
    out.push(cad_worker(config));
    out.push(print_log(config));
    out.push(match (config.tailscale, find_on_path("tailscale")) {
        (true, None) => Check::new(
            Level::Fail,
            "tailscale",
            "tailscale = true but the tailscale CLI is not on PATH",
        ),
        (true, Some(_)) => match tailscale_ipv4() {
            Ok(ip) => Check::new(Level::Ok, "tailscale", format!("will also bind {ip}")),
            Err(e) => Check::new(Level::Fail, "tailscale", e),
        },
        (false, Some(p)) => Check::new(
            Level::Ok,
            "tailscale",
            format!("{} (not used: tailscale = false)", p.display()),
        ),
        (false, None) => Check::new(
            Level::Ok,
            "tailscale",
            "not installed (not needed: tailscale = false)",
        ),
    });
    out
}

/// OrcaSlicer, using the same search as the slicer itself (`slicer.orca_path`, `~/Applications/OrcaSlicer*.AppImage`,
/// then `PATH`).
fn orca(config: &Config) -> Check {
    let cfg = physical_workers::OrcaConfig {
        binary: config.slicer.orca_path.clone(),
        ..Default::default()
    };
    match physical_workers::find_binary(&cfg) {
        Ok(p) if is_executable(&p) => Check::new(Level::Ok, "orca", p.display().to_string()),
        Ok(p) => Check::new(
            Level::Warn,
            "orca",
            format!("{} is not executable (slicing unavailable)", p.display()),
        ),
        Err(e) => Check::new(Level::Warn, "orca", format!("{e} (slicing unavailable)")),
    }
}

/// `cad_build` needs the worker's python and script. Missing ones only disable that tool.
fn cad_worker(config: &Config) -> Check {
    let cad = config.cad_worker();
    let python = is_executable(&cad.python);
    let script = cad.script.is_file();
    match (python, script) {
        (true, true) => Check::new(Level::Ok, "cad", cad.script.display().to_string()),
        _ => Check::new(
            Level::Warn,
            "cad",
            format!(
                "cad_build unavailable: python {} {}, script {} {} (run workers/cad/setup.sh, or set [cad] in the config)",
                cad.python.display(),
                if python { "found" } else { "missing" },
                cad.script.display(),
                if script { "found" } else { "missing" },
            ),
        ),
    }
}

/// The project folders agents may use must exist, or no path they send can be used.
fn roots(config: &Config) -> Check {
    let missing: Vec<String> = config
        .roots()
        .iter()
        .filter(|r| !r.is_dir())
        .map(|r| r.display().to_string())
        .collect();
    if config.roots().is_empty() {
        Check::new(
            Level::Warn,
            "roots",
            "no project folders configured; agents cannot use any file",
        )
    } else if let closed = crate::unit::closed_roots(config)
        && !closed.is_empty()
    {
        let closed: Vec<String> = closed.iter().map(|r| r.display().to_string()).collect();
        Check::new(
            Level::Warn,
            "roots",
            format!(
                "the service may not write in {}: run `physical-server allow-roots`, then \
                 `systemctl --user restart physical-server`",
                closed.join(", ")
            ),
        )
    } else if missing.is_empty() {
        Check::new(
            Level::Ok,
            "roots",
            config
                .roots()
                .iter()
                .map(|r| r.display().to_string())
                .collect::<Vec<_>>()
                .join(", "),
        )
    } else {
        Check::new(
            Level::Warn,
            "roots",
            format!("not found: {}", missing.join(", ")),
        )
    }
}

/// What the server records about prints, so the person can see at a glance what is kept and who sees it.
fn print_log(config: &Config) -> Check {
    let log = &config.print_log;
    if !log.enabled {
        return Check::new(Level::Ok, "print log", "off: nothing is recorded");
    }
    let summary = print_log_summary(config);
    let folder = config.print_log_folder();
    if !crate::unit::closed_folders(std::slice::from_ref(&folder)).is_empty() {
        return Check::new(
            Level::Warn,
            "print log",
            format!(
                "{summary}. But the service may not write there: run `physical-server allow-roots`, then \
                 `systemctl --user restart physical-server`"
            ),
        );
    }
    missing_photos(config).unwrap_or_else(|| Check::new(Level::Ok, "print log", summary))
}

/// A failure when photos are on and the last print got none.
fn missing_photos(config: &Config) -> Option<Check> {
    let log = &config.print_log;
    if !log.photos {
        return None;
    }
    let print = last_print_without_photos(&config.print_log_folder(), log.photo_every_s > 0)?;
    Some(Check::new(
        Level::Fail,
        "print log",
        format!(
            "{}. But the last print has no photos ({}): check that the printer's camera works; \
             `journalctl --user -u physical-server | grep photo` says why. This clears once a print gets a photo",
            print_log_summary(config),
            print.display()
        ),
    ))
}

/// How long a print may go without its first photo before that counts as a failure.
const FIRST_PHOTO_GRACE: Duration = Duration::from_secs(120);

/// The folder of the latest photographed print, if not one photo of it arrived. The server makes the `photos` folder
/// when a print starts, so an empty one means the camera gave nothing. A print that still runs counts only when it is
/// photographed `while_printing`.
fn last_print_without_photos(folder: &Path, while_printing: bool) -> Option<PathBuf> {
    let (started, print) = std::fs::read_dir(folder)
        .ok()?
        .flatten()
        .filter_map(|e| {
            let changed = e.path().join("photos").metadata().ok()?.modified().ok()?;
            Some((changed, e.path()))
        })
        .max()?;
    let has_photo = std::fs::read_dir(print.join("photos"))
        .ok()?
        .flatten()
        .any(|f| f.path().extension().is_some_and(|x| x == "jpg"));
    let waited = SystemTime::now()
        .duration_since(started)
        .is_ok_and(|t| t >= FIRST_PHOTO_GRACE);
    let ended = print.join("print.md").exists();
    (!has_photo && waited && (ended || while_printing)).then_some(print)
}

fn print_log_summary(config: &Config) -> String {
    let log = &config.print_log;
    let photos = match (log.photos, log.photo_every_s) {
        (false, _) => "no photos".to_string(),
        (true, 0) => "a photo after each print".to_string(),
        (true, s) => format!("a photo every {s} s and after each print"),
    };
    let agents = match (log.photos, log.show_photos_to_agent) {
        (false, _) => "",
        (true, false) => ", agents are not told about them",
        (true, true) => ", agents may look at them (they go to the AI provider)",
    };
    let summaries = match log.summary_model() {
        Some(model) => format!(
            "; the agent's `{model}` writes a summary of each print (what it reads goes to the AI provider) and \
             the agent may ask you to measure"
        ),
        None => String::new(),
    };
    format!(
        "on, kept on this computer in {}; {photos}{agents}{summaries}",
        config.print_log_folder().display()
    )
}

/// The simulation store: its directory and free disk, then one line per installed simulator with its status.
/// Outdated and broken simulators are warnings: runs of an outdated one still work, a broken one must be reinstalled.
pub fn sims(config: &Config) -> Vec<Check> {
    let dir = config.sims_dir();
    if let Err(e) = data_dir_writable(&dir) {
        return vec![Check::new(Level::Fail, "sims", format!("store: {e}"))];
    }
    let free = physical_api::disk_free_bytes(&dir)
        .map(|b| format!(", {:.1} GiB free", b as f64 / (1024.0 * 1024.0 * 1024.0)))
        .unwrap_or_default();
    let store = physical_sims::Store::new(dir.clone());
    let usage = physical_sims::disk_usage(&store);
    let mut out = vec![Check::new(
        Level::Ok,
        "sims",
        format!(
            "store {}: {:.1} GB on disk (envs + cache, shared files counted once){free}",
            dir.display(),
            usage.total_unique_bytes as f64 / (1024.0 * 1024.0 * 1024.0)
        ),
    )];
    let catalog = match physical_sims::Catalog::builtin() {
        Ok(c) => c,
        Err(e) => {
            out.push(Check::new(Level::Fail, "sim", e.to_string()));
            return out;
        }
    };
    let mut installed = 0;
    for entry in catalog.all() {
        let id = &entry.id;
        let check = match physical_sims::status(&store, entry).status {
            physical_sims::Status::NotInstalled => continue,
            physical_sims::Status::Installing { .. } => {
                Check::new(Level::Ok, "sim", format!("{id}: being installed"))
            }
            physical_sims::Status::Installed { version, .. } => {
                installed += 1;
                Check::new(Level::Ok, "sim", format!("{id} {version}: installed"))
            }
            physical_sims::Status::Outdated {
                installed_version,
                catalog_version,
            } => {
                installed += 1;
                Check::new(
                    Level::Warn,
                    "sim",
                    format!(
                        "{id}: outdated (installed {installed_version}, catalog pins {catalog_version}); runs still work. \
                         Reinstall: physical-server sim install {id} --force"
                    ),
                )
            }
            physical_sims::Status::Broken { reason } => {
                installed += 1;
                Check::new(
                    Level::Warn,
                    "sim",
                    format!(
                        "{id}: broken ({reason}). Reinstall: physical-server sim install {id} --force"
                    ),
                )
            }
        };
        out.push(check);
    }
    if installed == 0 {
        out.push(Check::new(
            Level::Ok,
            "sim",
            "no simulator installed (physical-server sim list)",
        ));
    }
    out
}

/// One-line warnings for `GET /health`, computed once at startup (health must stay quick).
pub fn health_warnings(config: &Config) -> Vec<String> {
    tools(config)
        .into_iter()
        .filter(|c| c.level == Level::Warn)
        .map(|c| format!("{}: {}", c.name, c.detail))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::parse;

    #[test]
    fn a_missing_cad_worker_is_a_health_warning() {
        let dir = tempfile::tempdir().unwrap();
        let config = parse(&format!(
            "[cad]\npython = \"{}\"\nscript = \"{}\"\n",
            dir.path().join("no-python").display(),
            dir.path().join("no-script.py").display(),
        ))
        .unwrap();
        let warnings = health_warnings(&config);
        assert!(
            warnings
                .iter()
                .any(|w| w.starts_with("cad: cad_build unavailable") && w.contains("setup.sh")),
            "{warnings:?}"
        );
    }

    #[test]
    fn the_print_log_line_says_what_is_kept_and_who_sees_it() {
        let config = |text: &str| parse(&format!("data_dir = \"/srv/physical\"\n{text}")).unwrap();
        for off in [
            "",
            "[print_log]\nphotos = true\nshow_photos_to_agent = true",
        ] {
            assert!(print_log(&config(off)).detail.starts_with("off"), "{off}");
        }
        let on = |text: &str| {
            print_log_summary(&config(&format!("[print_log]\nenabled = true\n{text}")))
        };
        assert_eq!(
            on(""),
            "on, kept on this computer in /srv/physical/print-log; no photos"
        );
        assert!(on("photos = true").ends_with("agents are not told about them"));
        assert!(on("photos = true\nshow_photos_to_agent = true").contains("AI provider"));
        assert!(!on("agent_summary = false").contains("summary"));
        let sums = on("agent_summary = true\nsummary_model = \"haiku\"");
        assert!(
            sums.contains("`haiku` writes a summary") && sums.contains("AI provider"),
            "{sums}"
        );
    }

    #[test]
    fn a_last_print_without_photos_fails_the_print_log_check() {
        let dir = tempfile::tempdir().unwrap();
        let config = |photos: bool| {
            parse(&format!(
                "[print_log]\nenabled = true\nphotos = {photos}\nfolder = \"{}\"",
                dir.path().display()
            ))
            .unwrap()
        };
        let photos_of = |name: &str, minutes_ago: u64| {
            let photos = dir.path().join(name).join("photos");
            std::fs::create_dir_all(&photos).unwrap();
            let at = SystemTime::now() - Duration::from_secs(minutes_ago * 60);
            std::fs::File::open(&photos)
                .unwrap()
                .set_modified(at)
                .unwrap();
            photos
        };
        let fails =
            |photos: bool| missing_photos(&config(photos)).is_some_and(|c| c.level == Level::Fail);
        assert!(!fails(true), "no print yet");
        let old = photos_of("old", 60);
        let check = missing_photos(&config(true)).unwrap();
        assert_eq!(check.level, Level::Fail);
        assert!(check.detail.contains("/old"), "{}", check.detail);
        assert!(!fails(false), "photos are off");

        // Only a photo after the print is wanted, so a running print has none yet.
        assert!(last_print_without_photos(dir.path(), false).is_none());
        std::fs::write(old.join("../print.md"), "").unwrap();
        assert!(last_print_without_photos(dir.path(), false).is_some());

        let new = photos_of("new", 0);
        assert!(!fails(true), "it just started");
        photos_of("new", 5);
        assert!(fails(true));
        std::fs::write(new.join("after-print.jpg"), "").unwrap();
        assert!(!fails(true), "only the last print counts");
    }

    #[test]
    fn a_present_cad_worker_is_not_warned_about() {
        let dir = tempfile::tempdir().unwrap();
        let script = dir.path().join("cad_build.py");
        std::fs::write(&script, b"").unwrap();
        let config = parse(&format!(
            "[cad]\npython = \"/bin/sh\"\nscript = \"{}\"\n",
            script.display()
        ))
        .unwrap();
        let cad = tools(&config)
            .into_iter()
            .find(|c| c.name == "cad")
            .unwrap();
        assert_eq!(cad.level, Level::Ok);
    }

    #[test]
    fn non_executable_configured_orca_is_a_warning() {
        let dir = tempfile::tempdir().unwrap();
        let fake = dir.path().join("OrcaSlicer.AppImage");
        std::fs::write(&fake, b"not executable").unwrap();
        let config = parse(&format!("[slicer]\norca_path = \"{}\"\n", fake.display())).unwrap();
        let check = tools(&config)
            .into_iter()
            .find(|c| c.name == "orca")
            .unwrap();
        assert_eq!(check.level, Level::Warn);
        assert!(check.detail.contains("not executable"), "{}", check.detail);
    }
}
