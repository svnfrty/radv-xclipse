#!/usr/bin/env python3
"""Per-frame flamegraphs from a Perfetto trace of radv-xclipse (tools/perf/capture.sh).

usage: frameflame.py TRACE [-p PROCESS] [--marker NAME | --every-ms N] [-o OUT.html] [--tp PATH]

Writes a self-contained HTML page (no network): a frame-time chart on top, click a frame (or drag
over a range) to see its flamegraph below. Each thread of the game is a column; inside it are the
driver's slices (every Vulkan call, plus compile/submit internals), and when the trace has
scheduler data each slice's own time is split into [on CPU] and [off CPU] (waiting: GPU fences,
locks, the kernel). Time a thread spent outside the driver shows as [app: on CPU] (game code) and
[app: off CPU] (hidden unless "idle" is ticked).

Frames come from, in order: --marker / --every-ms if given; the driver's present markers
("Frame: present", vkQueuePresentKHR); SurfaceFlinger's actual frame timeline for the process;
the per-frame sync fd export (vkGetSemaphoreFdKHR / vkGetFenceFdKHR) of apps that present
AHardwareBuffers themselves; else 16.67 ms windows.

Needs Perfetto's trace_processor_shell: --tp, $TRACE_PROCESSOR, PATH, or
~/.local/opt/perfetto/trace_processor_shell.
"""
import argparse
import bisect
import csv
import io
import json
import os
import shutil
import subprocess
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
PRESENT_MARKERS = ('Frame: present', 'vkQueuePresentKHR', 'wsi_QueuePresentKHR')
SYNC_FD_MARKERS = ('vkGetSemaphoreFdKHR', 'vkGetFenceFdKHR')


# ------------------------------------------------------------------------------------------------
# Trace loading

def find_tp(arg):
    for c in (arg, os.environ.get('TRACE_PROCESSOR'), shutil.which('trace_processor_shell'),
              shutil.which('trace_processor'),
              os.path.expanduser('~/.local/opt/perfetto/trace_processor_shell')):
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    sys.exit('error: trace_processor_shell not found (see --help); the trace still opens in '
             'https://ui.perfetto.dev')


def sql_quote(s):
    return "'" + s.replace("'", "''") + "'"


def query(tp, trace, process):
    pat = sql_quote('*' + process + '*')
    sql = f"""
CREATE PERFETTO TABLE _p AS SELECT upid, name FROM process WHERE name GLOB {pat};
CREATE PERFETTO TABLE _t AS SELECT utid, tid, upid, name FROM thread WHERE upid IN (SELECT upid FROM _p);
SELECT 'P' AS k, upid AS a, 0 AS b, 0 AS c, 0 AS d, 0 AS e, name FROM _p
UNION ALL
SELECT 'T', utid, tid, upid, 0, 0, name FROM _t
UNION ALL
SELECT 'S', s.id, s.ts, s.dur, IFNULL(s.parent_id, -1), tt.utid, s.name
  FROM slice s JOIN thread_track tt ON s.track_id = tt.id WHERE tt.utid IN (SELECT utid FROM _t)
UNION ALL
SELECT 'R', utid, ts, dur, 0, 0, '' FROM sched WHERE utid IN (SELECT utid FROM _t)
UNION ALL
SELECT 'F', 0, ts, dur, 0, 0, name FROM actual_frame_timeline_slice WHERE upid IN (SELECT upid FROM _p)
UNION ALL
SELECT 'B', 0, start_ts, end_ts, 0, 0, '' FROM trace_bounds;
"""
    qf = os.path.join(os.path.dirname(os.path.abspath(trace)), '.frameflame.sql')
    with open(qf, 'w') as f:
        f.write(sql)
    try:
        r = subprocess.run([tp, '-q', qf, trace], capture_output=True, text=True)
    finally:
        os.unlink(qf)
    if r.returncode != 0:
        sys.exit('error: trace_processor failed:\n' + r.stderr[-3000:])
    return r.stdout


def parse_rows(text):
    """CSV from trace_processor -> dict of row lists by kind."""
    rows = defaultdict(list)
    rd = csv.reader(io.StringIO(text))
    for row in rd:
        if len(row) != 7 or row[0] not in 'PTSRFB' or len(row[0]) != 1:
            continue  # header and status lines
        k, a, b, c, d, e, name = row
        rows[k].append((int(a), int(b), int(c), int(d), int(e), name))
    return rows


# ------------------------------------------------------------------------------------------------
# Analysis

