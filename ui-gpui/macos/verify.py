"""Exercise the isolated G1 bundle. Only GPUI surfaces are captured."""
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
app = (out / "stage" if args.stage else out) / "MiDisplay-G1.app"
binary = app / "Contents/MacOS/MiDisplay-G1"
sp.run(["codesign", "--verify", "--deep", "--strict", app], check=True)
dr = sp.check_output(["codesign", "-dr", "-", app], stderr=sp.STDOUT, text=True)
assert 'identifier "com.midisplay.app.g1"' in dr and "cdhash" not in dr
assert sp.check_output(["lipo", "-archs", binary], text=True).strip() == "arm64"


def sample(pid):
    return sp.check_output(
        ["ps", "-p", str(pid), "-o", "etime=,rss=,pcpu=,time="], text=True
    ).strip()


with tempfile.TemporaryDirectory(dir=out) as temp:
    run = sp.run([binary, "--smoke"], timeout=45, check=True, text=True,
                 env=dict(os.environ, MIDISPLAY_G1_SNAPSHOTS=temp), stderr=sp.PIPE)
    (out / "g1-smoke.log").write_text(run.stderr)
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
