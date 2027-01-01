"""Measures process start -> first page fully drawn for generated PDFs of different kinds. Output: a Markdown table."""
import os, statistics, subprocess, sys, tempfile, time
from ui import EXE, App, sandboxes
import pymupdf
from PIL import Image
import ctypes as C, ctypes.wintypes as W, io, random

RUNS = 10
LINE = 'The quick brown fox jumps over the lazy dog, and 1234567890 numbers follow.'

def text_page(d, i=0, lines=45):
    p = d.new_page(width=595, height=842); p.insert_text((50, 60), f'Chapter {i + 1}', fontsize=20)
    for k in range(lines): p.insert_text((50, 90 + k * 16), LINE, fontsize=11)
    return p

def text(d):
    for i in range(20): text_page(d, i)
def book(d):
    for i in range(1000): text_page(d, i)
def scan(d):  # 300 dpi color pages with scanner noise
    random.seed(1)
    for i in range(10):
        t = pymupdf.open(); pm = text_page(t, i).get_pixmap(dpi=300)
        im = Image.frombytes('RGB', (pm.width, pm.height), pm.samples)
        im = Image.blend(im, Image.effect_noise(im.size, 60).convert('RGB'), .12); b = io.BytesIO(); im.save(b, 'JPEG', quality=80)
        d.new_page(width=595, height=842).insert_image((0, 0, 595, 842), stream=b.getvalue())
def photos(d):  # 24-megapixel photos, two per page
    for i in range(5):
        p = d.new_page(width=595, height=842)
        for k in range(2):
            a = [Image.effect_noise((750, 500), 80).resize((6000, 4000), Image.BICUBIC) for _ in range(3)]
            b = io.BytesIO(); Image.merge('RGB', a).save(b, 'JPEG', quality=88); p.insert_image((40, 40 + k * 400, 555, 383 + k * 400), stream=b.getvalue())
def drawing(d):  # A1 technical drawing with 20,000 short lines
    random.seed(2); p = d.new_page(width=2384, height=1684); s = p.new_shape()
    for _ in range(20000):
        x, y = random.random() * 2280, random.random() * 1600; s.draw_line((x, y), (x + random.random() * 90, y + random.random() * 70))
    s.finish(width=.5); s.commit()
def art(d):  # extreme: 30,000 page-wide curves
    random.seed(3); p = d.new_page(width=3370, height=2384); s = p.new_shape(); r = lambda: (random.random() * 3370, random.random() * 2384)
    for _ in range(30000): s.draw_bezier(r(), r(), r(), r())
    s.finish(width=1); s.commit()
def form(d):
    p = text_page(d, 0, 2)
    for i in range(60):
        w = pymupdf.Widget(); w.field_type = pymupdf.PDF_WIDGET_TYPE_TEXT; w.field_name = f'f{i}'; w.field_value = f'Value {i}'
        x, y = 50 + i % 3 * 170, 150 + i // 3 * 32; w.rect = pymupdf.Rect(x, y, x + 150, y + 22); p.add_widget(w)

CASES = [('Text, 20 pages', text, {}), ('Book, 1,000 pages', book, {}), ('Encrypted (AES-256), 20 pages', text, dict(encryption=pymupdf.PDF_ENCRYPT_AES_256, owner_pw='x')),
         ('Form with 60 filled-in fields', form, {}), ('Color scan, 300 dpi, 10 pages', scan, {}), ('Photos, 24 megapixels, 2 per page', photos, {}),
         ('A1 drawing, 20,000 lines', drawing, {}), ('Extreme: 30,000 page-wide curves', art, {})]

def private_mb(pid):
    class PMC(C.Structure): _fields_ = [('cb', W.DWORD), ('pf', W.DWORD)] + [(f'a{i}', C.c_size_t) for i in range(9)]
    k = C.WinDLL('kernel32'); k.OpenProcess.restype = C.c_void_p; c = PMC(); c.cb = C.sizeof(c)
    k.K32GetProcessMemoryInfo.argtypes = [C.c_void_p, C.c_void_p, W.DWORD]; k.K32GetProcessMemoryInfo(k.OpenProcess(0x1010, False, pid), C.byref(c), c.cb)
    return c.a8 / 2**20

with tempfile.TemporaryDirectory() as tmp:
    print('| PDF | File size | First page drawn | Memory |\n|---|--:|--:|--:|')
    for name, make, opts in CASES:
        f, out = os.path.join(tmp, 'x.pdf'), os.path.join(tmp, 'x.txt'); d = pymupdf.open(); make(d); d.save(f, deflate=True, garbage=1, **opts); d.close()
        if os.path.exists(out): os.remove(out)
        subprocess.run([EXE, '--bench', out, f])  # warm up the file cache
        os.remove(out)
        for _ in range(RUNS if make is not art else 3): subprocess.run([EXE, '--bench', out, f])
        ms = statistics.median(int(x) for x in open(out).read().split())
        a = App(f, None); a.ready(); time.sleep(1.5 if make is not art else 8); mb = sum(map(private_mb, [a.p.pid, *sandboxes(a.p.pid)[0]])); a.kill(); a.p.wait()
        size = os.path.getsize(f); size = f'{size / 2**20:.1f} MB' if size > 2**20 else f'{size // 1024} KB'
        print(f'| {name} | {size} | **{ms:.0f} ms** | {mb:.0f} MB |', flush=True)
