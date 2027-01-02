//! Three-tier storage manager (`config.toml`, `state.json`, `secrets.json`) featuring:
//! - `toml_edit` comment/key-order preservation
//! - 300ms trailing-edge debounced atomic writes for `config.toml`
//! - Parent-directory file watcher with 250ms debounce + `(inode/file_id, blake3)` self-reload suppression
//! - Rejection of invalid external TOML edits without overwriting user files
//! - Offline advisory-locked `config.toml` mutation for CLI when engine is stopped

use crate::ipc_os::{
    self, atomic_write_file, read_file_with_id, read_secrets_bytes, write_secrets_atomic,
    AdvisoryFileLock, ParentDirWatcher, WatcherStopHandle,
};
use crate::migration::{migrate_legacy_snapshot, LegacySource, MigrationReport};
use crate::paths::StoragePaths;
use crate::protocol::{ErrorCode, RpcError};
use crate::schema::{
    ConfigV1, ConfigValidationError, PeerIdentitySecrets, SecretsSummary, SecretsV1, StateV1,
};
use crate::toml_store::{
    apply_set_entries, apply_unset_keys, config_to_toml_preserving, get_value_by_path,
    parse_and_validate_toml, DEFAULT_CONFIG_TOML,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};
use toml_edit::DocumentMut;

/// Trailing debounce delay before flushing debounced `config.toml` saves (§2.4).
pub const CONFIG_WRITE_DEBOUNCE: Duration = Duration::from_millis(300);
/// Debounce delay after receiving a parent-directory filesystem event (§2.4).
pub const CONFIG_WATCH_DEBOUNCE: Duration = Duration::from_millis(250);

/// File identity + content digest used for exact self-reload suppression (§2.4).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FileFingerprint {
    pub file_id: (u64, u64),
    pub blake3: [u8; 32],
}

/// Notification delivered to engine hosts whenever `config.toml` reloads or fails validation.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ConfigChangeEvent {
    Reloaded {
        source: String,
        changed_sections: Vec<String>,
        config: Box<ConfigV1>,
    },
    ReloadFailed {
        source: String,
        errors: Vec<ConfigValidationError>,
    },
}

pub type ConfigReloadCallback = Arc<dyn Fn(ConfigChangeEvent) + Send + Sync>;

struct InnerState {
    config: ConfigV1,
    doc: DocumentMut,
    state: StateV1,
    secrets: SecretsV1,
    last_written_fp: Option<FileFingerprint>,
    /// Dirty flag + deadline for 300ms trailing-edge debounced `config.toml` persistence.
    dirty: bool,
    flush_deadline: Option<Instant>,
    shutdown: bool,
}

/// Thread-safe three-tier storage controller.
pub struct StorageManager {
    paths: StoragePaths,
    inner: Arc<(Mutex<InnerState>, Condvar)>,
    reload_cb: Arc<Mutex<Option<ConfigReloadCallback>>>,
    flusher: Mutex<Option<JoinHandle<()>>>,
    watcher_stop: Mutex<Option<WatcherStopHandle>>,
    watcher_thread: Mutex<Option<JoinHandle<()>>>,
    watcher_running: AtomicBool,
}

