#!/usr/bin/env python3
"""Run dEQP-VK (Vulkan CTS) on the phone against a radv-xclipse build, over adb.

usage: run-cts.py SUITE|--cases GLOB[,GLOB...] [--driver zip|so] [--baseline results.csv] ...

  SUITE is a name from suites.txt (smoke, xclipse, textures, ..., full). Cases come from the CTS
  mustpass list of the checkout (--cts, default ~/Projects/ext/VK-GL-CTS), minus suites.txt's
  [exclude] globs (ray tracing and video: they hang the 960).
  Nothing is installed: deqp-vk, libvkshim.so (tools/cts/out) and the driver go to
  /data/local/tmp/cts, and deqp-vk loads the driver through the shim.

Cases run in batches; when deqp-vk crashes or a case hangs (--timeout), the case is recorded
(Crash / Timeout) and the run resumes after it. Results: tools/cts/results/<date>-<suite>.csv
(case,status,detail); with --baseline, prints what regressed and what got fixed.
"""
import argparse
import csv
import datetime
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
DEV = '/data/local/tmp/cts'
GOOD = {'Pass', 'NotSupported', 'QualityWarning', 'CompatibilityWarning'}


def pick_device():
    """Pin one device for the whole run (another connection to the same phone can appear mid-run:
    wireless debugging reconnecting under its mDNS name). Prefer wireless over USB, and an ip:port
    connection over the mDNS alias."""
    if os.environ.get('ANDROID_SERIAL'):
        return
    out = subprocess.run(['adb', 'devices'], capture_output=True, text=True).stdout.splitlines()
    devs = [l.split()[0] for l in out[1:] if l.strip().endswith('\tdevice')]
    if not devs:
        sys.exit('error: no device (adb devices)')
    ipport = [d for d in devs if ':' in d]
    mdns = [d for d in devs if '_adb-tls-connect' in d]
    os.environ['ANDROID_SERIAL'] = (ipport or mdns or devs)[0]


def adb(*args, check=True, **kw):
    return subprocess.run(['adb', *args], check=check, **kw)


def adb_out(cmd):
    return adb('shell', cmd, capture_output=True, text=True, check=False).stdout


def read_suites(path):
    suites, cur = {}, None
    for line in open(path):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        m = re.match(r'\[(.+)\]$', line)
        if m:
            cur = suites.setdefault(m.group(1), [])
        elif cur is not None:
            cur.append(line)
    return suites


def mustpass(cts):
    base = os.path.join(cts, 'external/vulkancts/mustpass/main')
    top = os.path.join(base, 'vk-default.txt')
    if not os.path.isfile(top):
        sys.exit('error: no mustpass list at %s' % top)
    out = []

    def read(path):
        for line in open(path):
            line = line.strip()
            if not line:
                continue
            if line.endswith('.txt'):  # include of a split list
                read(os.path.join(os.path.dirname(path), line))
            else:
                out.append(line)
    read(top)
    return out


def _matcher(globs):
    """Exact names go in a set, the globs into one combined regex: fast even for thousands of
    names against the ~3M-case list."""
    names = {g for g in globs if not any(ch in g for ch in '*?[')}
    pats = [fnmatch.translate(g) for g in globs if g not in names]
    rx = re.compile('|'.join('(?:%s)' % p for p in pats)) if pats else None
    return lambda c: c in names or (rx is not None and rx.match(c) is not None)


def select(cases, include, exclude):
    inc, exc = _matcher(include), _matcher(exclude)
    return [c for c in cases if inc(c) and not exc(c)]


