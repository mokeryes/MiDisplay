//! Safe engine auto-start and `daemon install-cli` helpers (§1.2, §5.3).
//!
//! CRITICAL macOS TCC invariant:
//! - Production macOS auto-start MUST NEVER `posix_spawn` `Contents/MacOS/MiDisplay`.
//! - Always verify an active console `gui/<uid>` session first (returning exit code 9
//!   `NO_GUI_SESSION` when absent) and launch via:
//!   `launchctl asuser <uid> /usr/bin/open -g -j -n -a <MiDisplay.app> --args --daemon ...`
//! - Hermetic tests using `MIDISPLAY_ENGINE_BIN` spawn the configured test daemon directly
//!   (and still refuse to directly spawn `*.app/Contents/MacOS/MiDisplay`).
//!
//! Windows engine discovery invariant (§1.2.2):
//! - Prioritize sibling `midisplayd.exe` next to `midisplay.exe`, falling back to legacy
//!   `MiDisplay.exe` ONLY if `midisplayd.exe` does not exist; then check
//!   `%LOCALAPPDATA%\Programs\MiDisplay` with the same `midisplayd.exe` -> `MiDisplay.exe` order.
//! - Launch with `CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS` and propagate
//!   `--daemon`, `--no-lan-bind`, and `--config-dir`.

use midisplay_control::ipc_os;
use midisplay_control::{ControlClient, ErrorCode, RpcError, StoragePaths};
use serde_json::{json, Value};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::thread;
use std::time::{Duration, Instant};

#[derive(Clone, Debug)]
pub struct LaunchOptions {
    pub headless: bool,
    pub no_lan_bind: bool,
    pub wait_timeout: Duration,
}

/// Builds engine launch CLI arguments preserving `--daemon`, `--no-lan-bind`, and `--config-dir`.
pub fn build_engine_launch_args(
    paths: &StoragePaths,
    opts: &LaunchOptions,
    env_no_lan_bind: bool,
) -> Vec<String> {
    let mut args: Vec<String> = Vec::new();
    if opts.headless {
        args.push("--daemon".to_owned());
    }
    if opts.no_lan_bind || env_no_lan_bind {
        args.push("--no-lan-bind".to_owned());
    }
    if paths.isolated {
        args.push("--config-dir".to_owned());
        args.push(paths.config_dir.to_string_lossy().into_owned());
    }
    args
}

/// Ensures the engine IPC endpoint is connectable, safely auto-starting if stopped.
pub fn ensure_engine_running(
    paths: &StoragePaths,
    endpoint: &str,
    opts: &LaunchOptions,
) -> Result<(), RpcError> {
    if ControlClient::connect(endpoint, Duration::from_millis(250)).is_ok() {
        return Ok(());
    }
    start_engine(paths, endpoint, opts)?;
    Ok(())
}

/// Launches the engine safely and polls until the target IPC endpoint accepts connections.
pub fn start_engine(
    paths: &StoragePaths,
    endpoint: &str,
    opts: &LaunchOptions,
) -> Result<Value, RpcError> {
    let env_no_lan_bind = env::var("MIDISPLAY_NO_LAN_BIND")
        .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        .unwrap_or(false);
    let args = build_engine_launch_args(paths, opts, env_no_lan_bind);

    // Hermetic test daemon hook (never used in production unless MIDISPLAY_ENGINE_BIN is explicitly set).
    if let Some(test_bin) = env::var_os("MIDISPLAY_ENGINE_BIN").filter(|v| !v.is_empty()) {
        let bin_path = PathBuf::from(test_bin);
        spawn_test_daemon(&bin_path, &args)?;
        wait_for_ipc_ready(endpoint, opts.wait_timeout)?;
        return Ok(json!({
            "started": true,
            "launcher": "test_engine_bin",
            "binary": bin_path,
            "endpoint": endpoint,
            "headless": opts.headless,
            "isolated": paths.isolated,
            "args": args,
        }));
    }

    #[cfg(target_os = "macos")]
    {
        start_macos_engine_with(
            paths,
            endpoint,
            opts,
            &args,
            ipc_os::has_active_mac_gui_session,
            resolve_macos_app_bundle,
            |bundle, launch_args| {
                ipc_os::launch_mac_app_via_launch_services(bundle, launch_args).map_err(|e| {
                    RpcError::new(
                        ErrorCode::EngineNotRunning,
                        format!(
                            "failed to launch {} via LaunchServices: {e}",
                            bundle.display()
                        ),
                    )
                })
            },
            wait_for_ipc_ready,
        )
    }

    #[cfg(windows)]
    {
        let exe = resolve_windows_engine_exe().ok_or_else(|| {
            RpcError::new(
                ErrorCode::EngineNotRunning,
                "could not locate midisplayd.exe (or legacy MiDisplay.exe) next to midisplay.exe or in %LOCALAPPDATA%\\Programs\\MiDisplay",
            )
        })?;
        let pid = ipc_os::spawn_detached_windows_process(&exe, &args).map_err(|e| {
            RpcError::new(
                ErrorCode::EngineNotRunning,
                format!("failed to spawn detached {}: {e}", exe.display()),
            )
        })?;
        wait_for_ipc_ready(endpoint, opts.wait_timeout)?;
        Ok(json!({
            "started": true,
            "launcher": "win32_breakaway_detached",
            "binary": exe,
            "pid": pid,
            "endpoint": endpoint,
            "headless": opts.headless,
            "isolated": paths.isolated,
            "args": args,
        }))
    }

    #[cfg(not(any(target_os = "macos", windows)))]
    {
        let _ = args;
        Err(RpcError::new(
            ErrorCode::UnsupportedPlatform,
            "engine auto-start is only supported on macOS and Windows (or via MIDISPLAY_ENGINE_BIN)",
        ))
    }
}

