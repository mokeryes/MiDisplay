//! Three-tier storage path resolution and `MIDISPLAY_CONFIG_DIR` isolation.
//!
//! Guarantees macOS UDS `sun_path` stays strictly below 104 bytes (`SUN_LEN` safe)
//! via short BLAKE3 `hash8` under `/tmp/midisplay-<uid>/`, and Windows Named Pipe
//! isolation via `\\.\pipe\MiDisplayEngine_<SID>_<hash8>`.

use crate::ipc_os;
use serde::{Deserialize, Serialize};
use std::env;
use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};

/// macOS `sockaddr_un.sun_path` hard cap is 104 bytes (including NUL).
/// We trigger fallback to `/tmp/midisplay-<uid>/default.sock` whenever the default
/// path exceeds 96 bytes so `-agent.sock` also stays safely below 104 bytes.
pub const UNIX_DEFAULT_SOCK_MAX_LEN: usize = 96;
/// Hard ceiling for any Unix domain socket path (`SUN_LEN` = 104 including NUL).
pub const UNIX_HARD_SOCK_MAX_LEN: usize = 103;

/// Resolved three-tier filesystem and IPC endpoint paths.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct StoragePaths {
    pub config_dir: PathBuf,
    pub config_file: PathBuf,
    pub config_lock_file: PathBuf,
    pub state_dir: PathBuf,
    pub state_file: PathBuf,
    pub secrets_file: PathBuf,
    pub audit_dir: PathBuf,
    pub instance_lock_file: PathBuf,
    pub control_endpoint: String,
    pub agent_endpoint: String,
    pub isolated: bool,
    pub hash8: Option<String>,
}

impl StoragePaths {
    /// Resolves three-tier paths using `override_dir`, falling back to `MIDISPLAY_CONFIG_DIR`,
    /// or OS-native standard directories.
    pub fn resolve(override_dir: Option<&Path>) -> io::Result<Self> {
        let env_dir = env::var_os("MIDISPLAY_CONFIG_DIR")
            .filter(|v| !v.is_empty())
            .map(PathBuf::from);
        let isolated_dir = override_dir.map(Path::to_path_buf).or(env_dir);

        if let Some(dir) = isolated_dir {
            Self::resolve_isolated(&dir)
        } else {
            Self::resolve_default()
        }
    }

    /// Resolves all three tiers inside a single isolated directory with short-hash IPC isolation.
    pub fn resolve_isolated(dir: &Path) -> io::Result<Self> {
        let canonical = canonicalize_best_effort(dir)?;
        let hash8 = compute_hash8(&canonical);

        let (control_endpoint, agent_endpoint) = build_isolated_endpoints(&hash8)?;

        Ok(Self {
            config_dir: canonical.clone(),
            config_file: canonical.join("config.toml"),
            config_lock_file: canonical.join("config.lock"),
            state_dir: canonical.clone(),
            state_file: canonical.join("state.json"),
            secrets_file: canonical.join("secrets.json"),
            audit_dir: canonical.join("audit"),
            instance_lock_file: canonical.join("instance.lock"),
            control_endpoint,
            agent_endpoint,
            isolated: true,
            hash8: Some(hash8),
        })
    }

    /// Resolves standard OS-native directories (§2.1).
    pub fn resolve_default() -> io::Result<Self> {
        let (config_dir, state_dir) = default_os_dirs()?;
        let (control_endpoint, agent_endpoint) = build_default_endpoints(&state_dir)?;

        Ok(Self {
            config_file: config_dir.join("config.toml"),
            config_lock_file: config_dir.join("config.lock"),
            state_file: state_dir.join("state.json"),
            secrets_file: state_dir.join("secrets.json"),
            audit_dir: state_dir.join("audit"),
            instance_lock_file: state_dir.join("instance.lock"),
            config_dir,
            state_dir,
            control_endpoint,
            agent_endpoint,
            isolated: false,
            hash8: None,
        })
    }

    /// Returns the runtime control endpoint, checking `state.json.ipc_endpoint` first
    /// so long-path fallback endpoints written by the running engine are discovered automatically.
    pub fn discover_control_endpoint(&self) -> String {
        if let Ok(raw) = fs::read_to_string(&self.state_file) {
            if let Ok(val) = serde_json::from_str::<serde_json::Value>(&raw) {
                if let Some(ep) = val
                    .get("ipc_endpoint")
                    .and_then(|v| v.as_str())
                    .filter(|s| !s.is_empty())
                {
                    if self.endpoint_matches_isolation(ep) {
                        return ep.to_owned();
                    }
                }
            }
        }
        self.control_endpoint.clone()
    }

