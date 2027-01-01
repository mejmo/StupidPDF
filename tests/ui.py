"""Drives the real app through window messages, without taking over mouse or keyboard."""
import contextlib, ctypes as C, ctypes.wintypes as W, os, re, subprocess, time, winreg
from PIL import Image
u = C.WinDLL('user32'); g = C.WinDLL('gdi32'); k = C.WinDLL('kernel32')
P = C.c_void_p
u.SetProcessDpiAwarenessContext.argtypes = [P]; u.SetProcessDpiAwarenessContext(P(-4 & (2**64 - 1)))
def sig(f, r, *a): f.argtypes = a; f.restype = r
sig(u.SendMessageW, C.c_ssize_t, W.HWND, C.c_uint, C.c_size_t, C.c_ssize_t)
sig(u.PostMessageW, W.BOOL, W.HWND, C.c_uint, C.c_size_t, C.c_ssize_t)
sig(u.GetClipboardData, P, C.c_uint); sig(u.SetClipboardData, P, C.c_uint, P)
sig(u.GetDC, P, W.HWND); sig(u.PrintWindow, W.BOOL, W.HWND, P, C.c_uint)
sig(u.SetWindowPos, W.BOOL, W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, C.c_uint)
sig(u.GetLastActivePopup, W.HWND, W.HWND); sig(u.GetDlgItem, W.HWND, W.HWND, C.c_int)
sig(k.GlobalLock, P, P); sig(k.GlobalUnlock, W.BOOL, P); sig(k.GlobalAlloc, P, C.c_uint, C.c_size_t)
sig(g.CreateCompatibleDC, P, P); sig(g.CreateCompatibleBitmap, P, P, C.c_int, C.c_int); sig(g.SelectObject, P, P, P)
sig(g.GetDIBits, C.c_int, P, P, C.c_uint, C.c_uint, P, P, C.c_uint)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.environ.get('STUPIDPDF_EXE') or os.path.join(ROOT, 'build', 'Release', 'StupidPDF.exe')

def wait(f, t=10):
    e = time.time() + t
    while time.time() < e:
        v = f()
        if v: return v
        time.sleep(.02)
    raise RuntimeError('TIMEOUT line %d' % f.__code__.co_firstlineno)

def clip(new=None):
    for _ in range(50):
        if u.OpenClipboard(None): break
        time.sleep(.02)
    r = None
    if new is None:
        h = u.GetClipboardData(13)
        if h: r = C.wstring_at(k.GlobalLock(h)); k.GlobalUnlock(h)
    else:
        u.EmptyClipboard(); b = C.create_unicode_buffer(new); h = k.GlobalAlloc(2, C.sizeof(b))
        C.memmove(k.GlobalLock(h), b, C.sizeof(b)); k.GlobalUnlock(h); u.SetClipboardData(13, h)
    u.CloseClipboard(); return r

@contextlib.contextmanager
def clean_settings():
    """Starts from default settings, as a remembered zoom or rotation would change what the tests see. Puts the user's back."""
    def values(k):
        out = []
        while True:
            try: out.append(winreg.EnumValue(k, len(out)))
            except OSError: return out
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, r'Software\StupidPDF', 0, winreg.KEY_ALL_ACCESS) as k:
        def clear():
            for v in values(k): winreg.DeleteValue(k, v[0])
        old = values(k); clear(); winreg.SetValueEx(k, 'OcrLanguage', 0, winreg.REG_SZ, 'en-US')  # the language of the test files
        winreg.SetValueEx(k, 'AutoUpdate', 0, winreg.REG_DWORD, 0)  # no network unless a test is about it
        try: yield
        finally:
            clear()
            for name, value, kind in old: winreg.SetValueEx(k, name, 0, kind, value)

def confine(process, mb, alone=False):
    """Limits the memory of a program and everything it starts, for files that try to use it all up."""
    k.CreateJobObjectW.restype = P; job = k.CreateJobObjectW(None, None)
    info = (C.c_uint64 * 18)(); info[2] = 0x2200 | (8 if alone else 0); info[15] = mb << 20  # JOB_MEMORY and KILL_ON_JOB_CLOSE
    if alone: info[5] = 1  # it can't start any other process
    assert k.SetInformationJobObject(P(job), 9, info, C.sizeof(info)) and k.AssignProcessToJobObject(P(job), P(int(process._handle))), C.GetLastError()
    return job