impl StorageManager {
    /// Loads existing three-tier files from `paths` (or initializes defaults in memory without
    /// clobbering any invalid user `config.toml`).
    pub fn open(paths: StoragePaths) -> io::Result<Self> {
        paths.ensure_dirs()?;

        let (config, doc, last_written_fp) = if paths.config_file.exists() {
            let (file_id, bytes) = read_file_with_id(&paths.config_file)?;
            let text = String::from_utf8(bytes).map_err(|e| {
                io::Error::new(io::ErrorKind::InvalidData, format!("config.toml UTF-8: {e}"))
            })?;
            let hash = *blake3::hash(text.as_bytes()).as_bytes();
            match parse_and_validate_toml(&text) {
                Ok((cfg, doc)) => (
                    cfg,
                    doc,
                    Some(FileFingerprint {
                        file_id,
                        blake3: hash,
                    }),
                ),
                Err(errs) => {
                    // Preserve user file untouched; fall back to defaults in memory.
                    let _ = errs;
                    let def_doc: DocumentMut = DEFAULT_CONFIG_TOML
                        .parse()
                        .expect("DEFAULT_CONFIG_TOML valid");
                    (ConfigV1::default(), def_doc, None)
                }
            }
        } else {
            let def_doc: DocumentMut = DEFAULT_CONFIG_TOML
                .parse()
                .expect("DEFAULT_CONFIG_TOML valid");
            (ConfigV1::default(), def_doc, None)
        };

        let state = if paths.state_file.exists() {
            fs::read_to_string(&paths.state_file)
                .ok()
                .and_then(|s| serde_json::from_str::<StateV1>(&s).ok())
                .unwrap_or_default()
        } else {
            StateV1::default()
        };

        let secrets = if paths.secrets_file.exists() {
            read_secrets_bytes(&paths.secrets_file)
                .ok()
                .and_then(|b| serde_json::from_slice::<SecretsV1>(&b).ok())
                .unwrap_or_default()
        } else {
            SecretsV1::default()
        };

        let inner = Arc::new((
            Mutex::new(InnerState {
                config,
                doc,
                state,
                secrets,
                last_written_fp,
                dirty: false,
                flush_deadline: None,
                shutdown: false,
            }),
            Condvar::new(),
        ));

        let flusher_inner = Arc::clone(&inner);
        let config_file = paths.config_file.clone();
        let flusher = thread::Builder::new()
            .name("midisplay-cfg-flush".into())
            .spawn(move || debounce_flush_loop(flusher_inner, config_file))?;

        Ok(Self {
            paths,
            inner,
            reload_cb: Arc::new(Mutex::new(None)),
            flusher: Mutex::new(Some(flusher)),
            watcher_stop: Mutex::new(None),
            watcher_thread: Mutex::new(None),
            watcher_running: AtomicBool::new(false),
        })
    }

    pub fn paths(&self) -> &StoragePaths {
        &self.paths
    }

    pub fn set_reload_callback(&self, cb: Option<ConfigReloadCallback>) {
        *self.reload_cb.lock().unwrap() = cb;
    }

    /// Starts the parent-directory file watcher for hot-reloading external `config.toml` edits (§2.4).
    pub fn start_watcher(&self) -> io::Result<()> {
        if self.watcher_running.swap(true, Ordering::AcqRel) {
            return Ok(());
        }
        let watcher = ParentDirWatcher::new(&self.paths.config_dir)?;
        let stop = watcher.stop_handle();
        *self.watcher_stop.lock().unwrap() = Some(stop);

        let inner = Arc::clone(&self.inner);
        let cb_slot = Arc::clone(&self.reload_cb);
        let config_file = self.paths.config_file.clone();

        let handle = thread::Builder::new()
            .name("midisplay-cfg-watch".into())
            .spawn(move || {
                watch_loop(watcher, inner, cb_slot, config_file);
            })?;

        *self.watcher_thread.lock().unwrap() = Some(handle);
        Ok(())
    }

    /// Stops the parent-directory file watcher cleanly.
    pub fn stop_watcher(&self) {
        if !self.watcher_running.swap(false, Ordering::AcqRel) {
            return;
        }
        if let Some(stop) = self.watcher_stop.lock().unwrap().take() {
            stop.signal();
        }
        if let Some(handle) = self.watcher_thread.lock().unwrap().take() {
            let _ = handle.join();
        }
    }

    /// Returns a cloned snapshot of the current in-memory `ConfigV1` (zero secrets).
    pub fn config_snapshot(&self) -> ConfigV1 {
        self.inner.0.lock().unwrap().config.clone()
    }

    /// Returns the redacted JSON value for `key` (or full config when `None`).
    pub fn config_get(&self, key: Option<&str>) -> Result<Value, RpcError> {
        let guard = self.inner.0.lock().unwrap();
        get_value_by_path(&guard.config, key)
    }

