//! Safe engine auto-start and `daemon install-cli` helpers (§1.2, §5.3).
//!
//! CRITICAL macOS TCC invariant:
//! - Production macOS auto-start MUST NEVER `posix_spawn` `Contents/MacOS/MiDisplay`.
//! - Always verify an active console `gui/<uid>` session first (returning exit code 9
//!   `NO_GUI_SESSION` when absent) and launch via:
//!   `launchctl asuser <uid> /usr/bin/open -g -j -n -a <MiDisplay.app> --args --daemon ...`
//! - Hermetic tests using `MIDISPLAY_ENGINE_BIN` spawn the configured test daemon directly.

use midisplay_control::{ControlClient, ErrorCode, RpcError, StoragePaths};
use serde_json::{json, Value};
use std::env;
use std::path::{Path, PathBuf};
use std::thread;
use std::time::{Duration, Instant};

#[derive(Clone, Debug)]
pub struct LaunchOptions {
    pub headless: bool,
    pub no_lan_bind: bool,
    pub wait_timeout: Duration,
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
    let mut args: Vec<String> = Vec::new();
    if opts.headless {
        args.push("--daemon".to_owned());
    }
    if opts.no_lan_bind
        || env::var("MIDISPLAY_NO_LAN_BIND")
            .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
            .unwrap_or(false)
    {
        args.push("--no-lan-bind".to_owned());
    }
    if paths.isolated {
        args.push("--config-dir".to_owned());
        args.push(paths.config_dir.to_string_lossy().into_owned());
    }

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
        }));
    }

    #[cfg(target_os = "macos")]
    {
        // Verify active console gui/<uid> session BEFORE launching (exit code 9 if absent).
        if !midisplay_control::ipc_os::has_active_mac_gui_session() {
            return Err(RpcError::new(
                ErrorCode::NoGuiSession,
                "no active macOS gui/<uid> Aqua console session; cannot safely launch MiDisplay.app without corrupting TCC attribution",
            ));
        }

        let app_bundle = resolve_macos_app_bundle().ok_or_else(|| {
            RpcError::new(
                ErrorCode::EngineNotRunning,
                "could not locate MiDisplay.app (checked executable bundle, MIDISPLAY_APP_BUNDLE, /Applications/MiDisplay.app, ~/Applications/MiDisplay.app)",
            )
        })?;

        midisplay_control::ipc_os::launch_mac_app_via_launch_services(&app_bundle, &args).map_err(
            |e| {
                RpcError::new(
                    ErrorCode::EngineNotRunning,
                    format!("failed to launch {} via LaunchServices: {e}", app_bundle.display()),
                )
            },
        )?;

        wait_for_ipc_ready(endpoint, opts.wait_timeout)?;
        Ok(json!({
            "started": true,
            "launcher": "launchctl_open",
            "app_bundle": app_bundle,
            "endpoint": endpoint,
            "headless": opts.headless,
        }))
    }

    #[cfg(windows)]
    {
        let exe = resolve_windows_engine_exe().ok_or_else(|| {
            RpcError::new(
                ErrorCode::EngineNotRunning,
                "could not locate midisplayd.exe / MiDisplay.exe next to midisplay.exe or in %LOCALAPPDATA%\\Programs\\MiDisplay",
            )
        })?;
        let pid = midisplay_control::ipc_os::spawn_detached_windows_process(&exe, &args).map_err(
            |e| {
                RpcError::new(
                    ErrorCode::EngineNotRunning,
                    format!("failed to spawn detached {}: {e}", exe.display()),
                )
            },
        )?;
        wait_for_ipc_ready(endpoint, opts.wait_timeout)?;
        Ok(json!({
            "started": true,
            "launcher": "win32_breakaway_detached",
            "binary": exe,
            "pid": pid,
            "endpoint": endpoint,
            "headless": opts.headless,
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

fn spawn_test_daemon(bin: &Path, args: &[String]) -> Result<(), RpcError> {
    #[cfg(windows)]
    {
        midisplay_control::ipc_os::spawn_detached_windows_process(bin, args).map_err(|e| {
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
    if let Some(p) = env::var_os("MIDISPLAY_APP_BUNDLE").filter(|v| !v.is_empty()) {
        let pb = PathBuf::from(p);
        if pb.exists() {
            return Some(pb);
        }
    }
    if let Ok(exe) = env::current_exe() {
        // Check if running from `<Bundle>.app/Contents/MacOS/midisplay`
        if let Some(macos_dir) = exe.parent() {
            if macos_dir.file_name().and_then(|s| s.to_str()) == Some("MacOS") {
                if let Some(contents) = macos_dir.parent() {
                    if contents.file_name().and_then(|s| s.to_str()) == Some("Contents") {
                        if let Some(bundle) = contents.parent() {
                            if bundle.extension().and_then(|s| s.to_str()) == Some("app")
                                && bundle.exists()
                            {
                                return Some(bundle.to_path_buf());
                            }
                        }
                    }
                }
            }
        }
    }
    let sys_app = PathBuf::from("/Applications/MiDisplay.app");
    if sys_app.exists() {
        return Some(sys_app);
    }
    if let Some(home) = env::var_os("HOME") {
        let user_app = PathBuf::from(home).join("Applications").join("MiDisplay.app");
        if user_app.exists() {
            return Some(user_app);
        }
    }
    None
}

#[cfg(windows)]
fn resolve_windows_engine_exe() -> Option<PathBuf> {
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            for name in ["midisplayd.exe", "MiDisplay.exe"] {
                let cand = dir.join(name);
                if cand.exists() {
                    return Some(cand);
                }
            }
        }
    }
    if let Some(local) = env::var_os("LOCALAPPDATA") {
        let base = PathBuf::from(local).join("Programs").join("MiDisplay");
        for name in ["midisplayd.exe", "MiDisplay.exe"] {
            let cand = base.join(name);
            if cand.exists() {
                return Some(cand);
            }
        }
    }
    None
}

/// Implements `midisplay daemon install-cli` (§1.2.1):
/// On macOS tries `/usr/local/bin/midisplay` -> `/opt/homebrew/bin/midisplay` -> `~/.local/bin/midisplay`.
pub fn install_cli_symlink(explicit_target: Option<&Path>) -> Result<Value, RpcError> {
    let source = env::current_exe().map_err(|e| {
        RpcError::new(
            ErrorCode::InternalError,
            format!("could not resolve current midisplay executable: {e}"),
        )
    })?;

    #[cfg(unix)]
    {
        use std::os::unix::fs::symlink;

        let candidates: Vec<PathBuf> = if let Some(target) = explicit_target {
            vec![target.to_path_buf()]
        } else {
            let mut list = vec![PathBuf::from("/usr/local/bin/midisplay")];
            let hb = PathBuf::from("/opt/homebrew/bin");
            if hb.is_dir() {
                list.push(hb.join("midisplay"));
            }
            if let Some(home) = env::var_os("HOME") {
                list.push(PathBuf::from(home).join(".local").join("bin").join("midisplay"));
            }
            list
        };

        let mut last_err = String::new();
        for dest in candidates {
            let Some(parent) = dest.parent() else {
                continue;
            };
            if !parent.exists() && std::fs::create_dir_all(parent).is_err() {
                continue;
            }
            if dest.exists() || dest.symlink_metadata().is_ok() {
                if let Err(e) = std::fs::remove_file(&dest) {
                    last_err = format!("{}: {e}", dest.display());
                    continue;
                }
            }
            match symlink(&source, &dest) {
                Ok(()) => {
                    let path_env = env::var("PATH").unwrap_or_default();
                    let parent_str = parent.to_string_lossy();
                    let in_path = path_env.split(':').any(|p| p == parent_str);
                    return Ok(json!({
                        "installed": true,
                        "symlink": dest,
                        "target": source,
                        "in_path": in_path,
                        "path_hint": if in_path { Value::Null } else { json!(format!("export PATH=\"{}:$PATH\"", parent.display())) }
                    }));
                }
                Err(e) => {
                    last_err = format!("{}: {e}", dest.display());
                }
            }
        }
        Err(RpcError::new(
            ErrorCode::PermissionDenied,
            format!("unable to install CLI symlink ({last_err})"),
        ))
    }

    #[cfg(windows)]
    {
        let _ = explicit_target;
        let dir = source
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| source.clone());
        let path_env = env::var("PATH").unwrap_or_default();
        let dir_str = dir.to_string_lossy();
        let in_path = path_env
            .split(';')
            .any(|p| p.eq_ignore_ascii_case(&dir_str));
        Ok(json!({
            "installed": in_path,
            "binary": source,
            "directory": dir,
            "in_path": in_path,
            "path_hint": if in_path { Value::Null } else { json!(format!("Add '{}' to your User PATH environment variable", dir.display())) }
        }))
    }
}
