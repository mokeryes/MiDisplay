"""Exercise only the local signed GPUI build, with the actual Mac services running."""
import argparse
import ctypes
import json
import math
import os
from pathlib import Path
import re
import subprocess as sp
import time

root = Path(__file__).resolve().parents[2]
app = root / 'build/g4/MiDisplay.app'
binary = app / 'Contents/MacOS/MiDisplay'
output = root / 'build/g9-results.json'
data = {}

def save():
    output.write_text(json.dumps(data, indent=2) + '\n')

def stats(values):
    s = sorted(values)
    return {name:round(s[math.ceil(len(s) * pct) - 1], 3)
            for name, pct in [('p50_ms',.5), ('p95_ms',.95), ('max_ms',1)]} | {'n':len(s)}

def usage(pid):
    # Darwin rusage_info_v4 prefix, UUID followed by 35 uint64 values.
    raw = (ctypes.c_uint64 * 37)()
    if ctypes.CDLL('/usr/lib/libproc.dylib').proc_pid_rusage(pid,4,ctypes.byref(raw)) != 0:
        return {}
    return dict(package_wakeups=raw[4],interrupt_wakeups=raw[5],footprint_bytes=raw[9])

def run(mode):
    if sp.run(['pgrep','-x','MiDisplay'],stdout=sp.DEVNULL).returncode != 1:
        raise RuntimeError('another client is running')
    samples, rss = [], []
    hidden = False
    start = time.perf_counter_ns()
    with sp.Popen([binary],env=dict(os.environ, MIDISPLAY_PROFILE=mode),
                  stdout=sp.DEVNULL,stderr=sp.PIPE,text=True,errors='replace') as proc:
        for line in proc.stderr:
            end = time.perf_counter_ns()
            draw = re.match(r'draw role=1 index=0 scale=[0-9.]+ cpu_us=(\d+)',line)
            if draw:
                samples.append((end-start)/1e6 if mode=='cold' else int(draw[1])/1000)
            if 'settled cycles=' in line:
                if 'retained=0' not in line:
                    raise RuntimeError('window retained')
                rss.append(int(sp.check_output(['ps','-p',str(proc.pid),'-o','rss='])))
            if hidden and 'profile render role=' in line:
                data['hidden_render_count'] += 1
            if 'hidden begin' in line:
                hidden = True
                data['hidden_render_count'] = 0
                data['usage_start']=usage(proc.pid)
                data['idle'] = []
                for _ in range(60):
                    metrics=sp.check_output(['ps','-p',str(proc.pid),'-o','rss=,pcpu=,time='],text=True).split()
                    data['idle'].append([round((time.perf_counter_ns()-start)/1e9,2),int(metrics[0]),float(metrics[1]),metrics[2]])
                    save()
                    data['usage_last']=usage(proc.pid)
                    time.sleep(max(0,10-(time.perf_counter_ns()-start)/1e9%10))
            if 'FAIL ' in line or 'panicked at' in line:
                raise RuntimeError('host reported failure')
        if proc.wait() or len(samples)!=(100 if mode in ('bench','cycles') else 1):
            raise RuntimeError(f'{mode} sample count {len(samples)} exit={proc.returncode}')
        if mode=='cycles':
            assert len(rss)==4
            data['settled_rss_kib']=rss
    return samples

if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--quick', action='store_true', help='omit ten-minute idle sample')
    quick = parser.parse_args().quick
    if quick:
        output = root / 'build/g9-final-summary.json'
    sp.run(['codesign','--verify','--deep','--strict',app],check=True)
    dr=sp.check_output(['codesign','-dr','-',app],stderr=sp.STDOUT)
    assert b'cdhash' not in dr and b'designated =>' in dr
    assert sp.check_output(['lipo','-archs',binary]).strip()==b'arm64'
    data['cold_samples_ms']=[run('cold')[0] for _ in range(10)]
    data['launch_to_draw']=stats(data['cold_samples_ms'])
    save()
    data['panel_samples_ms']=run('bench')
    data['panel_to_draw']=stats(data['panel_samples_ms'])
    save()
    run('cycles')
    save()
    if not quick:
        run('idle')
    data['complete']=True
    save()