    /// Applies `config.set` entries transactionally using `toml_edit`, scheduling a 300ms
    /// trailing-edge debounced atomic save (or immediate dry-run validation if `dry_run`).
    pub fn config_set(
        &self,
        entries: &BTreeMap<String, Value>,
        dry_run: bool,
        flush_immediately: bool,
    ) -> Result<(ConfigV1, Vec<String>), RpcError> {
        let (updated, changed_sections) = {
            let (lock, cvar) = &*self.inner;
            let mut guard = lock.lock().unwrap();
            let old = guard.config.clone();
            let mut doc_clone = guard.doc.clone();
            let updated = apply_set_entries(&mut doc_clone, entries)?;
            let changed = old.diff_sections(&updated);
            if dry_run {
                return Ok((updated, changed));
            }
            guard.config = updated.clone();
            guard.doc = doc_clone;
            if flush_immediately {
                let text = guard.doc.to_string();
                let fp = write_config_atomic_with_fp(&self.paths.config_file, text.as_bytes())
                    .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write config: {e}")))?;
                guard.last_written_fp = Some(fp);
                guard.dirty = false;
                guard.flush_deadline = None;
            } else {
                guard.dirty = true;
                guard.flush_deadline = Some(Instant::now() + CONFIG_WRITE_DEBOUNCE);
                cvar.notify_one();
            }
            (updated, changed)
        };

        if !changed_sections.is_empty() {
            self.emit_change(ConfigChangeEvent::Reloaded {
                source: "rpc".to_owned(),
                changed_sections: changed_sections.clone(),
                config: Box::new(updated.clone()),
            });
        }
        Ok((updated, changed_sections))
    }

    /// Resets specified keys to defaults (or deletes map entries) while preserving comments.
    pub fn config_unset(
        &self,
        keys: &[String],
        flush_immediately: bool,
    ) -> Result<(ConfigV1, Vec<String>), RpcError> {
        let (updated, changed_sections) = {
            let (lock, cvar) = &*self.inner;
            let mut guard = lock.lock().unwrap();
            let old = guard.config.clone();
            let mut doc_clone = guard.doc.clone();
            let updated = apply_unset_keys(&mut doc_clone, keys)?;
            let changed = old.diff_sections(&updated);
            guard.config = updated.clone();
            guard.doc = doc_clone;
            if flush_immediately {
                let text = guard.doc.to_string();
                let fp = write_config_atomic_with_fp(&self.paths.config_file, text.as_bytes())
                    .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write config: {e}")))?;
                guard.last_written_fp = Some(fp);
                guard.dirty = false;
                guard.flush_deadline = None;
            } else {
                guard.dirty = true;
                guard.flush_deadline = Some(Instant::now() + CONFIG_WRITE_DEBOUNCE);
                cvar.notify_one();
            }
            (updated, changed)
        };

        if !changed_sections.is_empty() {
            self.emit_change(ConfigChangeEvent::Reloaded {
                source: "rpc".to_owned(),
                changed_sections: changed_sections.clone(),
                config: Box::new(updated.clone()),
            });
        }
        Ok((updated, changed_sections))
    }

    /// Immediately flushes any pending debounced `config.toml` write to disk.
    /// Does nothing when no mutations are pending (`!guard.dirty`) so read-only / `--dry-run`
    /// operations never materialize a default `config.toml` prematurely.
    pub fn flush_config_now(&self) -> io::Result<()> {
        let (lock, _) = &*self.inner;
        let mut guard = lock.lock().unwrap();
        if !guard.dirty {
            return Ok(());
        }
        let text = guard.doc.to_string();
        let fp = write_config_atomic_with_fp(&self.paths.config_file, text.as_bytes())?;
        guard.last_written_fp = Some(fp);
        guard.dirty = false;
        guard.flush_deadline = None;
        Ok(())
    }

