"""Prints through the real Print dialog to "Microsoft Print to PDF" and checks the resulting files.

Never uses another printer: the name must match exactly and the port must be the one that asks for a file.
Usage: python tests/print_test.py [case ...]     Output goes to build/printtest.
"""
import os, sys
from ui import *
import pymupdf

SAFE = 'Microsoft Print to PDF'
OUT = os.path.join(ROOT, 'build', 'printtest'); os.makedirs(OUT, exist_ok=True)
CMB_PRINTER, EDT_COPIES, STC_WHERE = 0x473, 0x482, 0x44D
ALL, CURRENT, RANGE, PAGES, PERSHEET, ORIENT, COLOR, SIZE, PAPER, INFO = range(2000, 2010)
path = lambda n: os.path.join(OUT, n)

def fixtures():
    d = pymupdf.open()
    for i in range(15):
        p = d.new_page(width=595, height=842); p.insert_text((60, 90), f'Page {i + 1}', fontsize=48)
        for k in range(30): p.insert_text((60, 150 + k * 20), f'line {k + 1}: the quick brown fox jumps over the lazy dog', fontsize=14)
    d.save(path('text.pdf'))
    d = pymupdf.open()
    for w, h in ((595, 842), (842, 595), (595, 842)): d.new_page(width=w, height=h).insert_text((60, 90), f'{w} x {h}', fontsize=40)
    d.save(path('mixed.pdf'))
    d = pymupdf.open(); p = d.new_page(width=842, height=595)
    p.draw_rect((50, 50, 300, 300), color=(1, 0, 0), fill=(1, 0, 0), width=0)
    p.draw_rect((350, 200, 600, 500), fill=(0, 0, 1), fill_opacity=.4)
    im = pymupdf.Pixmap(pymupdf.csRGB, (0, 0, 64, 64)); im.set_rect(im.irect, (0, 200, 80)); p.insert_image((620, 50, 800, 230), pixmap=im)
    p.insert_text((60, 550), 'Color text', fontsize=30, color=(1, 0, 1)); d.save(path('color.pdf'))
    d = pymupdf.open(); p = d.new_page(); w = pymupdf.Widget(); w.field_type = pymupdf.PDF_WIDGET_TYPE_TEXT
    w.field_name = 'n'; w.field_value = 'FORM VALUE'; w.text_fontsize = 20; w.rect = pymupdf.Rect(72, 72, 300, 110); p.add_widget(w); d.save(path('form.pdf'))

def popup(a):
    h = u.GetLastActivePopup(a.h); return h if h != a.h else None
def text(h): b = C.create_unicode_buffer(600); u.SendMessageW(h, 13, 600, C.addressof(b)); return b.value
def settext(h, s): b = C.create_unicode_buffer(s); u.SendMessageW(h, 12, 0, C.addressof(b))
def select(d, id, n): u.SendMessageW(u.GetDlgItem(d, id), 0x14E, n, 0); u.SendMessageW(d, 0x111, (1 << 16) | id, u.GetDlgItem(d, id))
def pick(d, id, name):
    b = C.create_unicode_buffer(name); i = u.SendMessageW(u.GetDlgItem(d, id), 0x158, 2**64 - 1, C.addressof(b))  # exact match only
    assert i >= 0, f'{name!r} is not in the list'
    select(d, id, i)
def children(h):
    out = []
    @C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
    def cb(c, _): out.append(c); return True
    u.EnumChildWindows(W.HWND(h), cb, 0); return out

