#![forbid(unsafe_code)]

//! Compile-time/CI Workspace DAG Guard (RUST_CORE_SPEC §2.4).
//!
//! Verifies that all 10 active workspace crates strictly obey the layered DAG,
//! that L2 domain crates never depend on each other, and that banned crates
//! never enter the dependency graph.

use cargo_metadata::MetadataCommand;
use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;

const EXPECTED_MEMBERS: &[&str] = &[
    "midisplay-proto",
    "midisplay-crypto",
    "midisplay-clock",
    "midisplay-net",
    "midisplay-audio",
    "midisplay-display-sync",
    "midisplay-synergy",
    "midisplay-runtime",
    "midisplay-control",
    "midisplay-cli",
    "midisplay-ffi-c",
    "midisplay-sim",
];

const L2_CRATES: &[&str] = &[
    "midisplay-net",
    "midisplay-audio",
    "midisplay-display-sync",
    "midisplay-synergy",
];

const ALLOWED_EDGES: &[(&str, &[&str])] = &[
    ("midisplay-proto", &[]),
    ("midisplay-crypto", &[]),
    ("midisplay-clock", &["midisplay-proto"]),
    (
        "midisplay-net",
        &["midisplay-proto", "midisplay-crypto", "midisplay-clock"],
    ),
    ("midisplay-audio", &["midisplay-proto", "midisplay-clock"]),
    (
        "midisplay-display-sync",
        &["midisplay-proto", "midisplay-clock"],
    ),
    ("midisplay-synergy", &["midisplay-proto", "midisplay-clock"]),
    (
        "midisplay-runtime",
        &[
            "midisplay-net",
            "midisplay-audio",
            "midisplay-display-sync",
            "midisplay-synergy",
            "midisplay-clock",
            "midisplay-crypto",
            "midisplay-proto",
        ],
    ),
    ("midisplay-control", &["midisplay-proto"]),
    ("midisplay-cli", &["midisplay-control", "midisplay-proto"]),
    (
        "midisplay-ffi-c",
        &[
            "midisplay-runtime",
            "midisplay-proto",
            "midisplay-clock",
            "midisplay-control",
        ],
    ),
    (
        "midisplay-sim",
        &[
            "midisplay-runtime",
            "midisplay-net",
            "midisplay-clock",
            "midisplay-audio",
            "midisplay-display-sync",
            "midisplay-proto",
            "midisplay-synergy",
            "midisplay-control",
            "midisplay-ffi-c",
        ],
    ),
];

const BANNED_CRATES: &[&str] = &[
    "openssl",
    "openssl-sys",
    "native-tls",
    "ring",
    "aws-lc-sys",
    "aws-lc-rs",
    "tokio",
    "async-std",
    "audiopus_sys",
    "opus-sys",
];

#[test]
fn workspace_dag_strictly_obeys_allowed_edges_and_l2_isolation() {
    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    let workspace_manifest = manifest_dir
        .parent()
        .and_then(|p| p.parent())
        .expect("core-rs workspace root")
        .join("Cargo.toml");

    let metadata = MetadataCommand::new()
        .manifest_path(&workspace_manifest)
        .exec()
        .expect("cargo metadata failed");

    let workspace_member_ids: BTreeSet<_> = metadata.workspace_members.iter().cloned().collect();
    let workspace_packages: BTreeMap<String, _> = metadata
        .packages
        .iter()
        .filter(|pkg| workspace_member_ids.contains(&pkg.id))
        .map(|pkg| (pkg.name.to_string(), pkg))
        .collect();

    let expected_set: BTreeSet<String> = EXPECTED_MEMBERS.iter().map(|s| (*s).to_owned()).collect();
    let actual_set: BTreeSet<String> = workspace_packages.keys().cloned().collect();
    assert_eq!(
        actual_set, expected_set,
        "workspace members must match the exact 12 active crates"
    );

    let allowed_map: BTreeMap<&str, BTreeSet<&str>> = ALLOWED_EDGES
        .iter()
        .map(|(from, tos)| (*from, tos.iter().copied().collect()))
        .collect();
    let l2_set: BTreeSet<&str> = L2_CRATES.iter().copied().collect();

    for (pkg_name, pkg) in &workspace_packages {
        let allowed = allowed_map
            .get(pkg_name.as_str())
            .unwrap_or_else(|| panic!("missing ALLOWED_EDGES entry for {pkg_name}"));

        for dep in &pkg.dependencies {
            let dep_name = dep.name.as_str();
            if workspace_packages.contains_key(dep_name) {
                assert!(
                    allowed.contains(dep_name),
                    "forbidden internal DAG edge: {pkg_name} -> {dep_name}"
                );
                if l2_set.contains(pkg_name.as_str()) {
                    assert!(
                        !l2_set.contains(dep_name),
                        "L2 sibling dependency forbidden: {pkg_name} -> {dep_name}"
                    );
                }
            }
        }
    }

    // Verify no banned crate appears anywhere in the resolved dependency graph.
    let banned_set: BTreeSet<&str> = BANNED_CRATES.iter().copied().collect();
    for pkg in &metadata.packages {
        assert!(
            !banned_set.contains(pkg.name.as_str()),
            "banned dependency found in workspace graph: {}",
            pkg.name
        );
    }
}