    /// Forces a reload of `config.toml` from disk. Invalid TOML is rejected WITHOUT overwriting
    /// the on-disk file and keeps the previous in-memory configuration intact.
    pub fn reload_from_disk(&self, source: &str) -> Result<(ConfigV1, Vec<String>), RpcError> {
        if !self.paths.config_file.exists() {
            return Err(RpcError::new(
                ErrorCode::NotFound,
                format!(
                    "config file does not exist: {}",
                    self.paths.config_file.display()
                ),
            ));
        }
        let (file_id, bytes) = read_file_with_id(&self.paths.config_file)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("read config: {e}")))?;
        let text = String::from_utf8(bytes).map_err(|e| {
            RpcError::new(
                ErrorCode::InvalidConfig,
                format!("config.toml is not valid UTF-8: {e}"),
            )
        })?;
        let hash = *blake3::hash(text.as_bytes()).as_bytes();

        match parse_and_validate_toml(&text) {
            Ok((new_cfg, new_doc)) => {
                let changed = {
                    let mut guard = self.inner.0.lock().unwrap();
                    let diff = guard.config.diff_sections(&new_cfg);
                    guard.config = new_cfg.clone();
                    guard.doc = new_doc;
                    guard.last_written_fp = Some(FileFingerprint {
                        file_id,
                        blake3: hash,
                    });
                    guard.dirty = false;
                    guard.flush_deadline = None;
                    diff
                };
                self.emit_change(ConfigChangeEvent::Reloaded {
                    source: source.to_owned(),
                    changed_sections: changed.clone(),
                    config: Box::new(new_cfg.clone()),
                });
                Ok((new_cfg, changed))
            }
            Err(errors) => {
                self.emit_change(ConfigChangeEvent::ReloadFailed {
                    source: source.to_owned(),
                    errors: errors.clone(),
                });
                Err(RpcError::with_details(
                    ErrorCode::InvalidConfig,
                    errors
                        .first()
                        .map(|e| e.message.clone())
                        .unwrap_or_else(|| "invalid config.toml".to_owned()),
                    json!({ "errors": errors }),
                ))
            }
        }
    }

    /// Exports `config.toml` (redacted, zero secrets) as TOML or pretty JSON.
    pub fn export_config(&self, format: &str) -> Result<String, RpcError> {
        let guard = self.inner.0.lock().unwrap();
        match format {
            "toml" => Ok(guard.doc.to_string()),
            "json" => serde_json::to_string_pretty(&guard.config).map_err(|e| {
                RpcError::new(ErrorCode::InternalError, format!("serialize json: {e}"))
            }),
            other => Err(RpcError::new(
                ErrorCode::InvalidParams,
                format!("unsupported export format '{other}' (expected 'toml' or 'json')"),
            )),
        }
    }

    /// Imports TOML or JSON config content (supports `replace` vs merge and `dry_run`).
    pub fn import_config(
        &self,
        content: &str,
        format: &str,
        replace: bool,
        dry_run: bool,
    ) -> Result<(ConfigV1, Vec<String>), RpcError> {
        let (incoming_cfg, incoming_doc) = match format {
            "toml" => parse_and_validate_toml(content).map_err(|errs| {
                RpcError::with_details(
                    ErrorCode::InvalidConfig,
                    errs.first()
                        .map(|e| e.message.clone())
                        .unwrap_or_else(|| "invalid TOML import".to_owned()),
                    json!({ "errors": errs }),
                )
            })?,
            "json" => {
                let mut cfg: ConfigV1 = serde_json::from_str(content).map_err(|e| {
                    RpcError::new(ErrorCode::InvalidConfig, format!("invalid JSON import: {e}"))
                })?;
                cfg.normalize();
                let errs = cfg.validate();
                if !errs.is_empty() {
                    return Err(RpcError::with_details(
                        ErrorCode::InvalidConfig,
                        errs[0].message.clone(),
                        json!({ "errors": errs }),
                    ));
                }
                let rendered = config_to_toml_preserving(None, &cfg);
                let doc: DocumentMut = rendered.parse().map_err(|e| {
                    RpcError::new(ErrorCode::InternalError, format!("render TOML: {e}"))
                })?;
                (cfg, doc)
            }
            other => {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("unsupported import format '{other}' (expected 'toml' or 'json')"),
                ));
            }
        };

        let (final_cfg, changed) = {
            let mut guard = self.inner.0.lock().unwrap();
            let old = guard.config.clone();
            let (next_cfg, next_doc) = if replace {
                (incoming_cfg, incoming_doc)
            } else {
                // Merge incoming non-default sections onto existing doc preserving comments.
                let merged_text = config_to_toml_preserving(Some(&guard.doc), &incoming_cfg);
                let doc: DocumentMut = merged_text.parse().map_err(|e| {
                    RpcError::new(ErrorCode::InternalError, format!("merge TOML: {e}"))
                })?;
                (incoming_cfg, doc)
            };
            let diff = old.diff_sections(&next_cfg);
            if dry_run {
                return Ok((next_cfg, diff));
            }
            let text = next_doc.to_string();
            let fp = write_config_atomic_with_fp(&self.paths.config_file, text.as_bytes())
                .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write config: {e}")))?;
            guard.config = next_cfg.clone();
            guard.doc = next_doc;
            guard.last_written_fp = Some(fp);
            guard.dirty = false;
            guard.flush_deadline = None;
            (next_cfg, diff)
        };

        if !changed.is_empty() {
            self.emit_change(ConfigChangeEvent::Reloaded {
                source: "import".to_owned(),
                changed_sections: changed.clone(),
                config: Box::new(final_cfg.clone()),
            });
        }
        Ok((final_cfg, changed))
    }

    /// Runs idempotent §2.5 legacy migration from a macOS or Windows JSON snapshot.
    /// Never deletes or alters legacy storage.
    pub fn migrate_legacy(
        &self,
        source: LegacySource,
        legacy_snapshot: &Value,
        check_only: bool,
        force: bool,
    ) -> Result<MigrationReport, RpcError> {
        let mut guard = self.inner.0.lock().unwrap();
        let already_migrated = guard.state.migration.is_some() && self.paths.config_file.exists();
        if already_migrated && !force {
            return Ok(MigrationReport {
                source: source.as_str().to_owned(),
                already_migrated: true,
                migrated: false,
                would_migrate: false,
                legacy_preserved: true,
                keys_mapped: 0,
                secrets_extracted: 0,
                warnings: vec![
                    "already migrated (pass force=true to re-run migration from legacy snapshot)"
                        .to_owned(),
                ],
            });
        }

        let mut next_cfg = guard.config.clone();
        let mut next_state = guard.state.clone();
        let mut next_secrets = guard.secrets.clone();

        let report = migrate_legacy_snapshot(
            source,
            legacy_snapshot,
            &mut next_cfg,
            &mut next_state,
            &mut next_secrets,
            check_only,
        )?;

        if check_only {
            return Ok(report);
        }

        let rendered = config_to_toml_preserving(Some(&guard.doc), &next_cfg);
        let (_, validated_doc) = parse_and_validate_toml(&rendered).map_err(|errs| {
            RpcError::with_details(
                ErrorCode::InvalidConfig,
                "migrated config failed schema validation",
                json!({ "errors": errs }),
            )
        })?;

        let fp = write_config_atomic_with_fp(&self.paths.config_file, rendered.as_bytes())
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write config: {e}")))?;

        let state_bytes = serde_json::to_vec_pretty(&next_state)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("serialize state: {e}")))?;
        atomic_write_file(&self.paths.state_file, &state_bytes)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write state: {e}")))?;

        let secret_bytes = serde_json::to_vec_pretty(&next_secrets).map_err(|e| {
            RpcError::new(ErrorCode::InternalError, format!("serialize secrets: {e}"))
        })?;
        write_secrets_atomic(&self.paths.secrets_file, &secret_bytes)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write secrets: {e}")))?;

        guard.config = next_cfg;
        guard.doc = validated_doc;
        guard.state = next_state;
        guard.secrets = next_secrets;
        guard.last_written_fp = Some(fp);
        guard.dirty = false;
        guard.flush_deadline = None;

        Ok(report)
    }

    // ---- L2 state.json operations ----

    pub fn state_snapshot(&self) -> StateV1 {
        self.inner.0.lock().unwrap().state.clone()
    }

    pub fn update_state<F>(&self, f: F) -> io::Result<StateV1>
    where
        F: FnOnce(&mut StateV1),
    {
        let mut guard = self.inner.0.lock().unwrap();
        f(&mut guard.state);
        let bytes = serde_json::to_vec_pretty(&guard.state).map_err(io::Error::other)?;
        atomic_write_file(&self.paths.state_file, &bytes)?;
        Ok(guard.state.clone())
    }

    /// Deep-merges a JSON object patch into `state.json` and writes atomically.
    pub fn merge_state_json(&self, patch: &Value) -> Result<StateV1, RpcError> {
        let Some(patch_obj) = patch.as_object() else {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "state patch must be a JSON object",
            ));
        };
        let mut guard = self.inner.0.lock().unwrap();
        let mut current_val = serde_json::to_value(&guard.state)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))?;
        if let Value::Object(ref mut map) = current_val {
            for (k, v) in patch_obj {
                map.insert(k.clone(), v.clone());
            }
        }
        let next_state: StateV1 = serde_json::from_value(current_val)
            .map_err(|e| RpcError::new(ErrorCode::InvalidParams, format!("invalid state patch: {e}")))?;
        let bytes = serde_json::to_vec_pretty(&next_state)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))?;
        atomic_write_file(&self.paths.state_file, &bytes)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("write state.json: {e}")))?;
        guard.state = next_state.clone();
        Ok(next_state)
    }

    // ---- L3 secrets.json operations ----

    pub fn secrets_summary(&self) -> SecretsSummary {
        self.inner.0.lock().unwrap().secrets.summary()
    }

    pub fn get_ble_token(&self, monitor_id: &str) -> Option<String> {
        self.inner
            .0
            .lock()
            .unwrap()
            .secrets
            .ble_tokens
            .get(monitor_id)
            .cloned()
    }

    pub fn set_ble_token(&self, monitor_id: &str, token: Option<&str>) -> io::Result<()> {
        let mut guard = self.inner.0.lock().unwrap();
        match token.filter(|t| !t.is_empty()) {
            Some(tok) => {
                guard
                    .secrets
                    .ble_tokens
                    .insert(monitor_id.to_owned(), tok.to_owned());
            }
            None => {
                guard.secrets.ble_tokens.remove(monitor_id);
            }
        }
        let bytes = serde_json::to_vec_pretty(&guard.secrets).map_err(io::Error::other)?;
        write_secrets_atomic(&self.paths.secrets_file, &bytes)
    }

    pub fn get_peer_identity_secrets(&self) -> PeerIdentitySecrets {
        self.inner.0.lock().unwrap().secrets.peer_identity.clone()
    }

    pub fn set_peer_identity_secrets(&self, identity: PeerIdentitySecrets) -> io::Result<()> {
        let mut guard = self.inner.0.lock().unwrap();
        guard.secrets.peer_identity = identity;
        let bytes = serde_json::to_vec_pretty(&guard.secrets).map_err(io::Error::other)?;
        write_secrets_atomic(&self.paths.secrets_file, &bytes)
    }

    /// Executes an offline CLI config operation under exclusive advisory lock `config.lock` (§2.4).
    pub fn with_offline_lock<T, F>(paths: StoragePaths, f: F) -> Result<T, RpcError>
    where
        F: FnOnce(&StorageManager) -> Result<T, RpcError>,
    {
        let _lock = AdvisoryFileLock::acquire(&paths.config_lock_file).map_err(|e| {
            RpcError::new(
                ErrorCode::Conflict,
                format!("failed to acquire offline config lock: {e}"),
            )
        })?;
        let mgr = StorageManager::open(paths).map_err(|e| {
            RpcError::new(ErrorCode::InternalError, format!("open storage: {e}"))
        })?;
        let res = f(&mgr);
        let _ = mgr.flush_config_now();
        res
    }

    fn emit_change(&self, event: ConfigChangeEvent) {
        let cb = self.reload_cb.lock().unwrap().clone();
        if let Some(f) = cb {
            f(event);
        }
    }
}