class Interner:
    def __init__(self):
        self.names, self.name_ids = [], {}
        self.paths, self.path_ids = [], {}  # path = (parent path id, name id)

    def name(self, s):
        i = self.name_ids.get(s)
        if i is None:
            i = self.name_ids[s] = len(self.names)
            self.names.append(s)
        return i

    def path(self, parent, name):
        key = (parent, self.name(name))
        i = self.path_ids.get(key)
        if i is None:
            i = self.path_ids[key] = len(self.paths)
            self.paths.append(key)
        return i

    def chain(self, names):
        p = -1
        for n in names:
            p = self.path(p, n)
        return p


def thread_segments(slices, t_end):
    """Slices of one thread (id, ts, dur, parent, name) -> [(t0, t1, stack tuple)] covering the
    time any slice is open; the stack is outermost-first names."""
    events = []
    for sid, ts, dur, parent, name in slices:
        end = ts + dur if dur >= 0 else t_end
        if end <= ts:
            continue
        events.append((ts, 1, -end, name, sid))
        events.append((end, 0, 0, name, sid))
    # Ends before begins at the same time; outer (longer) begins first.
    events.sort(key=lambda e: (e[0], e[1], e[2]))
    segs, stack, t_prev = [], [], None
    for t, is_begin, _neg_end, name, sid in events:
        if stack and t_prev is not None and t > t_prev:
            segs.append((t_prev, t, tuple(n for n, _ in stack)))
        if is_begin:
            stack.append((name, sid))
        else:
            for i in range(len(stack) - 1, -1, -1):
                if stack[i][1] == sid:
                    del stack[i]
                    break
        t_prev = t
    return segs


class Running:
    """Prefix sums over a thread's on-CPU intervals: on(a, b) = ns running inside [a, b)."""

    def __init__(self, intervals):
        iv = sorted(intervals)
        self.starts = [s for s, _ in iv]
        self.ends = [e for _, e in iv]
        self.cum = [0]
        for s, e in iv:
            self.cum.append(self.cum[-1] + (e - s))

    def before(self, t):
        i = bisect.bisect_right(self.starts, t)
        total = self.cum[i]
        if i and self.ends[i - 1] > t:
            total -= self.ends[i - 1] - t
        return total

    def on(self, a, b):
        return self.before(b) - self.before(a)


def frames_from(rows, slices_by_name, args, t0, t1):
    if args.every_ms:
        step = int(args.every_ms * 1e6)
        b = list(range(t0, t1, step))
        return b + [t1], 'every %.2f ms' % args.every_ms
    if args.marker:
        ts = sorted(slices_by_name.get(args.marker, []))
        if len(ts) < 2:
            sys.exit('error: marker %r occurs %d times' % (args.marker, len(ts)))
        return ts, 'slice "%s"' % args.marker
    for m in PRESENT_MARKERS:
        ts = sorted(slices_by_name.get(m, []))
        if len(ts) >= 2:
            return ts, 'slice "%s"' % m
    ft = sorted(set(r[1] for r in rows.get('F', [])))
    if len(ft) >= 2:
        return ft, 'SurfaceFlinger frame timeline'
    # Apps that present AHardwareBuffers themselves (ASurfaceControl) export one sync fd per frame
    # for the compositor: Bloodborne-Android's bb:Present thread.
    for m in SYNC_FD_MARKERS:
        ts = sorted(slices_by_name.get(m, []))
        if len(ts) >= 2:
            return ts, 'slice "%s" (sync fd handed to the compositor)' % m
    step = int(16.667e6)
    return list(range(t0, t1, step)) + [t1], 'fixed 16.67 ms windows (no frame markers found)'