def push_files(driver, cts):
    out = os.path.join(HERE, 'out')
    for f in ('deqp-vk', 'libvkshim.so'):
        if not os.path.isfile(os.path.join(out, f)):
            sys.exit('error: %s missing: run tools/cts/build-cts.sh first' % f)
    tmp = tempfile.mkdtemp()
    try:
        so = os.path.join(tmp, 'vulkan.radeon.so')
        if driver.endswith('.zip'):
            with zipfile.ZipFile(driver) as z, open(so, 'wb') as f:
                f.write(z.read('vulkan.radeon.so'))
        else:
            shutil.copy(driver, so)
        adb('shell', 'mkdir -p %s' % DEV)
        adb('push', os.path.join(out, 'deqp-vk'), os.path.join(out, 'libvkshim.so'), so, DEV + '/',
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        adb('shell', 'chmod 755 %s/deqp-vk' % DEV)
    finally:
        shutil.rmtree(tmp)
    # Test data (shaders, images, amber scripts) once: deqp-vk looks for it under vulkan/data.
    data = os.path.join(cts, 'build-android-exe/external/vulkancts/modules/vulkan/vulkan')
    if adb_out('[ -d %s/vulkan/data ] && echo y' % DEV).strip() != 'y' and os.path.isdir(data):
        print('pushing CTS data (once) ...')
        adb('push', data, DEV + '/', stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


class Progress:
    """A progress bar: redrawn in place on a terminal; otherwise one line every few seconds (and on
    every failure), so a log or a chat relay shows it too. Also mirrored to results/progress.txt."""

    def __init__(self, total, name):
        self.total, self.name = total, name
        self.done, self.counts, self.t0 = 0, {}, time.time()
        self.tty = sys.stdout.isatty()
        self.last_print = 0
        self.path = os.path.join(HERE, 'results', 'progress.txt')
        os.makedirs(os.path.dirname(self.path), exist_ok=True)

    def line(self, current=''):
        width = 30
        frac = self.done / self.total if self.total else 1
        bar = '#' * int(frac * width) + '-' * (width - int(frac * width))
        el = time.time() - self.t0
        eta = (el / self.done * (self.total - self.done)) if self.done else 0
        c = self.counts
        bad = sum(v for k, v in c.items() if k not in GOOD)
        return ('[%s] %d/%d %3.0f%%  pass %d  fail %d  n/s %d  %ds, ~%ds left  %s' % (
            bar, self.done, self.total, 100 * frac, c.get('Pass', 0), bad,
            c.get('NotSupported', 0), el, eta, current))

    def update(self, case, status=None, detail=''):
        if status:
            self.done += 1
            self.counts[status] = self.counts.get(status, 0) + 1
        now = time.time()
        text = self.line(case)
        if self.tty:
            cols = shutil.get_terminal_size((120, 20)).columns
            sys.stdout.write('\r' + text[:cols - 1].ljust(cols - 1))
            if status and status not in GOOD:
                sys.stdout.write('\n  %-9s %s  %s\n' % (status, case, detail[:80]))
            sys.stdout.flush()
        else:
            if status and status not in GOOD:
                print('  %-9s %s  %s' % (status, case, detail[:80]), flush=True)
            if now - self.last_print >= float(os.environ.get('CTS_PROGRESS_SECS', 5)) or self.done == self.total:
                print(text, flush=True)
                self.last_print = now
        if now - getattr(self, 'last_file', 0) >= 1 or self.done == self.total:
            with open(self.path, 'w') as f:
                f.write('%s: %s\n' % (self.name, text))
            self.last_file = now


PROGRESS = None

CASE_RE = re.compile(r"^Test case '([^']+)'\.\.")
RES_RE = re.compile(r'^\s+(Pass|Fail|NotSupported|QualityWarning|CompatibilityWarning|'
                    r'InternalError|Crash|Timeout|ResourceError|Waiver)\s*\((.*)\)\s*$')


def run_batch(cases, timeout):
    """Run cases in one deqp-vk process. Returns {case: (status, detail)} for what ran."""
    with tempfile.NamedTemporaryFile('w', delete=False, suffix='.txt') as f:
        f.write('\n'.join(cases) + '\n')
        local = f.name
    adb('push', local, DEV + '/caselist.txt', stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.unlink(local)
    cmd = ('cd %s && XCLIPSE_ICD=%s/vulkan.radeon.so ./deqp-vk --deqp-caselist-file=caselist.txt '
           '--deqp-vk-library-path=%s/libvkshim.so --deqp-log-filename=last.qpa '
           '--deqp-log-images=disable --deqp-log-shader-sources=disable '
           '--deqp-archive-dir=%s 2>&1' % (DEV, DEV, DEV, DEV))
    p = subprocess.Popen(['adb', 'shell', cmd], stdout=subprocess.PIPE, text=True, bufsize=1)
    results, current = {}, [None, time.time()]
    hung = threading.Event()

    def watchdog():
        while p.poll() is None:
            if current[0] and time.time() - current[1] > timeout:
                hung.set()
                adb('shell', 'pkill -9 deqp-vk', check=False, capture_output=True)
                return
            time.sleep(1)
    threading.Thread(target=watchdog, daemon=True).start()
    for line in p.stdout:
        m = CASE_RE.match(line)
        if m:
            current[0], current[1] = m.group(1), time.time()
            PROGRESS.update(current[0])
            continue
        m = RES_RE.match(line)
        if m and current[0]:
            results[current[0]] = (m.group(1), m.group(2))
            PROGRESS.update(current[0], m.group(1), m.group(2))
            current[0] = None
    p.wait()
    if current[0] and current[0] not in results:
        results[current[0]] = ('Timeout' if hung.is_set() else 'Crash',
                               'deqp-vk exit %s' % p.returncode)
        PROGRESS.update(current[0], *results[current[0]])
    return results


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('suite', nargs='?', help='suite name from suites.txt')
    ap.add_argument('--cases', help='comma-separated globs instead of a suite')
    ap.add_argument('--case-file', help='file with one case name or glob per line, instead of a suite')
    ap.add_argument('--driver', help='driver zip or .so (default: newest plain dist/ zip)')
    ap.add_argument('--cts', default=os.path.expanduser('~/Projects/ext/VK-GL-CTS'))
    ap.add_argument('--batch', type=int, default=400, help='cases per deqp-vk process')
    ap.add_argument('--timeout', type=int, default=60, help='seconds per case before Timeout')
    ap.add_argument('--baseline', help='earlier results CSV to diff against')
    ap.add_argument('--list', action='store_true', help='print the selected cases and exit')
    ap.add_argument('--no-exclude', action='store_true', help='ignore the [exclude] section')
    args = ap.parse_args()

    suites = read_suites(os.path.join(HERE, 'suites.txt'))
    if args.case_file:
        with open(args.case_file) as f:
            include = [l.strip() for l in f if l.strip() and not l.startswith('#')]
        name = os.path.splitext(os.path.basename(args.case_file))[0]
    elif args.cases:
        include, name = args.cases.split(','), 'custom'
    elif args.suite in suites:
        include, name = suites[args.suite], args.suite
    else:
        sys.exit('error: pick a suite (%s) or --cases' % ', '.join(s for s in suites if s != 'exclude'))
    cases = select(mustpass(args.cts), include, [] if args.no_exclude else suites.get('exclude', []))
    if args.list:
        print('\n'.join(cases))
        return
    if not cases:
        sys.exit('error: no cases selected')

    driver = args.driver
    if not driver:
        zips = sorted((z for z in os.listdir(os.path.join(ROOT, 'dist'))
                       if z.startswith('radv-xclipse-') and z.endswith('.zip')
                       and not re.search(r'-(perfetto|glibc|wayland)', z)),
                      key=lambda z: os.path.getmtime(os.path.join(ROOT, 'dist', z)))
        if not zips:
            sys.exit('error: no driver zip in dist/')
        driver = os.path.join(ROOT, 'dist', zips[-1])
    print('suite %s: %d cases, driver %s' % (name, len(cases), os.path.basename(driver)))
    pick_device()
    push_files(driver, args.cts)

    global PROGRESS
    PROGRESS = Progress(len(cases), name)
    results, todo, t0 = {}, list(cases), time.time()
    while todo:
        batch = todo[:args.batch]
        got = run_batch(batch, args.timeout)
        if not got:
            # deqp-vk died before the first case: record it and move on.
            got = {batch[0]: ('Crash', 'deqp-vk failed to start')}
            PROGRESS.update(batch[0], 'Crash', 'deqp-vk failed to start')
        results.update(got)
        done = set(got)
        # Resume after the last case that produced a result (crash/timeout included).
        last = max(i for i, c in enumerate(batch) if c in done)
        todo = todo[last + 1:]
    print()

    os.makedirs(os.path.join(HERE, 'results'), exist_ok=True)
    out = os.path.join(HERE, 'results', '%s-%s.csv' % (
        datetime.datetime.now().strftime('%Y%m%d-%H%M%S'), name))
    with open(out, 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['case', 'status', 'detail'])
        for c in cases:
            if c in results:
                w.writerow([c, *results[c]])
    counts = {}
    for s, _ in results.values():
        counts[s] = counts.get(s, 0) + 1
    print('%s in %.0f s: %s' % (out, time.time() - t0,
                                ', '.join('%s %d' % kv for kv in sorted(counts.items()))))
    bad = [(c, s, d) for c, (s, d) in results.items() if s not in GOOD]
    for c, s, d in bad[:40]:
        print('  %-9s %s  %s' % (s, c, d[:100]))
    if len(bad) > 40:
        print('  ... %d more in the CSV' % (len(bad) - 40))

    if args.baseline:
        old = {r['case']: r['status'] for r in csv.DictReader(open(args.baseline))}
        regress = [c for c, (s, _) in results.items() if s not in GOOD and old.get(c) in GOOD]
        fixed = [c for c, (s, _) in results.items() if s in GOOD and c in old and old[c] not in GOOD]
        print('vs %s: %d regressions, %d fixed' % (os.path.basename(args.baseline), len(regress), len(fixed)))
        for c in regress:
            print('  REGRESSED %s: %s -> %s' % (c, old[c], results[c][0]))
        for c in fixed:
            print('  fixed     %s: %s -> %s' % (c, old[c], results[c][0]))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
