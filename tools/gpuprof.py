"""One-frame GPU profile on the device (L8): sets a fresh debug.lgpe.gpframe token, waits, reads the "[gpuprof]" report
from the runtime log and groups its rows.

  py -3 tools/gpuprof.py [--serial S] [--frames N] [--rows]

--frames N captures N frames (one after another, ~0.5 s apart) and prints the median of each group. --rows also prints
the last capture's rows, largest first.
Groups: scene (the guest pass with the most draws), shadow (2048x2048 depth passes with draws), clear-only (guest passes
with no draws), guest post (other guest passes: bloom, blur, tone map...), ours (our post-processing and present),
other (copies, dispatches, submission gaps).
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from framestats import ADB, PACKAGE, serial  # noqa: E402

ROW = re.compile(r'\[gpuprof\]\s+([\d.]+) ms\s+[\d.]+%\s+(.*)')
HEAD = re.compile(r'\[gpuprof\] (\d+) marks, ([\d.]+) ms first to last')


def capture(s, token):
    subprocess.run([str(ADB), '-s', s, 'shell', 'setprop', 'debug.lgpe.gpframe', str(token)], check=True)
    time.sleep(1.2)
    log = subprocess.run([str(ADB), '-s', s, 'shell', 'run-as', PACKAGE, 'tail', '-n', '400', 'files/lasrecomp.log'],
                         capture_output=True).stdout.decode('utf-8', 'replace').splitlines()
    start = max((i for i, l in enumerate(log) if HEAD.search(l)), default=None)
    if start is None:
        return None
    total = float(HEAD.search(log[start]).group(2))
    rows = []
    for l in log[start + 1:]:
        m = ROW.search(l)
        if not m:
            if '[gpuprof]' in l:
                continue
            break
        rows.append((float(m.group(1)), m.group(2).strip()))
    return total, rows


def group(rows):
    g = dict(scene=0.0, shadow=0.0, clear_only=0.0, guest_post=0.0, ours=0.0, other=0.0)
    n_clear = 0
    draws = [(int(re.search(r'(\d+) draws', l).group(1)) if re.search(r'(\d+) draws', l) else 0) for _, l in rows]
    scene_i = draws.index(max(draws)) if draws else -1
    for i, (ms, l) in enumerate(rows):
        if l.startswith('ours'):
            g['ours'] += ms
        elif l.startswith('pass'):
            if 'no guest draws' in l:
                g['clear_only'] += ms
                n_clear += 1
            elif i == scene_i:
                g['scene'] += ms
            elif '2048x2048' in l and draws[i] > 1:
                g['shadow'] += ms
            else:
                g['guest_post'] += ms
        else:
            g['other'] += ms
    return g, n_clear


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--serial')
    ap.add_argument('--frames', type=int, default=3)
    ap.add_argument('--rows', action='store_true')
    ap.add_argument('--shaders', metavar='DIR', help='per-draw capture (debug.lgpe.gpdraws=1) that also dumps each '
                    "program's GLSL by fragment-shader hash; pulled into DIR")
    a = ap.parse_args()
    s = serial(a.serial)
    if a.shaders:
        subprocess.run([str(ADB), '-s', s, 'shell', 'setprop', 'debug.lgpe.gpdraws', '1'], check=True)
    caps = []
    for i in range(a.frames):
        c = capture(s, int(time.time() * 1000) % 2000000000 + i)
        if c:
            caps.append(c)
    if a.shaders:
        subprocess.run([str(ADB), '-s', s, 'shell', 'setprop', 'debug.lgpe.gpdraws', '0'], check=True)
        tar = subprocess.run([str(ADB), '-s', s, 'exec-out', 'run-as', PACKAGE, 'tar', '-C', 'files', '-cf', '-',
                              'gpuprof_shaders'], capture_output=True).stdout
        import io
        import tarfile
        Path(a.shaders).mkdir(parents=True, exist_ok=True)
        with tarfile.open(fileobj=io.BytesIO(tar)) as t:
            members = [m for m in t.getmembers() if m.isfile() and re.fullmatch(r'gpuprof_shaders/[0-9a-f]{16}\.(frag|vert)', m.name)]
            for m in members:
                (Path(a.shaders) / Path(m.name).name).write_bytes(t.extractfile(m).read())
        print(f'{len(members)} shader files -> {a.shaders}')
    if not caps:
        sys.exit('no [gpuprof] report found (is the game running?)')
    groups = [group(r) for _, r in caps]
    med = lambda xs: statistics.median(xs)
    print(f'{len(caps)} frames: total {med([t for t, _ in caps]):.2f} ms (first to last mark), '
          f'clear-only passes {groups[-1][1]}')
    for k in groups[0][0]:
        print(f'  {k:11s} {med([g[k] for g, _ in groups]):6.2f} ms')
    if a.rows:
        for ms, l in sorted(caps[-1][1], reverse=True)[:25]:
            print(f'  {ms:6.3f}  {l}')


if __name__ == '__main__':
    main()
