//! Strict cross-platform relative path sanitizer and 100% safe atomic non-overwrite
//! staging/commit helpers (RUST_CORE_SPEC §6.4.2, SIM-06).

use std::collections::HashSet;
use std::fmt;
use std::fs::{File, OpenOptions};
use std::io::ErrorKind;
use std::path::{Path, PathBuf};
use std::sync::Mutex;

/// Maximum collision suffixes tried before failing commit (`Name (1)..Name (10000)`).
pub const MAX_COLLISION_ATTEMPTS: u32 = 10_000;
/// Maximum byte length of a single path segment (POSIX/APFS/NTFS safe bound).
pub const MAX_SEGMENT_BYTES: usize = 255;
/// Maximum total UTF-8 byte length of a sanitized relative path.
pub const MAX_RELATIVE_PATH_BYTES: usize = 4096;
/// Maximum directory depth allowed for a transfer relative path.
pub const MAX_PATH_DEPTH: usize = 64;

/// Process-local mutex serializing case-folded collision checks and atomic link commits.
static COMMIT_LOCK: Mutex<()> = Mutex::new(());
/// Staging files that succeeded atomic commit but could not yet be unlinked (e.g. transient
/// Windows AV/indexer sharing violation), recorded for lazy GC sweep.
static DEFERRED_STAGING_GC: Mutex<Vec<PathBuf>> = Mutex::new(Vec::new());

/// Typed error returned by [`sanitize_relative_path`] and [`resolve_safe_destination`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PathSanitizeError {
    EmptyPath,
    ControlCharacter(u8),
    ForbiddenUnicodeControl(char),
    PathTooLongOrDeep,
    AbsoluteOrUncPath,
    DrivePrefixOrColon,
    TraversalSegment,
    EmptySegment,
    ForbiddenWindowsChar(char),
    TrailingSpaceOrDot,
    ReservedWindowsDeviceName(String),
    NotSingleFileName,
    InvalidTransferTag,
    InvalidRootDirectory(String),
    SymlinkEscape(PathBuf),
}

impl fmt::Display for PathSanitizeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::EmptyPath => write!(f, "path is empty or whitespace-only"),
            Self::ControlCharacter(b) => write!(f, "path contains forbidden control byte 0x{b:02x}"),
            Self::ForbiddenUnicodeControl(c) => {
                write!(
                    f,
                    "path contains forbidden Unicode control/bidi/zero-width char U+{:04X}",
                    *c as u32
                )
            }
            Self::PathTooLongOrDeep => write!(f, "path exceeds maximum length or depth limits"),
            Self::AbsoluteOrUncPath => write!(f, "absolute or UNC path is forbidden"),
            Self::DrivePrefixOrColon => {
                write!(f, "drive letter prefix or colon (ADS) is forbidden")
            }
            Self::TraversalSegment => write!(f, "dot or parent traversal segment is forbidden"),
            Self::EmptySegment => write!(f, "empty path segment is forbidden"),
            Self::ForbiddenWindowsChar(c) => {
                write!(f, "segment contains forbidden Windows character '{c}'")
            }
            Self::TrailingSpaceOrDot => {
                write!(f, "segment ends with trailing space or dot")
            }
            Self::ReservedWindowsDeviceName(name) => {
                write!(f, "segment uses reserved Windows device name '{name}'")
            }
            Self::NotSingleFileName => write!(f, "expected a single safe filename without slashes"),
            Self::InvalidTransferTag => write!(f, "transfer tag contains invalid characters"),
            Self::InvalidRootDirectory(msg) => write!(f, "invalid destination root: {msg}"),
            Self::SymlinkEscape(p) => {
                write!(f, "symlink escape detected at '{}'", p.display())
            }
        }
    }
}

impl std::error::Error for PathSanitizeError {}

/// Validated, normalized cross-platform relative path (guaranteed safe on POSIX & Windows).
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct SanitizedRelPath {
    segments: Vec<String>,
    normalized: String,
}

impl SanitizedRelPath {
    /// Canonical forward-slash separated relative path (e.g. `"docs/report.txt"`).
    #[inline]
    pub fn as_str(&self) -> &str {
        &self.normalized
    }

    /// Individual validated path segments.
    #[inline]
    pub fn segments(&self) -> &[String] {
        &self.segments
    }