impl Drop for StorageManager {
    fn drop(&mut self) {
        self.stop_watcher();
        {
            let (lock, cvar) = &*self.inner;
            let mut guard = lock.lock().unwrap();
            guard.shutdown = true;
            cvar.notify_all();
        }
        if let Some(handle) = self.flusher.lock().unwrap().take() {
            let _ = handle.join();
        }
    }
}

fn write_config_atomic_with_fp(path: &std::path::Path, bytes: &[u8]) -> io::Result<FileFingerprint> {
    atomic_write_file(path, bytes)?;
    let file_id = ipc_os::file_id_only(path)?;
    let blake3 = *blake3::hash(bytes).as_bytes();
    Ok(FileFingerprint { file_id, blake3 })
}

fn debounce_flush_loop(inner: Arc<(Mutex<InnerState>, Condvar)>, config_file: std::path::PathBuf) {
    let (lock, cvar) = &*inner;
    loop {
        let mut guard = lock.lock().unwrap();
        loop {
            if guard.shutdown {
                if guard.dirty {
                    let text = guard.doc.to_string();
                    if let Ok(fp) = write_config_atomic_with_fp(&config_file, text.as_bytes()) {
                        guard.last_written_fp = Some(fp);
                        guard.dirty = false;
                        guard.flush_deadline = None;
                    }
                }
                return;
            }
            if guard.dirty {
                if let Some(deadline) = guard.flush_deadline {
                    let now = Instant::now();
                    if now >= deadline {
                        break;
                    }
                    let wait = deadline.saturating_duration_since(now);
                    let (g, _) = cvar.wait_timeout(guard, wait).unwrap();
                    guard = g;
                } else {
                    break;
                }
            } else {
                guard = cvar.wait(guard).unwrap();
            }
        }

        // Flush while holding mutex so `last_written_fp` is updated before watcher can inspect it.
        let text = guard.doc.to_string();
        if let Ok(fp) = write_config_atomic_with_fp(&config_file, text.as_bytes()) {
            guard.last_written_fp = Some(fp);
            guard.dirty = false;
            guard.flush_deadline = None;
        } else {
            // Back off slightly on transient I/O error.
            guard.flush_deadline = Some(Instant::now() + CONFIG_WRITE_DEBOUNCE);
        }
    }
}

