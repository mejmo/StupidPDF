"""Startup time of two builds, run alternately: python tests/compare.py old.exe new.exe file.pdf ...  [--runs N]"""
import os, statistics, subprocess, sys, tempfile
args = sys.argv[1:]; runs = 30
if '--runs' in args: i = args.index('--runs'); runs = int(args[i + 1]); del args[i:i + 2]
exes, files = [os.path.abspath(a) for a in args[:2]], args[2:]
out = os.path.join(tempfile.gettempdir(), 'stupidpdf_bench.txt')
def once(exe, f):
    if os.path.exists(out): os.remove(out)
    subprocess.run([exe, '--bench', out, f]); return int(open(out).read())
print(f'{"file":24} {"old":>12} {"new":>12}   median (fastest), ms')
for f in files:
    for e in exes: once(e, f); once(e, f)
    t = [[], []]
    for n in range(runs):
        for k in ((0, 1) if n % 2 else (1, 0)): t[k].append(once(exes[k], f))
    print(f'{os.path.basename(f):24} ' + ' '.join(f'{statistics.median(x):6.1f} ({min(x):3})' for x in t), flush=True)
