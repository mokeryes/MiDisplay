//! Isolated OS-level IPC, credentials, DPAPI/0600 secrets storage, advisory file locks,
//! parent-directory file watchers, and safe process launching.
//!
//! This is the ONLY module in `midisplay-control` permitted to use `unsafe`.
//! Every `unsafe` block carries an explicit `// SAFETY:` justification.

#![allow(unsafe_code)]

use std::fs;
use std::io::{self, Read, Write};
use std::path::Path;
use std::time::Duration;

/// Verified OS identity of an accepted local IPC peer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PeerIdentity {
    pub pid: u32,
    pub uid: Option<u32>,
}

/// Generates a 16-hex-char cryptographically random token for temp file uniqueness.
pub fn random_hex_suffix() -> String {
    let mut buf = [0u8; 8];
    let _ = getrandom::getrandom(&mut buf);
    let mut out = String::with_capacity(16);
    for b in buf {
        out.push_str(&format!("{b:02x}"));
    }
    out
}

/// Parses `/bin/launchctl print gui/<uid>` stdout to verify an active Aqua console session (§5.3).
///
/// Explicitly rejects non-Aqua session kinds (e.g., `Background`, `LoginWindow`, `StandardIO`)
/// so pure SSH / background domains without a graphical console session fail closed with
/// `NO_GUI_SESSION` (CLI exit code `9`).
pub fn parse_launchctl_gui_session_output(text: &str) -> bool {
    let mut saw_session_line = false;
    for line in text.lines() {
        let trimmed = line.trim();
        if let Some(rest) = trimmed.strip_prefix("session =") {
            saw_session_line = true;
            if rest.trim() == "Aqua" {
                return true;
            }
        }
    }
    if saw_session_line {
        return false;
    }
    text.contains("type = login") && text.contains("asid =")
}

/// Returns `true` if `path` points directly to a macOS `.app` bundle's main engine executable
/// (`*.app/Contents/MacOS/MiDisplay`, case-insensitive on APFS).
///
/// Direct `posix_spawn` of `MiDisplay.app/Contents/MacOS/MiDisplay` is strictly forbidden (§5.3)
/// because it inherits the calling terminal/SSH process's TCC responsibility attribution.
pub fn is_macos_app_bundle_engine_binary(path: &Path) -> bool {
    let Some(file_name) = path.file_name().and_then(|s| s.to_str()) else {
        return false;
    };
    if !file_name.eq_ignore_ascii_case("midisplay") {
        return false;
    }
    let Some(macos_dir) = path.parent() else {
        return false;
    };
    if macos_dir.file_name().and_then(|s| s.to_str()) != Some("MacOS") {
        return false;
    }
    let Some(contents_dir) = macos_dir.parent() else {
        return false;
    };
    if contents_dir.file_name().and_then(|s| s.to_str()) != Some("Contents") {
        return false;
    }
    contents_dir
        .parent()
        .and_then(|bundle| bundle.extension())
        .and_then(|ext| ext.to_str())
        .is_some_and(|ext| ext.eq_ignore_ascii_case("app"))
}

/// Builds the canonical `/bin/launchctl` argument vector for macOS LaunchServices auto-start (§5.3):
/// `launchctl asuser <uid> /usr/bin/open -g -j -n -a <app_bundle> [--args <extra_args...>]`
///
/// Always passes `-n` so isolated `--config-dir` launches spawn an independent engine instance
/// even when a production `MiDisplay.app` is already running.
pub fn build_mac_launch_services_args(
    uid: u32,
    app_bundle: &Path,
    extra_args: &[String],
) -> Vec<std::ffi::OsString> {
    let mut argv: Vec<std::ffi::OsString> = vec![
        "asuser".into(),
        uid.to_string().into(),
        "/usr/bin/open".into(),
        "-g".into(),
        "-j".into(),
        "-n".into(),
        "-a".into(),
        app_bundle.as_os_str().to_os_string(),
    ];
    if !extra_args.is_empty() {
        argv.push("--args".into());
        for arg in extra_args {
            argv.push(arg.into());
        }
    }
    argv
}

/// Atomically writes `bytes` to `target` using a same-directory temp file + `sync_all` + `rename`.
pub fn atomic_write_file(target: &Path, bytes: &[u8]) -> io::Result<()> {
    let parent = target.parent().ok_or_else(|| {
        io::Error::new(io::ErrorKind::InvalidInput, "target path has no parent dir")
    })?;
    fs::create_dir_all(parent)?;
    let name = target
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("file");
    let tmp_path = parent.join(format!(
        ".{name}.tmp.{}.{}",
        std::process::id(),
        random_hex_suffix()
    ));

    let write_res = (|| -> io::Result<()> {
        let mut f = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&tmp_path)?;
        f.write_all(bytes)?;
        f.sync_all()?;
        Ok(())
    })();

    if let Err(err) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }

    if let Err(err) = atomic_replace_path(&tmp_path, target) {
        let _ = fs::remove_file(&tmp_path);
        return Err(err);
    }
    Ok(())
}

// ============================================================================
// Unix (macOS / BSD / Linux) implementation
// ============================================================================

