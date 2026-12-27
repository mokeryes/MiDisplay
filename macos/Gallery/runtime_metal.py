#!/usr/bin/env python3
"""Embed the pinned IPR Metal shaders for Macs without an offline metallib tool."""
import argparse
from pathlib import Path
import re


def shader_source(directory):
    # IPR headers use pragma once. Inline them once; MTLDevice takes source
    # text and has no search path for the project's private shader headers.
    seen = set()

    def read(name):
        if name in seen:
            return ""
        seen.add(name)
        result = [f'#line 1 "{name}"']
        for line_no, line in enumerate((directory / name).read_text().splitlines(), 1):
            include = re.fullmatch(r'#include "(\w+\.h)"', line)
            if include:
                result.extend([read(include[1]), f'#line {line_no + 1} "{name}"'])
            else:
                result.append("" if line == "#pragma once" else line)
        return "\n".join(result)

    units = []
    for path in sorted(directory.glob("*.metal")):
        unit = read(path.name)
        # Private helpers duplicated in the two glass translation units
        # need distinct names in the single in-memory library.
        if path.name == "GlassForeground.metal":
            unit = re.sub(r'\b(kEps|projectNormalToUV|dispersionAxisUV|bevelDisplacement)\b',
                          r'iprForeground_\1', unit)
        if "#pragma METAL fp math_mode(safe)" in unit:
            unit += "\n#pragma METAL fp math_mode(fast)"
        units.append(unit)
    if not units:
        raise ValueError(f"No IPR shaders under {directory}")
    return "\n".join(units)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("metal", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source = shader_source(args.metal / "Shaders")
    original = (args.metal / "ShaderResources.mm").read_text()
    needle = 'library_ = [device newDefaultLibraryWithBundle:[NSBundle ipr_moduleBundle] error:&error];'
    if original.count(needle) != 1 or ')IPRShader"' in source:
        raise ValueError("Unexpected IPR version or shader delimiter")
    replacement = '''static const char shaders[] = R"IPRShader(
''' + source + '''
)IPRShader";
    NSString *source = [[NSString alloc] initWithBytes:shaders
                                               length:sizeof(shaders)-1
                                             encoding:NSUTF8StringEncoding];
    library_ = [device newLibraryWithSource:source options:nil error:&error];'''
    args.output.parent.mkdir(exist_ok=True, parents=True)
    args.output.write_text(original.replace(needle, replacement))


if __name__ == "__main__":
    main()
