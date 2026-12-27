"""Report platform-filtered Cargo metadata, including build-time dependencies."""
import csv
import json
import subprocess
import sys
from pathlib import Path

root = Path(__file__).resolve().parent
cargo = subprocess.check_output(
    ["rustup", "which", "--toolchain", "1.100.1", "cargo"], text=True
).strip()
rows = {}
for target, extra in (("aarch64-apple-darwin", ["--features", "snapshots"]),
                      ("x86_64-pc-windows-msvc", [])):
    meta = json.loads(subprocess.check_output(
        [cargo, "metadata", "--locked", "--format-version", "1",
         "--filter-platform", target, *extra], cwd=root
    ))
    for p in meta["packages"]:
        if p["source"] or p["name"] in {"gpui_platform_apple", "gpui_renderer_d3d11"}:
            key = (p["name"], p["version"], p["license"] or "REVIEW")
            rows.setdefault(key, []).append(target)
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["name", "version", "license", "targets"])
for key, targets in sorted(rows.items()):
    out.writerow([*key, " ".join(targets)])