#[cfg(unix)]
mod imp {
    use super::*;
    use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt, PermissionsExt};
    use std::path::PathBuf;
    use std::os::unix::io::{AsRawFd, FromRawFd, OwnedFd, RawFd};
    use std::os::unix::net::{UnixListener, UnixStream};
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::Arc;

    pub fn current_uid() -> u32 {
        // SAFETY: `geteuid` is an async-signal-safe POSIX getter with no pointer arguments.
        unsafe { libc::geteuid() as u32 }
    }

    pub fn ensure_private_dir(path: &Path) -> io::Result<()> {
        if !path.exists() {
            let mut builder = fs::DirBuilder::new();
            builder.recursive(true).mode(0o700);
            builder.create(path)?;
        }
        fs::set_permissions(path, fs::Permissions::from_mode(0o700))?;
        Ok(())
    }

    pub fn atomic_replace_path(src: &Path, dst: &Path) -> io::Result<()> {
        fs::rename(src, dst)
    }

    /// Writes `secrets.json` with ZERO TOCTOU window:
    /// opens temp file via `O_CREAT | O_EXCL | O_WRONLY` at mode `0o600` before writing any byte,
    /// flushes via `sync_all`, then atomically renames over `path`.
    pub fn write_secrets_atomic(path: &Path, plaintext_json: &[u8]) -> io::Result<()> {
        let parent = path.parent().ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidInput, "secrets path has no parent dir")
        })?;
        fs::create_dir_all(parent)?;
        let tmp_path = parent.join(format!(
            ".secrets.json.tmp.{}.{}",
            std::process::id(),
            random_hex_suffix()
        ));

        let res = (|| -> io::Result<()> {
            let mut file = fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(&tmp_path)?;
            // Enforce 0o600 even under restrictive/unusual umask.
            file.set_permissions(fs::Permissions::from_mode(0o600))?;
            file.write_all(plaintext_json)?;
            file.sync_all()?;
            Ok(())
        })();

        if let Err(err) = res {
            let _ = fs::remove_file(&tmp_path);
            return Err(err);
        }
        if let Err(err) = fs::rename(&tmp_path, path) {
            let _ = fs::remove_file(&tmp_path);
            return Err(err);
        }
        Ok(())
    }

    pub fn read_secrets_bytes(path: &Path) -> io::Result<Vec<u8>> {
        fs::read(path)
    }

    pub fn read_file_with_id(path: &Path) -> io::Result<((u64, u64), Vec<u8>)> {
        let mut f = fs::File::open(path)?;
        let meta = f.metadata()?;
        let mut buf = Vec::new();
        f.read_to_end(&mut buf)?;
        Ok(((meta.dev(), meta.ino()), buf))
    }

    pub fn file_id_only(path: &Path) -> io::Result<(u64, u64)> {
        let meta = fs::metadata(path)?;
        Ok((meta.dev(), meta.ino()))
    }

    /// Verifies same-UID peer credentials on an accepted Unix domain socket.
    /// Uses `LOCAL_PEERCRED` + `LOCAL_PEERPID` on macOS/BSD (Darwin has no `SO_PEERCRED`).
    #[cfg(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd",
        target_os = "ios"
    ))]
    pub fn verify_peer_credentials(fd: RawFd) -> io::Result<PeerIdentity> {
        let mut cred: libc::xucred =
            // SAFETY: `xucred` is a POD C struct zero-initialized before kernel writes into it.
            unsafe { std::mem::zeroed() };
        let mut cred_len = std::mem::size_of::<libc::xucred>() as libc::socklen_t;
        // SAFETY: `fd` is a valid connected Unix domain socket descriptor; `cred` and `cred_len`
        // point to properly aligned stack storage matching `SOL_LOCAL`/`LOCAL_PEERCRED`.
        let rc = unsafe {
            libc::getsockopt(
                fd,
                libc::SOL_LOCAL,
                libc::LOCAL_PEERCRED,
                (&mut cred as *mut libc::xucred).cast::<libc::c_void>(),
                &mut cred_len,
            )
        };
        if rc != 0 {
            return Err(io::Error::last_os_error());
        }
        let my_uid = current_uid();
        if cred.cr_uid != my_uid {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!(
                    "IPC peer UID {} does not match engine UID {}",
                    cred.cr_uid, my_uid
                ),
            ));
        }

        let mut pid: libc::pid_t = 0;
        let mut pid_len = std::mem::size_of::<libc::pid_t>() as libc::socklen_t;
        // SAFETY: `pid` and `pid_len` point to valid writable stack memory for `LOCAL_PEERPID`.
        let pid_rc = unsafe {
            libc::getsockopt(
                fd,
                libc::SOL_LOCAL,
                libc::LOCAL_PEERPID,
                (&mut pid as *mut libc::pid_t).cast::<libc::c_void>(),
                &mut pid_len,
            )
        };
        let peer_pid = if pid_rc == 0 && pid > 0 {
            pid as u32
        } else {
            0
        };

        Ok(PeerIdentity {
            pid: peer_pid,
            uid: Some(cred.cr_uid),
        })
    }

    #[cfg(target_os = "linux")]
    pub fn verify_peer_credentials(fd: RawFd) -> io::Result<PeerIdentity> {
        let mut cred: libc::ucred =
            // SAFETY: `ucred` is a POD C struct zero-initialized prior to `getsockopt`.
            unsafe { std::mem::zeroed() };
        let mut cred_len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
        // SAFETY: `fd` is an open Unix domain socket; `cred` and `cred_len` are valid stack pointers.
        let rc = unsafe {
            libc::getsockopt(
                fd,
                libc::SOL_SOCKET,
                libc::SO_PEERCRED,
                (&mut cred as *mut libc::ucred).cast::<libc::c_void>(),
                &mut cred_len,
            )
        };
        if rc != 0 {
            return Err(io::Error::last_os_error());
        }
        let my_uid = current_uid();
        if cred.uid != my_uid {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!(
                    "IPC peer UID {} does not match engine UID {}",
                    cred.uid, my_uid
                ),
            ));
        }
        Ok(PeerIdentity {
            pid: cred.pid.max(0) as u32,
            uid: Some(cred.uid),
        })
    }

    /// Exclusive advisory file lock (`flock`) used for offline CLI `config.toml` updates.
    pub struct AdvisoryFileLock {
        _file: fs::File,
    }

    impl AdvisoryFileLock {
        pub fn acquire(lock_path: &Path) -> io::Result<Self> {
            if let Some(parent) = lock_path.parent() {
                fs::create_dir_all(parent)?;
            }
            let file = fs::OpenOptions::new()
                .read(true)
                .write(true)
                .create(true)
                .truncate(false)
                .mode(0o600)
                .open(lock_path)?;
            // SAFETY: `file.as_raw_fd()` is a live descriptor; `LOCK_EX` acquires an exclusive
            // advisory lock released automatically when the file descriptor closes.
            let rc = unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX) };
            if rc != 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(Self { _file: file })
        }
    }

    impl Drop for AdvisoryFileLock {
        fn drop(&mut self) {
            // SAFETY: `self._file` is still open until after `drop` finishes.
            let _ = unsafe { libc::flock(self._file.as_raw_fd(), libc::LOCK_UN) };
        }
    }

    /// Unix domain socket listener with `0600` permissions, `SUN_LEN < 104B` guard,
    /// stale socket cleanup, and `LOCAL_PEERCRED` verification on accept.
    pub struct IpcListener {
        listener: UnixListener,
        path: PathBuf,
    }

    impl IpcListener {
        pub fn bind(endpoint: &str) -> io::Result<Self> {
            if endpoint.len() >= 104 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!(
                        "Unix domain socket path exceeds macOS SUN_LEN (104B): len={} ({endpoint})",
                        endpoint.len()
                    ),
                ));
            }
            let path = PathBuf::from(endpoint);
            if let Some(parent) = path.parent() {
                if parent.starts_with("/tmp/midisplay-") {
                    ensure_private_dir(parent)?;
                } else {
                    fs::create_dir_all(parent)?;
                }
            }

            if path.exists() {
                // Probe whether another active engine owns this socket.
                match UnixStream::connect(&path) {
                    Ok(_) => {
                        return Err(io::Error::new(
                            io::ErrorKind::AddrInUse,
                            format!("IPC endpoint already active: {endpoint}"),
                        ));
                    }
                    Err(_) => {
                        let _ = fs::remove_file(&path);
                    }
                }
            }

            let listener = UnixListener::bind(&path)?;
            fs::set_permissions(&path, fs::Permissions::from_mode(0o600))?;
            listener.set_nonblocking(true)?;
            Ok(Self { listener, path })
        }

        pub fn accept_nonblocking(&self) -> io::Result<Option<(IpcStream, PeerIdentity)>> {
            match self.listener.accept() {
                Ok((stream, _addr)) => {
                    stream.set_nonblocking(false)?;
                    let peer = verify_peer_credentials(stream.as_raw_fd())?;
                    Ok(Some((IpcStream { inner: stream }, peer)))
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => Ok(None),
                Err(e) => Err(e),
            }
        }

        pub fn endpoint(&self) -> String {
            self.path.to_string_lossy().into_owned()
        }
    }

    impl Drop for IpcListener {
        fn drop(&mut self) {
            let _ = fs::remove_file(&self.path);
        }
    }

    /// Connected bidirectional local IPC stream (UnixStream wrapper).
    pub struct IpcStream {
        inner: UnixStream,
    }

    impl IpcStream {
        pub fn connect(endpoint: &str, timeout: Duration) -> io::Result<Self> {
            let stream = UnixStream::connect(endpoint)?;
            stream.set_read_timeout(Some(timeout))?;
            stream.set_write_timeout(Some(timeout))?;
            Ok(Self { inner: stream })
        }

        pub fn set_read_timeout(&self, timeout: Option<Duration>) -> io::Result<()> {
            self.inner.set_read_timeout(timeout)
        }

        pub fn set_write_timeout(&self, timeout: Option<Duration>) -> io::Result<()> {
            self.inner.set_write_timeout(timeout)
        }

        pub fn try_clone(&self) -> io::Result<Self> {
            Ok(Self {
                inner: self.inner.try_clone()?,
            })
        }

        pub fn shutdown_both(&self) {
            let _ = self.inner.shutdown(std::net::Shutdown::Both);
        }
    }

    impl Read for IpcStream {
        fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
            self.inner.read(buf)
        }
    }

    impl Write for IpcStream {
        fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
            self.inner.write(buf)
        }

        fn flush(&mut self) -> io::Result<()> {
            self.inner.flush()
        }
    }

    /// Parent directory watcher detecting atomic `rename` swaps of `config.toml`.
    /// Uses native `kqueue` (`EVFILT_VNODE` on parent dir + `EVFILT_USER` shutdown) on macOS/BSD.
    #[cfg(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    ))]
    pub struct ParentDirWatcher {
        kq: OwnedFd,
        _dir_fd: OwnedFd,
        stopped: Arc<AtomicBool>,
    }

    #[cfg(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    ))]
    impl ParentDirWatcher {
        const USER_WAKE_IDENT: usize = 0x4D44_574B;

        pub fn new(dir: &Path) -> io::Result<Self> {
            fs::create_dir_all(dir)?;
            let c_path = std::ffi::CString::new(dir.as_os_str().as_encoded_bytes())
                .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "NUL in dir path"))?;

            // SAFETY: `c_path` is NUL-terminated; `O_EVTONLY` opens directory exclusively for kqueue events.
            let dir_raw = unsafe { libc::open(c_path.as_ptr(), libc::O_EVTONLY) };
            if dir_raw < 0 {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: `dir_raw >= 0` is a newly opened descriptor owned exclusively here.
            let dir_fd = unsafe { OwnedFd::from_raw_fd(dir_raw) };

            // SAFETY: `kqueue()` creates a new kqueue fd with no preconditions.
            let kq_raw = unsafe { libc::kqueue() };
            if kq_raw < 0 {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: `kq_raw >= 0` is a newly opened kqueue descriptor owned exclusively here.
            let kq = unsafe { OwnedFd::from_raw_fd(kq_raw) };

            let changes = [
                libc::kevent {
                    ident: dir_fd.as_raw_fd() as usize,
                    filter: libc::EVFILT_VNODE,
                    flags: libc::EV_ADD | libc::EV_CLEAR,
                    fflags: libc::NOTE_WRITE
                        | libc::NOTE_RENAME
                        | libc::NOTE_ATTRIB
                        | libc::NOTE_LINK
                        | libc::NOTE_DELETE,
                    data: 0,
                    udata: std::ptr::null_mut(),
                },
                libc::kevent {
                    ident: Self::USER_WAKE_IDENT,
                    filter: libc::EVFILT_USER,
                    flags: libc::EV_ADD | libc::EV_CLEAR,
                    fflags: 0,
                    data: 0,
                    udata: std::ptr::null_mut(),
                },
            ];

            // SAFETY: `kq` is a live kqueue fd; `changes` has length 2.
            let rc = unsafe {
                libc::kevent(
                    kq.as_raw_fd(),
                    changes.as_ptr(),
                    changes.len() as i32,
                    std::ptr::null_mut(),
                    0,
                    std::ptr::null(),
                )
            };
            if rc < 0 {
                return Err(io::Error::last_os_error());
            }

            Ok(Self {
                kq,
                _dir_fd: dir_fd,
                stopped: Arc::new(AtomicBool::new(false)),
            })
        }

        pub fn is_stopped(&self) -> bool {
            self.stopped.load(Ordering::Acquire)
        }

        pub fn stop_handle(&self) -> WatcherStopHandle {
            WatcherStopHandle {
                kq_fd: self.kq.as_raw_fd(),
                stopped: Arc::clone(&self.stopped),
            }
        }

        /// Blocks until a directory change occurs, `timeout` elapses, or `stop()` is signaled.
        /// Returns `Ok(true)` when a filesystem event fired, `Ok(false)` on timeout/stop.
        pub fn wait_event(&self, timeout: Duration) -> io::Result<bool> {
            if self.stopped.load(Ordering::Acquire) {
                return Ok(false);
            }
            let ts = libc::timespec {
                tv_sec: timeout.as_secs() as libc::time_t,
                tv_nsec: timeout.subsec_nanos() as libc::c_long,
            };
            let mut ev: libc::kevent =
                // SAFETY: `kevent` is POD zero-initializable.
                unsafe { std::mem::zeroed() };
            // SAFETY: `self.kq` is a live kqueue fd; `ev` and `ts` are valid stack pointers.
            let n = unsafe {
                libc::kevent(
                    self.kq.as_raw_fd(),
                    std::ptr::null(),
                    0,
                    &mut ev,
                    1,
                    &ts,
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    return Ok(false);
                }
                return Err(err);
            }
            if n == 0 || self.stopped.load(Ordering::Acquire) {
                return Ok(false);
            }
            Ok(ev.filter == libc::EVFILT_VNODE)
        }
    }

    #[cfg(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    ))]
    #[derive(Clone)]
    pub struct WatcherStopHandle {
        kq_fd: RawFd,
        stopped: Arc<AtomicBool>,
    }

    #[cfg(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    ))]
    impl WatcherStopHandle {
        pub fn signal(&self) {
            if self.stopped.swap(true, Ordering::AcqRel) {
                return;
            }
            let wake = libc::kevent {
                ident: ParentDirWatcher::USER_WAKE_IDENT,
                filter: libc::EVFILT_USER,
                flags: 0,
                fflags: libc::NOTE_TRIGGER,
                data: 0,
                udata: std::ptr::null_mut(),
            };
            // SAFETY: Best-effort trigger of `EVFILT_USER` on active watcher kqueue before join.
            let _ = unsafe {
                libc::kevent(
                    self.kq_fd,
                    &wake,
                    1,
                    std::ptr::null_mut(),
                    0,
                    std::ptr::null(),
                )
            };
        }
    }

    #[cfg(not(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    )))]
    pub struct ParentDirWatcher {
        stopped: Arc<AtomicBool>,
    }

    #[cfg(not(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    )))]
    impl ParentDirWatcher {
        pub fn new(dir: &Path) -> io::Result<Self> {
            fs::create_dir_all(dir)?;
            Ok(Self {
                stopped: Arc::new(AtomicBool::new(false)),
            })
        }

        pub fn is_stopped(&self) -> bool {
            self.stopped.load(Ordering::Acquire)
        }

        pub fn stop_handle(&self) -> WatcherStopHandle {
            WatcherStopHandle {
                stopped: Arc::clone(&self.stopped),
            }
        }

        pub fn wait_event(&self, timeout: Duration) -> io::Result<bool> {
            std::thread::sleep(timeout.min(Duration::from_millis(200)));
            Ok(!self.stopped.load(Ordering::Acquire))
        }
    }

    #[cfg(not(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    )))]
    #[derive(Clone)]
    pub struct WatcherStopHandle {
        stopped: Arc<AtomicBool>,
    }

    #[cfg(not(any(
        target_os = "macos",
        target_os = "freebsd",
        target_os = "openbsd",
        target_os = "netbsd"
    )))]
    impl WatcherStopHandle {
        pub fn signal(&self) {
            self.stopped.store(true, Ordering::Release);
        }
    }

    /// Detects whether macOS currently has an active console `gui/<uid>` Aqua session (§5.3).
    #[cfg(target_os = "macos")]
    pub fn has_active_mac_gui_session() -> bool {
        let uid = current_uid();
        let domain = format!("gui/{uid}");
        let output = std::process::Command::new("/bin/launchctl")
            .args(["print", &domain])
            .stdout(std::process::Stdio::piped())
            .stderr(std::process::Stdio::null())
            .output();
        match output {
            Ok(out) if out.status.success() => {
                let text = String::from_utf8_lossy(&out.stdout);
                parse_launchctl_gui_session_output(&text)
            }
            _ => false,
        }
    }

    /// Launches `MiDisplay.app` via LaunchServices inside `gui/<uid>` (§5.3):
    /// `launchctl asuser <uid> /usr/bin/open -g -j -n -a <app_bundle> [--args ...]`
    /// NEVER `posix_spawn`s `Contents/MacOS/MiDisplay` directly (preserves macOS TCC attribution).
    #[cfg(target_os = "macos")]
    pub fn launch_mac_app_via_launch_services(
        app_bundle: &Path,
        extra_args: &[String],
    ) -> io::Result<()> {
        if is_macos_app_bundle_engine_binary(app_bundle) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!(
                    "refusing to directly spawn '{}'; pass the enclosing .app bundle to LaunchServices",
                    app_bundle.display()
                ),
            ));
        }
        let is_app_bundle = app_bundle.is_dir()
            && app_bundle
                .extension()
                .and_then(|s| s.to_str())
                .is_some_and(|e| e.eq_ignore_ascii_case("app"));
        if !is_app_bundle {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!(
                    "LaunchServices target '{}' is not an existing .app bundle directory",
                    app_bundle.display()
                ),
            ));
        }

        let argv = build_mac_launch_services_args(current_uid(), app_bundle, extra_args);
        let output = std::process::Command::new("/bin/launchctl")
            .args(&argv)
            .stdin(std::process::Stdio::null())
            .stdout(std::process::Stdio::null())
            .stderr(std::process::Stdio::piped())
            .output()?;
        if !output.status.success() {
            let stderr_msg = String::from_utf8_lossy(&output.stderr).trim().to_owned();
            let detail = if stderr_msg.is_empty() {
                format!("launchctl open failed with status {}", output.status)
            } else {
                format!(
                    "launchctl open failed with status {}: {stderr_msg}",
                    output.status
                )
            };
            return Err(io::Error::other(detail));
        }
        Ok(())
    }
}