fn watch_loop(
    watcher: ParentDirWatcher,
    inner: Arc<(Mutex<InnerState>, Condvar)>,
    cb_slot: Arc<Mutex<Option<ConfigReloadCallback>>>,
    config_file: std::path::PathBuf,
) {
    loop {
        if watcher.is_stopped() || inner.0.lock().unwrap().shutdown {
            return;
        }
        match watcher.wait_event(Duration::from_secs(1)) {
            Ok(true) => {}
            Ok(false) => {
                if watcher.is_stopped() || inner.0.lock().unwrap().shutdown {
                    return;
                }
                continue;
            }
            Err(_) => {
                if watcher.is_stopped() || inner.0.lock().unwrap().shutdown {
                    return;
                }
                thread::sleep(Duration::from_millis(200));
                continue;
            }
        }

        // 250ms debounce to coalesce editor temp-file write + rename sequences (§2.4).
        thread::sleep(CONFIG_WATCH_DEBOUNCE);

        if watcher.is_stopped() || inner.0.lock().unwrap().shutdown {
            return;
        }
        if !config_file.exists() {
            continue;
        }
        let Ok((file_id, bytes)) = read_file_with_id(&config_file) else {
            continue;
        };
        let blake3 = *blake3::hash(&bytes).as_bytes();
        let observed_fp = FileFingerprint { file_id, blake3 };

        // Self-reload suppression: ignore if `(file_id, blake3)` matches our last write!
        {
            let guard = inner.0.lock().unwrap();
            if guard.last_written_fp == Some(observed_fp) {
                continue;
            }
            if guard
                .last_written_fp
                .is_some_and(|fp| fp.blake3 == observed_fp.blake3)
            {
                continue;
            }
        }

        let text = match String::from_utf8(bytes) {
            Ok(s) => s,
            Err(e) => {
                let ev = ConfigChangeEvent::ReloadFailed {
                    source: "file_watch".to_owned(),
                    errors: vec![ConfigValidationError::new(
                        "<utf8>",
                        format!("config.toml invalid UTF-8: {e}"),
                    )],
                };
                if let Some(cb) = cb_slot.lock().unwrap().clone() {
                    cb(ev);
                }
                continue;
            }
        };

        match parse_and_validate_toml(&text) {
            Ok((new_cfg, new_doc)) => {
                let changed = {
                    let mut guard = inner.0.lock().unwrap();
                    let diff = guard.config.diff_sections(&new_cfg);
                    guard.config = new_cfg.clone();
                    guard.doc = new_doc;
                    guard.last_written_fp = Some(observed_fp);
                    diff
                };
                if !changed.is_empty() {
                    if let Some(cb) = cb_slot.lock().unwrap().clone() {
                        cb(ConfigChangeEvent::Reloaded {
                            source: "file_watch".to_owned(),
                            changed_sections: changed,
                            config: Box::new(new_cfg),
                        });
                    }
                }
            }
            Err(errors) => {
                // CRITICAL §2.4: Keep current in-memory config untouched & NEVER overwrite user file!
                if let Some(cb) = cb_slot.lock().unwrap().clone() {
                    cb(ConfigChangeEvent::ReloadFailed {
                        source: "file_watch".to_owned(),
                        errors,
                    });
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::schema::UiTheme;
    use std::sync::atomic::AtomicUsize;

    #[test]
    fn debounced_write_suppresses_self_reload_and_external_edit_triggers_hot_reload() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let mgr = StorageManager::open(paths.clone()).unwrap();

        let watch_reloads = Arc::new(AtomicUsize::new(0));
        let watch_failures = Arc::new(AtomicUsize::new(0));
        let wr = Arc::clone(&watch_reloads);
        let wf = Arc::clone(&watch_failures);

        mgr.set_reload_callback(Some(Arc::new(move |ev| match ev {
            ConfigChangeEvent::Reloaded { source, .. } if source == "file_watch" => {
                wr.fetch_add(1, Ordering::SeqCst);
            }
            ConfigChangeEvent::ReloadFailed { source, .. } if source == "file_watch" => {
                wf.fetch_add(1, Ordering::SeqCst);
            }
            _ => {}
        })));
        mgr.start_watcher().unwrap();

        // Rapid debounced writes should coalesce and NOT trigger a `file_watch` self-reload!
        for depth in [40, 55, 65] {
            let mut m = BTreeMap::new();
            m.insert("ui.emboss_depth".into(), json!(depth));
            mgr.config_set(&m, false, false).unwrap();
        }
        // Wait for 300ms flush + 250ms watcher settle.
        thread::sleep(Duration::from_millis(750));
        assert_eq!(
            watch_reloads.load(Ordering::SeqCst),
            0,
            "self-writes must be suppressed by (file_id, blake3) fingerprint"
        );
        assert_eq!(mgr.config_snapshot().ui.emboss_depth, 65);

        // External atomic swap with valid edit MUST hot-reload via parent-dir watcher!
        let current_text = fs::read_to_string(&paths.config_file).unwrap();
        let modified = current_text.replace("theme = \"glass\"", "theme = \"soft\"");
        atomic_write_file(&paths.config_file, modified.as_bytes()).unwrap();

        let deadline = Instant::now() + Duration::from_secs(3);
        while watch_reloads.load(Ordering::SeqCst) == 0 && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(30));
        }
        assert_eq!(watch_reloads.load(Ordering::SeqCst), 1);
        assert_eq!(mgr.config_snapshot().ui.theme, UiTheme::Soft);

        // External edit with invalid TOML MUST emit ReloadFailed, keep Soft in memory,
        // and NEVER overwrite the user's broken file!
        let broken = "schema_version = 1\n[ui]\ntheme = \"invalid_theme_xyz\"\n";
        atomic_write_file(&paths.config_file, broken.as_bytes()).unwrap();

        let deadline2 = Instant::now() + Duration::from_secs(3);
        while watch_failures.load(Ordering::SeqCst) == 0 && Instant::now() < deadline2 {
            thread::sleep(Duration::from_millis(30));
        }
        assert!(watch_failures.load(Ordering::SeqCst) >= 1);
        assert_eq!(mgr.config_snapshot().ui.theme, UiTheme::Soft);
        assert_eq!(
            fs::read_to_string(&paths.config_file).unwrap(),
            broken,
            "engine must NEVER overwrite invalid user config.toml"
        );
    }

    #[test]
    fn offline_read_only_and_dry_run_never_create_config_toml() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        assert!(!paths.config_file.exists());

        // Offline config get
        let val = StorageManager::with_offline_lock(paths.clone(), |mgr| {
            mgr.config_get(Some("ui.theme"))
        })
        .unwrap();
        assert_eq!(val, json!("glass"));
        assert!(
            !paths.config_file.exists(),
            "offline config_get must not create config.toml"
        );

        // Offline config export
        let exported =
            StorageManager::with_offline_lock(paths.clone(), |mgr| mgr.export_config("toml"))
                .unwrap();
        assert!(exported.contains("schema_version = 1"));
        assert!(
            !paths.config_file.exists(),
            "offline config_export must not create config.toml"
        );

        // Offline config set --dry-run
        StorageManager::with_offline_lock(paths.clone(), |mgr| {
            let mut edits = BTreeMap::new();
            edits.insert("ui.theme".into(), json!("soft"));
            let (cfg, _) = mgr.config_set(&edits, true, false)?;
            assert_eq!(cfg.ui.theme, UiTheme::Soft);
            Ok(())
        })
        .unwrap();
        assert!(
            !paths.config_file.exists(),
            "offline config_set --dry-run must not create config.toml"
        );

        // Offline config migrate --check
        let report = StorageManager::with_offline_lock(paths.clone(), |mgr| {
            mgr.migrate_legacy(
                LegacySource::WindowsRegistry,
                &json!({ "DebugLogging": true }),
                true,
                false,
            )
        })
        .unwrap();
        assert!(report.would_migrate);
        assert!(!report.migrated);
        assert!(
            !paths.config_file.exists(),
            "offline config migrate --check must not create config.toml"
        );
    }
}
