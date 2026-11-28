"""Frame-time report for the RP6 / Thor runs (L8): pulls files/frametimes.csv and files/display.csv from the device
(debug.lgpe.framecsv=1) and summarizes a window.

  py -3 tools/framestats.py [--serial S] [--last SECONDS] [--save PREFIX]

Display (the panel's truth, VK_GOOGLE_display_timing): intervals between frames reaching the screen, their P50/P95/P99,
vsyncs per frame, and cadence breaks (frames not shown for the expected whole number of vsyncs).
Frames (render thread): present interval, game present thread and render thread CPU per frame, GPU time per frame,
waits for the GPU, GPU clock / load / temperature, prime core clock, thermal status and headroom.
"""
import argparse
import csv
import io
import math
import os
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from dev import tool  # noqa: E402

ADB = tool('adb')
PACKAGE = 'dev.lgpe.port'


def serial(arg):
    if arg:
        return arg
    if os.environ.get('LGPE_SERIAL'):
        return os.environ['LGPE_SERIAL']
    out = subprocess.run([str(ADB), 'devices', '-l'], capture_output=True, text=True).stdout
    for line in out.splitlines():
        if 'model:Retroid_Pocket_6' in line:
            return line.split()[0]
    sys.exit('no RP6 found (use --serial)')


def pull(s, name):
    r = subprocess.run([str(ADB), '-s', s, 'shell', 'run-as', PACKAGE, 'cat', f'files/{name}'], capture_output=True)
    return r.stdout.decode('utf-8', 'replace') if r.returncode == 0 else ''


def pct(v, p):
    v = sorted(v)
    return v[max(0, math.ceil(len(v) * p / 100) - 1)] if v else float('nan')


def rows(text):
    return [r for r in csv.DictReader(io.StringIO(text)) if r and all(r.values())]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--serial')
    ap.add_argument('--last', type=float, default=20.0, help='seconds of the latest frames to report (default 20)')
    ap.add_argument('--save', help='also save the pulled CSVs as PREFIX-frames.csv / PREFIX-display.csv')
    a = ap.parse_args()
    s = serial(a.serial)
    ft, dt = pull(s, 'frametimes.csv'), pull(s, 'display.csv')
    if a.save:
        Path(a.save).parent.mkdir(parents=True, exist_ok=True)
        Path(a.save + '-frames.csv').write_text(ft)
        Path(a.save + '-display.csv').write_text(dt)

    d = rows(dt)
    if d:
        end = float(d[-1]['actual_ms'])
        d = [r for r in d if float(r['actual_ms']) >= end - a.last * 1000 and float(r['interval_ms']) > 0]
    if d:
        iv = [float(r['interval_ms']) for r in d]
        vs = [int(r['vsyncs']) for r in d]
        mode = statistics.mode(vs)
        hist = {k: vs.count(k) for k in sorted(set(vs))}
        breaks = sum(v != mode for v in vs)
        lat = [float(r['actual_ms']) - float(r['call_ms']) for r in d]
        print(f'display: {len(d)} frames in {a.last:.0f} s ({len(d) / a.last:.2f} fps); interval mean {statistics.mean(iv):.2f} ms, '
              f'P50 {pct(iv, 50):.2f}, P95 {pct(iv, 95):.2f}, P99 {pct(iv, 99):.2f}, max {max(iv):.2f}')
        print(f'         vsyncs per frame {hist}; cadence breaks {breaks} ({100 * breaks / len(d):.2f}%); '
              f'present call to screen P50 {pct(lat, 50):.1f} ms, P99 {pct(lat, 99):.1f} ms')
    else:
        print('display: no rows (display timing off, or framecsv not set at launch)')

    f = rows(ft)
    if f and 'gpu_ms' in f[0]:
        n = max(1, int(a.last * 1000 / max(1e-3, statistics.median(float(r['dt_ms']) for r in f[-200:]))))
        f = f[-n:]
        col = lambda k: [float(r[k]) for r in f]
        known = lambda k: [v for v in col(k) if v >= 0]
        def m(k):
            v = known(k)
            return f'{statistics.mean(v):.1f}' if v else '?'
        dtv = col('dt_ms')
        print(f'frames:  {len(f)}; interval P50 {pct(dtv, 50):.2f} ms, P99 {pct(dtv, 99):.2f}; '
              f'game CPU {statistics.mean(col("game_cpu_ms")):.2f} ms (P99 {pct(col("game_cpu_ms"), 99):.2f}), '
              f'render CPU {statistics.mean(col("rt_cpu_ms")):.2f} (P99 {pct(col("rt_cpu_ms"), 99):.2f}), '
              f'GPU {statistics.mean(col("gpu_ms")):.2f} (P99 {pct(col("gpu_ms"), 99):.2f}), waits {statistics.mean(col("wait_ms")):.2f}')
        hr = [v for v in col('headroom') if not math.isnan(v)]
        print(f'device:  GPU {m("gpu_mhz")} MHz, load {m("gpu_busy")}%, {m("gpu_temp")} C; prime core {m("cpu_mhz")} MHz; '
              f'thermal status max {int(max(col("thermal")))}; headroom {statistics.mean(hr):.2f}' if hr else
              f'device:  GPU {m("gpu_mhz")} MHz, load {m("gpu_busy")}%, {m("gpu_temp")} C; prime core {m("cpu_mhz")} MHz')
        # GPU work per frame in clock cycles (ms x MHz): comparable across runs the governor clocks differently
        cyc = [float(r['gpu_ms']) * float(r['gpu_mhz']) for r in f if float(r['gpu_mhz']) > 0]
        if cyc:
            print(f'work:    GPU {statistics.mean(cyc) / 1000:.2f} Mcycles/frame (P99 {pct(cyc, 99) / 1000:.2f})')
    elif f:
        print('frames: old CSV format (present,dt_ms only)')


if __name__ == '__main__':
    main()