#[cfg_attr(not(target_os = "macos"), allow(dead_code))]
#[allow(clippy::too_many_arguments)]
fn start_macos_engine_with<FGui, FResolve, FLaunch, FWait>(
    paths: &StoragePaths,
    endpoint: &str,
    opts: &LaunchOptions,
    args: &[String],
    has_gui_session: FGui,
    resolve_bundle: FResolve,
    launch_bundle: FLaunch,
    wait_ready: FWait,
) -> Result<Value, RpcError>
where
    FGui: FnOnce() -> bool,
    FResolve: FnOnce() -> Option<PathBuf>,
    FLaunch: FnOnce(&Path, &[String]) -> Result<(), RpcError>,
    FWait: FnOnce(&str, Duration) -> Result<(), RpcError>,
{
    // Verify active console gui/<uid> session BEFORE launching (exit code 9 if absent).
    if !has_gui_session() {
        return Err(RpcError::new(
            ErrorCode::NoGuiSession,
            "no active macOS gui/<uid> Aqua console session; cannot safely launch MiDisplay.app without corrupting TCC attribution",
        ));
    }

    let app_bundle = resolve_bundle().ok_or_else(|| {
        RpcError::new(
            ErrorCode::EngineNotRunning,
            "could not locate MiDisplay.app (checked MIDISPLAY_APP_BUNDLE, running bundle, /Applications/MiDisplay.app, ~/Applications/MiDisplay.app)",
        )
    })?;

    if ipc_os::is_macos_app_bundle_engine_binary(&app_bundle) {
        return Err(RpcError::new(
            ErrorCode::PermissionDenied,
            format!(
                "refusing direct spawn of '{}'; MiDisplay.app must be launched via LaunchServices",
                app_bundle.display()
            ),
        ));
    }

    launch_bundle(&app_bundle, args)?;
    wait_ready(endpoint, opts.wait_timeout)?;

    Ok(json!({
        "started": true,
        "launcher": "launchctl_open",
        "app_bundle": app_bundle,
        "endpoint": endpoint,
        "headless": opts.headless,
        "isolated": paths.isolated,
        "args": args,
    }))
}

fn spawn_test_daemon(bin: &Path, args: &[String]) -> Result<(), RpcError> {
    if ipc_os::is_macos_app_bundle_engine_binary(bin) {
        return Err(RpcError::new(
            ErrorCode::PermissionDenied,
            format!(
                "refusing to directly posix_spawn '{}'; macOS engine must launch via LaunchServices on MiDisplay.app",
                bin.display()
            ),
        ));
    }

    #[cfg(windows)]
    {
        ipc_os::spawn_detached_windows_process(bin, args).map_err(|e| {
            RpcError::new(
                ErrorCode::EngineNotRunning,
                format!("failed to spawn MIDISPLAY_ENGINE_BIN {}: {e}", bin.display()),
            )
        })?;
        Ok(())
    }
    #[cfg(not(windows))]
    {
        std::process::Command::new(bin)
            .args(args)
            .stdin(std::process::Stdio::null())
            .stdout(std::process::Stdio::null())
            .stderr(std::process::Stdio::null())
            .spawn()
            .map_err(|e| {
                RpcError::new(
                    ErrorCode::EngineNotRunning,
                    format!("failed to spawn MIDISPLAY_ENGINE_BIN {}: {e}", bin.display()),
                )
            })?;
        Ok(())
    }
}

fn wait_for_ipc_ready(endpoint: &str, max_wait: Duration) -> Result<(), RpcError> {
    let budget = max_wait.min(Duration::from_secs(5));
    let deadline = Instant::now() + budget;
    loop {
        if ControlClient::connect(endpoint, Duration::from_millis(200)).is_ok() {
            return Ok(());
        }
        if Instant::now() >= deadline {
            return Err(RpcError::new(
                ErrorCode::EngineNotRunning,
                format!(
                    "engine did not become ready at {endpoint} within {}ms",
                    budget.as_millis()
                ),
            ));
        }
        thread::sleep(Duration::from_millis(50));
    }
}

#[cfg(target_os = "macos")]
fn resolve_macos_app_bundle() -> Option<PathBuf> {
    let env_bundle = env::var_os("MIDISPLAY_APP_BUNDLE")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from);
    let current_exe = env::current_exe().ok();
    let home = env::var_os("HOME").map(PathBuf::from);
    resolve_macos_app_bundle_from(
        env_bundle.as_deref(),
        current_exe.as_deref(),
        home.as_deref(),
        Path::new("/Applications"),
    )
}