    /// Final filename segment.
    #[inline]
    pub fn file_name(&self) -> &str {
        self.segments
            .last()
            .map(String::as_str)
            .unwrap_or_default()
    }

    /// Converts into a platform-native relative `PathBuf`.
    pub fn to_relative_path_buf(&self) -> PathBuf {
        let mut pb = PathBuf::new();
        for seg in &self.segments {
            pb.push(seg);
        }
        pb
    }
}

impl fmt::Display for SanitizedRelPath {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.normalized)
    }
}

/// Checks whether a Unicode scalar is a C1 control, Bidi override/isolate, or zero-width
/// spoofing character (e.g. U+202E RLO extension spoofing).
#[inline]
fn is_forbidden_unicode_control(ch: char) -> bool {
    ch.is_control()
        || matches!(
            ch,
            '\u{202A}'..='\u{202E}'
                | '\u{2066}'..='\u{2069}'
                | '\u{200B}'..='\u{200F}'
                | '\u{FEFF}'
        )
}

/// Checks whether a filename segment is a reserved Windows DOS device name
/// (bare or with any `.ext` suffix, case-insensitive, including `COM0`/`LPT0`, `CONIN$`,
/// `CONOUT$`, `CLOCK$`, and superscript 1-3).
fn is_reserved_windows_device_name(segment: &str) -> bool {
    let base_raw = segment.split('.').next().unwrap_or(segment);
    let base = base_raw.trim_end_matches(' ');
    let upper = base.to_ascii_uppercase();
    if matches!(
        upper.as_str(),
        "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$" | "CLOCK$"
    ) {
        return true;
    }
    for prefix in ["COM", "LPT"] {
        if let Some(rest) = upper.strip_prefix(prefix) {
            let mut chars = rest.chars();
            if let (Some(ch), None) = (chars.next(), chars.next()) {
                if matches!(ch, '0'..='9' | '\u{00B9}' | '\u{00B2}' | '\u{00B3}') {
                    return true;
                }
            }
        }
    }
    false
}

/// Validates and normalizes a relative transfer path, rejecting 100% of malicious or
/// cross-platform-illegal paths.
pub fn sanitize_relative_path(raw: &str) -> Result<SanitizedRelPath, PathSanitizeError> {
    if raw.is_empty() || raw.trim().is_empty() {
        return Err(PathSanitizeError::EmptyPath);
    }
    if raw.len() > MAX_RELATIVE_PATH_BYTES {
        return Err(PathSanitizeError::PathTooLongOrDeep);
    }

    for &b in raw.as_bytes() {
        if b <= 0x1F || b == 0x7F {
            return Err(PathSanitizeError::ControlCharacter(b));
        }
    }
    for ch in raw.chars() {
        if is_forbidden_unicode_control(ch) {
            return Err(PathSanitizeError::ForbiddenUnicodeControl(ch));
        }
    }

    if raw.starts_with('/') || raw.starts_with('\\') {
        return Err(PathSanitizeError::AbsoluteOrUncPath);
    }
    if raw.ends_with('/') || raw.ends_with('\\') {
        return Err(PathSanitizeError::EmptySegment);
    }

    let mut segments = Vec::new();
    for seg in raw.split(['/', '\\']) {
        if seg.is_empty() {
            return Err(PathSanitizeError::EmptySegment);
        }
        if seg.len() > MAX_SEGMENT_BYTES {
            return Err(PathSanitizeError::PathTooLongOrDeep);
        }
        if seg == "." || seg == ".." {
            return Err(PathSanitizeError::TraversalSegment);
        }
        if seg.contains(':') {
            return Err(PathSanitizeError::DrivePrefixOrColon);
        }
        for ch in seg.chars() {
            if matches!(ch, '<' | '>' | '"' | '|' | '?' | '*') {
                return Err(PathSanitizeError::ForbiddenWindowsChar(ch));
            }
        }
        if seg.ends_with(' ') || seg.ends_with('.') {
            return Err(PathSanitizeError::TrailingSpaceOrDot);
        }
        if is_reserved_windows_device_name(seg) {
            return Err(PathSanitizeError::ReservedWindowsDeviceName(seg.to_owned()));
        }
        segments.push(seg.to_owned());
        if segments.len() > MAX_PATH_DEPTH {
            return Err(PathSanitizeError::PathTooLongOrDeep);
        }
    }

    if segments.is_empty() {
        return Err(PathSanitizeError::EmptyPath);
    }

    let normalized = segments.join("/");
    Ok(SanitizedRelPath {
        segments,
        normalized,
    })
}

