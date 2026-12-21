//! Build script for `midisplay-audio`.
//!
//! Independently compiles:
//! - `third_party/webrtc_aec3/src/midisplay_aec3.cc` as `midisplay_aec3_bundled`
//!   when the `bundled-aec3` Cargo feature is enabled.
//! - `third_party/libopus` (trimmed Xiph `opus` v1.5.2 pure C99 48 kHz 5 ms CELT)
//!   as `midisplay_opus_bundled` when the `bundled-opus` Cargo feature is enabled.

use std::env;
use std::path::{Path, PathBuf};

fn main() {
    let manifest_dir =
        PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be set"));
    let target = env::var("TARGET").expect("TARGET must be set");

    if env::var_os("CARGO_FEATURE_BUNDLED_AEC3").is_some() {
        build_bundled_aec3(&manifest_dir, &target);
    }

    if env::var_os("CARGO_FEATURE_BUNDLED_OPUS").is_some() {
        build_bundled_opus(&manifest_dir, &target);
    }
}

fn build_bundled_aec3(manifest_dir: &Path, target: &str) {
    let aec3_root = manifest_dir.join("../../../third_party/webrtc_aec3");
    let src = aec3_root.join("src/midisplay_aec3.cc");
    let inc = aec3_root.join("include");
    let hdr = inc.join("midisplay_aec3.h");

    println!("cargo:rerun-if-changed={}", src.display());
    println!("cargo:rerun-if-changed={}", hdr.display());

    let mut build = cc::Build::new();
    build.cpp(true).file(&src).include(&inc);

    if target.contains("windows-msvc") {
        // Match MonitorSwitch.vcxproj dynamic CRT (/MD) and disable C++ exceptions & RTTI.
        build
            .flag("/std:c++17")
            .flag("/O2")
            .flag("/MD")
            .flag("/EHs-c-")
            .define("_HAS_EXCEPTIONS", "0")
            .flag("/GR-");
    } else {
        build
            .flag("-std=c++17")
            .flag("-O3")
            .flag("-fno-exceptions")
            .flag("-fno-rtti");
        if target.contains("aarch64") {
            build.define("WEBRTC_HAS_NEON", None);
        }
        if target.contains("linux-gnu") || target.contains("linux-ohos") {
            build.flag("-fPIC");
        }
    }

    build.compile("midisplay_aec3_bundled");
}

fn build_bundled_opus(manifest_dir: &Path, target: &str) {
    const CELT_SOURCES: &[&str] = &[
        "bands.c",
        "celt.c",
        "celt_decoder.c",
        "celt_encoder.c",
        "celt_lpc.c",
        "cwrs.c",
        "entcode.c",
        "entdec.c",
        "entenc.c",
        "kiss_fft.c",
        "laplace.c",
        "mathops.c",
        "mdct.c",
        "modes.c",
        "pitch.c",
        "quant_bands.c",
        "rate.c",
        "vq.c",
    ];

    const CELT_HEADERS: &[&str] = &[
        "_kiss_fft_guts.h",
        "arch.h",
        "bands.h",
        "celt.h",
        "celt_lpc.h",
        "cpu_support.h",
        "cwrs.h",
        "ecintrin.h",
        "entcode.h",
        "entdec.h",
        "entenc.h",
        "float_cast.h",
        "kiss_fft.h",
        "laplace.h",
        "mathops.h",
        "mdct.h",
        "mfrngcod.h",
        "modes.h",
        "os_support.h",
        "pitch.h",
        "quant_bands.h",
        "rate.h",
        "stack_alloc.h",
        "static_modes_float.h",
        "vq.h",
    ];

    const PUBLIC_HEADERS: &[&str] = &[
        "midisplay_opus.h",
        "opus_custom.h",
        "opus_defines.h",
        "opus_types.h",
    ];

    let opus_root = manifest_dir.join("../../../third_party/libopus");
    let celt_dir = opus_root.join("celt");
    let inc_dir = opus_root.join("include");
    let wrapper_src = opus_root.join("src/midisplay_opus.c");

    println!("cargo:rerun-if-changed={}", wrapper_src.display());
    for hdr in PUBLIC_HEADERS {
        println!("cargo:rerun-if-changed={}", inc_dir.join(hdr).display());
    }
    for hdr in CELT_HEADERS {
        println!("cargo:rerun-if-changed={}", celt_dir.join(hdr).display());
    }

    let mut build = cc::Build::new();
    build
        .include(&inc_dir)
        .include(&celt_dir)
        .file(&wrapper_src)
        .define("OPUS_BUILD", None)
        .define("SMALL_FOOTPRINT", None)
        .warnings(false);

    for src in CELT_SOURCES {
        let path = celt_dir.join(src);
        println!("cargo:rerun-if-changed={}", path.display());
        build.file(path);
    }

    if target.contains("windows-msvc") {
        // Match MonitorSwitch.vcxproj dynamic CRT (/MD) and use stack _alloca (thread-safe, zero heap).
        build
            .flag("/O2")
            .flag("/MD")
            .define("USE_ALLOCA", None)
            .define("_CRT_SECURE_NO_WARNINGS", None);
    } else {
        build
            .flag("-std=c99")
            .flag("-Os")
            .flag("-ffunction-sections")
            .flag("-fdata-sections")
            .flag("-fvisibility=hidden")
            .define("VAR_ARRAYS", None)
            .define("HAVE_LRINTF", None)
            .define("HAVE_LRINT", None);
        if target.contains("linux-gnu") || target.contains("linux-ohos") {
            build.flag("-fPIC");
        }
    }

    build.compile("midisplay_opus_bundled");
}
