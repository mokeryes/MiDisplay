//! Build script generating C99 header `midisplay_core.h` via embedded `cbindgen`.
//!
//! Always writes to `$OUT_DIR/midisplay_core.h` so parallel cross-arch builds
//! (`arm64` / `x86_64`) never race on the source tree. Updates the committed
//! `core-rs/include/midisplay_core.h` and `module.modulemap` only when
//! `MIDISPLAY_UPDATE_HEADER=1` or when the committed header does not yet exist.

use std::env;
use std::fs;
use std::path::PathBuf;

const MODULE_MAP_CONTENT: &str = "module MiDisplayCoreFFI [system] {\n    header \"midisplay_core.h\"\n    export *\n}\n";

const STATIC_ASSERTS_BLOCK: &str = r#"#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent ABI size drift");
_Static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent ABI size drift");
_Static_assert(sizeof(MdRenderResult) == 12, "MdRenderResult ABI size drift");
_Static_assert(sizeof(MdAudioEndpointTelemetry) == 80, "MdAudioEndpointTelemetry ABI size drift");
_Static_assert(sizeof(MdActiveAgentSessionSummary) == 152, "MdActiveAgentSessionSummary ABI size drift");
_Static_assert(sizeof(MdCoreSnapshotHeader) == 32, "MdCoreSnapshotHeader ABI size drift");
_Static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod ABI size drift");
_Static_assert(sizeof(MdV2Record) == 16, "MdV2Record ABI size drift");
_Static_assert(sizeof(MdV2Batch) == 32, "MdV2Batch ABI size drift");
#elif defined(__cplusplus)
static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent ABI size drift");
static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent ABI size drift");
static_assert(sizeof(MdRenderResult) == 12, "MdRenderResult ABI size drift");
static_assert(sizeof(MdAudioEndpointTelemetry) == 80, "MdAudioEndpointTelemetry ABI size drift");
static_assert(sizeof(MdActiveAgentSessionSummary) == 152, "MdActiveAgentSessionSummary ABI size drift");
static_assert(sizeof(MdCoreSnapshotHeader) == 32, "MdCoreSnapshotHeader ABI size drift");
static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod ABI size drift");
static_assert(sizeof(MdV2Record) == 16, "MdV2Record ABI size drift");
static_assert(sizeof(MdV2Batch) == 32, "MdV2Batch ABI size drift");
#endif
"#;

const INCLUDE_GUARD_ENDIF: &str = "#endif  /* MIDISPLAY_CORE_H */";

fn main() {
    let manifest_dir =
        PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR not set"));
    let workspace_root = manifest_dir
        .parent()
        .and_then(|p| p.parent())
        .expect("workspace root not found");
    let config_path = workspace_root.join("cbindgen.toml");
    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR not set"));
    let out_header = out_dir.join("midisplay_core.h");

    println!("cargo:rerun-if-changed={}", config_path.display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/lib.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/media.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/file_chunk.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/native_state.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/control.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/types.rs").display());
    println!("cargo:rerun-if-changed={}", manifest_dir.join("src/os_clock.rs").display());
    println!("cargo:rerun-if-env-changed=MIDISPLAY_UPDATE_HEADER");

    let config = cbindgen::Config::from_file(&config_path)
        .unwrap_or_else(|e| panic!("failed to load {}: {e}", config_path.display()));

    let bindings = cbindgen::Builder::new()
        .with_crate(&manifest_dir)
        .with_config(config)
        .generate()
        .expect("cbindgen failed to generate midisplay_core.h");

    let mut rendered = Vec::new();
    bindings.write(&mut rendered);
    let raw_header = String::from_utf8(rendered)
        .expect("cbindgen output must be valid UTF-8")
        .replace("\r\n", "\n");
    let guard_idx = raw_header
        .rfind(INCLUDE_GUARD_ENDIF)
        .expect("midisplay_core.h missing MIDISPLAY_CORE_H include guard #endif");
    let mut header_text = String::with_capacity(raw_header.len() + STATIC_ASSERTS_BLOCK.len() + 2);
    header_text.push_str(&raw_header[..guard_idx]);
    header_text.push_str(STATIC_ASSERTS_BLOCK);
    header_text.push('\n');
    header_text.push_str(&raw_header[guard_idx..]);

    fs::write(&out_header, &header_text)
        .unwrap_or_else(|e| panic!("failed to write {}: {e}", out_header.display()));

    let include_dir = workspace_root.join("include");
    let committed_header = include_dir.join("midisplay_core.h");
    let committed_modulemap = include_dir.join("module.modulemap");

    let force_update = env::var("MIDISPLAY_UPDATE_HEADER")
        .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        .unwrap_or(false);

    if force_update || !committed_header.exists() {
        fs::create_dir_all(&include_dir)
            .unwrap_or_else(|e| panic!("failed to create {}: {e}", include_dir.display()));
        fs::write(&committed_header, &header_text)
            .unwrap_or_else(|e| panic!("failed to write {}: {e}", committed_header.display()));
    }

    if force_update || !committed_modulemap.exists() {
        fs::create_dir_all(&include_dir)
            .unwrap_or_else(|e| panic!("failed to create {}: {e}", include_dir.display()));
        fs::write(&committed_modulemap, MODULE_MAP_CONTENT)
            .unwrap_or_else(|e| panic!("failed to write {}: {e}", committed_modulemap.display()));
    }
}
