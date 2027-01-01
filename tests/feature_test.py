"""Drives the app through links, contents, rotation, dark mode, recent files and OCR, and checks what comes out.

Changes this user's StupidPDF settings and clipboard, and puts them back. Don't run it twice at the same time. Output goes to build/featuretest.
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
            ps = f"(Get-CimInstance Win32_Process -Filter 'ParentProcessId={a.p.pid}' | Measure-Object).Count"
            children = subprocess.run(['powershell', '-NoProfile', '-Command', ps], capture_output=True, text=True).stdout.strip()
            assert a.p.poll() is None and not hits and children == '0', (a.p.poll(), hits, children)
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
                ended = a.p.poll() is not None; mb = 0 if ended else memory(a.p.pid)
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
