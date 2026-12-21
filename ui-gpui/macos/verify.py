"""Exercise the isolated G2 bundle. Only GPUI surfaces are captured."""
import argparse
from pathlib import Path
import os
import re
import struct
import subprocess as sp
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--idle", action="store_true", help="also sample one hidden window for 10 min")
parser.add_argument("--stage", action="store_true")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
out = root / "build"
app = (out / "stage" if args.stage else out) / "MiDisplay-G2.app"
binary = app / "Contents/MacOS/MiDisplay-G2"
sp.run(["codesign", "--verify", "--deep", "--strict", app], check=True)
dr = sp.check_output(["codesign", "-dr", "-", app], stderr=sp.STDOUT, text=True)
assert 'identifier "com.midisplay.app.g2"' in dr and "cdhash" not in dr
assert sp.check_output(["lipo", "-archs", binary], text=True).strip() == "arm64"


def sample(pid):
    return sp.check_output(
        ["ps", "-p", str(pid), "-o", "etime=,rss=,pcpu=,time="], text=True
    ).strip()


with tempfile.TemporaryDirectory(dir=out) as temp:
    run = sp.run([binary, "--smoke"], timeout=45, check=True, text=True,
                 env=dict(os.environ, MIDISPLAY_G2_SNAPSHOTS=temp), stderr=sp.PIPE)
    (out / "g2-smoke.log").write_text(run.stderr)
    print(run.stderr)
    assert "smoke failures=0" in run.stderr and "quit failures=0" in run.stderr
    assert "FAIL" not in run.stderr and "rejected" not in run.stderr
    captures = out / "captures"
    captures.mkdir(exist_ok=True)
    frames = list(Path(temp).glob("*.png"))
    assert len(frames) == run.stderr.count("pass edge bounds") + 3
    for path in frames:
        width, height = struct.unpack(">II", path.read_bytes()[16:24])
        if path.name.startswith("1-"):
            scale = float(re.search(r"window=1 .*?scale=([0-9.]+)", run.stderr)[1])
            assert (width, height) == (388 * scale, 620 * scale)
        print(path.name, width, height)
        path.replace(captures / path.name)

with sp.Popen([binary, "--cycles"], stderr=sp.PIPE, text=True) as process:
    rows = []
    for line in process.stderr:
        if "settled cycles=" in line:
            stats = sample(process.pid)
            assert int(stats.split()[1]) > 0 and "retained=0" in line
            rows.append(line.strip() + " " + stats)
        if "FAIL" in line or "rejected" in line:
            raise RuntimeError(line)
    assert process.wait() == 0 and len(rows) == 4
    print(*rows, sep="\n")
    (out / "cycles.txt").write_text("\n".join(rows) + "\n")

with tempfile.TemporaryDirectory(dir=out) as temp:
    gallery = sp.run([binary, "--gallery"], timeout=45, check=True, text=True,
                     env=dict(os.environ, MIDISPLAY_G2_SNAPSHOTS=temp), stderr=sp.PIPE)
    assert "quit failures=0" in gallery.stderr and "FAIL" not in gallery.stderr
    dest = out / "gallery"
    dest.mkdir(exist_ok=True)
    for suffix in ["1-1", "2-0"]:
        frames = [Path(temp) / f"{i}-{suffix}.png" for i in range(1, 13)]
        assert len({path.read_bytes() for path in frames}) == 12, "stale or missing frames"
        for path in frames:
            path.replace(dest / path.name)
    print("24 panel and center renders passed")

exercise = sp.run([binary, "--exercise"], timeout=12, check=True, text=True, stderr=sp.PIPE)
(out / "exercise.log").write_text(exercise.stderr)
assert "pass edge grip drag updates shared layout" in exercise.stderr
assert "pass calibration closed" in exercise.stderr
assert "pass keyboard selects collaboration" in exercise.stderr
assert "pass menu route reuses center" in exercise.stderr and "quit failures=0" in exercise.stderr
print("AppKit menu, keyboard and single-window checks passed")

if args.idle:
    with (out / "idle.log").open("w") as log, sp.Popen([binary, "--idle"], stderr=log) as process:
        with (out / "idle-samples.txt").open("w") as stream:
            while process.poll() is None:
                print(sample(process.pid), file=stream, flush=True)
                try:
                    process.wait(timeout=10)
                except sp.TimeoutExpired:
                    pass
        assert process.returncode == 0
    assert "hidden end" in (out / "idle.log").read_text()
