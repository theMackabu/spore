use super::{digest, run};
use serde::Deserialize;
use std::{
    fs, io,
    io::Read,
    os::unix::fs::PermissionsExt,
    path::{Path, PathBuf},
    process::Command,
};
use tempfile::tempdir_in;

const MANIFEST: &str = "https://manifest.antjs.org/v1/latest?channel=canary";
const TARGET: &str = "linux-aarch64-musl";

#[derive(Deserialize)]
struct Canary {
    version: String,
    revision: String,
    download_url: String,
    artifact: Artifact,
}

#[derive(Deserialize)]
struct Artifact {
    id: u64,
    size_in_bytes: u64,
}

fn select(bytes: &[u8]) -> io::Result<Canary> {
    let manifest: serde_json::Value = serde_json::from_slice(bytes)?;
    let entry = manifest["ant"]
        .as_array()
        .filter(|_| manifest["channel"] == "canary")
        .and_then(|entries| {
            entries
                .iter()
                .find(|e| e["target"] == TARGET && e["available"] == true)
        })
        .ok_or_else(|| io::Error::other("Ant canary unavailable for Linux AArch64 musl"))?;
    let build: Canary = serde_json::from_value(entry.clone())?;
    if !build.download_url.starts_with(&format!(
        "https://manifest.antjs.org/v1/download/ant/{TARGET}?"
    )) || build.revision.len() != 40
        || !build.revision.bytes().all(|b| b.is_ascii_hexdigit())
    {
        return Err(io::Error::other("invalid Ant canary manifest"));
    }
    Ok(build)
}

// Resolve at image assembly time, even when Cargo reuses the userland build.
pub fn ant_canary(cache: &Path) -> io::Result<PathBuf> {
    let cache = cache.join("ant-canary");
    fs::create_dir_all(&cache)?;
    let tmp = tempdir_in(&cache)?;
    let fetch = |url: &str, out: &str| {
        run(Command::new("curl")
            .args([
                "-fsS",
                "--retry",
                "3",
                "--connect-timeout",
                "10",
                "--max-time",
                "120",
                "-D",
            ])
            .arg(tmp.path().join("headers"))
            .arg("-o")
            .arg(tmp.path().join(out))
            .arg(url))
    };
    fetch(MANIFEST, "manifest")?;
    let build = select(&fs::read(tmp.path().join("manifest"))?)?;
    let dest = cache.join(format!("{}-{}", build.revision, build.artifact.id));
    let path = dest.join("ant");
    eprintln!("Ant canary {} ({})", build.version, build.revision);
    if path.is_file()
        && fs::read_to_string(dest.join("sha256"))
            .is_ok_and(|hash| digest(&path).is_ok_and(|d| d == hash))
    {
        return Ok(path);
    }

    fetch(&build.download_url, "ant")?;
    let binary = tmp.path().join("ant");
    let headers = fs::read_to_string(tmp.path().join("headers"))?;
    let mut elf = [0; 20];
    fs::File::open(&binary)?.read_exact(&mut elf)?;
    if !headers.lines().any(|line| {
        line.split_once(':').is_some_and(|(k, v)| {
            k.eq_ignore_ascii_case("x-ant-revision") && v.trim() == build.revision
        })
    }) || binary.metadata()?.len() != build.artifact.size_in_bytes
        || &elf[..6] != b"\x7fELF\x02\x01"
        || elf[18..20] != 183u16.to_le_bytes()
    {
        return Err(io::Error::other(
            "Ant download does not match the Linux AArch64 canary",
        ));
    }
    fs::set_permissions(&binary, fs::Permissions::from_mode(0o755))?;
    fs::write(tmp.path().join("sha256"), digest(&binary)?)?;
    fs::create_dir_all(&dest)?;
    for file in ["ant", "sha256"] {
        fs::rename(tmp.path().join(file), dest.join(file))?;
    }
    Ok(path)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn follows_the_available_musl_canary() {
        let mut manifest = serde_json::json!({
            "channel": "canary",
            "ant": [
                {"target": "linux-aarch64", "available": true},
                {"target": TARGET, "available": false},
                {
                    "target": TARGET, "available": true, "version": "test",
                    "revision": "a".repeat(40),
                    "download_url": "https://manifest.antjs.org/v1/download/ant/linux-aarch64-musl?run_id=1",
                    "artifact": {"id": 1, "size_in_bytes": 100}
                }
            ]
        });
        let resolve = |m: &serde_json::Value| select(m.to_string().as_bytes());
        assert_eq!(resolve(&manifest).unwrap().artifact.id, 1);
        manifest["ant"][2]["artifact"]["id"] = 2.into();
        assert_eq!(resolve(&manifest).unwrap().artifact.id, 2);
        manifest["channel"] = "stable".into();
        assert!(resolve(&manifest).is_err());
        manifest["channel"] = "canary".into();
        manifest["ant"][2]["available"] = false.into();
        assert!(resolve(&manifest).is_err());
    }
}
