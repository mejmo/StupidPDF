"""Drives the app through links, contents, rotation, dark mode, recent files and OCR, and checks what comes out.

Changes this user's StupidPDF settings and clipboard. Output goes to build/featuretest.
Usage: python tests/feature_test.py [case ...]
"""
import http.server, os, subprocess, sys, threading
from ui import *
import pymupdf
from PIL import Image

OUT = os.path.join(ROOT, 'build', 'featuretest'); os.makedirs(OUT, exist_ok=True)
path = lambda n: os.path.join(OUT, n)
CMD = dict(reload=202, copy=203, all=204, ocr=205, zoom100=208, page_fit=210, escape=213, down=215, next=219, home=220, end=221,
           find=222, ocrall=226, outline=227, back=228, left=229, right=230, dark=231, nextpage=235, prevpage=236, recent=400)
SERVED = []

def fixtures():
    d = pymupdf.open()
    for i in range(12):
        p = d.new_page(width=595, height=842); p.insert_text((72, 100), f'Chapter {i + 1}', fontsize=30)
        for k in range(20): p.insert_text((72, 300 + k * 20), f'Chapter {i + 1} line {k + 1} of text', fontsize=12)
    p = d[0]
    p.insert_link(dict(kind=pymupdf.LINK_GOTO, page=6, to=pymupdf.Point(72, 400), **{'from': pymupdf.Rect(72, 150, 300, 180)}))
    p.insert_link(dict(kind=pymupdf.LINK_URI, uri='file:///C:/Windows/win.ini', **{'from': pymupdf.Rect(72, 190, 300, 220)}))
    p.insert_link(dict(kind=pymupdf.LINK_URI, uri='http://127.0.0.1:8123/clicked', **{'from': pymupdf.Rect(72, 230, 300, 260)}))
    d.set_toc([[1 if i % 3 == 0 else 2, f'Kapitola {i + 1} – žltý kôň', i + 1] for i in range(12)]); d.save(path('book.pdf'))
    d = pymupdf.open()
    for i in range(4):  # a scan; the last page lies on its side
        t = pymupdf.open(); q = t.new_page(width=595, height=842); q.insert_text((72, 120), f'Scanned page number {i + 1}', fontsize=28)
        q.insert_text((72, 200), 'The quick brown fox jumps over the lazy dog', fontsize=18)
        pm = q.get_pixmap(dpi=200); im = Image.frombytes('RGB', (pm.width, pm.height), pm.samples)
        if i == 3: im = im.rotate(90, expand=True)
        im.save(path('scan.png')); w, h = (842, 595) if i == 3 else (595, 842)
        d.new_page(width=w, height=h).insert_image((0, 0, w, h), filename=path('scan.png'))
    d.save(path('scan.pdf'))
    d = pymupdf.open(); p = d.new_page(width=595, height=842); p.insert_text((72, 100), 'Text and a photo', fontsize=30)
    pm = pymupdf.Pixmap(pymupdf.csRGB, (0, 0, 64, 64)); pm.set_rect(pm.irect, (250, 200, 40)); p.insert_image((72, 300, 272, 500), pixmap=pm); d.save(path('photo.pdf'))

def page(a): return int(a.ready()[0].split(' /')[0])
def zoom(a): return int(re.search(r'(\d+)%', a.title())[1])
def dpi(a): return u.GetDpiForWindow(W.HWND(a.h))
def at(a, x, y, ox=0):
    """Window position of a point of the first page, at 100% and scrolled to the top."""
    r = W.RECT(); u.GetClientRect(W.HWND(a.h), C.byref(r)); k = dpi(a) / 72; w = round(595 * k)
    return ox + (r.right - ox - w) // 2 + int(x * k), 8 * dpi(a) // 96 + int(y * k)