def run(name, src, pages=None, current=False, persheet=0, orient=0, color=0, size=0, copies=None, paper=None, cancel=False):
    """Returns the printed document, or what happened instead."""
    out = path(f'out_{name}.pdf')
    if os.path.exists(out): os.remove(out)
    a = App(path(src)); a.ready()
    try:
        u.PostMessageW(a.h, 0x111, 225, 0)
        d = wait(lambda: popup(a)); wait(lambda: text(u.GetDlgItem(d, INFO))); time.sleep(.3)
        pick(d, CMB_PRINTER, SAFE); time.sleep(.5)
        if pages: settext(u.GetDlgItem(d, PAGES), pages)
        if current: u.SendMessageW(u.GetDlgItem(d, CURRENT), 0xF5, 0, 0)
        for id, v in ((PERSHEET, persheet), (ORIENT, orient), (COLOR, color), (SIZE, size)): select(d, id, v)
        if copies: settext(u.GetDlgItem(d, EDT_COPIES), str(copies))
        if paper: u.SendMessageW(d, 0x111, (7 << 16) | PAPER, u.GetDlgItem(d, PAPER)); pick(d, PAPER, paper)
        time.sleep(1); h = a.h; a.h = d; a.shot(path(f'dialog_{name}.png')); a.h = h
        where = text(u.GetDlgItem(d, STC_WHERE))
        assert text(u.GetDlgItem(d, CMB_PRINTER)) == SAFE and where == 'PORTPROMPT:', where
        u.PostMessageW(d, 0x111, 1, 0)
        if pages == 'nonsense':
            m = wait(lambda: popup(a) if popup(a) != d else None); time.sleep(.2)
            return text(u.GetDlgItem(m, 0xFFFF))
        s = wait(lambda: popup(a) if popup(a) not in (None, d) else None, 30)
        box = wait(lambda: [c for c in children(s) if u.GetDlgCtrlID(W.HWND(c)) == 1001]); time.sleep(.5)
        settext(box[0], out); u.PostMessageW(u.GetDlgItem(s, 1), 0xF5, 0, 0)
        if cancel:
            wait(lambda: not u.IsWindow(W.HWND(s))); a.cmd(213); time.sleep(1); assert a.p.poll() is None; return 'cancelled'
        def done():
            p = popup(a)
            if p and p != s: raise AssertionError('message: ' + text(u.GetDlgItem(p, 0xFFFF)))
            try: return pymupdf.open(out)
            except Exception: return None
        r = wait(done, 60); r[0].get_pixmap(dpi=70).save(path(f'page_{name}.png')); return r
    finally: a.kill()

def pixels(page, dpi=72):
    x = page.get_pixmap(dpi=dpi); s, n = x.samples, x.n
    return x.width, [(s[i], s[i + 1], s[i + 2]) for i in range(0, len(s), n)]
def colored(page): return sum(max(c) - min(c) > 24 for c in pixels(page)[1])
def dark(page): return sum(max(c) < 128 for c in pixels(page)[1])
def shape(d): return ''.join('L' if p.rect.width > p.rect.height else 'P' for p in d)
def red_width(page):
    w, px = pixels(page); xs = [i % w for i, c in enumerate(px) if c[0] > 200 and c[1] < 60 and c[2] < 60]; return max(xs) - min(xs) + 1

CASES = {
    'range': (dict(src='text.pdf', pages='1-3, 5'), lambda d: shape(d) == 'PPPP'),
    'two': (dict(src='text.pdf', pages='2-5', persheet=1), lambda d: shape(d) == 'LL'),
    'four': (dict(src='text.pdf', persheet=2), lambda d: shape(d) == 'PPPP'),
    'landscape': (dict(src='text.pdf', current=True, orient=2), lambda d: shape(d) == 'L'),
    'mixed': (dict(src='mixed.pdf'), lambda d: shape(d) == 'PLP'),
    'color': (dict(src='color.pdf'), lambda d: colored(d[0]) > 20000),
    'gray': (dict(src='color.pdf', color=1), lambda d: colored(d[0]) == 0 and dark(d[0]) > 500),
    'actual': (dict(src='color.pdf', size=1, paper='A3'), lambda d: abs(red_width(d[0]) - 250) <= 2 and max(d[0].rect[2:]) > 1100),
    'form': (dict(src='form.pdf'), lambda d: dark(d[0]) > 100),
    'copies': (dict(src='text.pdf', pages='1,2', copies=3), lambda d: len(d) == 6),
    'nonsense': (dict(src='text.pdf', pages='nonsense'), lambda m: 'from 1 to 15' in m),
    'cancel': (dict(src='text.pdf', cancel=True), lambda m: m == 'cancelled'),
}
if __name__ == '__main__':
    fixtures(); failed = []
    for n in sys.argv[1:] or CASES:
        args, check = CASES[n]
        try:
            with clean_settings(): r = run(n, **args)
            ok = check(r); info = r if isinstance(r, str) else f'{len(r)} sides, {shape(r)}'
        except Exception as e: ok, info = False, repr(e)
        print('ok  ' if ok else 'FAIL', n, '-', info, flush=True)
        if not ok: failed.append(n)
    sys.exit(bool(failed))
