"""Drives the app through links, contents, rotation, dark mode, recent files and OCR, and checks what comes out.

Changes this user's StupidPDF settings and clipboard, and puts them back. Don't run it twice at the same time. Output goes to build/featuretest.
Usage: python tests/feature_test.py [case ...]
"""
import http.server, os, subprocess, sys, threading, zlib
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
        wait(lambda: u.SendMessageW(t, 0x1105, 0, 0) == 12)  # they are added bit by bit
        for _ in range(2): u.PostMessageW(t, 0x100, 0x28, 0)  # Down
        wait(lambda: page(a) == 7); time.sleep(.3); image(a, 'contents'); p = page(a); assert p == 7, p
        marked = lambda: u.SendMessageW(t, 0x110A, 9, 0); was = marked()  # the entry of the page being read is marked
        a.cmd(CMD['home']); wait(lambda: marked() != was); first = marked(); a.cmd(CMD['end']); wait(lambda: marked() not in (first, was)); assert page(a) == 12
        a.cmd(CMD['outline']); time.sleep(.2); assert not u.IsWindowVisible(W.HWND(t)); return f'12 entries, went to page {p}, marks what is being read'
    finally: a.kill()

def t_contents_web():
    """Entries that open a web page are marked, and show the address as soon as the mouse is there. Needs no click."""
    def pdf(name, web):
        o = simple(root=b'/Outlines 6 0 R'); o[6] = b'<</First 7 0 R/Last 7 0 R/Count 1>>'
        o[7] = b'<</Title(Entry)/Parent 6 0 R%s>>' % (b'/A<</S/URI/URI(https://example.com/%s)>>' % (b'x' * 60) if web else b'/Dest[3 0 R/Fit]'); raw(name, o)
    seen = {}
    for name, web in (('tocpage.pdf', False), ('tocweb.pdf', True)):
        pdf(name, web); a = start(name)
        try:
            a.cmd(CMD['outline']); t = wait(lambda: tree(a)); wait(lambda: u.IsWindowVisible(W.HWND(t))); time.sleep(.5)
            r = W.RECT(); u.GetClientRect(W.HWND(t), C.byref(r)); k = dpi(a) / 96; pane = image(a, name[:-4]); full = pane.size
            row = pane.crop((r.right - int(32 * k), int(4 * k), r.right - int(8 * k), full[1] // 4)).getcolors(1 << 16)
            hint = lambda: sum(n for n, c in image(a, name[:-4] + '_hover').crop((r.right + int(20 * k), full[1] * 3 // 4, full[0], full[1])).getcolors(1 << 16) if c < 45)
            shown = web
            if os.environ.get('CI'):  # moves the real mouse
                was = hint(); p = W.POINT(int(60 * k), int(15 * k)); u.ClientToScreen(W.HWND(t), C.byref(p))
                u.SetCursorPos(p.x, p.y); time.sleep(.3); u.SetCursorPos(p.x + 2, p.y); time.sleep(.3); shown = hint() - was > 2000
                u.SetCursorPos(0, 0); time.sleep(.3); assert hint() - was < 200, 'stays after the mouse left'
            seen[web] = len(row), shown
        finally: a.kill(); a.p.wait(10); os.remove(path(name))
    assert seen[True][0] > seen[False][0] and seen[True][1] and not seen[False][1], seen
    return 'marked' + (', address shown at once' if os.environ.get('CI') else '')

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

def where(a, i):
    """Middle of a toolbar button on the screen; None if it isn't shown."""
    v = u.SendMessageW(a.h, 0x8000 + 200, i, 0)
    if not v: return None
    p = W.POINT(C.c_short(v & 0xffff).value, C.c_short(v >> 16 & 0xffff).value); u.ClientToScreen(W.HWND(a.h), C.byref(p)); return p
def press(a, i):
    p = where(a, i); assert p, f'button {i} is not there'; at = lambda q: (q.y & 0xffff) << 16 | (q.x & 0xffff)
    hit = u.SendMessageW(a.h, 0x84, 0, at(p)); assert hit == 19, (i, hit); u.SendMessageW(a.h, 0xA1, hit, at(p))
    u.ScreenToClient(W.HWND(a.h), C.byref(p)); u.SendMessageW(a.h, 0x202, 0, at(p))
def popup(a):
    """The menu of the app that is open now."""
    out = []
    @C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
    def cb(h, _):
        p = W.DWORD(); u.GetWindowThreadProcessId(W.HWND(h), C.byref(p))
        if p.value == a.p.pid and cls(h) == '#32768' and u.IsWindowVisible(W.HWND(h)): out.append(h)
        return True
    u.EnumWindows(cb, 0); return out

def t_toolbar():
    a = start('book.pdf')
    try:
        every = [200, 205, 206, 207, 209, 211, 222, 225, 227, 230, 231, 235, 236, 238, 239]; d = dpi(a) / 96
        u.SetWindowPos(W.HWND(a.h), None, 0, 0, int(960 * d), int(600 * d), 0x16); assert all(where(a, i) for i in every), 'not all fit in a new window'
        a.cmd(CMD['home']); press(a, 235); wait(lambda: page(a) == 2); press(a, 236); wait(lambda: page(a) == 1)
        z = zoom(a); press(a, 206); wait(lambda: zoom(a) > z); press(a, 207); wait(lambda: abs(zoom(a) - z) < 2); press(a, 209); wait(lambda: zoom(a) > z or zoom(a) > 100)
        press(a, 227); wait(lambda: tree(a) and u.IsWindowVisible(W.HWND(tree(a)))); press(a, 227); wait(lambda: not u.IsWindowVisible(W.HWND(tree(a))))
        box = lambda: any(cls(c) == 'Edit' and u.IsWindowVisible(W.HWND(c)) for c in children(a.h))
        press(a, 222); wait(box); press(a, 222); wait(lambda: not box())
        p = where(a, 235); q = where(a, 225); u.SendMessageW(a.h, 0xA1, 19, p.y << 16 | p.x); u.ScreenToClient(W.HWND(a.h), C.byref(q))  # let go somewhere else
        now = page(a); u.SendMessageW(a.h, 0x202, 0, (q.y & 0xffff) << 16 | (q.x & 0xffff)); time.sleep(.2); assert page(a) == now and not popup(a)
        for i in (239, 238):  # the two that open a menu
            p = where(a, i); u.PostMessageW(a.h, 0xA1, 19, p.y << 16 | p.x); wait(lambda: popup(a)); u.PostMessageW(a.h, 0x1F, 0, 0); wait(lambda: not popup(a))
        look = lambda: image(a, 'toolbar').resize((1, 1)).getpixel((0, 0)); light = look()
        u.PostMessageW(a.h, 0x112, 0xF100, ord('v')); wait(lambda: len(popup(a)) == 2); u.PostMessageW(a.h, 0x102, ord('d'), 0); wait(lambda: look() < light - 60)  # Alt+V, D: dark mode
        r = W.RECT(); u.GetClientRect(W.HWND(a.h), C.byref(r)); a.cmd(237); r2 = W.RECT(); u.GetClientRect(W.HWND(a.h), C.byref(r2)); assert r2.bottom > r.bottom; press(a, 235); wait(lambda: page(a) == 2)
        u.SetWindowPos(W.HWND(a.h), None, 0, 0, int(300 * d), int(400 * d), 0x16); time.sleep(.2); assert where(a, 239) and where(a, 222) and not where(a, 230); a.shot(path('toolbar_narrow.png'), True)
        return 'buttons, both menus, Alt, names off, narrow window'
    finally: a.kill()

def setting(name, value=None):
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r'Software\StupidPDF', 0, winreg.KEY_ALL_ACCESS) as k:
        if value is not None: return winreg.SetValueEx(k, name, 0, winreg.REG_DWORD, value)
        try: return winreg.QueryValueEx(k, name)[0]
        except OSError: return None

def t_update():
    """Asks GitHub for real, and pretends that a much newer version is known."""
    def top(a):  # the first entry of the menu
        a.cmd(213); u.PostMessageW(a.h, 0x111, 239, 0); p = wait(lambda: popup(a)); b = C.create_unicode_buffer(99); u.GetMenuStringW.argtypes = [W.HMENU, C.c_uint, W.LPWSTR, C.c_int, C.c_uint]
        u.GetMenuStringW(u.SendMessageW(W.HWND(p[0]), 0x1E1, 0, 0), 0, b, 99, 0x400); u.PostMessageW(a.h, 0x1F, 0, 0); wait(lambda: not popup(a)); return b.value
    a = start('book.pdf')
    try:
        assert 'Open' in top(a); time.sleep(3.5); assert setting('LatestVersion') is None, 'asked although it is turned off'
        a.cmd(242); latest = wait(lambda: setting('LatestVersion'), 30); assert latest >= 1002000, latest; time.sleep(.3); image(a, 'update_checked')
    finally: a.kill()
    days = int(time.time() // 86400) + 134774; setting('AutoUpdate', 1); setting('LatestVersion', 9008007); setting('UpdateChecked', days)
    a = start('book.pdf')
    try:
        time.sleep(3.5); assert 'Update to 9.8.7' in top(a), top(a); a.shot(path('update_available.png'), True); assert setting('LatestVersion') == 9008007, 'asked twice a day'
    finally: a.kill()
    setting('UpdateChecked', days - 1); a = start('book.pdf')
    try: wait(lambda: setting('LatestVersion') == latest, 30); assert setting('UpdateChecked') == days; assert 'Update' not in top(a) or latest > 1004000; return f'GitHub has {latest}; once a day, can be turned off'
    finally: a.kill()

def t_fullscreen():
    a = start('book.pdf')
    try:
        has = lambda: bool(where(a, 239)); r1, r2 = W.RECT(), W.RECT()
        assert has(); u.GetWindowRect(W.HWND(a.h), C.byref(r1)); a.cmd(212); time.sleep(.3); assert not has()
        c, f = W.RECT(), W.RECT(); u.GetClientRect(W.HWND(a.h), C.byref(c)); u.GetWindowRect(W.HWND(a.h), C.byref(f)); assert c.bottom == f.bottom - f.top
        a.cmd(CMD['escape']); time.sleep(.3); assert has(); u.GetWindowRect(W.HWND(a.h), C.byref(r2)); assert r1.right == r2.right and r1.bottom == r2.bottom
        return 'toolbar hidden and restored'
    finally: a.kill()

def t_empty():
    a = start('photo.pdf')
    try: a.cmd(CMD['outline']); time.sleep(.4); assert not tree(a); image(a, 'no_contents'); return 'no contents: says so'
    finally: a.kill()

def raw(name, objects):
    """Writes a PDF from scratch: {number: content}."""
    out = b'%PDF-1.7\n'; at = {}
    for n, c in objects.items(): at[n] = len(out); out += b'%d 0 obj\n' % n + c + b'\nendobj\n'
    x = len(out); size = max(objects) + 1; out += b'xref\n0 %d\n' % size
    out += b''.join(b'%010d 00000 n \n' % at[n] if n in at else b'0000000000 65535 f \n' for n in range(size))
    with open(path(name), 'wb') as f: f.write(out + b'trailer<</Root 1 0 R/Size %d>>startxref\n%d\n%%%%EOF' % (size, x))
def stream(d, c): return b'<<%s/Length %d>>stream\n' % (d, len(c)) + c + b'\nendstream'
def simple(content=b'BT /F1 9 Tf 40 700 Td (x) Tj ET', root=b''):
    return {1: b'<</Type/Catalog/Pages 2 0 R%s>>' % root, 2: b'<</Type/Pages/Kids[3 0 R]/Count 1>>',
            3: b'<</Type/Page/Parent 2 0 R/MediaBox[0 0 600 800]/Resources<</Font<</F1 5 0 R>>>>/Contents 4 0 R>>',
            4: stream(b'', content), 5: b'<</Type/Font/Subtype/Type1/BaseFont/Courier>>'}

def t_protections():
    """What Windows says about the running program, and whether the file is marked for shadow stacks."""
    a = start('book.pdf')
    try:
        k.OpenProcess.restype = P; h = P(k.OpenProcess(0x400, False, a.p.pid)); got = {}
        for name, policy, bits in (('DEP', 0, 1), ('ASLR', 1, 1), ('extension points', 6, 1), ('CFG', 7, 1), ('fonts', 9, 1), ('DLLs', 10, 3)):
            v = (W.DWORD * 2)(); assert k.GetProcessMitigationPolicy(h, policy, v, 8 if policy == 0 else 4), (name, C.GetLastError()); got[name] = v[0] & bits == bits
        v = W.DWORD(); stack = k.GetProcessMitigationPolicy(h, 15, C.byref(v), 4) and v.value & 1; k.CloseHandle(h)
    finally: a.kill()
    b = open(EXE, 'rb').read(); word = lambda at, n=4: int.from_bytes(b[at:at + n], 'little'); pe = word(0x3c); opt = pe + 24
    sections = [opt + word(pe + 20, 2) + 40 * i for i in range(word(pe + 6, 2))]; rva = word(opt + 112 + 6 * 8)
    at = next(word(x + 20) + rva - word(x + 12) for x in sections if word(x + 12) <= rva < word(x + 12) + word(x + 16))
    entries = [at + 28 * i for i in range(word(opt + 112 + 6 * 8 + 4) // 28)]
    got['CETCOMPAT'] = any(word(e + 12) == 20 and word(word(e + 24)) & 1 for e in entries)
    assert all(got.values()), got; return ', '.join(got) + '; shadow stack ' + ('on' if stack else 'not supported on this computer')

def child(a):
    """The one sandbox that reads PDFs."""
    return wait(lambda: len(sandboxes(a.p.pid)[0]) == 1 and sandboxes(a.p.pid)[0][0])
def modules(pid):
    k.OpenProcess.restype = P; h = P(k.OpenProcess(0x410, False, pid)); m = (C.c_void_p * 1000)(); n = W.DWORD(); b = C.create_unicode_buffer(600)
    assert k.K32EnumProcessModules(h, m, C.sizeof(m), C.byref(n)), C.GetLastError(); out = []
    for i in range(n.value // 8): k.K32GetModuleBaseNameW(h, P(m[i]), b, 600); out.append(b.value.lower())
    k.CloseHandle(h); return out

def t_sandbox():
    """PDFium is only in a process that Windows says is a container without any capabilities."""
    a = start('book.pdf')
    try:
        c = child(a); assert 'pdfium.dll' not in modules(a.p.pid) and 'pdfium.dll' in modules(c)
        adv = C.WinDLL('advapi32'); k.OpenProcess.restype = P; got = {}
        for name, pid in (('window', a.p.pid), ('sandbox', c)):
            h = P(k.OpenProcess(0x400, False, pid)); t = P(); assert adv.OpenProcessToken(h, 8, C.byref(t)); v = W.DWORD(); n = W.DWORD(); b = C.create_string_buffer(9000)
            assert adv.GetTokenInformation(t, 29, C.byref(v), 4, C.byref(n)); assert adv.GetTokenInformation(t, 30, b, 9000, C.byref(n))  # IsAppContainer, Capabilities
            pol = {}
            for policy in (2, 6, 9, 10, 13):
                x = W.DWORD(); assert k.GetProcessMitigationPolicy(h, policy, C.byref(x), 4); pol[policy] = x.value
            got[name] = (v.value, int.from_bytes(b.raw[:4], 'little'), pol); k.CloseHandle(t); k.CloseHandle(h)
        assert got['window'][0] == 0 and got['sandbox'][:2] == (1, 0), got
        pol = got['sandbox'][2]; assert pol[2] & 1 and pol[6] & 1 and pol[9] & 1 and pol[10] & 3 == 3 and pol[13] & 1, pol  # code, extensions, fonts, DLLs, children
        return 'PDFium only in a container without capabilities, dynamic code or child processes'
    finally: a.kill()

def t_crash():
    a = start('book.pdf')
    try:
        c = child(a); h = P(k.OpenProcess(1, False, c)); assert k.TerminateProcess(h, 0xC0000005 - 2**32); k.CloseHandle(h)
        a.cmd(CMD['end']); wait(lambda: not re.search(r'\d+ / \d+', a.title())); time.sleep(.3); image(a, 'crashed'); assert a.p.poll() is None
        a.cmd(CMD['reload']); a.ready(); assert page(a) == 1 and child(a) != c; a.cmd(CMD['all']); assert 'Chapter 12' in a.copy()
        return 'window stays, says so, and F5 opens the file again'
    finally: a.kill()

def t_nosandbox():
    a = App(path('book.pdf'), 1000, 1200, alone=True)
    try:
        time.sleep(2); image(a, 'nosandbox'); assert not re.search(r'\d+ / \d+', a.title()) and a.p.poll() is None and sandboxes(a.p.pid) == ([], []) and 'pdfium.dll' not in modules(a.p.pid)
        return 'nothing is opened without a sandbox'
    finally: a.kill()

def t_hang():
    """A page that takes forever: the others stay usable, and the page itself is given up after half a minute."""
    o = simple(b'BT /F1 30 Tf 40 700 Td (First) Tj ET')
    o[2] = b'<</Type/Pages/Kids[3 0 R 10 0 R 11 0 R]/Count 3>>'
    o[10] = b'<</Type/Page/Parent 2 0 R/MediaBox[0 0 600 800]/Resources<</ColorSpace<</P/Pattern>>/Pattern<</P1 12 0 R>>>>/Contents 13 0 R>>'
    o[11] = o[3].replace(b'4 0 R', b'14 0 R'); o[14] = stream(b'', b'BT /F1 30 Tf 40 700 Td (Third) Tj ET')
    o[12] = stream(b'/PatternType 1/PaintType 1/TilingType 1/BBox[0 0 20 20]/XStep 0.00001/YStep 0.00001/Resources<<>>', b'1 0 0 rg 0 0 9 9 re f')
    o[13] = stream(b'', b'/P cs /P1 scn 0 0 600 800 re f'); raw('hang.pdf', o); a = None
    try:
        a = App(path('hang.pdf'), 1000, 700, 3000); a.ready(); first = child(a); a.cmd(CMD['page_fit']); a.cmd(CMD['nextpage']); time.sleep(1); a.cmd(CMD['nextpage']); t = time.time()
        wait(lambda: sandboxes(a.p.pid)[0] not in ([], [first]), 15); left = time.time() - t; second = child(a)
        gone = [[], [first], [second]]
        def ended(limit):
            """Waits until the sandbox has been replaced once more."""
            t = time.time(); wait(lambda: sandboxes(a.p.pid)[0] not in gone, limit); gone.append([child(a)]); return time.time() - t
        time.sleep(8); gone.append([child(a)])  # preparing the page in advance is given up by now, if it was tried at all
        a.cmd(CMD['prevpage']); time.sleep(2); a.cmd(CMD['nextpage']); left = max(left, ended(12))  # drawn because it is looked at, then left
        a.cmd(CMD['prevpage']); stuck = ended(45)
        time.sleep(.5); image(a, 'hang'); third = child(a); a.cmd(CMD['all']); text = a.copy(20); assert 'First' in text and 'Third' in text, text
        time.sleep(1); assert child(a) == third, 'tried again'; return f'ended {left:.0f} s after leaving the page, {stuck:.0f} s while looking at it; the rest works'
    finally: a and (a.kill(), a.p.wait(10)); os.remove(path('hang.pdf'))

def t_memory():
    """Small files that unfold to many gigabytes: the sandbox stops at 2 GB, and the window hardly notices."""
    forms = simple(b'/X10 Do')
    forms[3] = forms[3].replace(b'/Resources<<', b'/Resources<</XObject<</X10 20 0 R>>')
    for i in range(10): forms[20 + i] = stream(b'/Type/XObject/Subtype/Form/BBox[0 0 600 800]/Resources<</XObject<</X %d 0 R>>>>' % (21 + i), b'/X Do ' * 10)
    forms[30] = stream(b'/Type/XObject/Subtype/Form/BBox[0 0 600 800]', b'0 0 9 9 re f ' * 10)
    z = zlib.compressobj(9); inner = b''.join(z.compress(b' ' * (1 << 24)) for _ in range(192)) + z.flush(); spaces = simple(); spaces[4] = stream(b'/Filter[/FlateDecode/FlateDecode]', zlib.compress(inner, 9))
    done = []
    for name, o in (('forms', forms), ('spaces', spaces)):
        raw(name + '.pdf', o); a = None
        try:
            a = App(path(name + '.pdf'), 1000, 700, 3500); most = frozen = 0; end = time.time() + 45; seen = set()
            while time.time() < end and a.p.poll() is None:
                t = time.time(); u.SendMessageW(a.h, 0, 0, 0); frozen = max(frozen, time.time() - t); now = sandboxes(a.p.pid)[0]; seen |= set(now)
                for c in now:
                    try: most = max(most, memory(c))
                    except AssertionError: pass
                if len(seen) > 1 or seen and not now: break
                time.sleep(.05)
            time.sleep(1); image(a, name); assert a.p.poll() is None, name + ': window gone'; mb = memory(a.p.pid); assert most <= 2100 and mb < 300 and frozen < .5, (name, most, mb, frozen)
            done.append(f'{name}: sandbox {most} MB, window {mb} MB')
        finally: a and (a.kill(), a.p.wait(10)); os.remove(path(name + '.pdf'))
    return '; '.join(done)

def t_active():
    """Actions that try to run or contact something: on opening, and after a click on each. Nothing may come of them."""
    hits = []
    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(s): hits.append(s.path); s.send_response(200); s.end_headers()
        do_POST = do_GET
        def log_message(*_): pass
    web = http.server.HTTPServer(('127.0.0.1', 0), H); threading.Thread(target=web.serve_forever, daemon=True).start()
    url = b'http://127.0.0.1:%d/' % web.server_port; site = b'<</FS/URL/F(%s)>>' % url
    acts = [b'/S/JavaScript/JS(app.launchURL\\("%s"\\))' % url, b'/S/Launch/F(made-up-program.exe)', b'/S/Launch/Win<</F(made-up-program.exe)/P(x)>>',
            b'/S/SubmitForm/F%s' % site, b'/S/GoToR/F%s/D[0/Fit]' % site, b'/S/ImportData/F%s' % site, b'/S/URI/URI(made-up-scheme:x)', b'/S/URI/URI(file:///C:/Windows/win.ini)']
    o = simple(root=b'/OpenAction 10 0 R/AA<</WC 10 0 R/DP 10 0 R>>/AcroForm<</Fields[]/XFA 9 0 R>>')
    o[3] = o[3][:-2] + b'/AA<</O 10 0 R/C 10 0 R>>/Annots[%s]>>' % b' '.join(b'%d 0 R' % (20 + i) for i in range(len(acts)))
    o[4] = b'<</Length 0/F%s>>stream\n\nendstream' % site  # the page's own content is somewhere on the web
    o[9] = stream(b'', b'<xdp:xdp xmlns:xdp="http://ns.adobe.com/xdp/"><script>x</script></xdp:xdp>')
    for i, c in enumerate(acts):
        o[10 + i] = b'<<%s%s>>' % (c, b'/Next %d 0 R' % (11 + i) if i + 1 < len(acts) else b'')
        o[20 + i] = b'<</Type/Annot/Subtype/Link/Rect[72 %d 300 %d]/A<<%s>>>>' % (700 - i * 30, 720 - i * 30, c)
    raw('active.pdf', o)
    try:
        a = start('active.pdf')
        try:
            a.cmd(CMD['zoom100']); a.cmd(CMD['home']); time.sleep(.3)
            for i in range(len(acts)): click(a, at(a, 100, 800 - 710 + i * 30)); time.sleep(.1)
            time.sleep(1); image(a, 'active')
            ours, others = sandboxes(a.p.pid); more = [sandboxes(c) for c in ours]
            assert a.p.poll() is None and not hits and len(ours) == 1 and not others and more == [([], [])], (a.p.poll(), hits, ours, others, more)
        finally: a.kill(); a.p.wait(10)
    finally: web.shutdown(); os.remove(path('active.pdf'))
    return f'{len(acts)} kinds of actions: nothing started, nothing contacted'

def t_limits():
    """Files made to use up memory or freeze the window. Runs with 1.5 GB at most; the files are deleted afterwards."""
    files = {}
    # Contents linked in a circle, with one 2 MB title
    files['loop'] = {**simple(root=b'/Outlines 6 0 R'), 6: b'<</First 7 0 R/Last 8 0 R>>', 7: b'<</Title 9 0 R/Parent 6 0 R/Next 8 0 R>>',
                     8: b'<</Title 9 0 R/Parent 6 0 R/Next 7 0 R>>', 9: b'(' + b'A' * (2 << 20) + b')'}
    n = 20000  # in one long list
    files['many'] = {**simple(root=b'/Outlines 6 0 R'), 6: b'<</First 7 0 R>>',
                     **{7 + i: b'<</Title(Entry %d)/Dest[3 0 R/Fit]%s>>' % (i, b'/Next %d 0 R' % (8 + i) if i < n - 1 else b'') for i in range(n)}}
    # Addresses drawn letter by letter: every letter is a link of its own
    for name, size in (('letters', 8000), ('longletters', 20000)):
        files[name] = simple(b'BT /F1 9 Tf 40 700 Td ' + b''.join(b'(%c) Tj ' % c for c in b'http://example.com/' + b'a' * size) + b'ET')
    done, bad = [], []
    try:
        for name, objects in files.items():
            raw(name + '.pdf', objects); a = App(path(name + '.pdf'), 1000, 800, 1500)
            try:
                a.ready(); time.sleep(.5); frozen = 0; u.PostMessageW(a.h, 0x111, CMD['outline'], 0); end = time.time() + 12; count = None
                while time.time() < end and a.p.poll() is None:
                    t = time.time(); u.SendMessageW(a.h, 0, 0, 0); count = u.SendMessageW(tree(a), 0x1105, 0, 0) if tree(a) else 0
                    frozen = max(frozen, time.time() - t); time.sleep(.01)
                    if name == 'many' and count == n or name != 'many' and time.time() > end - 9: break
                ended = a.p.poll() is not None; mb = 0 if ended else memory(a.p.pid) + sum(map(memory, sandboxes(a.p.pid)[0]))
                done.append(f'{name} ' + ('ended' if ended else f'{mb} MB/{frozen * 1000:.0f} ms'))
                if ended or mb >= 300 or frozen >= .5 or name == 'many' and count != n: bad.append(name)
            finally: a.kill(); a.p.wait(10)
    finally:
        for name in files:
            if os.path.exists(path(name + '.pdf')): os.remove(path(name + '.pdf'))
    assert not bad, (bad, done)
    return 'memory/longest freeze: ' + ', '.join(done)

if __name__ == '__main__':
    fixtures(); old = clip(); failed = 0
    cases = {k[2:]: f for k, f in list(globals().items()) if k.startswith('t_')}
    for n in sys.argv[1:] or cases:
        try:
            with clean_settings(): print('ok  ', n, '-', cases[n](), flush=True)
        except Exception as e: failed += 1; print('FAIL', n, '-', repr(e), flush=True)
    if old is not None: clip(old)
    sys.exit(bool(failed))