def analyze(rows, args):
    if not rows.get('P'):
        sys.exit('error: no process matches %r' % args.process)
    procs = sorted(set(r[5] for r in rows['P']))
    bounds = rows['B'][0] if rows.get('B') else (0, 0, 0, 0, 0, '')
    t0, t1 = bounds[1], bounds[2]

    threads = {r[0]: (r[1], r[5] or 'thread') for r in rows.get('T', [])}
    per_thread = defaultdict(list)
    slices_by_name = defaultdict(list)
    for sid, ts, dur, parent, utid, name in rows.get('S', []):
        per_thread[utid].append((sid, ts, dur, parent, name))
        slices_by_name[name].append(ts)
    running = defaultdict(list)
    for utid, ts, dur, _, _, _ in rows.get('R', []):
        running[utid].append((ts, ts + (dur if dur >= 0 else max(0, t1 - ts))))
    have_sched = bool(running)

    # Each thread only exists between its first and last activity (slice or time on CPU).
    life = {}
    for utid, lst in per_thread.items():
        for _, ts, dur, _, _ in lst:
            end = ts + dur if dur >= 0 else t1
            lo, hi = life.get(utid, (ts, end))
            life[utid] = (min(lo, ts), max(hi, end))
    for utid, lst in running.items():
        for a, b in lst:
            lo, hi = life.get(utid, (a, b))
            life[utid] = (min(lo, a), max(hi, b))
    if life:
        # Fixed windows only over the time the process was alive.
        t0 = max(t0, min(lo for lo, _ in life.values()))
        t1 = min(t1, max(hi for _, hi in life.values()))

    bounds_list, frame_src = frames_from(rows, slices_by_name, args, t0, t1)
    nframes = len(bounds_list) - 1
    frames = [defaultdict(int) for _ in range(nframes)]
    it = Interner()

    def add(a, b, path_names_fn):
        """Spread [a, b) over the frames it overlaps."""
        if b <= bounds_list[0] or a >= bounds_list[-1]:
            return
        i = max(0, bisect.bisect_right(bounds_list, a) - 1)
        while i < nframes and bounds_list[i] < b:
            lo, hi = max(a, bounds_list[i]), min(b, bounds_list[i + 1])
            if hi > lo:
                path_names_fn(i, lo, hi)
            i += 1

    for utid in sorted(set(per_thread) | set(running)):
        tid, tname = threads.get(utid, (0, 'thread'))
        troot = '%s [%d]' % (tname, tid)
        run = Running(running.get(utid, []))
        segs = thread_segments(per_thread.get(utid, []), t1)

        def put(fi, lo, hi, stack):
            if have_sched:
                on = run.on(lo, hi)
                off = (hi - lo) - on
                base = (troot,) + stack
                if stack:
                    if on:
                        frames[fi][it.chain(base + ('[on CPU]',))] += on
                    if off:
                        frames[fi][it.chain(base + ('[off CPU]',))] += off
                else:
                    if on:
                        frames[fi][it.chain((troot, '[app: on CPU]'))] += on
                    if off:
                        frames[fi][it.chain((troot, '[app: off CPU]'))] += off
            elif stack:
                frames[fi][it.chain((troot,) + stack)] += hi - lo

        # Time covered by driver slices, then the gaps between them, within the thread's life.
        t_lo, t_hi = life.get(utid, (bounds_list[0], bounds_list[-1]))
        cursor = max(bounds_list[0], t_lo)
        for a, b, stack in segs:
            if a > cursor:
                add(cursor, a, lambda fi, lo, hi: put(fi, lo, hi, ()))
            add(a, b, lambda fi, lo, hi, s=stack: put(fi, lo, hi, s))
            cursor = max(cursor, b)
        if cursor < min(bounds_list[-1], t_hi):
            add(cursor, min(bounds_list[-1], t_hi), lambda fi, lo, hi: put(fi, lo, hi, ()))

    out_frames = []
    for i in range(nframes):
        items = [[p, v] for p, v in frames[i].items() if v > 0]
        out_frames.append({'ts': bounds_list[i] - bounds_list[0],
                           'dur': bounds_list[i + 1] - bounds_list[i], 'items': items})
    return {
        'process': ', '.join(procs),
        'frame_source': frame_src,
        'have_sched': have_sched,
        'slice_count': len(rows.get('S', [])),
        'names': it.names,
        'paths': [list(p) for p in it.paths],
        'frames': out_frames,
    }


# ------------------------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('trace')
    ap.add_argument('-p', '--process', default='bloodborne',
                    help='substring of the process name (default: bloodborne)')
    ap.add_argument('--marker', help='slice name that starts each frame')
    ap.add_argument('--every-ms', type=float, help='fixed windows instead of frames')
    ap.add_argument('-o', '--out', help='output HTML (default: TRACE.html)')
    ap.add_argument('--tp', help='path to trace_processor_shell')
    ap.add_argument('--rows', help=argparse.SUPPRESS)  # testing: read query CSV from a file
    args = ap.parse_args()

    text = open(args.rows).read() if args.rows else query(find_tp(args.tp), args.trace, args.process)
    data = analyze(parse_rows(text), args)
    data['trace'] = os.path.basename(args.trace)

    page = open(os.path.join(HERE, 'frameflame.html')).read()
    page = page.replace('/*__DATA__*/null', json.dumps(data, separators=(',', ':')))
    out = args.out or os.path.splitext(args.trace)[0] + '.html'
    with open(out, 'w') as f:
        f.write(page)
    durs = sorted(f['dur'] for f in data['frames'])
    med = durs[len(durs) // 2] / 1e6 if durs else 0
    print('%d frames (%s), median %.2f ms, %d slices%s -> %s' % (
        len(durs), data['frame_source'], med, data['slice_count'],
        '' if data['have_sched'] else ', NO scheduler data', out))


if __name__ == '__main__':
    main()