def click(a, p): a.mouse(0x201, *p, 1); a.mouse(0x202, *p)
def close(a): u.PostMessageW(a.h, 0x10, 0, 0); a.p.wait(10)
def tree(a): u.FindWindowExW.restype = W.HWND; return u.FindWindowExW(W.HWND(a.h), None, 'SysTreeView32', None)
def start(f): a = App(path(f) if f else None, 1000 * 2, 1300); f and a.ready(); time.sleep(.5); return a
def image(a, n): a.shot(path(n + '.png')); return Image.open(path(n + '.png')).convert('L')
def children(h):
    out = []
    @C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
    def cb(c, _): out.append(c); return True
    u.EnumChildWindows(W.HWND(h), cb, 0); return out
def cls(h): b = C.create_unicode_buffer(99); u.GetClassNameW(W.HWND(h), b, 99); return b.value
def ocr_available():
    ps = "Add-Type -A System.Runtime.WindowsRuntime; [Windows.Media.Ocr.OcrEngine,Windows.Foundation,ContentType=WindowsRuntime]::AvailableRecognizerLanguages.Count"
    return subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, text=True).stdout.strip() not in ('', '0')
def forget():
    subprocess.run(['reg', 'delete', r'HKCU\Software\StupidPDF', '/v', 'Recent', '/f'], capture_output=True)

def t_links():
    a = start('book.pdf')
    try:
        a.cmd(CMD['zoom100']); a.cmd(CMD['home']); time.sleep(.3)
        click(a, at(a, 100, 165)); wait(lambda: page(a) == 7); a.cmd(CMD['back']); assert page(a) == 1
        click(a, at(a, 100, 205)); time.sleep(.3); image(a, 'blocked'); assert page(a) == 1
        if os.environ.get('CI'):  # opens a real browser
            class H(http.server.BaseHTTPRequestHandler):
                def do_GET(s): SERVED.append(s.path); s.send_response(200); s.end_headers()
                def log_message(*_): pass
            threading.Thread(target=http.server.HTTPServer(('127.0.0.1', 8123), H).serve_forever, daemon=True).start()
            click(a, at(a, 100, 245)); wait(lambda: '/clicked' in SERVED, 60)
        return 'jump, back, blocked file link' + (', web link' if SERVED else '')
    finally: a.kill()

def t_contents():
    a = start('book.pdf')
    try:
        a.cmd(CMD['outline']); t = wait(lambda: tree(a)); wait(lambda: u.IsWindowVisible(W.HWND(t)))
        n = u.SendMessageW(t, 0x1105, 0, 0); assert n == 12, n
        for _ in range(2): u.PostMessageW(t, 0x100, 0x28, 0)  # Down
        time.sleep(.5); image(a, 'contents'); p = page(a); assert p in (4, 7), p
        a.cmd(CMD['outline']); time.sleep(.2); assert not u.IsWindowVisible(W.HWND(t)); return f'12 entries, went to page {p}'
    finally: a.kill()

def t_resume():
    forget(); a = start('book.pdf'); a.cmd(CMD['outline']); time.sleep(.5); a.cmd(CMD['zoom100']); a.cmd(CMD['right'])
    for _ in range(5): a.cmd(CMD['nextpage'])
    a.cmd(CMD['down']); before = (page(a), zoom(a)); image(a, 'resume1'); close(a)
    a = start('book.pdf')
    try:
        after = (page(a), zoom(a)); image(a, 'resume2'); assert before == after == (6, 100), (before, after)
        assert tree(a) and u.IsWindowVisible(W.HWND(tree(a))), 'panel not restored'
        x, y = Image.open(path('resume1.png')), Image.open(path('resume2.png')); assert x.size == y.size
        return f'page {after[0]}, {after[1]}%, rotated, panel open'
    finally: a.kill(); forget()

def t_recent():
    forget()
    for f in ('scan.pdf', 'book.pdf'): close(start(f))
    a = start(None)
    try:
        image(a, 'start'); a.cmd(CMD['recent'] + 1); a.ready(); assert 'scan.pdf' in a.title(), a.title(); return 'start screen list opens the right file'
    finally: a.kill(); forget()

