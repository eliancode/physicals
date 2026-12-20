//! Safe access to files on this machine. Agents name files by absolute path; this is where "inside one of the
//! allowed folders" is decided, by canonicalizing (so `..` and symlinks that lead outside are resolved first)
//! and then checking the prefix.

use crate::ToolError;
use std::path::{Path, PathBuf};

/// Largest file a tool will read (models and G-code).
pub const MAX_FILE_BYTES: u64 = 256 * 1024 * 1024;

/// Resolve `requested` to a canonical path inside one of `roots`.
///
/// `requested` must be absolute. A relative path is refused with a message that tells the agent to pass the
/// absolute path of a file in its project. Fails too when the path is empty, does not exist, or resolves outside
/// every root once `..` and symlinks are followed.
pub async fn resolve_existing(roots: &[PathBuf], requested: &str) -> Result<PathBuf, ToolError> {
    resolve_inside(roots, requested, "file").await
}

/// Like [`resolve_existing`], for a folder: the path must also be a directory. Simulation runs use it for their
/// working folder.
pub async fn resolve_folder(roots: &[PathBuf], requested: &str) -> Result<PathBuf, ToolError> {
    let resolved = resolve_inside(roots, requested, "folder").await?;
    if !tokio::fs::metadata(&resolved)
        .await
        .is_ok_and(|m| m.is_dir())
    {
        return Err(ToolError::InvalidInput(format!(
            "`{requested}` is not a folder. Pass the absolute path of the folder in your project that the \
             simulation works in (its input files live there), not a file inside it."
        )));
    }
    Ok(resolved)
}

/// The shared check behind both: an absolute path that exists and resolves inside a root. `kind` ("file" or
/// "folder") only words the messages.
async fn resolve_inside(
    roots: &[PathBuf],
    requested: &str,
    kind: &str,
) -> Result<PathBuf, ToolError> {
    if requested.trim().is_empty() || requested.contains('\0') {
        return Err(ToolError::InvalidInput(
            "The path is empty or contains invalid characters. Give the absolute path of a file in your \
             project, such as `/home/me/Repos/bracket/part.stl`."
                .into(),
        ));
    }
    if !Path::new(requested).is_absolute() {
        return Err(ToolError::InvalidInput(format!(
            "`{requested}` is a relative path. Pass an ABSOLUTE path to a file in your project, such as \
             `/home/me/Repos/bracket/part.stl`. Relative paths are not resolved."
        )));
    }
    let resolved = tokio::fs::canonicalize(requested).await.map_err(|e| {
        if e.kind() == std::io::ErrorKind::NotFound {
            ToolError::InvalidInput(format!(
                "There is no {kind} at `{requested}`. Check the spelling; the path must be an absolute path to \
                 an existing {kind}."
            ))
        } else {
            ToolError::Failed(format!("Cannot open `{requested}`: {e}"))
        }
    })?;
    let mut allowed = Vec::new();
    for root in roots {
        let Ok(root) = tokio::fs::canonicalize(root).await else {
            continue;
        };
        if resolved.starts_with(&root) {
            return Ok(resolved);
        }
        allowed.push(format!("`{}`", root.display()));
    }
    Err(ToolError::InvalidInput(if !allowed.is_empty() {
        format!(
            "`{requested}` is outside the folders this server may use, which are {}. Put the file in your project \
             inside one of them. If your project is somewhere else, the person can add its folder to `roots` in \
             `server.toml`; do not change that yourself.",
            allowed.join(", ")
        )
    } else {
        "This server has no project folder it can use (`roots` in the server config is empty or missing). \
         Tell the person; no file can be used until it is set."
            .into()
    }))
}

/// Read a file, refusing directories and files over [`MAX_FILE_BYTES`].
pub async fn read_file(path: &Path) -> Result<Vec<u8>, ToolError> {
    let meta = tokio::fs::metadata(path)
        .await
        .map_err(|e| ToolError::Failed(format!("Cannot read `{}`: {e}", path.display())))?;
    if !meta.is_file() {
        return Err(ToolError::InvalidInput(format!(
            "`{}` is not a file.",
            path.display()
        )));
    }
    if meta.len() > MAX_FILE_BYTES {
        return Err(ToolError::InvalidInput(format!(
            "`{}` is too large ({} bytes; the limit is {MAX_FILE_BYTES}).",
            path.display(),
            meta.len()
        )));
    }
    tokio::fs::read(path)
        .await
        .map_err(|e| ToolError::Failed(format!("Cannot read `{}`: {e}", path.display())))
}