// ============================================================================
// Windows implementation (Named Pipe + SID DACL + DPAPI + LockFileEx + RDW)
// ============================================================================

#[cfg(windows)]
mod imp {
    use super::*;
    use base64::Engine as _;
    use std::ffi::OsStr;
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::{AsRawHandle, RawHandle};
    use std::os::windows::process::CommandExt;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::Arc;
    use windows_sys::Win32::Foundation::{
        CloseHandle, GetLastError, LocalFree, ERROR_BROKEN_PIPE, ERROR_IO_PENDING,
        ERROR_PIPE_BUSY, ERROR_PIPE_CONNECTED, GENERIC_READ, GENERIC_WRITE, HANDLE,
        INVALID_HANDLE_VALUE, WAIT_OBJECT_0, WAIT_TIMEOUT,
    };
    use windows_sys::Win32::Security::Authorization::{
        ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
        SDDL_REVISION_1,
    };
    use windows_sys::Win32::Security::Cryptography::{
        CryptProtectData, CryptUnprotectData, CRYPTPROTECT_UI_FORBIDDEN, CRYPT_INTEGER_BLOB,
    };
    use windows_sys::Win32::Security::{
        GetTokenInformation, TokenUser, SECURITY_ATTRIBUTES, SECURITY_DESCRIPTOR, TOKEN_QUERY,
        TOKEN_USER,
    };
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FlushFileBuffers, GetFileInformationByHandle, LockFileEx, MoveFileExW,
        ReadDirectoryChangesW, ReadFile, UnlockFileEx, WriteFile, BY_HANDLE_FILE_INFORMATION,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, FILE_FLAG_BACKUP_SEMANTICS, FILE_FLAG_OVERLAPPED,
        FILE_LIST_DIRECTORY, FILE_NOTIFY_CHANGE_FILE_NAME, FILE_NOTIFY_CHANGE_LAST_WRITE,
        FILE_NOTIFY_CHANGE_SIZE, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE,
        LOCKFILE_EXCLUSIVE_LOCK, MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH, OPEN_EXISTING,
        PIPE_ACCESS_DUPLEX,
    };
    use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
    use windows_sys::Win32::System::Pipes::{
        ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, GetNamedPipeClientProcessId,
        WaitNamedPipeW, PIPE_READMODE_BYTE, PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE,
        PIPE_UNLIMITED_INSTANCES, PIPE_WAIT,
    };
    use windows_sys::Win32::System::Threading::{
        CreateEventW, GetCurrentProcess, OpenProcessToken, SetEvent, WaitForMultipleObjects,
        CREATE_BREAKAWAY_FROM_JOB, DETACHED_PROCESS, INFINITE,
    };

    fn to_wide_null(s: &OsStr) -> Vec<u16> {
        s.encode_wide().chain(std::iter::once(0)).collect()
    }

    fn str_to_wide_null(s: &str) -> Vec<u16> {
        s.encode_utf16().chain(std::iter::once(0)).collect()
    }

    /// Queries the current Windows user's SID string (e.g. `S-1-5-21-...`).
    pub fn current_user_sid_string() -> io::Result<String> {
        let mut token: HANDLE = 0;
        // SAFETY: `GetCurrentProcess()` returns a pseudo-handle; `token` receives our process token.
        let ok = unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }

        let mut needed: u32 = 0;
        // SAFETY: First call queries required buffer size for `TokenUser`.
        unsafe {
            GetTokenInformation(token, TokenUser, std::ptr::null_mut(), 0, &mut needed);
        }
        if needed == 0 {
            // SAFETY: Close owned token handle.
            unsafe { CloseHandle(token) };
            return Err(io::Error::last_os_error());
        }

        let mut buf = vec![0u8; needed as usize];
        // SAFETY: `buf` has size `needed` as reported by `GetTokenInformation`.
        let ok2 = unsafe {
            GetTokenInformation(
                token,
                TokenUser,
                buf.as_mut_ptr().cast(),
                needed,
                &mut needed,
            )
        };
        // SAFETY: Close owned token handle before inspecting buffer.
        unsafe { CloseHandle(token) };
        if ok2 == 0 {
            return Err(io::Error::last_os_error());
        }

        // SAFETY: `buf` contains a kernel-populated `TOKEN_USER` structure.
        let user = unsafe { &*(buf.as_ptr().cast::<TOKEN_USER>()) };
        let mut sid_wptr: *mut u16 = std::ptr::null_mut();
        // SAFETY: `user.User.Sid` is valid for lifetime of `buf`; `sid_wptr` is freed via `LocalFree`.
        let ok3 = unsafe { ConvertSidToStringSidW(user.User.Sid, &mut sid_wptr) };
        if ok3 == 0 || sid_wptr.is_null() {
            return Err(io::Error::last_os_error());
        }

        // SAFETY: `sid_wptr` is a NUL-terminated UTF-16 string allocated by `ConvertSidToStringSidW`.
        let sid_str = unsafe {
            let mut len = 0usize;
            while *sid_wptr.add(len) != 0 {
                len += 1;
            }
            let slice = std::slice::from_raw_parts(sid_wptr, len);
            let s = String::from_utf16_lossy(slice);
            LocalFree(sid_wptr.cast());
            s
        };
        Ok(sid_str)
    }

    struct ProtectedDacl {
        sd: *mut SECURITY_DESCRIPTOR,
    }

    impl ProtectedDacl {
        /// Builds a protected DACL granting full access ONLY to Current User SID and Local SYSTEM,
        /// blocking inherited permissions (`D:P(A;;FA;;;<SID>)(A;;FA;;;SY)`).
        fn for_current_user() -> io::Result<Self> {
            let sid = current_user_sid_string()?;
            let sddl = format!("D:P(A;;FA;;;{sid})(A;;FA;;;SY)");
            let wide = str_to_wide_null(&sddl);
            let mut sd: *mut std::ffi::c_void = std::ptr::null_mut();
            // SAFETY: `wide` is NUL-terminated SDDL; `sd` is allocated by Win32 and freed in `Drop`.
            let ok = unsafe {
                ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    wide.as_ptr(),
                    SDDL_REVISION_1,
                    &mut sd,
                    std::ptr::null_mut(),
                )
            };
            if ok == 0 || sd.is_null() {
                return Err(io::Error::last_os_error());
            }
            Ok(Self {
                sd: sd.cast::<SECURITY_DESCRIPTOR>(),
            })
        }

        fn security_attributes(&self) -> SECURITY_ATTRIBUTES {
            SECURITY_ATTRIBUTES {
                nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
                lpSecurityDescriptor: self.sd.cast(),
                bInheritHandle: 0,
            }
        }
    }

    impl Drop for ProtectedDacl {
        fn drop(&mut self) {
            if !self.sd.is_null() {
                // SAFETY: `self.sd` was allocated by `ConvertStringSecurityDescriptorToSecurityDescriptorW`.
                unsafe {
                    LocalFree(self.sd.cast());
                }
            }
        }
    }

    pub fn atomic_replace_path(src: &Path, dst: &Path) -> io::Result<()> {
        let src_w = to_wide_null(src.as_os_str());
        let dst_w = to_wide_null(dst.as_os_str());
        // SAFETY: Both paths are NUL-terminated UTF-16 strings.
        let ok = unsafe {
            MoveFileExW(
                src_w.as_ptr(),
                dst_w.as_ptr(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
            )
        };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    /// Encrypts `plaintext_json` via Windows DPAPI (`CryptProtectData` with `CRYPTPROTECT_UI_FORBIDDEN`)
    /// and writes atomically using a protected user-SID + SYSTEM DACL (`D:P(A;;FA;;;<SID>)(A;;FA;;;SY)`).
    pub fn write_secrets_atomic(path: &Path, plaintext_json: &[u8]) -> io::Result<()> {
        let parent = path.parent().ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidInput, "secrets path has no parent dir")
        })?;
        fs::create_dir_all(parent)?;

        let in_blob = CRYPT_INTEGER_BLOB {
            cbData: u32::try_from(plaintext_json.len())
                .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "secrets too large"))?,
            pbData: plaintext_json.as_ptr() as *mut u8,
        };
        let mut out_blob = CRYPT_INTEGER_BLOB {
            cbData: 0,
            pbData: std::ptr::null_mut(),
        };
        // SAFETY: `in_blob` points to valid `plaintext_json` bytes; `out_blob.pbData` is freed via `LocalFree`.
        let ok = unsafe {
            CryptProtectData(
                &in_blob,
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                std::ptr::null(),
                CRYPTPROTECT_UI_FORBIDDEN,
                &mut out_blob,
            )
        };
        if ok == 0 || out_blob.pbData.is_null() {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: `out_blob.pbData` has `out_blob.cbData` valid bytes allocated by `CryptProtectData`.
        let ciphertext = unsafe {
            let slice = std::slice::from_raw_parts(out_blob.pbData, out_blob.cbData as usize);
            let vec = slice.to_vec();
            LocalFree(out_blob.pbData.cast());
            vec
        };

        let envelope = serde_json::json!({
            "schema_version": 1,
            "encoding": "dpapi-v1",
            "ciphertext_b64": base64::engine::general_purpose::STANDARD.encode(&ciphertext),
        });
        let encoded_bytes = serde_json::to_vec_pretty(&envelope).map_err(io::Error::other)?;

        let dacl = ProtectedDacl::for_current_user()?;
        let sa = dacl.security_attributes();
        let tmp_path = parent.join(format!(
            ".secrets.json.tmp.{}.{}",
            std::process::id(),
            random_hex_suffix()
        ));
        let tmp_w = to_wide_null(tmp_path.as_os_str());
        // SAFETY: `tmp_w` is NUL-terminated; `sa` carries our live protected DACL.
        let handle = unsafe {
            CreateFileW(
                tmp_w.as_ptr(),
                GENERIC_WRITE,
                0,
                &sa,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL,
                0,
            )
        };
        if handle == INVALID_HANDLE_VALUE {
            return Err(io::Error::last_os_error());
        }

        let write_res = (|| -> io::Result<()> {
            let mut written = 0u32;
            let mut total = 0usize;
            while total < encoded_bytes.len() {
                let chunk = &encoded_bytes[total..];
                // SAFETY: `handle` is open writable; `chunk` is valid for its length.
                let wok = unsafe {
                    WriteFile(
                        handle,
                        chunk.as_ptr(),
                        chunk.len().min(u32::MAX as usize) as u32,
                        &mut written,
                        std::ptr::null_mut(),
                    )
                };
                if wok == 0 {
                    return Err(io::Error::last_os_error());
                }
                total += written as usize;
            }
            // SAFETY: Flush buffers before closing and atomically replacing target.
            if unsafe { FlushFileBuffers(handle) } == 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(())
        })();

        // SAFETY: Always close handle before moving or deleting temp file.
        unsafe { CloseHandle(handle) };
        if let Err(err) = write_res {
            let _ = fs::remove_file(&tmp_path);
            return Err(err);
        }
        if let Err(err) = atomic_replace_path(&tmp_path, path) {
            let _ = fs::remove_file(&tmp_path);
            return Err(err);
        }
        Ok(())
    }

    pub fn read_secrets_bytes(path: &Path) -> io::Result<Vec<u8>> {
        let raw = fs::read(path)?;
        if let Ok(val) = serde_json::from_slice::<serde_json::Value>(&raw) {
            if val.get("encoding").and_then(|v| v.as_str()) == Some("dpapi-v1") {
                let b64 = val
                    .get("ciphertext_b64")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| {
                        io::Error::new(io::ErrorKind::InvalidData, "missing ciphertext_b64")
                    })?;
                let cipher = base64::engine::general_purpose::STANDARD
                    .decode(b64)
                    .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e))?;
                let in_blob = CRYPT_INTEGER_BLOB {
                    cbData: u32::try_from(cipher.len()).map_err(|_| {
                        io::Error::new(io::ErrorKind::InvalidData, "ciphertext too large")
                    })?,
                    pbData: cipher.as_ptr() as *mut u8,
                };
                let mut out_blob = CRYPT_INTEGER_BLOB {
                    cbData: 0,
                    pbData: std::ptr::null_mut(),
                };
                // SAFETY: `in_blob` points to decoded DPAPI bytes; `out_blob.pbData` is freed via `LocalFree`.
                let ok = unsafe {
                    CryptUnprotectData(
                        &in_blob,
                        std::ptr::null_mut(),
                        std::ptr::null(),
                        std::ptr::null(),
                        std::ptr::null(),
                        CRYPTPROTECT_UI_FORBIDDEN,
                        &mut out_blob,
                    )
                };
                if ok == 0 || out_blob.pbData.is_null() {
                    return Err(io::Error::last_os_error());
                }
                // SAFETY: `out_blob.pbData` is valid for `out_blob.cbData` bytes; zeroize before freeing.
                let plain = unsafe {
                    let slice =
                        std::slice::from_raw_parts_mut(out_blob.pbData, out_blob.cbData as usize);
                    let vec = slice.to_vec();
                    for b in slice.iter_mut() {
                        std::ptr::write_volatile(b, 0);
                    }
                    LocalFree(out_blob.pbData.cast());
                    vec
                };
                return Ok(plain);
            }
        }
        Ok(raw)
    }

    pub fn read_file_with_id(path: &Path) -> io::Result<((u64, u64), Vec<u8>)> {
        let mut f = fs::File::open(path)?;
        let id = file_id_from_handle(f.as_raw_handle())?;
        let mut buf = Vec::new();
        f.read_to_end(&mut buf)?;
        Ok((id, buf))
    }

    pub fn file_id_only(path: &Path) -> io::Result<(u64, u64)> {
        let f = fs::File::open(path)?;
        file_id_from_handle(f.as_raw_handle())
    }

    fn file_id_from_handle(handle: RawHandle) -> io::Result<(u64, u64)> {
        let mut info: BY_HANDLE_FILE_INFORMATION =
            // SAFETY: POD Win32 struct zero-initialized prior to kernel fill.
            unsafe { std::mem::zeroed() };
        // SAFETY: `handle` is an open Win32 file handle.
        let ok = unsafe { GetFileInformationByHandle(handle as HANDLE, &mut info) };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        let idx = ((info.nFileIndexHigh as u64) << 32) | (info.nFileIndexLow as u64);
        Ok((info.dwVolumeSerialNumber as u64, idx))
    }

    pub struct AdvisoryFileLock {
        file: fs::File,
    }

    impl AdvisoryFileLock {
        pub fn acquire(lock_path: &Path) -> io::Result<Self> {
            if let Some(parent) = lock_path.parent() {
                fs::create_dir_all(parent)?;
            }
            let file = fs::OpenOptions::new()
                .read(true)
                .write(true)
                .create(true)
                .truncate(false)
                .open(lock_path)?;
            let mut ov: OVERLAPPED =
                // SAFETY: `OVERLAPPED` is zero-initializable POD.
                unsafe { std::mem::zeroed() };
            // SAFETY: Acquires blocking exclusive byte-range lock on `file`.
            let ok = unsafe {
                LockFileEx(
                    file.as_raw_handle() as HANDLE,
                    LOCKFILE_EXCLUSIVE_LOCK,
                    0,
                    u32::MAX,
                    u32::MAX,
                    &mut ov,
                )
            };
            if ok == 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(Self { file })
        }
    }

    impl Drop for AdvisoryFileLock {
        fn drop(&mut self) {
            let mut ov: OVERLAPPED =
                // SAFETY: `OVERLAPPED` is zero-initializable POD.
                unsafe { std::mem::zeroed() };
            // SAFETY: Unlocks byte range previously locked on `self.file`.
            let _ = unsafe {
                UnlockFileEx(
                    self.file.as_raw_handle() as HANDLE,
                    0,
                    u32::MAX,
                    u32::MAX,
                    &mut ov,
                )
            };
        }
    }

    /// Windows Named Pipe listener enforcing `PIPE_REJECT_REMOTE_CLIENTS`, protected user-SID
    /// DACL, and client PID inspection via `GetNamedPipeClientProcessId`.
    pub struct IpcListener {
        endpoint: String,
        wide_name: Vec<u16>,
        pending_pipe: std::sync::Mutex<Option<PendingPipe>>,
    }

    struct PendingPipe {
        pipe: HANDLE,
        event: HANDLE,
        overlapped: Box<OVERLAPPED>,
    }

    // SAFETY: Win32 `HANDLE` values are process-wide kernel handles synchronized via `Mutex`.
    unsafe impl Send for PendingPipe {}
    // SAFETY: Access is serialized by `IpcListener::pending_pipe`.
    unsafe impl Sync for PendingPipe {}

    impl PendingPipe {
        fn disarm_handles(&mut self) -> (HANDLE, HANDLE) {
            let pipe = std::mem::replace(&mut self.pipe, 0);
            let event = std::mem::replace(&mut self.event, 0);
            (pipe, event)
        }
    }

    impl Drop for PendingPipe {
        fn drop(&mut self) {
            if self.pipe != 0 {
                // SAFETY: Cancel pending overlapped accept and close owned pipe handle.
                unsafe {
                    CancelIoEx(self.pipe, self.overlapped.as_mut());
                    DisconnectNamedPipe(self.pipe);
                    CloseHandle(self.pipe);
                }
            }
            if self.event != 0 {
                // SAFETY: Close owned event handle.
                unsafe {
                    CloseHandle(self.event);
                }
            }
        }
    }

    impl IpcListener {
        pub fn bind(endpoint: &str) -> io::Result<Self> {
            let wide_name = str_to_wide_null(endpoint);
            let pending = Self::create_pending_instance(&wide_name)?;
            Ok(Self {
                endpoint: endpoint.to_owned(),
                wide_name,
                pending_pipe: std::sync::Mutex::new(Some(pending)),
            })
        }

        fn create_pending_instance(wide_name: &[u16]) -> io::Result<PendingPipe> {
            let dacl = ProtectedDacl::for_current_user()?;
            let sa = dacl.security_attributes();
            // SAFETY: Creates a duplex byte-mode Named Pipe rejecting remote SMB clients with user-SID DACL.
            let pipe = unsafe {
                CreateNamedPipeW(
                    wide_name.as_ptr(),
                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                    PIPE_UNLIMITED_INSTANCES,
                    65536,
                    65536,
                    0,
                    &sa,
                )
            };
            if pipe == INVALID_HANDLE_VALUE {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: Manual-reset unnamed event for overlapped `ConnectNamedPipe`.
            let event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if event == 0 {
                // SAFETY: Clean up `pipe` on failure.
                unsafe { CloseHandle(pipe) };
                return Err(io::Error::last_os_error());
            }

            let mut overlapped: Box<OVERLAPPED> = Box::new(
                // SAFETY: `OVERLAPPED` is zero-initializable POD.
                unsafe { std::mem::zeroed() },
            );
            overlapped.hEvent = event;

            // SAFETY: Initiates overlapped accept on `pipe` backed by heap-stable `overlapped`.
            let ok = unsafe { ConnectNamedPipe(pipe, overlapped.as_mut()) };
            if ok == 0 {
                // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
                let err = unsafe { GetLastError() };
                if err == ERROR_PIPE_CONNECTED {
                    // SAFETY: Client already connected synchronously; signal event.
                    unsafe { SetEvent(event) };
                } else if err != ERROR_IO_PENDING {
                    // SAFETY: Release resources on error.
                    unsafe {
                        CloseHandle(pipe);
                        CloseHandle(event);
                    }
                    return Err(io::Error::from_raw_os_error(err as i32));
                }
            }

            Ok(PendingPipe {
                pipe,
                event,
                overlapped,
            })
        }

        pub fn accept_nonblocking(&self) -> io::Result<Option<(IpcStream, PeerIdentity)>> {
            let mut guard = self.pending_pipe.lock().unwrap();
            let Some(ref pending) = *guard else {
                return Ok(None);
            };
            let handles = [pending.event];
            // SAFETY: Non-blocking poll (0ms timeout) on pending connect event.
            let wait = unsafe { WaitForMultipleObjects(1, handles.as_ptr(), 0, 0) };
            if wait == WAIT_TIMEOUT {
                return Ok(None);
            }
            if wait != WAIT_OBJECT_0 {
                return Err(io::Error::last_os_error());
            }

            let mut finished = guard.take().unwrap();
            let mut transferred = 0u32;
            // SAFETY: Event signaled; retrieve overlapped completion status.
            let ok = unsafe {
                GetOverlappedResult(
                    finished.pipe,
                    finished.overlapped.as_ref(),
                    &mut transferred,
                    0,
                )
            };
            let (pipe_handle, ev_handle) = finished.disarm_handles();
            drop(finished); // Frees `overlapped: Box<OVERLAPPED>` cleanly without leaking.
            // SAFETY: Close per-accept event handle.
            unsafe { CloseHandle(ev_handle) };

            // Immediately arm the next pipe instance for subsequent clients.
            *guard = Some(Self::create_pending_instance(&self.wide_name)?);
            drop(guard);

            if ok == 0 {
                // SAFETY: Close failed pipe instance.
                unsafe { CloseHandle(pipe_handle) };
                return Err(io::Error::last_os_error());
            }

            let mut client_pid: u32 = 0;
            // SAFETY: Query kernel-verified PID of connected local Named Pipe client.
            let pid_ok = unsafe { GetNamedPipeClientProcessId(pipe_handle, &mut client_pid) };
            let peer = PeerIdentity {
                pid: if pid_ok != 0 { client_pid } else { 0 },
                uid: None,
            };

            Ok(Some((IpcStream::from_handle(pipe_handle, true), peer)))
        }

        pub fn endpoint(&self) -> String {
            self.endpoint.clone()
        }
    }

    pub struct IpcStream {
        handle: Arc<PipeHandle>,
        read_timeout: std::sync::Mutex<Option<Duration>>,
    }

    struct PipeHandle {
        raw: HANDLE,
        is_server: bool,
    }

    // SAFETY: Win32 `HANDLE` is thread-safe for concurrent overlapped I/O.
    unsafe impl Send for PipeHandle {}
    // SAFETY: See `Send`.
    unsafe impl Sync for PipeHandle {}

    impl Drop for PipeHandle {
        fn drop(&mut self) {
            // SAFETY: Close owned Named Pipe handle on last clone drop.
            unsafe {
                if self.is_server {
                    DisconnectNamedPipe(self.raw);
                }
                CloseHandle(self.raw);
            }
        }
    }

    impl IpcStream {
        fn from_handle(raw: HANDLE, is_server: bool) -> Self {
            Self {
                handle: Arc::new(PipeHandle { raw, is_server }),
                read_timeout: std::sync::Mutex::new(None),
            }
        }

        pub fn connect(endpoint: &str, timeout: Duration) -> io::Result<Self> {
            let wide = str_to_wide_null(endpoint);
            let deadline = std::time::Instant::now() + timeout;
            loop {
                // SAFETY: Connects to local Named Pipe with overlapped I/O enabled.
                let handle = unsafe {
                    CreateFileW(
                        wide.as_ptr(),
                        GENERIC_READ | GENERIC_WRITE,
                        0,
                        std::ptr::null(),
                        OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED,
                        0,
                    )
                };
                if handle != INVALID_HANDLE_VALUE {
                    let s = Self::from_handle(handle, false);
                    let _ = s.set_read_timeout(Some(timeout));
                    return Ok(s);
                }
                // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
                let err = unsafe { GetLastError() };
                if err == ERROR_PIPE_BUSY {
                    let rem = deadline.saturating_duration_since(std::time::Instant::now());
                    if rem.is_zero() {
                        return Err(io::Error::new(
                            io::ErrorKind::TimedOut,
                            "named pipe busy timeout",
                        ));
                    }
                    let ms = rem.as_millis().min(200) as u32;
                    // SAFETY: Wait for busy pipe instance to become available.
                    let _ = unsafe { WaitNamedPipeW(wide.as_ptr(), ms) };
                    continue;
                }
                return Err(io::Error::from_raw_os_error(err as i32));
            }
        }

        pub fn set_read_timeout(&self, timeout: Option<Duration>) -> io::Result<()> {
            *self.read_timeout.lock().unwrap() = timeout;
            Ok(())
        }

        pub fn set_write_timeout(&self, _timeout: Option<Duration>) -> io::Result<()> {
            Ok(())
        }

        pub fn try_clone(&self) -> io::Result<Self> {
            Ok(Self {
                handle: Arc::clone(&self.handle),
                read_timeout: std::sync::Mutex::new(*self.read_timeout.lock().unwrap()),
            })
        }

        pub fn shutdown_both(&self) {
            // SAFETY: Cancels any blocked I/O on the pipe handle.
            unsafe {
                CancelIoEx(self.handle.raw, std::ptr::null());
            }
        }
    }

    impl Read for IpcStream {
        fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
            if buf.is_empty() {
                return Ok(0);
            }
            // SAFETY: Per-call manual-reset event for overlapped `ReadFile`.
            let ev = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if ev == 0 {
                return Err(io::Error::last_os_error());
            }
            let mut ov: OVERLAPPED =
                // SAFETY: POD zero-init.
                unsafe { std::mem::zeroed() };
            ov.hEvent = ev;
            let mut read_bytes = 0u32;
            // SAFETY: `buf` remains valid until `GetOverlappedResult` or `CancelIoEx` completes.
            let ok = unsafe {
                ReadFile(
                    self.handle.raw,
                    buf.as_mut_ptr(),
                    buf.len().min(u32::MAX as usize) as u32,
                    &mut read_bytes,
                    &mut ov,
                )
            };
            if ok != 0 {
                // SAFETY: Close event handle.
                unsafe { CloseHandle(ev) };
                return Ok(read_bytes as usize);
            }
            // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
            let err = unsafe { GetLastError() };
            if err == ERROR_BROKEN_PIPE {
                // SAFETY: Close event handle; broken pipe maps to clean EOF.
                unsafe { CloseHandle(ev) };
                return Ok(0);
            }
            if err != ERROR_IO_PENDING {
                // SAFETY: Close event handle.
                unsafe { CloseHandle(ev) };
                return Err(io::Error::from_raw_os_error(err as i32));
            }

            let wait_ms = self
                .read_timeout
                .lock()
                .unwrap()
                .map(|d| d.as_millis().min(u32::MAX as u128 - 1) as u32)
                .unwrap_or(INFINITE);
            let handles = [ev];
            // SAFETY: Wait on overlapped read completion event.
            let w = unsafe { WaitForMultipleObjects(1, handles.as_ptr(), 0, wait_ms) };
            if w == WAIT_TIMEOUT {
                // SAFETY: Cancel pending I/O and wait for cancellation before dropping stack `ov`/`buf`.
                unsafe {
                    CancelIoEx(self.handle.raw, &ov);
                    let _ = GetOverlappedResult(self.handle.raw, &ov, &mut read_bytes, 1);
                    CloseHandle(ev);
                }
                return Err(io::Error::new(io::ErrorKind::TimedOut, "pipe read timeout"));
            }
            // SAFETY: Retrieve completed overlapped read count.
            let res_ok = unsafe { GetOverlappedResult(self.handle.raw, &ov, &mut read_bytes, 1) };
            // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
            let res_err = unsafe { GetLastError() };
            // SAFETY: Close event handle.
            unsafe { CloseHandle(ev) };
            if res_ok == 0 {
                if res_err == ERROR_BROKEN_PIPE {
                    return Ok(0);
                }
                return Err(io::Error::from_raw_os_error(res_err as i32));
            }
            Ok(read_bytes as usize)
        }
    }

    impl Write for IpcStream {
        fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
            if buf.is_empty() {
                return Ok(0);
            }
            // SAFETY: Per-call manual-reset event for overlapped `WriteFile`.
            let ev = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if ev == 0 {
                return Err(io::Error::last_os_error());
            }
            let mut ov: OVERLAPPED =
                // SAFETY: POD zero-init.
                unsafe { std::mem::zeroed() };
            ov.hEvent = ev;
            let mut written = 0u32;
            // SAFETY: `buf` remains valid until synchronous or overlapped completion.
            let ok = unsafe {
                WriteFile(
                    self.handle.raw,
                    buf.as_ptr(),
                    buf.len().min(u32::MAX as usize) as u32,
                    &mut written,
                    &mut ov,
                )
            };
            if ok != 0 {
                // SAFETY: Close event handle.
                unsafe { CloseHandle(ev) };
                return Ok(written as usize);
            }
            // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
            let err = unsafe { GetLastError() };
            if err != ERROR_IO_PENDING {
                // SAFETY: Close event handle.
                unsafe { CloseHandle(ev) };
                return Err(io::Error::from_raw_os_error(err as i32));
            }
            // SAFETY: Wait for overlapped write completion.
            let res_ok = unsafe { GetOverlappedResult(self.handle.raw, &ov, &mut written, 1) };
            // SAFETY: `GetLastError` reads thread-local Win32 error code with no preconditions.
            let res_err = unsafe { GetLastError() };
            // SAFETY: Close event handle.
            unsafe { CloseHandle(ev) };
            if res_ok == 0 {
                return Err(io::Error::from_raw_os_error(res_err as i32));
            }
            Ok(written as usize)
        }

        fn flush(&mut self) -> io::Result<()> {
            // SAFETY: Flush pipe output buffer.
            let _ = unsafe { FlushFileBuffers(self.handle.raw) };
            Ok(())
        }
    }

    pub struct ParentDirWatcher {
        dir_handle: HANDLE,
        stop_event: HANDLE,
        stopped: Arc<AtomicBool>,
    }

    // SAFETY: Win32 handles owned exclusively by watcher thread until Drop.
    unsafe impl Send for ParentDirWatcher {}

    impl ParentDirWatcher {
        pub fn new(dir: &Path) -> io::Result<Self> {
            fs::create_dir_all(dir)?;
            let wide = to_wide_null(dir.as_os_str());
            // SAFETY: Opens directory handle with `FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED`
            // for `ReadDirectoryChangesW`.
            let dir_handle = unsafe {
                CreateFileW(
                    wide.as_ptr(),
                    FILE_LIST_DIRECTORY,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    std::ptr::null(),
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                    0,
                )
            };
            if dir_handle == INVALID_HANDLE_VALUE {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: Manual-reset shutdown wakeup event.
            let stop_event = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if stop_event == 0 {
                // SAFETY: Close dir handle on error.
                unsafe { CloseHandle(dir_handle) };
                return Err(io::Error::last_os_error());
            }
            Ok(Self {
                dir_handle,
                stop_event,
                stopped: Arc::new(AtomicBool::new(false)),
            })
        }

        pub fn is_stopped(&self) -> bool {
            self.stopped.load(Ordering::Acquire)
        }

        pub fn stop_handle(&self) -> WatcherStopHandle {
            WatcherStopHandle {
                stop_event: self.stop_event,
                stopped: Arc::clone(&self.stopped),
            }
        }

        pub fn wait_event(&self, timeout: Duration) -> io::Result<bool> {
            if self.stopped.load(Ordering::Acquire) {
                return Ok(false);
            }
            // SAFETY: Per-wait manual-reset event for overlapped `ReadDirectoryChangesW`.
            let io_ev = unsafe { CreateEventW(std::ptr::null(), 1, 0, std::ptr::null()) };
            if io_ev == 0 {
                return Err(io::Error::last_os_error());
            }
            let mut buf = [0u8; 4096];
            let mut ov: OVERLAPPED =
                // SAFETY: POD zero-init.
                unsafe { std::mem::zeroed() };
            ov.hEvent = io_ev;
            let mut bytes = 0u32;
            // SAFETY: Watches parent directory for file name / write / size changes (catches atomic rename).
            let ok = unsafe {
                ReadDirectoryChangesW(
                    self.dir_handle,
                    buf.as_mut_ptr().cast(),
                    buf.len() as u32,
                    0,
                    FILE_NOTIFY_CHANGE_FILE_NAME
                        | FILE_NOTIFY_CHANGE_LAST_WRITE
                        | FILE_NOTIFY_CHANGE_SIZE,
                    &mut bytes,
                    &mut ov,
                    None,
                )
            };
            if ok == 0 {
                // SAFETY: Close event handle.
                unsafe { CloseHandle(io_ev) };
                return Err(io::Error::last_os_error());
            }

            let handles = [io_ev, self.stop_event];
            let ms = timeout.as_millis().min(u32::MAX as u128 - 1) as u32;
            // SAFETY: Wait for either directory notification or stop event.
            let w = unsafe { WaitForMultipleObjects(2, handles.as_ptr(), 0, ms) };
            let fired = if w == WAIT_OBJECT_0 {
                // SAFETY: Complete overlapped operation before stack `buf`/`ov` go out of scope.
                let _ = unsafe { GetOverlappedResult(self.dir_handle, &ov, &mut bytes, 1) };
                true
            } else {
                // SAFETY: Cancel pending watch and await completion before dropping `buf`/`ov`.
                unsafe {
                    CancelIoEx(self.dir_handle, &ov);
                    let _ = GetOverlappedResult(self.dir_handle, &ov, &mut bytes, 1);
                }
                false
            };
            // SAFETY: Close per-wait event handle.
            unsafe { CloseHandle(io_ev) };
            Ok(fired && !self.stopped.load(Ordering::Acquire))
        }
    }

    impl Drop for ParentDirWatcher {
        fn drop(&mut self) {
            // SAFETY: Close directory and stop event handles on watcher teardown.
            unsafe {
                CloseHandle(self.dir_handle);
                CloseHandle(self.stop_event);
            }
        }
    }

    #[derive(Clone)]
    pub struct WatcherStopHandle {
        stop_event: HANDLE,
        stopped: Arc<AtomicBool>,
    }

    // SAFETY: `stop_event` is a process-wide Win32 event handle signaled before watcher thread join.
    unsafe impl Send for WatcherStopHandle {}
    // SAFETY: See `Send`.
    unsafe impl Sync for WatcherStopHandle {}

    impl WatcherStopHandle {
        pub fn signal(&self) {
            if self.stopped.swap(true, Ordering::AcqRel) {
                return;
            }
            // SAFETY: Signals stop event to wake `WaitForMultipleObjects` immediately.
            unsafe {
                SetEvent(self.stop_event);
            }
        }
    }

    /// Spawns detached Windows engine process with `CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS` (§5.3).
    ///
    /// Falls back to `DETACHED_PROCESS` ONLY if the caller resides in a restricted Job Object
    /// without `JOB_OBJECT_LIMIT_BREAKAWAY_OK` (`ERROR_ACCESS_DENIED`).
    pub fn spawn_detached_windows_process(exe: &Path, args: &[String]) -> io::Result<u32> {
        let spawn_with_flags = |flags: u32| -> io::Result<u32> {
            let mut cmd = std::process::Command::new(exe);
            cmd.args(args)
                .stdin(std::process::Stdio::null())
                .stdout(std::process::Stdio::null())
                .stderr(std::process::Stdio::null())
                .creation_flags(flags);
            let child = cmd.spawn()?;
            Ok(child.id())
        };

        match spawn_with_flags(CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS) {
            Ok(pid) => Ok(pid),
            Err(err) if err.kind() == io::ErrorKind::PermissionDenied => {
                spawn_with_flags(DETACHED_PROCESS)
            }
            Err(err) => Err(err),
        }
    }
}