def t_rotate():
    a = start('book.pdf')
    try:
        a.cmd(CMD['page_fit']); time.sleep(.3); a.cmd(CMD['right']); time.sleep(.5); image(a, 'rotated')
        r = W.RECT(); u.GetClientRect(W.HWND(a.h), C.byref(r)); a.drag((r.right // 2 - 300, 60), (r.right // 2 + 300, r.bottom - 80)); time.sleep(.1); image(a, 'rotated_selection')
        c = a.copy(); assert 'line' in c; a.cmd(CMD['all']); assert a.copy().count('of text') == 240
        for _ in range(3): a.cmd(CMD['right'])
        assert page(a) == 1; return 'selects and copies while rotated'
    finally: a.kill()

def t_dark():
    a = start('photo.pdf')
    try:
        light = image(a, 'light').resize((1, 1)).getpixel((0, 0)); a.cmd(CMD['dark']); time.sleep(.6); dark = image(a, 'dark').resize((1, 1)).getpixel((0, 0))
        im = Image.open(path('dark.png')).convert('RGB'); photo = sum(1 for p in im.resize((200, 130)).get_flattened_data() if p[0] > 200 and p[2] < 90)
        assert light > 150 and dark < 70, (light, dark); assert photo > 100, 'photo was inverted'
    finally: a.cmd(CMD['dark']); a.kill()
    return f'brightness {light} -> {dark}, photo kept'

def t_ocr():
    if not ocr_available(): return 'skipped: no OCR language on this computer'
    a = start('scan.pdf')
    try:
        t = time.time(); a.cmd(CMD['ocrall'])
        def done(): a.cmd(CMD['all']); c = a.copy(); return c if all(f'number {i}' in c for i in (1, 2, 3)) else None
        wait(done, 60); t = time.time() - t
        a.cmd(CMD['escape']); a.cmd(CMD['end']); a.cmd(CMD['right']); a.cmd(CMD['end']); time.sleep(.3); a.cmd(CMD['ocr'])
        def side(): a.cmd(CMD['all']); c = a.copy(); return 'number 4' in c and 'quick brown' in c.split('number 4')[1]
        wait(side, 30); time.sleep(.2); image(a, 'ocr_sideways'); return f'whole document in {t:.1f} s, sideways page after rotating'
    finally: a.kill()

def t_search():
    a = start('book.pdf')
    try:
        a.cmd(CMD['outline']); time.sleep(.4); a.cmd(CMD['find'])
        e = wait(lambda: [c for c in children(a.h) if u.GetWindowTextLengthW(W.HWND(c)) == 0 and cls(c) == 'Edit'])[0]
        b = C.create_unicode_buffer('CHÁPTER 9 line 4'); u.SendMessageW(e, 12, 0, C.addressof(b)); wait(lambda: page(a) == 9); image(a, 'search')
        a.cmd(CMD['escape']); c = a.copy(); assert c == 'Chapter 9 line 4', c; return 'found on page 9, ignoring case and accents'
    finally: a.kill()

def t_fullscreen():
    a = start('book.pdf')
    try:
        u.GetMenu.restype = W.HMENU; has = lambda: bool(u.GetMenu(W.HWND(a.h))); r1, r2 = W.RECT(), W.RECT()
        assert has(); u.GetWindowRect(W.HWND(a.h), C.byref(r1)); a.cmd(212); time.sleep(.3); assert not has()
        a.cmd(CMD['escape']); time.sleep(.3); assert has(); u.GetWindowRect(W.HWND(a.h), C.byref(r2)); assert r1.right == r2.right and r1.bottom == r2.bottom
        return 'menu hidden and restored'
    finally: a.kill()

def t_empty():
    a = start('photo.pdf')
    try: a.cmd(CMD['outline']); time.sleep(.4); assert not tree(a); image(a, 'no_contents'); return 'no contents: says so'
    finally: a.kill()

if __name__ == '__main__':
    fixtures(); old = clip(); failed = 0
    cases = {k[2:]: f for k, f in list(globals().items()) if k.startswith('t_')}
    for n in sys.argv[1:] or cases:
        try: print('ok  ', n, '-', cases[n](), flush=True)
        except Exception as e: failed += 1; print('FAIL', n, '-', repr(e), flush=True)
    if old is not None: clip(old)
    sys.exit(bool(failed))