    /// Returns the runtime restricted Agent endpoint, checking `state.json.agent_ipc_endpoint`.
    pub fn discover_agent_endpoint(&self) -> String {
        if let Ok(raw) = fs::read_to_string(&self.state_file) {
            if let Ok(val) = serde_json::from_str::<serde_json::Value>(&raw) {
                if let Some(ep) = val
                    .get("agent_ipc_endpoint")
                    .and_then(|v| v.as_str())
                    .filter(|s| !s.is_empty())
                {
                    if self.endpoint_matches_isolation(ep) {
                        return ep.to_owned();
                    }
                }
            }
        }
        self.agent_endpoint.clone()
    }

    /// Ensures config, state, and audit parent directories exist with appropriate permissions.
    pub fn ensure_dirs(&self) -> io::Result<()> {
        fs::create_dir_all(&self.config_dir)?;
        fs::create_dir_all(&self.state_dir)?;
        fs::create_dir_all(&self.audit_dir)?;
        Ok(())
    }

    fn endpoint_matches_isolation(&self, ep: &str) -> bool {
        match &self.hash8 {
            Some(h) => ep.contains(h.as_str()),
            None => true,
        }
    }
}

/// Computes lowercase 8-char hex `blake3(canonical_dir)[..4]`.
pub fn compute_hash8(canonical_dir: &Path) -> String {
    let raw = canonical_dir.to_string_lossy();
    let digest = blake3::hash(raw.as_bytes());
    let bytes = digest.as_bytes();
    format!(
        "{:02x}{:02x}{:02x}{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3]
    )
}

/// Canonicalizes the longest existing ancestor and appends remaining lexical components
/// so macOS `/var` vs `/private/var` symlinks hash identically even before `mkdir`.
pub fn canonicalize_best_effort(path: &Path) -> io::Result<PathBuf> {
    let abs = if path.is_absolute() {
        path.to_path_buf()
    } else {
        env::current_dir()?.join(path)
    };

    if let Ok(canon) = fs::canonicalize(&abs) {
        return Ok(canon);
    }

    let mut existing = abs.as_path();
    let mut suffix: Vec<std::ffi::OsString> = Vec::new();
    while !existing.exists() {
        if let Some(name) = existing.file_name() {
            suffix.push(name.to_os_string());
        }
        match existing.parent() {
            Some(parent) if parent != existing => existing = parent,
            _ => break,
        }
    }

    let mut base = fs::canonicalize(existing).unwrap_or_else(|_| lexical_normalize(existing));
    for part in suffix.into_iter().rev() {
        base.push(part);
    }
    Ok(lexical_normalize(&base))
}

fn lexical_normalize(path: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for comp in path.components() {
        match comp {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            other => out.push(other.as_os_str()),
        }
    }
    out
}

#[cfg(target_os = "macos")]
fn default_os_dirs() -> io::Result<(PathBuf, PathBuf)> {
    let home = env::var_os("HOME")
        .map(PathBuf::from)
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "HOME not set"))?;
    let config_dir = match env::var_os("XDG_CONFIG_HOME").filter(|v| !v.is_empty()) {
        Some(xdg) => PathBuf::from(xdg).join("midisplay"),
        None => home.join(".config").join("midisplay"),
    };
    let state_dir = home
        .join("Library")
        .join("Application Support")
        .join("MiDisplay");
    Ok((config_dir, state_dir))
}

#[cfg(windows)]
fn default_os_dirs() -> io::Result<(PathBuf, PathBuf)> {
    let appdata = env::var_os("APPDATA")
        .map(PathBuf::from)
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "APPDATA not set"))?;
    let localappdata = env::var_os("LOCALAPPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(|| appdata.clone());
    Ok((appdata.join("MiDisplay"), localappdata.join("MiDisplay")))
}