pub use imp::*;

#[cfg(test)]
mod tests {
    use super::*;

    #[cfg(unix)]
    #[test]
    fn unix_secrets_file_created_with_0600_mode_and_peer_cred_verified() {
        use std::os::unix::fs::PermissionsExt;

        let tmp = tempfile::tempdir().unwrap();
        let secrets = tmp.path().join("secrets.json");
        write_secrets_atomic(&secrets, br#"{"ble_tokens":{"m1":"secret"}}"#).unwrap();
        let mode = fs::metadata(&secrets).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o600, "secrets.json must have exact 0o600 mode");
        assert_eq!(
            read_secrets_bytes(&secrets).unwrap(),
            br#"{"ble_tokens":{"m1":"secret"}}"#
        );

        let sock_path = format!(
            "/tmp/midisplay-{}/test_cred_{}_{}.sock",
            current_uid(),
            std::process::id(),
            random_hex_suffix()
        );
        let listener = IpcListener::bind(&sock_path).unwrap();
        let sock_mode = fs::metadata(&sock_path).unwrap().permissions().mode() & 0o777;
        assert_eq!(sock_mode, 0o600, "UDS socket must have 0o600 mode");

        let mut client = IpcStream::connect(&sock_path, Duration::from_secs(2)).unwrap();
        let (mut server_stream, peer) = loop {
            if let Some(pair) = listener.accept_nonblocking().unwrap() {
                break pair;
            }
            std::thread::sleep(Duration::from_millis(5));
        };
        assert_eq!(peer.uid, Some(current_uid()));
        assert_eq!(peer.pid, std::process::id());

        client.write_all(b"ping\n").unwrap();
        let mut buf = [0u8; 5];
        server_stream.read_exact(&mut buf).unwrap();
        assert_eq!(&buf, b"ping\n");
    }

