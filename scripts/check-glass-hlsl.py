#!/usr/bin/env python3
"""Compile every MiDisplay D3D11 HLSL entry, including both glass stages.

Run with Python 3 and either the Windows SDK's fxc.exe or glslc (shaderc).
glslc checks HLSL syntax and generates SPIR-V. That output is not DXBC and
cannot replace an FXC Shader Model 4.1 build or a Windows D3D11 runtime test.
No generated artifacts are written to the repository or used in release builds.
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RENDERER = ROOT / "third_party" / "gpui_renderer_d3d11"
SHADER = RENDERER / "src" / "shaders.hlsl"
INCLUDE = ROOT / "third_party" / "glass"


def shader_entries():
    # Follow the same module and stage tables as cargo build. Require every
    # compiled object to also be referenced by the Rust renderer and vice versa.
    source = (RENDERER / "build.rs").read_text(encoding="utf-8")

    def table(name):
        match = re.search(rf"const {name}:[^=]+=[\s]*\[(.*?)\];", source, re.S)
        if not match:
            raise ValueError(f"Missing build.rs {name} table")
        return match.group(1)

    modules = re.findall(r'"(\w+)"', table("SHADER_MODULES"))
    stages = re.findall(r'\("(\w+)",\s*"(\w+)"\)', table("SHADER_STAGES"))
    if "glass" not in modules or set(stages) != {("vertex", "vs"), ("fragment", "ps")}:
        raise ValueError("Missing required glass vertex or fragment stage")
    entries = [(f"{m}_{stage}", stage, f"{m}_{target}", target)
               for m in modules for stage, target in stages]
    renderer = (RENDERER / "src" / "directx_renderer.rs").read_text(encoding="utf-8")
    objects = re.findall(r'compiled_shader!\("(\w+)"\)', renderer)
    if sorted(objects) != sorted(obj for _, _, obj, _ in entries):
        raise ValueError("D3D11 embedded shader objects do not match build.rs")
    return entries


def main():
    fxc = os.environ.get("GPUI_FXC_PATH") or shutil.which("fxc.exe")
    compiler = fxc or shutil.which("glslc")
    if not compiler:
        sys.exit("Install glslc or set GPUI_FXC_PATH to the Windows SDK's fxc.exe")
    entries = shader_entries()
    with tempfile.TemporaryDirectory(prefix="midisplay-hlsl-") as scratch:
        for name, stage, obj, target in entries:
            if fxc:
                out = Path(scratch) / (obj + ".cso")
                args = ["/nologo", "/T", target + "_4_1", "/E", name, "/Fo",
                        out, "/O3", "/I", INCLUDE, SHADER]
                magic = b"DXBC"
            else:
                out = Path(scratch) / (obj + ".spv")
                args = ["-x", "hlsl", "-fshader-stage=" + stage, "-fentry-point=" + name,
                        "-I", INCLUDE, "-Werror", SHADER, "-o", out]
                magic = bytes.fromhex("03 02 23 07")
            print(f"Checking {name}", flush=True)
            subprocess.run([compiler, *args], check=True)
            if not out.read_bytes().startswith(magic):
                raise ValueError(f"{name} produced an invalid shader object")
    result = "FXC SM 4.1" if fxc else "glslc SPIR-V, no FXC/D3D11 runtime coverage"
    print(f"PASS {len(entries)} shader entries ({result})")


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.CalledProcessError, ValueError) as exc:
        sys.exit(f"Shader check failed — {exc}")