#[cfg_attr(not(target_os = "macos"), allow(dead_code))]
fn resolve_macos_app_bundle_from(
    env_bundle: Option<&Path>,
    current_exe: Option<&Path>,
    home_dir: Option<&Path>,
    system_apps_dir: &Path,
) -> Option<PathBuf> {
    if let Some(pb) = env_bundle {
        if is_valid_app_bundle_dir(pb) {
            return Some(pb.to_path_buf());
        }
    }
    if let Some(exe) = current_exe {
        // Resolve symlinked CLI paths (e.g., `/usr/local/bin/midisplay` ->
        // `/Applications/MiDisplay.app/Contents/MacOS/midisplay-cli`) back to the real `.app` bundle.
        let resolved_exe = fs::canonicalize(exe).unwrap_or_else(|_| exe.to_path_buf());
        for candidate_exe in [resolved_exe.as_path(), exe] {
            if let Some(bundle) = enclosing_app_bundle_for_exe(candidate_exe) {
                return Some(bundle);
            }
        }
    }
    let sys_app = system_apps_dir.join("MiDisplay.app");
    if is_valid_app_bundle_dir(&sys_app) {
        return Some(sys_app);
    }
    if let Some(home) = home_dir {
        let user_app = home.join("Applications").join("MiDisplay.app");
        if is_valid_app_bundle_dir(&user_app) {
            return Some(user_app);
        }
    }
    None
}

#[cfg_attr(not(target_os = "macos"), allow(dead_code))]
fn is_valid_app_bundle_dir(path: &Path) -> bool {
    path.is_dir()
        && path
            .extension()
            .and_then(|s| s.to_str())
            .is_some_and(|e| e.eq_ignore_ascii_case("app"))
}

#[cfg_attr(not(target_os = "macos"), allow(dead_code))]
fn enclosing_app_bundle_for_exe(exe: &Path) -> Option<PathBuf> {
    let macos_dir = exe.parent()?;
    if macos_dir.file_name().and_then(|s| s.to_str()) != Some("MacOS") {
        return None;
    }
    let contents = macos_dir.parent()?;
    if contents.file_name().and_then(|s| s.to_str()) != Some("Contents") {
        return None;
    }
    let bundle = contents.parent()?;
    if is_valid_app_bundle_dir(bundle) {
        Some(bundle.to_path_buf())
    } else {
        None
    }
}

#[cfg(windows)]
fn resolve_windows_engine_exe() -> Option<PathBuf> {
    let current_exe = env::current_exe().ok();
    let local_appdata = env::var_os("LOCALAPPDATA").map(PathBuf::from);
    resolve_windows_engine_exe_from(current_exe.as_deref(), local_appdata.as_deref())
}

/// Resolves the Windows engine binary (§1.2.2):
/// 1. Sibling `midisplayd.exe` next to `midisplay.exe`
/// 2. Legacy sibling `MiDisplay.exe` ONLY if sibling `midisplayd.exe` does not exist
/// 3. `%LOCALAPPDATA%\Programs\MiDisplay\midisplayd.exe`
/// 4. Legacy `%LOCALAPPDATA%\Programs\MiDisplay\MiDisplay.exe` ONLY if `midisplayd.exe` does not exist
#[cfg_attr(not(windows), allow(dead_code))]
fn resolve_windows_engine_exe_from(
    current_exe: Option<&Path>,
    local_appdata: Option<&Path>,
) -> Option<PathBuf> {
    let resolved_cur = current_exe.map(|exe| fs::canonicalize(exe).unwrap_or_else(|_| exe.to_path_buf()));
    if let Some(ref resolved) = resolved_cur {
        if let Some(dir) = resolved.parent() {
            if let Some(found) = find_windows_engine_in_dir(dir, Some(resolved.as_path())) {
                return Some(found);
            }
        }
    }
    if let Some(local) = local_appdata {
        let base = local.join("Programs").join("MiDisplay");
        if let Some(found) = find_windows_engine_in_dir(&base, resolved_cur.as_deref()) {
            return Some(found);
        }
    }
    None
}

/// Guards against case-insensitive filesystems (NTFS / APFS) where `dir\MiDisplay.exe`
/// aliases the running CLI executable `dir\midisplay.exe` and would cause a self-spawn loop.
#[cfg_attr(not(windows), allow(dead_code))]
fn is_same_exe(candidate: &Path, current_exe: Option<&Path>) -> bool {
    let Some(cur) = current_exe else {
        return false;
    };
    if let (Ok(c_cand), Ok(c_cur)) = (fs::canonicalize(candidate), fs::canonicalize(cur)) {
        if c_cand == c_cur {
            return true;
        }
    }
    if let (Some(cand_parent), Some(cur_parent), Some(cand_name), Some(cur_name)) = (
        candidate.parent(),
        cur.parent(),
        candidate.file_name().and_then(|s| s.to_str()),
        cur.file_name().and_then(|s| s.to_str()),
    ) {
        if cand_parent == cur_parent && cand_name.eq_ignore_ascii_case(cur_name) {
            return true;
        }
    }
    false
}

#[cfg_attr(not(windows), allow(dead_code))]
fn find_windows_engine_in_dir(dir: &Path, current_exe: Option<&Path>) -> Option<PathBuf> {
    let primary = dir.join("midisplayd.exe");
    if primary.is_file() && !is_same_exe(&primary, current_exe) {
        return Some(primary);
    }
    let legacy = dir.join("MiDisplay.exe");
    if legacy.is_file() && !is_same_exe(&legacy, current_exe) {
        return Some(legacy);
    }
    None
}