def started(pid):
    """When a process was started; None if it is gone or can't be asked."""
    k.OpenProcess.restype = P; h = k.OpenProcess(0x1000, False, pid); t = (C.c_uint64 * 4)()
    if not h: return None
    ok = k.GetProcessTimes(P(h), C.byref(t, 0), C.byref(t, 8), C.byref(t, 16), C.byref(t, 24)); k.CloseHandle(P(h)); return t[0] if ok else None

def sandboxes(pid):
    """Process ids of what a program has started: those that are our sandbox, and any others.

    Windows uses ids again, so what was there before the program belongs to an earlier one with the same id."""
    since = started(pid) or 0
    class PE(C.Structure): _fields_ = [('size', W.DWORD), ('usage', W.DWORD), ('pid', W.DWORD), ('heap', C.c_size_t), ('module', W.DWORD), ('threads', W.DWORD), ('parent', W.DWORD), ('pri', W.LONG), ('flags', W.DWORD), ('exe', C.c_wchar * 260)]
    k.CreateToolhelp32Snapshot.restype = P; snap = P(k.CreateToolhelp32Snapshot(2, 0)); e = PE(); e.size = C.sizeof(e); ours, others = [], []
    more = k.Process32FirstW(snap, C.byref(e))
    while more:
        if e.parent == pid and (started(e.pid) or since) >= since: (ours if e.exe.lower() == os.path.basename(EXE).lower() else others).append(e.pid)
        more = k.Process32NextW(snap, C.byref(e))
    k.CloseHandle(snap); return ours, others

def memory(pid):
    """Peak private memory in MB."""
    k.OpenProcess.restype = P; h = k.OpenProcess(0x1000, False, pid); c = (C.c_uint64 * 10)(); c[0] = 80
    assert k.K32GetProcessMemoryInfo(P(h), c, 80); k.CloseHandle(P(h)); return c[8] >> 20

class App:
    def __init__(s, f, w=1000, h=1200, mb=0, alone=False):
        si = subprocess.STARTUPINFO(); si.dwFlags = 1; si.wShowWindow = 4  # show without stealing focus
        s.p = subprocess.Popen([EXE] + ([f] if f else []), startupinfo=si, creationflags=4 if mb or alone else 0)
        if mb or alone:  # started suspended, so that the limits are there first
            s.job = confine(s.p, mb or 4000, alone); C.WinDLL('ntdll').NtResumeProcess(P(int(s.p._handle)))
        s.h = wait(s.find)
        if w: u.SetWindowPos(s.h, None, 40, 20, w, h, 0x14)
    def find(s):
        out = []
        @C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
        def cb(h, _):
            p = W.DWORD(); u.GetWindowThreadProcessId(h, C.byref(p))
            b = C.create_unicode_buffer(99); u.GetClassNameW(h, b, 99)
            if p.value == s.p.pid and b.value == 'StupidPDF': out.append(h)
            return True
        u.EnumWindows(cb, 0); return out and out[0]
    def title(s): b = C.create_unicode_buffer(600); u.GetWindowTextW(W.HWND(s.h), b, 600); return b.value
    def ready(s): return wait(lambda: re.search(r'\d+ / \d+', s.title()))
    def cmd(s, i): u.SendMessageW(s.h, 0x111, i, 0)
    def mouse(s, m, x, y, w=0): u.SendMessageW(s.h, m, w, (y << 16) | (x & 0xffff))
    def drag(s, a, b): s.mouse(0x201, *a, 1); s.mouse(0x200, *b, 1); s.mouse(0x202, *b)
    def copy(s, t=10):
        clip('@@'); s.cmd(203)
        def got():
            c = clip(); return c if c != '@@' else None
        return wait(got, t)
    def shot(s, n, frame=False):
        """Saves what the window shows, with its frame and toolbar if asked to."""
        r = W.RECT(); (u.GetWindowRect if frame else u.GetClientRect)(W.HWND(s.h), C.byref(r)); w, h = r.right - r.left, r.bottom - r.top
        d = u.GetDC(None); m = g.CreateCompatibleDC(d); b = g.CreateCompatibleBitmap(d, w, h); g.SelectObject(m, b)
        u.PrintWindow(s.h, m, 2 if frame else 3)
        bi = (C.c_uint32 * 10)(40, w, (-h) & 0xffffffff, 1 | (32 << 16), 0); buf = C.create_string_buffer(w * h * 4)
        g.GetDIBits(m, b, 0, h, buf, bi, 0)
        Image.frombuffer('RGB', (w, h), buf, 'raw', 'BGRX', 0, 1).save(n)
    def kill(s): s.p.kill()
