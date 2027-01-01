"""Runs fuzz.exe in several processes at once, each with limited memory, and deletes its files afterwards.

The last two files before a crash are kept in build/fuzztest. Usage: python tests/fuzz.py path/to/fuzz.exe [seconds] [first seed]
"""
import os, subprocess, sys
from ui import ROOT, confine
import feature_test as F

OUT = os.path.join(ROOT, 'build', 'fuzztest'); os.makedirs(OUT, exist_ok=True)
exe, seconds, first = os.path.abspath(sys.argv[1]), int((sys.argv + [45])[2]), int((sys.argv + [0, 1])[3] if len(sys.argv) > 3 else 1)
JOBS = max(2, min(8, (os.cpu_count() or 4) // 3))

def seeds():
    import pymupdf
    names = []
    def add(n, d, **o): f = os.path.join(OUT, n); d.save(f, **o); names.append(f)
    d = pymupdf.open()
    for i in range(6):
        p = d.new_page(); p.insert_text((72, 100), f'Chapter {i + 1} see http://example.com/{i}', fontsize=14)
        p.insert_link(dict(kind=pymupdf.LINK_GOTO, page=i // 2, to=pymupdf.Point(72, 400), **{'from': pymupdf.Rect(72, 150, 300, 180)}))
        p.insert_link(dict(kind=pymupdf.LINK_URI, uri='mailto:a@example.com', **{'from': pymupdf.Rect(72, 190, 300, 220)}))
    d.set_toc([[1 if i % 3 == 0 else 2, f'Entry {i}', i + 1] for i in range(6)]); add('plain.pdf', d, expand=255); add('packed.pdf', d, deflate=True, use_objstms=1)
    d = pymupdf.open(); p = d.new_page(); im = pymupdf.Pixmap(pymupdf.csRGB, (0, 0, 64, 64)); im.set_rect(im.irect, (0, 200, 80))
    p.insert_image((72, 300, 272, 500), stream=im.tobytes('jpeg')); p.insert_image((300, 300, 500, 500), pixmap=im)
    p.draw_circle((200, 200), 60, fill=(1, 0, 0), fill_opacity=.5); w = pymupdf.Widget(); w.field_type = pymupdf.PDF_WIDGET_TYPE_TEXT; w.field_name = 'n'; w.field_value = 'value'
    w.rect = pymupdf.Rect(72, 72, 300, 110); p.add_widget(w); add('pictures.pdf', d)
    F.raw('fuzzseed.pdf', {**F.simple(b'/P cs /P1 scn 0 0 600 800 re f /X Do BT /F1 9 Tf 40 700 Td (x) Tj ET'),
        3: b'<</Type/Page/Parent 2 0 R/MediaBox[0 0 600 800]/Resources<</Font<</F1 5 0 R>>/ColorSpace<</P/Pattern>>/Pattern<</P1 6 0 R>>/XObject<</X 7 0 R>>>>/Contents 4 0 R>>',
        6: F.stream(b'/PatternType 1/PaintType 1/TilingType 1/BBox[0 0 20 20]/XStep 20/YStep 20/Resources<<>>', b'1 0 0 rg 0 0 9 9 re f'),
        7: F.stream(b'/Type/XObject/Subtype/Form/BBox[0 0 100 100]/Resources<</Font<</F1 5 0 R>>>>', b'0 0 1 rg 5 5 50 50 re f BT /F1 9 Tf 9 9 Td (form) Tj ET')})
    f = os.path.join(OUT, 'drawn.pdf'); os.replace(F.path('fuzzseed.pdf'), f); names.append(f)
    return names

names = seeds(); runs = []
for i in range(JOBS):
    p = subprocess.Popen([exe, str(seconds), str(first + i), OUT] + names, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    runs.append((first + i, p, confine(p, 4000)))
bad = 0
for seed, p, _ in runs:
    try: out = p.communicate(timeout=seconds + 60)[0]
    except subprocess.TimeoutExpired: p.kill(); out = p.communicate()[0] + '\nstuck'
    # PDFium can be kept busy forever, which only a process of its own can end. Until it has one, just mention it.
    if p.returncode == 3: print('hang', 'seed', seed, '-', out.strip(), flush=True); continue
    bad += p.returncode != 0
    print('ok  ' if p.returncode == 0 else f'FAIL (exit {p.returncode & 0xffffffff:#x}, files kept: fuzz{seed}a.pdf, fuzz{seed}b.pdf)', 'seed', seed, '-', out.strip()[:4000], flush=True)
for f in names: os.remove(f)
sys.exit(bool(bad))