    #[test]
    fn parse_launchctl_gui_session_accepts_aqua_and_rejects_background_or_empty() {
        let aqua = "gui/501 = {\n\ttype = login\n\tsession = Aqua\n\tsecurity context = {\n\t\tuid = 501\n\t\tasid = 100016\n\t}\n}";
        assert!(parse_launchctl_gui_session_output(aqua));

        let background = "user/501 = {\n\ttype = user\n\tsession = Background\n\tsecurity context = {\n\t\tuid = 501\n\t\tasid = 100001\n\t}\n}";
        assert!(!parse_launchctl_gui_session_output(background));

        let loginwindow = "gui/501 = {\n\tsession = LoginWindow\n\tasid = 100002\n}";
        assert!(!parse_launchctl_gui_session_output(loginwindow));

        assert!(!parse_launchctl_gui_session_output(""));
    }

    #[test]
    fn mac_launch_services_args_include_n_flag_and_propagate_isolated_config_dir() {
        let app = Path::new("/Applications/MiDisplay.app");
        let extra = vec![
            "--daemon".to_owned(),
            "--no-lan-bind".to_owned(),
            "--config-dir".to_owned(),
            "/tmp/isolated-cfg".to_owned(),
        ];
        let argv = build_mac_launch_services_args(501, app, &extra);
        let strings: Vec<String> = argv
            .iter()
            .map(|s| s.to_string_lossy().into_owned())
            .collect();
        assert_eq!(
            strings,
            vec![
                "asuser",
                "501",
                "/usr/bin/open",
                "-g",
                "-j",
                "-n",
                "-a",
                "/Applications/MiDisplay.app",
                "--args",
                "--daemon",
                "--no-lan-bind",
                "--config-dir",
                "/tmp/isolated-cfg",
            ]
        );

        let empty_argv = build_mac_launch_services_args(501, app, &[]);
        assert!(
            !empty_argv.iter().any(|a| a == "--args"),
            "no trailing --args when extra_args is empty"
        );
    }

    #[test]
    fn macos_app_bundle_engine_binary_detector_blocks_direct_spawn() {
        assert!(is_macos_app_bundle_engine_binary(Path::new(
            "/Applications/MiDisplay.app/Contents/MacOS/MiDisplay"
        )));
        assert!(is_macos_app_bundle_engine_binary(Path::new(
            "/Users/alice/Build/MiDisplay.app/Contents/MacOS/midisplay"
        )));
        assert!(!is_macos_app_bundle_engine_binary(Path::new(
            "/Applications/MiDisplay.app/Contents/MacOS/midisplay-cli"
        )));
        assert!(!is_macos_app_bundle_engine_binary(Path::new(
            "/Applications/MiDisplay.app"
        )));
        assert!(!is_macos_app_bundle_engine_binary(Path::new(
            "/tmp/mock-engine-daemon"
        )));
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn launch_mac_app_via_launch_services_rejects_direct_binary_path() {
        let direct = Path::new("/Applications/MiDisplay.app/Contents/MacOS/MiDisplay");
        let err = launch_mac_app_via_launch_services(direct, &["--daemon".into()]).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::InvalidInput);
        assert!(err.to_string().contains("refusing to directly spawn"));
    }
}
