"""Verify frozen references and the scope of the legacy inventory."""
import csv, hashlib, re, subprocess
from pathlib import Path
root = Path(__file__).resolve().parents[2]
for line in (root / "docs/gpui/baseline.sha256").read_text().splitlines():
    sha, path = line.split("  ")
    assert hashlib.sha256((root / path).read_bytes()).hexdigest() == sha, path
with (root / "docs/GPUI-MIGRATION.csv").open(encoding="utf-8-sig") as f:
    rows = list(csv.reader(f))[1:]
assert len(rows) == len({r[0] for r in rows}) == 100
files = set(subprocess.check_output(["git","ls-tree","-r","--name-only","41f2883"],cwd=root,text=True).splitlines())
for row in rows:
    assert len(row)==11 and row[7], row[0]
    for col in row[5:7]:
        for name in re.findall(r'〔([^#〕]+)', col):
            assert name in files, name
print("OK: frozen HTML/assets, 100 unique legacy capabilities and their source paths")