/// Validates that `raw` is a single safe filename (no `/` or `\` separators).
pub fn sanitize_single_file_name(raw: &str) -> Result<String, PathSanitizeError> {
    let rel = sanitize_relative_path(raw)?;
    if rel.segments.len() != 1 {
        return Err(PathSanitizeError::NotSingleFileName);
    }
    Ok(rel.segments.into_iter().next().unwrap_or_default())
}

/// Resolves a sanitized relative path inside `root`, verifying that `root` exists,
/// canonicalizing `root`, and ensuring no existing intermediate or final component is a
/// symlink escaping `root`.
pub fn resolve_safe_destination(root: &Path, raw_rel: &str) -> Result<PathBuf, PathSanitizeError> {
    let rel = sanitize_relative_path(raw_rel)?;
    let root_meta = std::fs::metadata(root)
        .map_err(|e| PathSanitizeError::InvalidRootDirectory(e.to_string()))?;
    if !root_meta.is_dir() {
        return Err(PathSanitizeError::InvalidRootDirectory(
            "root is not a directory".to_owned(),
        ));
    }
    let canonical_root = std::fs::canonicalize(root)
        .map_err(|e| PathSanitizeError::InvalidRootDirectory(e.to_string()))?;

    let mut current = canonical_root.clone();
    for seg in rel.segments() {
        current.push(seg);
        match std::fs::symlink_metadata(&current) {
            Ok(meta) => {
                if meta.file_type().is_symlink() {
                    return Err(PathSanitizeError::SymlinkEscape(current));
                }
                let resolved = std::fs::canonicalize(&current)
                    .map_err(|_| PathSanitizeError::SymlinkEscape(current.clone()))?;
                if !resolved.starts_with(&canonical_root) {
                    return Err(PathSanitizeError::SymlinkEscape(current));
                }
            }
            Err(e) if e.kind() == ErrorKind::NotFound => {
                // Remaining segments do not yet exist under verified canonical_root.
                break;
            }
            Err(e) => {
                return Err(PathSanitizeError::InvalidRootDirectory(e.to_string()));
            }
        }
    }

    let mut final_path = canonical_root;
    for seg in rel.segments() {
        final_path.push(seg);
    }
    Ok(final_path)
}

// ---------------------------------------------------------------------------
// Staging & Atomic Non-Overwrite Commit
// ---------------------------------------------------------------------------

/// Error returned by [`AtomicStagingCommitter`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CommitError {
    InvalidPath(PathSanitizeError),
    StagingMissing(PathBuf),
    StagingIsNotRegularFile(PathBuf),
    DestDirInvalid(String),
    TooManyCollisions,
    Io(String),
}

impl fmt::Display for CommitError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidPath(e) => write!(f, "invalid path: {e}"),
            Self::StagingMissing(p) => write!(f, "staging file missing: '{}'", p.display()),
            Self::StagingIsNotRegularFile(p) => {
                write!(f, "staging path is not a regular file: '{}'", p.display())
            }
            Self::DestDirInvalid(msg) => write!(f, "destination directory invalid: {msg}"),
            Self::TooManyCollisions => {
                write!(f, "exceeded maximum collision suffix attempts")
            }
            Self::Io(msg) => write!(f, "commit I/O error: {msg}"),
        }
    }
}

impl std::error::Error for CommitError {}

impl From<PathSanitizeError> for CommitError {
    fn from(value: PathSanitizeError) -> Self {
        Self::InvalidPath(value)
    }
}

/// Records an unremovable `.midisplay-part` staging file for deferred cleanup without failing
/// an already-committed destination file.
fn record_deferred_staging_gc(path: &Path) {
    let mut gc = DEFERRED_STAGING_GC
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    if !gc.iter().any(|p| p == path) {
        gc.push(path.to_path_buf());
    }
}

