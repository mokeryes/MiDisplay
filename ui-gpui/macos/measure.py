"""Measure process start through GPUI scene construction. Not a presentation timer."""
import json
import math
import re
import subprocess
import time
from pathlib import Path

root = Path(__file__).resolve().parents[2]
binary = root / "build/MiDisplay-G2.app/Contents/MacOS/MiDisplay-G2"
log = root / "build/g2-measure.log"
def run(mode, output):
    start = time.perf_counter_ns()
    samples = []
    with subprocess.Popen([binary,mode],stderr=subprocess.PIPE,text=True) as p:
        for line in p.stderr:
            end = time.perf_counter_ns()
            output.write(line)
            match = re.match(r'draw role=1 index=0 scale=[0-9.]+ cpu_us=(\d+)',line)
            if match:
                samples.append((end-start)/1e6 if mode=="--cold" else int(match[1])/1000)
        if p.wait() or len(samples)!=(1 if mode=="--cold" else 100):
            raise RuntimeError("probe failed, see build/g2-measure.log")
    return samples

def summary(times):
    s=sorted(times)
    return dict(n=len(s),p50_ms=round(s[math.ceil(.5*len(s))-1],3),
                p95_ms=round(s[math.ceil(.95*len(s))-1],3),max_ms=round(max(s),3),
                samples_ms=[round(t,3) for t in times])
with log.open("w") as out:
    cold=[run("--cold",out)[0] for _ in range(10)]
    hot=run("--bench",out)
print(json.dumps(dict(launch_to_draw=summary(cold),rebuild_to_draw=summary(hot)),indent=2))