#[cfg(all(unix, not(target_os = "macos")))]
fn default_os_dirs() -> io::Result<(PathBuf, PathBuf)> {
    let home = env::var_os("HOME")
        .map(PathBuf::from)
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "HOME not set"))?;
    let config_dir = match env::var_os("XDG_CONFIG_HOME").filter(|v| !v.is_empty()) {
        Some(xdg) => PathBuf::from(xdg).join("midisplay"),
        None => home.join(".config").join("midisplay"),
    };
    let state_dir = match env::var_os("XDG_DATA_HOME").filter(|v| !v.is_empty()) {
        Some(xdg) => PathBuf::from(xdg).join("midisplay"),
        None => home.join(".local").join("share").join("midisplay"),
    };
    Ok((config_dir, state_dir))
}

#[cfg(unix)]
fn build_isolated_endpoints(hash8: &str) -> io::Result<(String, String)> {
    let uid = ipc_os::current_uid();
    let control = format!("/tmp/midisplay-{uid}/{hash8}.sock");
    let agent = format!("/tmp/midisplay-{uid}/{hash8}-agent.sock");
    debug_assert!(control.len() <= UNIX_HARD_SOCK_MAX_LEN);
    debug_assert!(agent.len() <= UNIX_HARD_SOCK_MAX_LEN);
    Ok((control, agent))
}

#[cfg(unix)]
fn build_default_endpoints(state_dir: &Path) -> io::Result<(String, String)> {
    let control = state_dir.join("engine.sock").to_string_lossy().into_owned();
    let agent = state_dir
        .join("engine-agent.sock")
        .to_string_lossy()
        .into_owned();
    if control.len() > UNIX_DEFAULT_SOCK_MAX_LEN || agent.len() > UNIX_DEFAULT_SOCK_MAX_LEN {
        let uid = ipc_os::current_uid();
        return Ok((
            format!("/tmp/midisplay-{uid}/default.sock"),
            format!("/tmp/midisplay-{uid}/default-agent.sock"),
        ));
    }
    Ok((control, agent))
}

#[cfg(windows)]
fn build_isolated_endpoints(hash8: &str) -> io::Result<(String, String)> {
    let sid = ipc_os::current_user_sid_string()?;
    Ok((
        format!(r"\\.\pipe\MiDisplayEngine_{sid}_{hash8}"),
        format!(r"\\.\pipe\MiDisplayAgent_{sid}_{hash8}"),
    ))
}

#[cfg(windows)]
fn build_default_endpoints(_state_dir: &Path) -> io::Result<(String, String)> {
    let sid = ipc_os::current_user_sid_string()?;
    Ok((
        format!(r"\\.\pipe\MiDisplayEngine_{sid}"),
        format!(r"\\.\pipe\MiDisplayAgent_{sid}"),
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn isolated_paths_use_short_hash8_under_sun_len_limit() {
        let tmp = tempfile::tempdir().unwrap();
        // Deliberately build a very long nested path > 110 bytes.
        let deep = tmp
            .path()
            .join("very_long_segment_for_hermetic_e2e_testing_0123456789")
            .join("another_very_long_segment_exceeding_macos_sun_len_104_bytes");
        fs::create_dir_all(&deep).unwrap();
        assert!(deep.to_string_lossy().len() > 104);

        let paths = StoragePaths::resolve_isolated(&deep).unwrap();
        assert!(paths.isolated);
        let h = paths.hash8.as_ref().expect("hash8 must be present");
        assert_eq!(h.len(), 8);
        assert!(h.chars().all(|c| c.is_ascii_hexdigit()));

        #[cfg(unix)]
        {
            assert!(
                paths.control_endpoint.len() < 104,
                "control endpoint exceeds SUN_LEN: {}",
                paths.control_endpoint
            );
            assert!(
                paths.agent_endpoint.len() < 104,
                "agent endpoint exceeds SUN_LEN: {}",
                paths.agent_endpoint
            );
            assert!(paths.control_endpoint.starts_with("/tmp/midisplay-"));
            assert!(paths.agent_endpoint.ends_with("-agent.sock"));
        }
    }

    #[cfg(unix)]
    #[test]
    fn default_endpoint_falls_back_when_exceeding_96_bytes() {
        let long_state = PathBuf::from(
            "/Users/someone_with_an_unusually_long_username_directory/Library/Application Support/MiDisplay",
        );
        let (ctrl, agent) = build_default_endpoints(&long_state).unwrap();
        assert!(ctrl.starts_with("/tmp/midisplay-"));
        assert!(ctrl.ends_with("/default.sock"));
        assert!(agent.ends_with("/default-agent.sock"));
        assert!(ctrl.len() < 104);
        assert!(agent.len() < 104);
    }
}