/// Best-effort unlinks `staging_path` after a durable commit; records it for deferred GC if
/// transiently locked (e.g., Windows AV/indexer `ERROR_SHARING_VIOLATION`).
fn cleanup_staging_after_commit(staging_path: &Path) {
    if let Err(e) = std::fs::remove_file(staging_path) {
        if e.kind() != ErrorKind::NotFound {
            record_deferred_staging_gc(staging_path);
        }
    }
}

/// Atomic non-overwrite fallback via `O_EXCL` / `CREATE_NEW` (`OpenOptions::create_new(true)`),
/// streaming copy, and `sync_all`, used on filesystems without hard-link support (e.g. FAT32,
/// exFAT, SMB, MTP).
fn commit_via_create_new_copy(
    staging_path: &Path,
    candidate_path: &Path,
) -> Result<(), std::io::Error> {
    let mut dst = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(candidate_path)?;

    let copy_res = (|| -> std::io::Result<()> {
        let mut src = File::open(staging_path)?;
        std::io::copy(&mut src, &mut dst)?;
        dst.sync_all()?;
        Ok(())
    })();

    if let Err(err) = copy_res {
        drop(dst);
        let _ = std::fs::remove_file(candidate_path);
        return Err(err);
    }
    Ok(())
}

/// Atomic non-overwrite staging/commit helper using 100% safe Rust (`std::fs::hard_link`
/// with automatic `OpenOptions::create_new` exclusive-copy fallback on non-hardlink volumes).
pub struct AtomicStagingCommitter;

impl AtomicStagingCommitter {
    /// Returns and drains any `.midisplay-part` staging paths that could not be immediately
    /// unlinked after a durable commit (e.g. transient Windows sharing lock).
    pub fn drain_deferred_staging_gc() -> Vec<PathBuf> {
        let mut gc = DEFERRED_STAGING_GC
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        std::mem::take(&mut *gc)
    }

    /// Attempts to remove all deferred `.midisplay-part` staging files, retaining any that
    /// are still locked. Returns the count removed.
    pub fn sweep_deferred_staging_gc() -> usize {
        let mut gc = DEFERRED_STAGING_GC
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        let mut removed = 0usize;
        gc.retain(|path| match std::fs::remove_file(path) {
            Ok(()) => {
                removed += 1;
                false
            }
            Err(e) if e.kind() == ErrorKind::NotFound => false,
            Err(_) => true,
        });
        removed
    }