/// Refuse early, and with the remedy, when the server cannot write in `dir` (a folder inside a root). The usual cause
/// is a root the person added to the config but not to the systemd service, whose home directory is read-only.
pub async fn ensure_writable(dir: &Path) -> Result<(), ToolError> {
    let probe = dir.join(format!(".physical-{}.tmp", uuid::Uuid::now_v7().simple()));
    let made = tokio::fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&probe)
        .await;
    match made {
        Ok(_) => {
            let _ = tokio::fs::remove_file(&probe).await;
            Ok(())
        }
        Err(e) => Err(cannot_write(dir, &e)),
    }
}

fn cannot_write(dir: &Path, e: &std::io::Error) -> ToolError {
    let dir = dir.display();
    ToolError::Failed(if e.kind() == std::io::ErrorKind::ReadOnlyFilesystem {
        format!(
            "The server may read `{dir}` but not write there, because its system service is not allowed to. Your \
             file is fine. Ask the person to run `physical-server allow-roots` and then `systemctl --user restart \
             physical-server`, once."
        )
    } else {
        format!("The server cannot write in `{dir}`: {e}. Nothing was made.")
    })
}

/// Write `data` to `target` (whose directory is already known to be inside a root) without ever following a
/// symlink at `target`: write to a fresh sibling file (`create_new` does not follow links) and rename it over the
/// target (rename replaces a link, it does not write through it).
pub async fn write_file_no_follow(target: &Path, data: &[u8]) -> Result<(), ToolError> {
    use tokio::io::AsyncWriteExt;
    let parent = target
        .parent()
        .ok_or_else(|| ToolError::Failed("the output path has no folder".into()))?;
    let name = target
        .file_name()
        .and_then(|n| n.to_str())
        .ok_or_else(|| ToolError::Failed("the output path has no file name".into()))?;
    let tmp = parent.join(format!(".{name}.{}.tmp", uuid::Uuid::now_v7().simple()));
    let io = |e: std::io::Error| ToolError::Failed(format!("Cannot write `{name}`: {e}"));
    let mut f = tokio::fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&tmp)
        .await
        .map_err(io)?;
    let written = async {
        f.write_all(data).await?;
        f.flush().await?;
        drop(f);
        tokio::fs::rename(&tmp, target).await
    }
    .await;
    if let Err(e) = written {
        let _ = tokio::fs::remove_file(&tmp).await;
        return Err(io(e));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn abs(p: &Path) -> String {
        p.display().to_string()
    }

    #[tokio::test]
    async fn resolves_inside_a_root_and_rejects_outside() {
        let dir = tempfile::tempdir().unwrap();
        let ws = dir.path().join("ws");
        std::fs::create_dir_all(ws.join("sub")).unwrap();
        std::fs::write(ws.join("sub/part.stl"), b"solid").unwrap();
        std::fs::write(dir.path().join("secret.stl"), b"solid").unwrap();
        let roots = vec![ws.clone()];

        let ok = resolve_existing(&roots, &abs(&ws.join("sub/part.stl")))
            .await
            .unwrap();
        assert!(ok.ends_with("sub/part.stl"));
        // `..` that stays inside is fine
        assert!(
            resolve_existing(&roots, &abs(&ws.join("sub/../sub/part.stl")))
                .await
                .is_ok()
        );

        for bad in [
            abs(&ws.join("../secret.stl")),
            abs(&ws.join("sub/../../secret.stl")),
            abs(&dir.path().join("secret.stl")),
            "/etc/passwd".to_string(),
        ] {
            let err = resolve_existing(&roots, &bad).await.unwrap_err();
            assert!(
                matches!(&err, ToolError::InvalidInput(m) if m.contains("outside the folders")
                    && m.contains(&format!("`{}`", abs(&ws.canonicalize().unwrap())))),
                "{bad}: {err:?}"
            );
        }
        assert!(resolve_existing(&roots, "").await.is_err());
        assert!(
            resolve_existing(&roots, &abs(&ws.join("missing.stl")))
                .await
                .is_err()
        );
    }

    #[tokio::test]
    async fn a_folder_that_cannot_be_written_is_named_with_the_remedy() {
        let dir = tempfile::tempdir().unwrap();
        ensure_writable(dir.path()).await.unwrap();
        assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 0);

        let err = ensure_writable(&dir.path().join("gone")).await.unwrap_err();
        assert!(matches!(&err, ToolError::Failed(m) if m.contains("gone")));
        let read_only = std::io::Error::from(std::io::ErrorKind::ReadOnlyFilesystem);
        let err = cannot_write(dir.path(), &read_only);
        assert!(matches!(&err, ToolError::Failed(m) if m.contains("allow-roots")));
    }

    #[tokio::test]
    async fn a_relative_path_is_refused_with_advice() {
        let dir = tempfile::tempdir().unwrap();
        let ws = dir.path().join("ws");
        std::fs::create_dir_all(&ws).unwrap();
        std::fs::write(ws.join("part.stl"), b"solid").unwrap();
        let err = resolve_existing(&[ws], "part.stl").await.unwrap_err();
        assert!(
            matches!(&err, ToolError::InvalidInput(m) if m.contains("ABSOLUTE") && m.contains("relative")),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn several_roots_each_count() {
        let dir = tempfile::tempdir().unwrap();
        let a = dir.path().join("a");
        let b = dir.path().join("b");
        std::fs::create_dir_all(&a).unwrap();
        std::fs::create_dir_all(&b).unwrap();
        std::fs::write(b.join("x.stl"), b"solid").unwrap();
        let roots = vec![a, b.clone()];
        assert!(
            resolve_existing(&roots, &abs(&b.join("x.stl")))
                .await
                .is_ok()
        );
        let none: Vec<PathBuf> = vec![];
        assert!(
            resolve_existing(&none, &abs(&b.join("x.stl")))
                .await
                .is_err()
        );
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn symlinks_leading_outside_are_rejected() {
        let dir = tempfile::tempdir().unwrap();
        let ws = dir.path().join("ws");
        std::fs::create_dir_all(&ws).unwrap();
        std::fs::write(dir.path().join("secret.stl"), b"solid").unwrap();
        std::os::unix::fs::symlink(dir.path().join("secret.stl"), ws.join("link.stl")).unwrap();
        std::os::unix::fs::symlink(dir.path(), ws.join("dirlink")).unwrap();
        std::fs::write(ws.join("real.stl"), b"solid").unwrap();
        std::os::unix::fs::symlink(ws.join("real.stl"), ws.join("inner.stl")).unwrap();
        let roots = vec![ws.clone()];

        assert!(
            resolve_existing(&roots, &abs(&ws.join("link.stl")))
                .await
                .is_err()
        );
        assert!(
            resolve_existing(&roots, &abs(&ws.join("dirlink/secret.stl")))
                .await
                .is_err()
        );
        assert!(
            resolve_existing(&roots, &abs(&ws.join("inner.stl")))
                .await
                .is_ok()
        );
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn writing_never_goes_through_a_symlink() {
        let dir = tempfile::tempdir().unwrap();
        let outside = dir.path().join("outside.txt");
        std::fs::write(&outside, b"keep").unwrap();
        let ws = dir.path().join("ws");
        std::fs::create_dir_all(&ws).unwrap();
        let target = ws.join("part.gcode");
        std::os::unix::fs::symlink(&outside, &target).unwrap();

        write_file_no_follow(&target, b"G28").await.unwrap();
        assert_eq!(std::fs::read(&outside).unwrap(), b"keep");
        assert_eq!(std::fs::read(&target).unwrap(), b"G28");
        assert!(!std::fs::symlink_metadata(&target).unwrap().is_symlink());
    }
}