fn normalize_dir_for_path_match(dir: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for comp in dir.components() {
        out.push(comp.as_os_str());
    }
    out
}

fn dir_is_in_path(dir: &Path, path_env: &str) -> bool {
    let norm_dir = normalize_dir_for_path_match(dir);
    let canon_dir = fs::canonicalize(dir).ok();

    for entry in env::split_paths(path_env) {
        if entry.as_os_str().is_empty() {
            continue;
        }
        let norm_entry = normalize_dir_for_path_match(&entry);
        #[cfg(windows)]
        {
            if norm_entry
                .to_string_lossy()
                .eq_ignore_ascii_case(&norm_dir.to_string_lossy())
            {
                return true;
            }
        }
        #[cfg(not(windows))]
        {
            if norm_entry == norm_dir {
                return true;
            }
        }
        if let Some(ref cd) = canon_dir {
            if let Ok(ce) = fs::canonicalize(&entry) {
                #[cfg(windows)]
                {
                    if ce.to_string_lossy().eq_ignore_ascii_case(&cd.to_string_lossy()) {
                        return true;
                    }
                }
                #[cfg(not(windows))]
                {
                    if ce == *cd {
                        return true;
                    }
                }
            }
        }
    }
    false
}

/// Implements `midisplay daemon install-cli` (§1.2.1):
/// - Resolves the real running CLI binary (`Contents/MacOS/midisplay-cli`).
/// - On macOS/Unix, when no explicit target is specified, applies the exact unprivileged fallback
///   priority:
///   1. `/usr/local/bin/midisplay` (if writable)
///   2. `/opt/homebrew/bin/midisplay` (if directory exists, is on `PATH`, and is writable)
///   3. `~/.local/bin/midisplay` (creating directory if needed and returning structured PATH guidance)
/// - Supports `--target-dir <dir>` (for hermetic testing without touching `/usr/local/bin`) and
///   `--target <path>`.
pub fn install_cli_symlink(
    explicit_target_dir: Option<&Path>,
    explicit_target: Option<&Path>,
) -> Result<Value, RpcError> {
    let raw_source = env::current_exe().map_err(|e| {
        RpcError::new(
            ErrorCode::InternalError,
            format!("could not resolve current midisplay executable: {e}"),
        )
    })?;
    // Canonicalize so running through an existing symlink (e.g. `/usr/local/bin/midisplay`)
    // resolves to the real underlying binary (`.../Contents/MacOS/midisplay-cli`) and never
    // creates a self-referential symlink loop.
    let source = fs::canonicalize(&raw_source).unwrap_or(raw_source);

    #[cfg(unix)]
    {
        let user_local_bin = env::var_os("HOME")
            .filter(|v| !v.is_empty())
            .map(|h| PathBuf::from(h).join(".local").join("bin"));
        let path_env = env::var("PATH").unwrap_or_default();
        install_cli_symlink_unix_with(
            &source,
            explicit_target_dir,
            explicit_target,
            Path::new("/usr/local/bin"),
            Path::new("/opt/homebrew/bin"),
            user_local_bin.as_deref(),
            &path_env,
        )
    }

    #[cfg(windows)]
    {
        let dir = explicit_target_dir
            .map(Path::to_path_buf)
            .or_else(|| explicit_target.and_then(Path::parent).map(Path::to_path_buf))
            .or_else(|| source.parent().map(Path::to_path_buf))
            .unwrap_or_else(|| source.clone());
        let path_env = env::var("PATH").unwrap_or_default();
        let in_path = dir_is_in_path(&dir, &path_env);
        let hint = format!("Add '{}' to your User PATH environment variable", dir.display());
        let ps_cmd = format!(
            "[Environment]::SetEnvironmentVariable('Path', [Environment]::GetEnvironmentVariable('Path','User') + ';{}', 'User')",
            dir.display()
        );
        Ok(json!({
            "installed": in_path,
            "binary": source,
            "directory": dir,
            "target_dir": dir,
            "in_path": in_path,
            "path_hint": if in_path { Value::Null } else { json!(hint) },
            "path_guidance": {
                "in_path": in_path,
                "action_required": !in_path,
                "directory": dir,
                "export_command": if in_path { Value::Null } else { json!(ps_cmd) },
                "shell_profiles": [],
            }
        }))
    }
}