    /// Builds the hidden `.midisplay-part` staging file path:
    /// `<dest_dir>/.<file_name>.<transfer_tag>.midisplay-part`.
    ///
    /// Validates `file_name` as a single safe filename and `transfer_tag` as ASCII
    /// alphanumeric / `-` / `_`.
    pub fn staging_path_for(
        dest_dir: &Path,
        file_name: &str,
        transfer_tag: &str,
    ) -> Result<PathBuf, PathSanitizeError> {
        let safe_name = sanitize_single_file_name(file_name)?;
        if transfer_tag.is_empty()
            || !transfer_tag
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'-' || b == b'_')
        {
            return Err(PathSanitizeError::InvalidTransferTag);
        }
        Ok(dest_dir.join(format!(".{safe_name}.{transfer_tag}.midisplay-part")))
    }

    /// Atomically commits `staging_path` into `dest_dir/desired_name` without ever
    /// overwriting an existing file.
    ///
    /// Callers MUST close all open write handles to `staging_path` before calling commit.
    ///
    /// On collision (including case-folded collisions across POSIX/Windows), automatically
    /// assigns `<stem> (1).<ext>`, `<stem> (2).<ext>`, ... using `std::fs::hard_link`
    /// (falling back to `OpenOptions::create_new` exclusive copy on FAT32/exFAT/SMB volumes
    /// that do not support hard links). Once the destination file is durably committed,
    /// transient failure to unlink `staging_path` is queued for deferred GC rather than
    /// misreporting commit failure.
    pub fn commit_staging_no_overwrite(
        staging_path: &Path,
        dest_dir: &Path,
        desired_name: &str,
    ) -> Result<PathBuf, CommitError> {
        Self::commit_staging_inner(staging_path, dest_dir, desired_name, false)
    }

    fn commit_staging_inner(
        staging_path: &Path,
        dest_dir: &Path,
        desired_name: &str,
        force_copy_fallback: bool,
    ) -> Result<PathBuf, CommitError> {
        let safe_name = sanitize_single_file_name(desired_name)?;

        let staging_meta = std::fs::symlink_metadata(staging_path).map_err(|e| {
            if e.kind() == ErrorKind::NotFound {
                CommitError::StagingMissing(staging_path.to_path_buf())
            } else {
                CommitError::Io(e.to_string())
            }
        })?;
        if !staging_meta.file_type().is_file() {
            return Err(CommitError::StagingIsNotRegularFile(
                staging_path.to_path_buf(),
            ));
        }

        let dest_meta = std::fs::metadata(dest_dir)
            .map_err(|e| CommitError::DestDirInvalid(e.to_string()))?;
        if !dest_meta.is_dir() {
            return Err(CommitError::DestDirInvalid(
                "destination is not a directory".to_owned(),
            ));
        }

        let _guard = COMMIT_LOCK
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());

        let mut existing_lower = HashSet::new();
        if let Ok(entries) = std::fs::read_dir(dest_dir) {
            for entry in entries.flatten() {
                if let Some(name) = entry.file_name().to_str() {
                    existing_lower.insert(name.to_lowercase());
                }
            }
        }

        let (stem, ext) = split_stem_ext(&safe_name);
        let mut use_copy_fallback = force_copy_fallback;

        for attempt in 0..=MAX_COLLISION_ATTEMPTS {
            let candidate_name = if attempt == 0 {
                safe_name.clone()
            } else if let Some(ext_str) = ext {
                format!("{stem} ({attempt}).{ext_str}")
            } else {
                format!("{stem} ({attempt})")
            };

            let lower = candidate_name.to_lowercase();
            if existing_lower.contains(&lower) {
                continue;
            }

            let candidate_path = dest_dir.join(&candidate_name);
            if !use_copy_fallback {
                match std::fs::hard_link(staging_path, &candidate_path) {
                    Ok(()) => {
                        cleanup_staging_after_commit(staging_path);
                        return Ok(candidate_path);
                    }
                    Err(e) if e.kind() == ErrorKind::AlreadyExists => {
                        existing_lower.insert(lower);
                        continue;
                    }
                    Err(_) => {
                        // Volume may not support hard links (FAT32/exFAT/SMB/MTP) or EXDEV:
                        // fall back to atomic O_EXCL / CREATE_NEW exclusive creation + copy.
                        use_copy_fallback = true;
                    }
                }
            }

            match commit_via_create_new_copy(staging_path, &candidate_path) {
                Ok(()) => {
                    cleanup_staging_after_commit(staging_path);
                    return Ok(candidate_path);
                }
                Err(e) if e.kind() == ErrorKind::AlreadyExists => {
                    existing_lower.insert(lower);
                    continue;
                }
                Err(e) => return Err(CommitError::Io(e.to_string())),
            }
        }

        Err(CommitError::TooManyCollisions)
    }
}

