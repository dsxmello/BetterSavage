#!/usr/bin/env python3
"""BetterSavage PC bench: Continue from a copy of save/, warp to a place, read the [vk] fps lines.

  tools/bench.py [--exe build/savagewind] [--secs 60] [--warm 25] [--hidden] [--env K=V ...] plateau kakariko hateno

Prints per place the median fps and the worst 1 s window after the warm-up. Uncapped, vsync off, 1920x1080.
"""
import argparse, glob, os, re, shutil, statistics, subprocess, sys, tempfile, time

TREE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CONTINUE = ','.join(f'{f}:A:4' for f in range(500, 4000, 100))  # start menu, title, Continue (the menu shows at ~1000)
FPS = re.compile(rb'\[vk\] t=([\d.]+) frame \d+ ([\d.]+) fps')


def cool(limit_c):
    # a 28 W laptop throttles more the hotter it starts: each run starts at the same package temperature (Linux)
    zones = [z for z in glob.glob('/sys/class/thermal/thermal_zone*') if open(z + '/type').read().strip() == 'x86_pkg_temp']
    while zones and int(open(zones[0] + '/temp').read()) / 1000 > limit_c:
        time.sleep(5)


def run(args, place):
    cool(args.cool)
    tmp = tempfile.mkdtemp(prefix='swbench-')
    try:
        shutil.copytree(os.path.join(TREE, 'save'), os.path.join(tmp, 'save'))
        ini = os.path.join(tmp, 'settings.ini')
        with open(ini, 'w') as f:
            f.write('frame_rate = off\nvsync = off\nwindow_size = 1920x1080\nperf_overlay = full\nupscaler = off\nrender_scale = 100\n' + ''.join(l + '\n' for l in args.ini))  # (overlay on: the owner watches)
        env = dict(os.environ, SAVAGEWIND_NO_LAUNCHER='1', SAVAGEWIND_SAVE_DIR=os.path.join(tmp, 'save'),
                   SAVAGEWIND_SETTINGS=ini, SAVAGEWIND_FPS_INTERVAL='1', SAVAGEWIND_INPUT=CONTINUE,
                   SAVAGEWIND_TEST_WARP=place, SAVAGEWIND_TEST_WEATHER='0')  # (no TEST_TIME: its address is 1.8.2's)
        if args.hidden:
            env['SAVAGEWIND_HIDDEN'] = '1'
        for kv in args.env:
            k, v = kv.split('=', 1)
            env[k] = v
        logp = os.path.join(tmp, 'log.txt')
        with open(logp, 'wb') as log:
            cmd = [os.path.join(TREE, args.exe), 'extracted']
            if args.perf:  # (perf record from --perf-delay s on: the game's own threads, by name, with perf report --comm)
                cmd = ['perf', 'record', '-F', '997', '-D', str(int(args.perf_delay * 1000)), '-o',
                       args.perf.format(place=place), '--'] + cmd
            p = subprocess.Popen(cmd, cwd=TREE, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                p.wait(timeout=args.secs)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, 2 if args.perf else 9)  # (perf writes its file on SIGINT)
                try:
                    p.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    os.killpg(p.pid, 9)
                    p.wait()
        data = open(logp, 'rb').read()
        if args.keep_log:
            shutil.copy(logp, args.keep_log.format(place=place))
        pts = [(float(t), float(f)) for t, f in FPS.findall(data)]
        if not pts:
            return None
        t0 = pts[0][0]
        fps = [f for t, f in pts if t - t0 >= args.warm]
        return fps or None
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('places', nargs='+')
    ap.add_argument('--exe', default='build/savagewind')
    ap.add_argument('--secs', type=int, default=60)
    ap.add_argument('--warm', type=float, default=25, help='seconds after the first fps line to skip (load, warp)')
    ap.add_argument('--cool', type=float, default=55, help='wait for the CPU package to cool to this (C)')
    ap.add_argument('--ini', action='append', default=[], help='an extra settings line, e.g. "upscaler = fsr1"')
    ap.add_argument('--hidden', action='store_true')
    ap.add_argument('--env', action='append', default=[])
    ap.add_argument('--perf', help='perf record into this file, e.g. /tmp/p-{place}.data')
    ap.add_argument('--perf-delay', type=float, default=60, help='seconds before perf starts recording')
    ap.add_argument('--keep-log', help='copy each log here, e.g. /tmp/x-{place}.log')
    args = ap.parse_args()
    for place in args.places:
        fps = run(args, place)
        if not fps:
            print(f'{place}: no fps lines', flush=True)
            continue
        print(f'{place}: median {statistics.median(fps):.1f} fps, worst {min(fps):.1f} ({len(fps)} s)', flush=True)


if __name__ == '__main__':
    sys.exit(main())