#[cfg(unix)]
fn install_cli_symlink_unix_with(
    source: &Path,
    explicit_target_dir: Option<&Path>,
    explicit_target: Option<&Path>,
    usr_local_bin: &Path,
    homebrew_bin: &Path,
    user_local_bin: Option<&Path>,
    path_env: &str,
) -> Result<Value, RpcError> {
    use std::os::unix::fs::symlink;

    if explicit_target_dir.is_some() && explicit_target.is_some() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "specify only one of --target-dir or --target",
        ));
    }

    let candidates: Vec<(&'static str, PathBuf, bool)> = if let Some(dir) = explicit_target_dir {
        vec![("explicit_target_dir", dir.join("midisplay"), true)]
    } else if let Some(target) = explicit_target {
        vec![("explicit_target", target.to_path_buf(), true)]
    } else {
        let mut list: Vec<(&'static str, PathBuf, bool)> = Vec::new();
        // Tier 1 (§1.2.1): `/usr/local/bin/midisplay` if writable.
        if usr_local_bin.is_dir() {
            list.push(("usr_local_bin", usr_local_bin.join("midisplay"), false));
        }
        // Tier 2 (§1.2.1): `/opt/homebrew/bin/midisplay` ONLY if dir exists, is on PATH, and is writable.
        if homebrew_bin.is_dir() && dir_is_in_path(homebrew_bin, path_env) {
            list.push(("homebrew_bin", homebrew_bin.join("midisplay"), false));
        }
        // Tier 3 (§1.2.1): `~/.local/bin/midisplay` (creating dir if needed).
        if let Some(local_bin) = user_local_bin {
            list.push(("user_local_bin", local_bin.join("midisplay"), true));
        }
        list
    };

    if candidates.is_empty() {
        return Err(RpcError::new(
            ErrorCode::PermissionDenied,
            "no candidate install directory available (HOME is unset and /usr/local/bin unavailable)",
        ));
    }

    let mut attempts: Vec<String> = Vec::new();
    for (tier, dest, create_parent) in candidates {
        let Some(parent) = dest.parent() else {
            attempts.push(format!("{tier}: invalid destination '{}'", dest.display()));
            continue;
        };

        if !parent.exists() {
            if !create_parent {
                attempts.push(format!("{tier}: {} does not exist", parent.display()));
                continue;
            }
            if let Err(e) = fs::create_dir_all(parent) {
                attempts.push(format!("{tier}: create {}: {e}", parent.display()));
                continue;
            }
        }
        if !parent.is_dir() {
            attempts.push(format!("{tier}: {} is not a directory", parent.display()));
            continue;
        }

        let (already_existed, prev_target) = match fs::symlink_metadata(&dest) {
            Ok(meta) => {
                if meta.is_dir() {
                    attempts.push(format!(
                        "{tier}: destination '{}' is a directory",
                        dest.display()
                    ));
                    continue;
                }
                if !meta.file_type().is_symlink() {
                    if fs::canonicalize(&dest).ok().as_deref() == Some(source) {
                        attempts.push(format!(
                            "{tier}: refusing to overwrite running binary '{}' with symlink to itself",
                            dest.display()
                        ));
                        continue;
                    }
                    (true, None)
                } else {
                    (true, fs::read_link(&dest).ok())
                }
            }
            Err(_) => (false, None),
        };

        // Atomically stage a sibling temp symlink and rename over `dest`:
        // - Non-writable dirs fail immediately WITHOUT deleting any existing `dest`.
        // - Idempotent updates replace stale or dangling symlinks atomically with zero gap.
        let tmp_dest = parent.join(format!(
            ".midisplay.symlink.tmp.{}.{}",
            std::process::id(),
            ipc_os::random_hex_suffix()
        ));
        if let Err(e) = symlink(source, &tmp_dest) {
            attempts.push(format!("{tier}: {}: {e}", dest.display()));
            continue;
        }
        if let Err(e) = fs::rename(&tmp_dest, &dest) {
            let _ = fs::remove_file(&tmp_dest);
            attempts.push(format!("{tier}: {}: {e}", dest.display()));
            continue;
        }

        let in_path = dir_is_in_path(parent, path_env);
        let unchanged = prev_target.as_deref() == Some(source);
        let export_cmd = format!("export PATH=\"{}:$PATH\"", parent.display());
        return Ok(json!({
            "installed": true,
            "updated": already_existed,
            "unchanged": unchanged,
            "symlink": dest,
            "target": source,
            "target_dir": parent,
            "tier": tier,
            "in_path": in_path,
            "path_hint": if in_path { Value::Null } else { json!(export_cmd) },
            "path_guidance": {
                "in_path": in_path,
                "action_required": !in_path,
                "directory": parent,
                "export_command": if in_path { Value::Null } else { json!(export_cmd) },
                "shell_profiles": if in_path {
                    json!([])
                } else {
                    json!(["~/.zshrc", "~/.bash_profile"])
                },
            }
        }));
    }

    Err(RpcError::new(
        ErrorCode::PermissionDenied,
        format!("unable to install CLI symlink ({})", attempts.join("; ")),
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn windows_engine_discovery_prioritizes_sibling_midisplayd_over_legacy_midisplay() {
        let tmp = tempfile::tempdir().unwrap();
        let sibling_dir = tmp.path().join("bin");
        let local_appdata = tmp.path().join("LocalAppData");
        let installed_dir = local_appdata.join("Programs").join("MiDisplay");
        fs::create_dir_all(&sibling_dir).unwrap();
        fs::create_dir_all(&installed_dir).unwrap();

        let cli_exe = sibling_dir.join("midisplay.exe");
        let sibling_new = sibling_dir.join("midisplayd.exe");
        fs::write(&cli_exe, b"cli").unwrap();
        fs::write(&sibling_new, b"new").unwrap();

        // Also test case where sibling CLI has distinct name (`midisplay-cli.exe`) alongside BOTH
        // `midisplayd.exe` and legacy `MiDisplay.exe`: `midisplayd.exe` MUST win!
        let found = resolve_windows_engine_exe_from(Some(&cli_exe), Some(&local_appdata)).unwrap();
        assert_eq!(
            found.file_name().and_then(|s| s.to_str()),
            Some("midisplayd.exe"),
            "sibling midisplayd.exe MUST take priority over legacy MiDisplay.exe"
        );
        assert_eq!(found, fs::canonicalize(&sibling_new).unwrap());

        let sibling_dir2 = tmp.path().join("bin_both");
        fs::create_dir_all(&sibling_dir2).unwrap();
        let alt_cli = sibling_dir2.join("midisplay-cli.exe");
        let both_new = sibling_dir2.join("midisplayd.exe");
        let both_legacy = sibling_dir2.join("MiDisplay.exe");
        fs::write(&alt_cli, b"cli").unwrap();
        fs::write(&both_new, b"new").unwrap();
        fs::write(&both_legacy, b"legacy").unwrap();
        let found_both =
            resolve_windows_engine_exe_from(Some(&alt_cli), Some(&local_appdata)).unwrap();
        assert_eq!(found_both, fs::canonicalize(&both_new).unwrap());
    }

    #[test]
    fn windows_engine_discovery_falls_back_to_legacy_midisplay_only_when_midisplayd_absent() {
        let tmp = tempfile::tempdir().unwrap();
        let sibling_dir = tmp.path().join("bin_legacy");
        let local_appdata = tmp.path().join("LocalAppData");
        fs::create_dir_all(&sibling_dir).unwrap();

        // 1. Sibling CLI with distinct name + legacy `MiDisplay.exe` (no `midisplayd.exe`) -> uses legacy sibling.
        let alt_cli = sibling_dir.join("midisplay-cli.exe");
        let sibling_legacy = sibling_dir.join("MiDisplay.exe");
        fs::write(&alt_cli, b"cli").unwrap();
        fs::write(&sibling_legacy, b"legacy").unwrap();
        let found = resolve_windows_engine_exe_from(Some(&alt_cli), Some(&local_appdata)).unwrap();
        assert_eq!(
            found.file_name().and_then(|s| s.to_str()),
            Some("MiDisplay.exe")
        );
        assert_eq!(found, fs::canonicalize(&sibling_legacy).unwrap());

        // 2. Case-insensitive NTFS/APFS self-spawn guard: `midisplay.exe` alone in its own directory
        //    MUST NOT falsely match itself as legacy `MiDisplay.exe`!
        let self_only_dir = tmp.path().join("bin_self_only");
        fs::create_dir_all(&self_only_dir).unwrap();
        let self_cli = self_only_dir.join("midisplay.exe");
        fs::write(&self_cli, b"cli").unwrap();
        assert_eq!(
            resolve_windows_engine_exe_from(Some(&self_cli), Some(&local_appdata)),
            None,
            "midisplay.exe MUST NOT match itself as legacy MiDisplay.exe on case-insensitive FS"
        );

        // 3. When `%LOCALAPPDATA%\Programs\MiDisplay` has legacy `MiDisplay.exe`, falls back there;
        //    once `midisplayd.exe` is present there, `midisplayd.exe` takes priority!
        let installed_dir = local_appdata.join("Programs").join("MiDisplay");
        fs::create_dir_all(&installed_dir).unwrap();
        let app_legacy = installed_dir.join("MiDisplay.exe");
        fs::write(&app_legacy, b"legacy").unwrap();
        let found_legacy =
            resolve_windows_engine_exe_from(Some(&self_cli), Some(&local_appdata)).unwrap();
        assert_eq!(found_legacy, app_legacy);

        let app_new = installed_dir.join("midisplayd.exe");
        fs::write(&app_new, b"new").unwrap();
        let found_new =
            resolve_windows_engine_exe_from(Some(&self_cli), Some(&local_appdata)).unwrap();
        assert_eq!(found_new, app_new);
    }

    #[test]
    fn launch_args_propagate_daemon_no_lan_bind_and_isolated_config_dir() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let opts = LaunchOptions {
            headless: true,
            no_lan_bind: true,
            wait_timeout: Duration::from_secs(2),
        };
        let args = build_engine_launch_args(&paths, &opts, false);
        assert_eq!(
            args,
            vec![
                "--daemon",
                "--no-lan-bind",
                "--config-dir",
                paths.config_dir.to_str().unwrap(),
            ]
        );

        // Also propagate --no-lan-bind via env flag even when opts.no_lan_bind is false.
        let opts_tray = LaunchOptions {
            headless: false,
            no_lan_bind: false,
            wait_timeout: Duration::from_secs(2),
        };
        let args2 = build_engine_launch_args(&paths, &opts_tray, true);
        assert_eq!(
            args2,
            vec![
                "--no-lan-bind",
                "--config-dir",
                paths.config_dir.to_str().unwrap(),
            ]
        );
    }

    #[test]
    fn macos_app_bundle_resolution_handles_symlinked_cli_and_env_override() {
        let tmp = tempfile::tempdir().unwrap();
        let apps = tmp.path().join("Applications");
        let bundle = apps.join("MiDisplay.app");
        let macos_dir = bundle.join("Contents").join("MacOS");
        fs::create_dir_all(&macos_dir).unwrap();
        let real_cli = macos_dir.join("midisplay-cli");
        fs::write(&real_cli, b"cli").unwrap();

        #[cfg(unix)]
        {
            use std::os::unix::fs::symlink;
            let link_dir = tmp.path().join("bin");
            fs::create_dir_all(&link_dir).unwrap();
            let link_cli = link_dir.join("midisplay");
            symlink(&real_cli, &link_cli).unwrap();

            let resolved = resolve_macos_app_bundle_from(
                None,
                Some(&link_cli),
                None,
                Path::new("/nonexistent-apps"),
            )
            .unwrap();
            assert_eq!(resolved, fs::canonicalize(&bundle).unwrap());
        }

        // MIDISPLAY_APP_BUNDLE override takes priority only for valid .app dirs,
        // and rejects raw Mach-O binaries inside Contents/MacOS/MiDisplay.
        let raw_engine = macos_dir.join("MiDisplay");
        fs::write(&raw_engine, b"engine").unwrap();
        let resolved_skip_binary =
            resolve_macos_app_bundle_from(Some(&raw_engine), None, None, &apps).unwrap();
        assert_eq!(resolved_skip_binary, bundle);
    }

    #[test]
    fn macos_autostart_fails_with_no_gui_session_exit_9_when_aqua_session_absent() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let opts = LaunchOptions {
            headless: true,
            no_lan_bind: true,
            wait_timeout: Duration::from_secs(1),
        };
        let args = build_engine_launch_args(&paths, &opts, false);
        let mut launch_called = false;

        let err = start_macos_engine_with(
            &paths,
            &paths.control_endpoint,
            &opts,
            &args,
            || false,
            || Some(PathBuf::from("/Applications/MiDisplay.app")),
            |_, _| {
                launch_called = true;
                Ok(())
            },
            |_, _| Ok(()),
        )
        .unwrap_err();

        assert!(!launch_called, "LaunchServices MUST NOT run without gui/<uid>");
        assert_eq!(err.error_code(), ErrorCode::NoGuiSession);
        assert_eq!(err.exit_code(), 9);
    }

    #[test]
    fn macos_autostart_launches_bundle_and_refuses_direct_engine_binary_spawn() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let opts = LaunchOptions {
            headless: true,
            no_lan_bind: true,
            wait_timeout: Duration::from_secs(1),
        };
        let args = build_engine_launch_args(&paths, &opts, false);

        // Refuses direct spawn even if resolver were misconfigured to return Contents/MacOS/MiDisplay.
        let direct_err = start_macos_engine_with(
            &paths,
            &paths.control_endpoint,
            &opts,
            &args,
            || true,
            || Some(PathBuf::from("/Applications/MiDisplay.app/Contents/MacOS/MiDisplay")),
            |_, _| panic!("must never invoke launch on raw Contents/MacOS/MiDisplay"),
            |_, _| Ok(()),
        )
        .unwrap_err();
        assert_eq!(direct_err.error_code(), ErrorCode::PermissionDenied);

        // Direct test-hook spawn ALSO refuses `*.app/Contents/MacOS/MiDisplay`.
        let hook_err = spawn_test_daemon(
            Path::new("/Applications/MiDisplay.app/Contents/MacOS/MiDisplay"),
            &args,
        )
        .unwrap_err();
        assert_eq!(hook_err.error_code(), ErrorCode::PermissionDenied);

        // Valid bundle launches cleanly via LaunchServices callback with isolated args.
        let mut seen_bundle: Option<PathBuf> = None;
        let mut seen_args: Vec<String> = Vec::new();
        let res = start_macos_engine_with(
            &paths,
            &paths.control_endpoint,
            &opts,
            &args,
            || true,
            || Some(PathBuf::from("/Applications/MiDisplay.app")),
            |bundle, a| {
                seen_bundle = Some(bundle.to_path_buf());
                seen_args = a.to_vec();
                Ok(())
            },
            |_, _| Ok(()),
        )
        .unwrap();

        assert_eq!(seen_bundle.as_deref(), Some(Path::new("/Applications/MiDisplay.app")));
        assert!(seen_args.contains(&"--daemon".to_owned()));
        assert!(seen_args.contains(&"--no-lan-bind".to_owned()));
        assert!(seen_args.contains(&"--config-dir".to_owned()));
        assert_eq!(res["started"], true);
        assert_eq!(res["launcher"], "launchctl_open");
        assert_eq!(res["isolated"], true);
    }

    #[cfg(unix)]
    #[test]
    fn install_cli_fallback_chain_usr_local_homebrew_and_user_local_bin() {
        use std::os::unix::fs::PermissionsExt;

        let tmp = tempfile::tempdir().unwrap();
        let bundle_cli = tmp
            .path()
            .join("MiDisplay.app")
            .join("Contents")
            .join("MacOS")
            .join("midisplay-cli");
        fs::create_dir_all(bundle_cli.parent().unwrap()).unwrap();
        fs::write(&bundle_cli, b"#!/bin/sh\necho ok\n").unwrap();
        let source = fs::canonicalize(&bundle_cli).unwrap();

        let usr_local = tmp.path().join("usr_local_bin");
        let homebrew = tmp.path().join("homebrew_bin");
        let user_local = tmp.path().join("home").join(".local").join("bin");
        fs::create_dir_all(&usr_local).unwrap();
        fs::create_dir_all(&homebrew).unwrap();

        // 1. Tier 1: writable `/usr/local/bin` wins first.
        let path_with_both = format!("{}:{}", usr_local.display(), homebrew.display());
        let r1 = install_cli_symlink_unix_with(
            &source,
            None,
            None,
            &usr_local,
            &homebrew,
            Some(&user_local),
            &path_with_both,
        )
        .unwrap();
        assert_eq!(r1["installed"], true);
        assert_eq!(r1["tier"], "usr_local_bin");
        assert_eq!(r1["in_path"], true);
        assert!(r1["path_hint"].is_null());
        assert_eq!(r1["path_guidance"]["action_required"], false);
        assert_eq!(fs::read_link(usr_local.join("midisplay")).unwrap(), source);

        // Lock Tier 1 read-only (`0o555`) to simulate unprivileged macOS `/usr/local/bin`.
        // Skip permission-denial fallback assertions only if running as root (uid 0 ignores 0o555).
        if ipc_os::current_uid() != 0 {
            fs::set_permissions(&usr_local, fs::Permissions::from_mode(0o555)).unwrap();

            // 2. Tier 2: `/opt/homebrew/bin` exists, is writable, AND is on PATH -> wins!
            let path_with_hb = format!("{}:/usr/bin", homebrew.display());
            let r2 = install_cli_symlink_unix_with(
                &source,
                None,
                None,
                &usr_local,
                &homebrew,
                Some(&user_local),
                &path_with_hb,
            )
            .unwrap();
            assert_eq!(r2["installed"], true);
            assert_eq!(r2["tier"], "homebrew_bin");
            assert_eq!(r2["in_path"], true);
            assert_eq!(fs::read_link(homebrew.join("midisplay")).unwrap(), source);

            // 3. Tier 2 SKIPPED when `/opt/homebrew/bin` is NOT on PATH -> falls back to Tier 3
            //    (`~/.local/bin`), creating the directory and emitting structured PATH guidance!
            let r3 = install_cli_symlink_unix_with(
                &source,
                None,
                None,
                &usr_local,
                &homebrew,
                Some(&user_local),
                "/usr/bin:/bin",
            )
            .unwrap();
            assert_eq!(r3["installed"], true);
            assert_eq!(r3["tier"], "user_local_bin");
            assert_eq!(r3["in_path"], false);
            assert_eq!(r3["path_guidance"]["action_required"], true);
            assert!(r3["path_hint"]
                .as_str()
                .unwrap()
                .contains(&user_local.display().to_string()));
            assert!(r3["path_guidance"]["export_command"]
                .as_str()
                .unwrap()
                .starts_with("export PATH="));
            assert_eq!(
                fs::read_link(user_local.join("midisplay")).unwrap(),
                source
            );

            // Restore writable permissions so tempfile cleanup succeeds cleanly.
            fs::set_permissions(&usr_local, fs::Permissions::from_mode(0o755)).unwrap();
        }
    }

    #[cfg(unix)]
    #[test]
    fn install_cli_target_dir_is_atomic_idempotent_and_replaces_dangling_symlink() {
        use std::os::unix::fs::symlink;

        let tmp = tempfile::tempdir().unwrap();
        let src = tmp.path().join("midisplay-cli");
        fs::write(&src, b"bin").unwrap();
        let source = fs::canonicalize(&src).unwrap();

        let target_dir = tmp.path().join("custom").join("bin");
        assert!(!target_dir.exists());

        // 1. Fresh install creates missing directory + symlink.
        let r1 = install_cli_symlink_unix_with(
            &source,
            Some(&target_dir),
            None,
            Path::new("/nonexistent"),
            Path::new("/nonexistent"),
            None,
            "/usr/bin",
        )
        .unwrap();
        assert_eq!(r1["installed"], true);
        assert_eq!(r1["updated"], false);
        assert_eq!(r1["unchanged"], false);
        assert_eq!(r1["tier"], "explicit_target_dir");
        assert_eq!(r1["in_path"], false);
        assert_eq!(fs::read_link(target_dir.join("midisplay")).unwrap(), source);

        // 2. Second identical install is idempotent (`updated: true, unchanged: true`).
        let r2 = install_cli_symlink_unix_with(
            &source,
            Some(&target_dir),
            None,
            Path::new("/nonexistent"),
            Path::new("/nonexistent"),
            None,
            &format!("{}:/usr/bin", target_dir.display()),
        )
        .unwrap();
        assert_eq!(r2["installed"], true);
        assert_eq!(r2["updated"], true);
        assert_eq!(r2["unchanged"], true);
        assert_eq!(r2["in_path"], true);
        assert!(r2["path_hint"].is_null());

        // 3. Stale/dangling symlink is atomically replaced.
        let link = target_dir.join("midisplay");
        fs::remove_file(&link).unwrap();
        symlink(Path::new("/nonexistent/stale/midisplay-cli"), &link).unwrap();
        assert!(!link.exists());
        assert!(fs::symlink_metadata(&link).is_ok());

        let r3 = install_cli_symlink_unix_with(
            &source,
            Some(&target_dir),
            None,
            Path::new("/nonexistent"),
            Path::new("/nonexistent"),
            None,
            "/usr/bin",
        )
        .unwrap();
        assert_eq!(r3["installed"], true);
        assert_eq!(r3["updated"], true);
        assert_eq!(r3["unchanged"], false);
        assert_eq!(fs::read_link(&link).unwrap(), source);
    }
}