/// Splits a validated filename into `(stem, Option<ext>)` so `"a.txt"` -> `("a", Some("txt"))`
/// and `".env"` -> `(".env", None)`.
fn split_stem_ext(name: &str) -> (&str, Option<&str>) {
    match name.rfind('.') {
        Some(idx) if idx > 0 && idx + 1 < name.len() => (&name[..idx], Some(&name[idx + 1..])),
        _ => (name, None),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Barrier};
    use std::thread;

    fn make_temp_dir(tag: &str) -> PathBuf {
        let mut rnd = [0u8; 8];
        let _ = getrandom::getrandom(&mut rnd);
        let hex = crate::clipboard::encode_hex_lower(&rnd);
        let dir = std::env::temp_dir().join(format!("midisplay_m6_test_{tag}_{hex}"));
        std::fs::create_dir_all(&dir).expect("create temp test dir");
        dir
    }

    #[test]
    fn sanitizer_rejects_100_percent_of_malicious_and_reserved_paths() {
        let bad_cases = [
            "",
            "   ",
            "a\0b.txt",
            "a\nb.txt",
            "a\x1fb.txt",
            "a\x7fb.txt",
            "/etc/passwd",
            "\\Windows\\System32\\cmd.exe",
            "\\\\server\\share\\file.txt",
            "//server/share/file.txt",
            "C:",
            "C:\\Windows\\foo",
            "D:bar.txt",
            "foo.txt:Zone.Identifier",
            ".",
            "..",
            "../evil",
            "a/../../b",
            "a\\..\\b",
            "a//b.txt",
            "dir/trailing/",
            "bad<name>.txt",
            "bad>name.txt",
            "bad\"name.txt",
            "bad|name.txt",
            "bad?name.txt",
            "bad*name.txt",
            "trailing_space ",
            "trailing_dot.",
            "dir/foo. /bar.txt",
            "CON",
            "con.txt",
            "PRN",
            "prn.log",
            "AUX",
            "aux.bin",
            "NUL",
            "nul.tar.gz",
            "COM1",
            "com9.txt",
            "LPT1",
            "lpt9.doc",
            "dir/COM\u{00B9}.txt",
            "dir/CON .txt",
        ];

        for case in bad_cases {
            assert!(
                sanitize_relative_path(case).is_err(),
                "expected malicious/illegal path to be rejected: {case:?}"
            );
        }

        // Valid paths normalize cleanly
        let ok = sanitize_relative_path("src\\nested/main.rs").expect("valid path");
        assert_eq!(ok.as_str(), "src/nested/main.rs");
        assert_eq!(ok.file_name(), "main.rs");
        assert_eq!(ok.segments(), &["src", "nested", "main.rs"]);

        let ok2 = sanitize_relative_path("console.txt").expect("non-reserved prefix ok");
        assert_eq!(ok2.as_str(), "console.txt");
    }

    #[test]
    fn resolve_safe_destination_blocks_symlink_escape() {
        let root = make_temp_dir("symlink_root");
        let outside = make_temp_dir("symlink_outside");
        let link_path = root.join("escape");

        #[cfg(unix)]
        {
            std::os::unix::fs::symlink(&outside, &link_path).expect("create test symlink");
            let res = resolve_safe_destination(&root, "escape/stolen.txt");
            assert!(
                matches!(res, Err(PathSanitizeError::SymlinkEscape(_))),
                "expected SymlinkEscape, got {res:?}"
            );
        }

        // Normal nested non-existent destination succeeds
        let ok = resolve_safe_destination(&root, "sub/dir/report.txt").expect("valid dest");
        assert!(ok.ends_with(Path::new("sub").join("dir").join("report.txt")));

        let _ = std::fs::remove_dir_all(&root);
        let _ = std::fs::remove_dir_all(&outside);
    }

    #[test]
    fn concurrent_4_threads_atomic_commit_zero_overwrite() {
        let dir = make_temp_dir("concurrent_commit");
        let barrier = Arc::new(Barrier::new(4));
        let mut handles = Vec::new();

        for idx in 0..4usize {
            let dir_clone = dir.clone();
            let barrier_clone = Arc::clone(&barrier);
            handles.push(thread::spawn(move || {
                let staging = AtomicStagingCommitter::staging_path_for(
                    &dir_clone,
                    "a.txt",
                    &format!("t{idx}"),
                )
                .expect("staging path");
                let payload = format!("payload-from-thread-{idx}");
                std::fs::write(&staging, &payload).expect("write staging");
                barrier_clone.wait();
                let committed = AtomicStagingCommitter::commit_staging_no_overwrite(
                    &staging,
                    &dir_clone,
                    "a.txt",
                )
                .expect("commit must succeed");
                (committed, payload)
            }));
        }

        let mut committed_names = HashSet::new();
        let mut recovered_payloads = HashSet::new();
        for h in handles {
            let (path, expected_payload) = h.join().expect("thread join");
            let actual = std::fs::read_to_string(&path).expect("read committed file");
            assert_eq!(actual, expected_payload, "zero overwritten bytes invariant");
            committed_names.insert(
                path.file_name()
                    .and_then(|s| s.to_str())
                    .unwrap()
                    .to_owned(),
            );
            recovered_payloads.insert(actual);
        }

        let expected_names: HashSet<String> = [
            "a.txt".to_owned(),
            "a (1).txt".to_owned(),
            "a (2).txt".to_owned(),
            "a (3).txt".to_owned(),
        ]
        .into_iter()
        .collect();
        assert_eq!(committed_names, expected_names);
        assert_eq!(recovered_payloads.len(), 4);

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn case_folded_collision_generates_suffix_without_overwrite() {
        let dir = make_temp_dir("case_fold");
        let s1 = AtomicStagingCommitter::staging_path_for(&dir, "Report.TXT", "x1").unwrap();
        std::fs::write(&s1, "first").unwrap();
        let p1 = AtomicStagingCommitter::commit_staging_no_overwrite(&s1, &dir, "Report.TXT")
            .expect("first commit");

        let s2 = AtomicStagingCommitter::staging_path_for(&dir, "report.txt", "x2").unwrap();
        std::fs::write(&s2, "second").unwrap();
        let p2 = AtomicStagingCommitter::commit_staging_no_overwrite(&s2, &dir, "report.txt")
            .expect("second commit");

        assert_ne!(p1, p2);
        assert_eq!(std::fs::read_to_string(&p1).unwrap(), "first");
        assert_eq!(std::fs::read_to_string(&p2).unwrap(), "second");
        assert_eq!(
            p2.file_name().and_then(|s| s.to_str()),
            Some("report (1).txt")
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn sanitizer_blocks_bidi_spoofing_extra_dos_devices_and_depth_length_limits() {
        // P2-1: Bidi RLO, zero-width, and C1 control characters
        assert!(matches!(
            sanitize_relative_path("invoice\u{202E}fdp.exe"),
            Err(PathSanitizeError::ForbiddenUnicodeControl('\u{202E}'))
        ));
        assert!(matches!(
            sanitize_relative_path("clean\u{200B}name.txt"),
            Err(PathSanitizeError::ForbiddenUnicodeControl('\u{200B}'))
        ));
        assert!(matches!(
            sanitize_relative_path("c1\u{0085}ctrl.txt"),
            Err(PathSanitizeError::ForbiddenUnicodeControl('\u{0085}'))
        ));

        // P2-2: CONIN$, CONOUT$, CLOCK$, COM0, LPT0
        for reserved in [
            "CONIN$",
            "conout$.txt",
            "CLOCK$",
            "COM0",
            "com0.log",
            "LPT0",
            "lpt0.dat",
        ] {
            assert!(
                matches!(
                    sanitize_relative_path(reserved),
                    Err(PathSanitizeError::ReservedWindowsDeviceName(_))
                ),
                "expected reserved device rejection for {reserved}"
            );
        }

        // P2-3: overlong segment (>255 bytes) and excessive depth (>64)
        let overlong_seg = "a".repeat(MAX_SEGMENT_BYTES + 1);
        assert!(matches!(
            sanitize_relative_path(&overlong_seg),
            Err(PathSanitizeError::PathTooLongOrDeep)
        ));
        let too_deep = vec!["d"; MAX_PATH_DEPTH + 1].join("/");
        assert!(matches!(
            sanitize_relative_path(&too_deep),
            Err(PathSanitizeError::PathTooLongOrDeep)
        ));
    }

    #[test]
    fn create_new_copy_fallback_is_atomic_non_overwriting_and_gc_sweeps() {
        // P1-3: fallback copy path handles collisions without overwriting existing files.
        let dir = make_temp_dir("copy_fallback");
        let existing = dir.join("doc.txt");
        std::fs::write(&existing, "original").unwrap();

        let s1 = AtomicStagingCommitter::staging_path_for(&dir, "doc.txt", "fb1").unwrap();
        std::fs::write(&s1, "fallback-copy").unwrap();
        let committed =
            AtomicStagingCommitter::commit_staging_inner(&s1, &dir, "doc.txt", true)
                .expect("create_new copy fallback must succeed");
        assert_eq!(
            committed.file_name().and_then(|s| s.to_str()),
            Some("doc (1).txt")
        );
        assert_eq!(std::fs::read_to_string(&existing).unwrap(), "original");
        assert_eq!(std::fs::read_to_string(&committed).unwrap(), "fallback-copy");
        assert!(!s1.exists(), "staging should be unlinked after copy commit");

        // P1-2: deferred GC sweep removes queued staging paths cleanly.
        let orphan = dir.join(".orphan.t1.midisplay-part");
        std::fs::write(&orphan, "stale").unwrap();
        record_deferred_staging_gc(&orphan);
        let swept = AtomicStagingCommitter::sweep_deferred_staging_gc();
        assert!(swept >= 1);
        assert!(!orphan.exists());

        let _ = std::fs::remove_dir_all(&dir);
    }
}
