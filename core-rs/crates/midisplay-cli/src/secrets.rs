//! Secret input hygiene helpers (§4.3).
//!
//! Enforces:
//! - BLE pairing tokens MUST NEVER be accepted via bare CLI flags (`--token`) or positional args.
//! - Accepted sources ONLY: `--token-stdin`, `--token-file <path>`, or `MIDISPLAY_BLE_TOKEN` env var.
//! - Secret material is held in `Zeroizing<String>` and zeroized on drop.
//! - Never blocks on an interactive TTY stdin.

use midisplay_control::{ErrorCode, RpcError};
use std::env;
use std::fs;
use std::io::{self, IsTerminal, Read};
use std::path::Path;
use zeroize::Zeroizing;

pub const BLE_TOKEN_ENV_VAR: &str = "MIDISPLAY_BLE_TOKEN";

/// Reads a BLE pairing token strictly from `--token-stdin`, `--token-file <path>`,
/// or the `MIDISPLAY_BLE_TOKEN` environment variable, zeroizing the buffer on drop.
pub fn read_ble_token_secret(
    from_stdin: bool,
    token_file: Option<&Path>,
) -> Result<Zeroizing<String>, RpcError> {
    if from_stdin && token_file.is_some() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "specify only one of --token-stdin or --token-file",
        ));
    }

    let raw = if from_stdin {
        if io::stdin().is_terminal() {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "--token-stdin requires piped stdin input (interactive TTY stdin is rejected)",
            ));
        }
        let mut buf = Zeroizing::new(String::new());
        io::stdin().read_to_string(&mut buf).map_err(|e| {
            RpcError::new(
                ErrorCode::InternalError,
                format!("failed to read BLE token from stdin: {e}"),
            )
        })?;
        buf
    } else if let Some(path) = token_file {
        let content = fs::read_to_string(path).map_err(|e| {
            RpcError::new(
                ErrorCode::NotFound,
                format!("failed to read BLE token file '{}': {e}", path.display()),
            )
        })?;
        Zeroizing::new(content)
    } else {
        match env::var(BLE_TOKEN_ENV_VAR) {
            Ok(val) => Zeroizing::new(val),
            Err(_) => {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!(
                        "BLE token required via --token-stdin, --token-file <path>, or {BLE_TOKEN_ENV_VAR} env var (bare --token CLI arguments are forbidden)"
                    ),
                ));
            }
        }
    };

    let trimmed = Zeroizing::new(raw.trim_end_matches(&['\r', '\n'][..]).trim().to_owned());
    if trimmed.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "BLE token cannot be empty",
        ));
    }
    Ok(trimmed)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_ble_token_from_file_and_rejects_empty_or_conflicting_sources() {
        let tmp = tempfile::tempdir().unwrap();
        let tok_file = tmp.path().join("ble.tok");
        fs::write(&tok_file, "  super-secret-ble-token-1234 \r\n").unwrap();

        let tok = read_ble_token_secret(false, Some(&tok_file)).unwrap();
        assert_eq!(tok.as_str(), "super-secret-ble-token-1234");

        // Conflict rejected
        let err = read_ble_token_secret(true, Some(&tok_file)).unwrap_err();
        assert_eq!(err.error_code(), ErrorCode::InvalidParams);

        // Empty file rejected
        let empty_file = tmp.path().join("empty.tok");
        fs::write(&empty_file, "   \n").unwrap();
        let err = read_ble_token_secret(false, Some(&empty_file)).unwrap_err();
        assert_eq!(err.error_code(), ErrorCode::InvalidParams);
    }
}
