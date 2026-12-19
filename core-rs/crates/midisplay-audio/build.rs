//! Build script for `midisplay-audio`.
//!
//! Compiles `third_party/webrtc_aec3/src/midisplay_aec3.cc` as a static C++17 library
//! (`midisplay_aec3_bundled`) ONLY when the `bundled-aec3` Cargo feature is enabled.

use std::env;
use std::path::PathBuf;

fn main() {
    if env::var_os("CARGO_FEATURE_BUNDLED_AEC3").is_none() {
        return;
    }

    let manifest_dir =
        PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be set"));
    let aec3_root = manifest_dir.join("../../../third_party/webrtc_aec3");
    let src = aec3_root.join("src/midisplay_aec3.cc");
    let inc = aec3_root.join("include");
    let hdr = inc.join("midisplay_aec3.h");

    println!("cargo:rerun-if-changed={}", src.display());
    println!("cargo:rerun-if-changed={}", hdr.display());

    let target = env::var("TARGET").expect("TARGET must be set");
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
