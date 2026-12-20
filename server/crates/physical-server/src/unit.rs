//! The systemd unit's write access to the project folders and the print log's folder.
//!
//! The unit mounts the home directory read-only and opens `~/Repos`. A folder the person adds to `roots` has to be
//! opened too, or every tool that writes there fails. `physical-server allow-roots` does that: it writes the
//! configured roots and an enabled print log's folder, and nothing else, into a drop-in of the unit. The server cannot
//! do it for itself, since the same sandbox keeps it from changing its own unit.

use crate::config::{self, Config, home};
use anyhow::Context;
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const UNIT: &str = "physical-server.service";

/// Open the configured roots to the installed service. Takes effect when the service starts next.
pub fn allow_roots(config_path: Option<&Path>) -> anyhow::Result<bool> {
    let loaded = config::load(config_path)?;
    let mut roots = loaded.config.roots();
    if loaded.config.print_log.enabled {
        let folder = loaded.config.print_log_folder();
        // The service can only be given a folder that exists, and cannot make this one itself.
        std::fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(&folder)
            .with_context(|| format!("cannot create {}", folder.display()))?;
        roots.push(folder);
    }
    let file = config::config_base()
        .join("systemd/user")
        .join(format!("{UNIT}.d"))
        .join("roots.conf");
    let text = drop_in(&roots)?;
    let dir = file.parent().expect("the drop-in has a folder");
    std::fs::create_dir_all(dir).with_context(|| format!("cannot create {}", dir.display()))?;
    std::fs::write(&file, text).with_context(|| format!("cannot write {}", file.display()))?;
    let reloaded = Command::new("systemctl")
        .args(["--user", "daemon-reload"])
        .status()
        .is_ok_and(|s| s.success());
    for root in &roots {
        println!("writable for the service: {}", root.display());
    }
    if !reloaded {
        eprintln!("physical-server: `systemctl --user daemon-reload` failed; run it yourself");
    }
    println!("Restart to apply it: systemctl --user restart physical-server");
    Ok(reloaded)
}

fn drop_in(roots: &[PathBuf]) -> anyhow::Result<String> {
    let mut out = String::from(
        "# Written by `physical-server allow-roots` from `roots` and `[print_log]` in server.toml. Change them there and run it again.\n[Service]\n",
    );
    for root in roots {
        let path = root
            .to_str()
            .filter(|p| p.starts_with('/') && !p.contains(['\n', '\r']))
            .with_context(|| format!("the root {} is not an absolute path", root.display()))?;
        let path = path
            .replace('\\', "\\\\")
            .replace('"', "\\\"")
            .replace('%', "%%");
        // "-": a folder that does not exist (yet) must not keep the service from starting.
        out.push_str(&format!("ReadWritePaths=\"-{path}\"\n"));
    }
    Ok(out)
}

/// The configured roots the installed service may not write in. Empty without an installed, sandboxed unit.
pub fn closed_roots(config: &Config) -> Vec<PathBuf> {
    closed_folders(&config.roots())
}

/// Those of `folders` the installed service may not write in.
pub fn closed_folders(folders: &[PathBuf]) -> Vec<PathBuf> {
    let Ok(out) = Command::new("systemctl")
        .args([
            "--user",
            "show",
            UNIT,
            "-p",
            "LoadState",
            "-p",
            "ProtectHome",
            "-p",
            "ProtectSystem",
            "-p",
            "ReadWritePaths",
        ])
        .output()
    else {
        return Vec::new();
    };
    closed(&String::from_utf8_lossy(&out.stdout), folders)
}

/// `show` is what `systemctl show` prints for the unit.
fn closed(show: &str, roots: &[PathBuf]) -> Vec<PathBuf> {
    let value = |key: &str| {
        show.lines()
            .find_map(|l| l.strip_prefix(key)?.strip_prefix('='))
            .unwrap_or("")
    };
    if value("LoadState") != "loaded" {
        return Vec::new();
    }
    let strict = value("ProtectSystem") == "strict";
    let home_closed = !matches!(value("ProtectHome"), "" | "no");
    let open = value("ReadWritePaths");
    // systemd separates the paths with spaces and does not mark spaces inside one, so look for whole paths in
    // the text instead of splitting it.
    let is_open = |dir: &Path| {
        let dir = dir.display().to_string();
        open.match_indices(&dir).any(|(i, _)| {
            let before = open[..i].chars().next_back();
            let after = open[i + dir.len()..].chars().next();
            matches!(before, None | Some(' ' | '-' | '+')) && matches!(after, None | Some(' '))
        })
    };
    roots
        .iter()
        .filter(|root| {
            let shut = strict || (home_closed && root.starts_with(home()));
            shut && !root
                .ancestors()
                .filter(|a| *a != Path::new("/"))
                .any(is_open)
        })
        .cloned()
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    const SHOW: &str = "ReadWritePaths=/home/me/data -/home/me/Repos -/srv/my parts\nProtectHome=read-only\nProtectSystem=strict\nLoadState=loaded\n";

    #[test]
    fn a_root_outside_the_units_paths_is_closed() {
        let roots = [
            "/home/me/Repos",
            "/home/me/Repos/inside",
            "/home/me/repos/other",
            "/home/me/Repos2",
            "/srv/my parts",
        ]
        .map(PathBuf::from);
        assert_eq!(
            closed(SHOW, &roots),
            [
                PathBuf::from("/home/me/repos/other"),
                PathBuf::from("/home/me/Repos2")
            ]
        );
        assert!(
            closed("LoadState=not-found\n", &roots).is_empty(),
            "no installed service"
        );
        assert!(
            closed(
                "LoadState=loaded\nProtectHome=no\nProtectSystem=no\n",
                &roots
            )
            .is_empty(),
            "no sandbox"
        );
    }

    #[test]
    fn the_drop_in_opens_the_roots_and_nothing_else() {
        let text = drop_in(&["/home/me/Repos".into(), "/srv/100% \"mine\"".into()]).unwrap();
        let lines: Vec<&str> = text.lines().skip(1).collect();
        assert_eq!(
            lines,
            [
                "[Service]",
                "ReadWritePaths=\"-/home/me/Repos\"",
                "ReadWritePaths=\"-/srv/100%% \\\"mine\\\"\"",
            ]
        );
        assert!(drop_in(&["relative".into()]).is_err());
        assert!(drop_in(&["/a\nReadWritePaths=/".into()]).is_err());
    }
}
