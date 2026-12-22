"""gamepilot: look at a game window and drive it with keyboard/mouse input.

Used by run-test.ps1 (-Recipe) and interactively by Claude Code to get games from their title screen into
gameplay and back out through their menus. README.md has the main commands, the recipe format and the discovery
workflow; `python gamepilot.py - -h` / `<process> <command> -h` list all commands and options.

<process> is the exe name without ".exe" ("-" for commands that don't touch a game). Coordinates for click/move
are in the last screenshot's pixels (the shot is scaled to --max-width); the mapping is stored next to it.

Keys are sent with SendInput using scan codes, so games that read DirectInput / Raw Input see them.
The game window is brought to the foreground first (input only reaches the focused window).
"""

import argparse
import ctypes
import ctypes.wintypes as wt
import json
import math
import os
import random
import re
import sys
import time

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
dwmapi = ctypes.WinDLL("dwmapi")

# Physical pixels everywhere (the displays here run at 200% scaling).
try:
    user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # PER_MONITOR_AWARE_V2
except Exception:
    user32.SetProcessDPIAware()

STATE_DIR = os.path.join(os.environ.get("TEMP", "."), "gamepilot")
os.makedirs(STATE_DIR, exist_ok=True)

# ---------------------------------------------------------------------------------------------------------------
# windows

PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def process_name(pid):
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return None
    try:
        buf = ctypes.create_unicode_buffer(1024)
        size = wt.DWORD(len(buf))
        if kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            return os.path.splitext(os.path.basename(buf.value))[0]
    finally:
        kernel32.CloseHandle(h)
    return None


def window_rect(hwnd):
    rect = wt.RECT()
    # DWMWA_EXTENDED_FRAME_BOUNDS = 9 (without the invisible resize borders)
    if dwmapi.DwmGetWindowAttribute(hwnd, 9, ctypes.byref(rect), ctypes.sizeof(rect)) != 0:
        user32.GetWindowRect(hwnd, ctypes.byref(rect))
    return rect.left, rect.top, rect.right, rect.bottom


class WINDOWPLACEMENT(ctypes.Structure):
    _fields_ = [("length", wt.UINT), ("flags", wt.UINT), ("showCmd", wt.UINT), ("ptMinPosition", wt.POINT),
                ("ptMaxPosition", wt.POINT), ("rcNormalPosition", wt.RECT)]


def find_window(proc):
    """Largest visible top-level window owned by the process."""
    found = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        if not user32.IsWindowVisible(hwnd):
            return True
        pid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        name = process_name(pid.value)
        if name and name.lower() == proc.lower():
            l, t, r, b = window_rect(hwnd)
            if user32.IsIconic(hwnd):
                placement = WINDOWPLACEMENT()
                placement.length = ctypes.sizeof(placement)
                if user32.GetWindowPlacement(hwnd, ctypes.byref(placement)):
                    n = placement.rcNormalPosition
                    l, t, r, b = n.left, n.top, n.right, n.bottom
            if r - l > 100 and b - t > 100:
                found.append(((r - l) * (b - t), hwnd))
        return True

    user32.EnumWindows(cb, 0)
    if not found:
        return None
    found.sort(reverse=True)
    return found[0][1]


def dialog_windows(proc, title_part):
    """Visible standard dialog boxes (class #32770) of the process whose title contains `title_part`."""
    found = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        if not user32.IsWindowVisible(hwnd):
            return True
        cls = ctypes.create_unicode_buffer(64)
        user32.GetClassNameW(hwnd, cls, 64)
        if cls.value != "#32770":
            return True
        pid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        name = process_name(pid.value)
        if not name or name.lower() != proc.lower():
            return True
        n = user32.GetWindowTextLengthW(hwnd)
        buf = ctypes.create_unicode_buffer(n + 1)
        user32.GetWindowTextW(hwnd, buf, n + 1)
        if title_part.lower() in buf.value.lower():
            found.append(hwnd)
        return True

    user32.EnumWindows(cb, 0)
    return found


def dialog_ok_button(box):
    """(control id, hwnd) of the box's OK button: the Button labelled OK / 확인, else its only / first Button; None
    when it has none. A system-error box's lone OK is IDCANCEL (2), not IDOK, so the id is read, not assumed."""
    buttons = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        cls = ctypes.create_unicode_buffer(64)
        user32.GetClassNameW(hwnd, cls, 64)
        if cls.value == "Button" and user32.IsWindowVisible(hwnd):
            buf = ctypes.create_unicode_buffer(64)
            user32.GetWindowTextW(hwnd, buf, 64)
            buttons.append((buf.value.replace("&", "").strip().lower(), user32.GetDlgCtrlID(hwnd), hwnd))
        return True

    user32.EnumChildWindows(box, cb, 0)
    for text, cid, hwnd in buttons:
        if text in ("ok", "확인"):
            return cid, hwnd
    return (buttons[0][1], buttons[0][2]) if buttons else None


def dialog_text(box):
    """The message of a standard box: its Static children's text, joined (the icon's Static has none)."""
    parts = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        cls = ctypes.create_unicode_buffer(64)
        user32.GetClassNameW(hwnd, cls, 64)
        if cls.value == "Static":
            n = user32.GetWindowTextLengthW(hwnd)
            buf = ctypes.create_unicode_buffer(n + 1)
            user32.GetWindowTextW(hwnd, buf, n + 1)
            if buf.value.strip():
                parts.append(" ".join(buf.value.split()))
        return True

    user32.EnumChildWindows(box, cb, 0)
    return " / ".join(parts)


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ProcessID", wt.DWORD),
                ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD),
                ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", wt.LONG), ("dwFlags", wt.DWORD),
                ("szExeFile", wt.WCHAR * 260)]


def processes():
    """(pid, lower-case exe name) of all processes (Toolhelp32 works without opening the processes)."""
    procs = []
    snap = kernel32.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
    if snap in (0, -1):
        return procs
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        ok = kernel32.Process32FirstW(snap, ctypes.byref(entry))
        while ok:
            procs.append((entry.th32ProcessID, entry.szExeFile.lower()))
            ok = kernel32.Process32NextW(snap, ctypes.byref(entry))
    finally:
        kernel32.CloseHandle(snap)
    return procs


def process_names():
    return {name for _, name in processes()}


def process_threads():
    """{pid: thread count} of all processes."""
    counts = {}
    snap = kernel32.CreateToolhelp32Snapshot(0x2, 0)  # TH32CS_SNAPPROCESS
    if snap in (0, -1):
        return counts
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        ok = kernel32.Process32FirstW(snap, ctypes.byref(entry))
        while ok:
            counts[entry.th32ProcessID] = entry.cntThreads
            ok = kernel32.Process32NextW(snap, ctypes.byref(entry))
    finally:
        kernel32.CloseHandle(snap)
    return counts


def process_alive(pid):
    """An exited process stays in the process list while anyone (the harness) holds a handle to it."""
    h = kernel32.OpenProcess(0x00100000 | PROCESS_QUERY_LIMITED_INFORMATION, False, pid)  # SYNCHRONIZE
    if not h:
        return True  # can't tell; assume it's still there
    try:
        return kernel32.WaitForSingleObject(h, 0) == 0x102  # WAIT_TIMEOUT: not signaled, still running
    finally:
        kernel32.CloseHandle(h)


def is_locked():
    """True while Windows shows the lock screen (input and capture don't reach the user desktop then)."""
    if "logonui.exe" in process_names():
        return True

    desk = user32.OpenInputDesktop(0, False, 0)
    if not desk:
        return True
    try:
        name = ctypes.create_unicode_buffer(256)
        needed = wt.DWORD()
        user32.GetUserObjectInformationW(desk, 2, name, ctypes.sizeof(name), ctypes.byref(needed))  # UOI_NAME
        return name.value.lower() != "default"
    finally:
        user32.CloseDesktop(desk)


def focus(hwnd):
    if user32.GetForegroundWindow() == hwnd:
        return True
    fg = user32.GetForegroundWindow()
    cur_tid = kernel32.GetCurrentThreadId()
    fg_tid = user32.GetWindowThreadProcessId(fg, None) if fg else 0
    target_tid = user32.GetWindowThreadProcessId(hwnd, None)
    # An ALT tap lets a background process take the foreground.
    send_keys_raw([(0x38, False, True)], hold_ms=0)
    send_keys_raw([(0x38, False, False)], hold_ms=0)
    if fg_tid:
        user32.AttachThreadInput(cur_tid, fg_tid, True)
    user32.AttachThreadInput(cur_tid, target_tid, True)
    if user32.IsIconic(hwnd):
        user32.ShowWindow(hwnd, 9)  # SW_RESTORE
    user32.BringWindowToTop(hwnd)
    user32.SetForegroundWindow(hwnd)
    user32.AttachThreadInput(cur_tid, target_tid, False)
    if fg_tid:
        user32.AttachThreadInput(cur_tid, fg_tid, False)
    time.sleep(0.15)
    return user32.GetForegroundWindow() == hwnd

# ---------------------------------------------------------------------------------------------------------------
# input

INPUT_MOUSE, INPUT_KEYBOARD = 0, 1
KEYEVENTF_EXTENDEDKEY, KEYEVENTF_KEYUP, KEYEVENTF_SCANCODE = 0x1, 0x2, 0x8
MOUSEEVENTF_MOVE, MOUSEEVENTF_ABSOLUTE, MOUSEEVENTF_VIRTUALDESK = 0x1, 0x8000, 0x4000
MOUSEEVENTF_WHEEL = 0x0800
MOUSE_BUTTONS = {"left": (0x2, 0x4), "right": (0x8, 0x10), "middle": (0x20, 0x40)}

ULONG_PTR = ctypes.c_size_t


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wt.LONG), ("dy", wt.LONG), ("mouseData", wt.DWORD), ("dwFlags", wt.DWORD),
                ("time", wt.DWORD), ("dwExtraInfo", ULONG_PTR)]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wt.WORD), ("wScan", wt.WORD), ("dwFlags", wt.DWORD), ("time", wt.DWORD),
                ("dwExtraInfo", ULONG_PTR)]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wt.DWORD), ("wParamL", wt.WORD), ("wParamH", wt.WORD)]


class _INPUTUNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]


class INPUT(ctypes.Structure):
    _fields_ = [("type", wt.DWORD), ("u", _INPUTUNION)]


def _send(inputs):
    arr = (INPUT * len(inputs))(*inputs)
    user32.SendInput(len(inputs), arr, ctypes.sizeof(INPUT))


# name -> (scan code, extended)
SCAN = {
    "esc": (0x01, False), "escape": (0x01, False), "enter": (0x1C, False), "return": (0x1C, False),
    "space": (0x39, False), "tab": (0x0F, False), "backspace": (0x0E, False),
    "lshift": (0x2A, False), "shift": (0x2A, False), "lctrl": (0x1D, False), "ctrl": (0x1D, False),
    "lalt": (0x38, False), "alt": (0x38, False),
    "up": (0x48, True), "down": (0x50, True), "left": (0x4B, True), "right": (0x4D, True),
    "home": (0x47, True), "end": (0x4F, True), "pageup": (0x49, True), "pagedown": (0x51, True),
    "insert": (0x52, True), "delete": (0x53, True),
    "f1": (0x3B, False), "f2": (0x3C, False), "f3": (0x3D, False), "f4": (0x3E, False), "f5": (0x3F, False),
    "f6": (0x40, False), "f7": (0x41, False), "f8": (0x42, False), "f9": (0x43, False), "f10": (0x44, False),
    "f11": (0x57, False), "f12": (0x58, False),
    "minus": (0x0C, False), "equals": (0x0D, False), "tilde": (0x29, False), "grave": (0x29, False),
}
for i, ch in enumerate("1234567890"):
    SCAN[ch] = (0x02 + i, False)
for row, start in (("qwertyuiop", 0x10), ("asdfghjkl", 0x1E), ("zxcvbnm", 0x2C)):
    for i, ch in enumerate(row):
        SCAN[ch] = (start + i, False)


def send_keys_raw(events, hold_ms=60):
    """events: [(scan, extended, down)]"""
    for scan, ext, down in events:
        flags = KEYEVENTF_SCANCODE | (KEYEVENTF_EXTENDEDKEY if ext else 0) | (0 if down else KEYEVENTF_KEYUP)
        _send([INPUT(INPUT_KEYBOARD, _INPUTUNION(ki=KEYBDINPUT(0, scan, flags, 0, 0)))])
        if down and hold_ms:
            time.sleep(hold_ms / 1000.0)


def mouse_look(dx, dy, ms):
    """Relative mouse motion of (dx, dy) mickeys spread over `ms` (camera turns: games read these as raw input)."""
    n = max(1, int(ms) // 10)
    for i in range(n):
        sx, sy = dx * (i + 1) // n - dx * i // n, dy * (i + 1) // n - dy * i // n
        _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(sx, sy, 0, MOUSEEVENTF_MOVE, 0, 0)))])
        time.sleep(max(0, int(ms)) / 1000.0 / n)


def press(name, hold_ms=80):
    """name, or a chord like 'alt+f4' / 'shift+tab'; 'lmb' / 'rmb' click where the mouse is; 'look:dx,dy' moves
    the mouse by that much (relative, spread over the hold time: a camera turn); 'wheel:N' turns the mouse wheel N
    notches (negative: down / towards the end of a list) where the mouse is."""
    if name.lower().startswith("wheel:"):
        try:
            notches = int(name[6:])
        except ValueError:
            raise SystemExit(f"bad mouse wheel '{name}' (wheel:N, e.g. wheel:-5)")
        for _ in range(abs(notches)):
            delta = (120 if notches > 0 else -120) & 0xFFFFFFFF
            _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(0, 0, delta, MOUSEEVENTF_WHEEL, 0, 0)))])
            time.sleep(0.06)
        return
    if name.lower().startswith("look:"):
        try:
            dx, dy = (int(v) for v in name[5:].split(","))
        except ValueError:
            raise SystemExit(f"bad mouse look '{name}' (look:dx,dy, e.g. look:-600,0)")
        mouse_look(dx, dy, hold_ms)
        return
    if name.lower() in ("lmb", "rmb"):
        down, up = MOUSE_BUTTONS["left" if name.lower() == "lmb" else "right"]
        _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(0, 0, 0, down, 0, 0)))])
        time.sleep(hold_ms / 1000.0)
        _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(0, 0, 0, up, 0, 0)))])
        return
    parts = [p.strip().lower() for p in name.split("+")]
    for p in parts:
        if p not in SCAN:
            raise SystemExit(f"unknown key '{p}' (known: {', '.join(sorted(SCAN))})")
    for p in parts[:-1]:
        send_keys_raw([(SCAN[p][0], SCAN[p][1], True)], hold_ms=20)
    scan, ext = SCAN[parts[-1]]
    send_keys_raw([(scan, ext, True)], hold_ms=hold_ms)
    send_keys_raw([(scan, ext, False)], hold_ms=0)
    for p in reversed(parts[:-1]):
        send_keys_raw([(SCAN[p][0], SCAN[p][1], False)], hold_ms=0)


def mouse_to(x, y):
    vx, vy = user32.GetSystemMetrics(76), user32.GetSystemMetrics(77)   # SM_XVIRTUALSCREEN / SM_YVIRTUALSCREEN
    vw, vh = user32.GetSystemMetrics(78), user32.GetSystemMetrics(79)   # SM_CXVIRTUALSCREEN / SM_CYVIRTUALSCREEN
    nx = int(round((x - vx) * 65535 / max(1, vw - 1)))
    ny = int(round((y - vy) * 65535 / max(1, vh - 1)))
    _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(nx, ny, 0,
          MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, 0, 0)))])


def click_at(x, y, button="left", double=False):
    mouse_to(x, y)
    time.sleep(0.05)
    down, up = MOUSE_BUTTONS[button]
    for _ in range(2 if double else 1):
        _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(0, 0, 0, down, 0, 0)))])
        time.sleep(0.06)
        _send([INPUT(INPUT_MOUSE, _INPUTUNION(mi=MOUSEINPUT(0, 0, 0, up, 0, 0)))])
        time.sleep(0.08)

# ---------------------------------------------------------------------------------------------------------------
# screenshots

def mopic_monitor():
    """The Mopic display (EDID manufacturer MPL), where the runtime shows what the viewer sees."""
    import mss
    with mss.MSS() as sct:
        for m in sct.monitors[1:]:
            if "MPL" in (m.get("unique_id") or "").upper() or "MPL" in (m.get("name") or "").upper():
                return m["left"], m["top"], m["left"] + m["width"], m["top"] + m["height"]
    return None


MOPIC_SOURCES = ("mopic", "mopic-sbs")


def sbs_left_eye(img, width, height):
    """A capture of the Mopic display while monado-service runs with MOPIC_MODE=sbs (left eye | right eye, each
    squeezed into half the width) -> the left eye stretched back to width x height (the full display's shape), so
    it lines up with what the checkpoints were recorded on (the woven display, where UI at the zero-parallax plane
    sits where the 2D picture has it)."""
    from PIL import Image
    return img.crop((0, 0, img.width // 2, img.height)).resize((width, height), Image.LANCZOS)


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", wt.DWORD), ("biWidth", wt.LONG), ("biHeight", wt.LONG), ("biPlanes", wt.WORD),
                ("biBitCount", wt.WORD), ("biCompression", wt.DWORD), ("biSizeImage", wt.DWORD),
                ("biXPelsPerMeter", wt.LONG), ("biYPelsPerMeter", wt.LONG), ("biClrUsed", wt.DWORD),
                ("biClrImportant", wt.DWORD)]


def print_window(hwnd, rect):
    """The window's own content (PrintWindow PW_RENDERFULLCONTENT), cropped to rect (screen coordinates inside its
    window rect), or None. For a game window under another one: monado-service moves a UEVR game's window onto the
    Mopic display under its always-on-top "Mopic XR" window, where a screen grab sees the woven 3D picture."""
    from PIL import Image
    gdi32 = ctypes.WinDLL("gdi32")
    gdi32.CreateCompatibleDC.restype = ctypes.c_void_p
    gdi32.CreateCompatibleDC.argtypes = [ctypes.c_void_p]
    gdi32.CreateCompatibleBitmap.restype = ctypes.c_void_p
    gdi32.CreateCompatibleBitmap.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    gdi32.SelectObject.restype = ctypes.c_void_p
    gdi32.SelectObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    gdi32.GetDIBits.argtypes = [ctypes.c_void_p, ctypes.c_void_p, wt.UINT, wt.UINT, ctypes.c_void_p,
                                ctypes.c_void_p, wt.UINT]
    gdi32.DeleteObject.argtypes = [ctypes.c_void_p]
    gdi32.DeleteDC.argtypes = [ctypes.c_void_p]
    user32.GetDC.restype = ctypes.c_void_p
    user32.GetDC.argtypes = [wt.HWND]
    user32.ReleaseDC.argtypes = [wt.HWND, ctypes.c_void_p]
    user32.PrintWindow.argtypes = [wt.HWND, ctypes.c_void_p, wt.UINT]

    wr = wt.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(wr)):
        return None
    w, h = wr.right - wr.left, wr.bottom - wr.top
    if w <= 0 or h <= 0:
        return None
    screen = user32.GetDC(None)
    dc = gdi32.CreateCompatibleDC(screen)
    bmp = gdi32.CreateCompatibleBitmap(screen, w, h)
    old = gdi32.SelectObject(dc, bmp)
    try:
        if not user32.PrintWindow(hwnd, dc, 2):  # PW_RENDERFULLCONTENT
            return None
        bih = BITMAPINFOHEADER(ctypes.sizeof(BITMAPINFOHEADER), w, -h, 1, 32, 0, 0, 0, 0, 0, 0)
        buf = ctypes.create_string_buffer(w * h * 4)
        if gdi32.GetDIBits(dc, bmp, 0, h, buf, ctypes.byref(bih), 0) != h:
            return None
    finally:
        gdi32.SelectObject(dc, old)
        gdi32.DeleteObject(bmp)
        gdi32.DeleteDC(dc)
        user32.ReleaseDC(None, screen)
    img = Image.frombuffer("RGB", (w, h), buf.raw, "raw", "BGRX", 0, 1)
    box = img.getbbox()
    if box is None:  # all black: nothing came back this way
        return None
    # A swap chain smaller than the window comes back unscaled in the top-left corner (DWM stretches it on screen):
    # its size is learned from a frame whose content box starts there with the window's shape, kept per window size
    # (dark frames have smaller boxes), and stretched back to the window.
    key = (hwnd, w, h)
    if box[:2] == (0, 0) and box[2] < w * 0.98 and abs(box[2] / box[3] - w / h) < 0.02 * w / h:
        _swapchain_size[key] = box[2:]
    size = _swapchain_size.get(key)
    if size and (box[2] > size[0] or box[3] > size[1]):  # content past it: the swap chain grew
        del _swapchain_size[key]
        size = None
    if size:
        img = img.crop((0, 0) + size).resize((w, h), Image.LANCZOS)
    l, t, r, b = rect
    return img.crop((l - wr.left, t - wr.top, r - wr.left, b - wr.top))


_swapchain_size = {}


def on_mopic_monitor(rect):
    m = mopic_monitor()
    if m is None:
        return False
    l, t, r, b = rect
    return l < m[2] and r > m[0] and t < m[3] and b > m[1]


def grab(hwnd, max_width, source="window"):
    """(image, meta) of the game window, or of the Mopic display with source="mopic" ("mopic-sbs": its left eye
    while monado-service shows side by side). A game window on the Mopic display is read with PrintWindow: it sits
    under the "Mopic XR" window there."""
    import mss
    from PIL import Image
    l, t, r, b = window_rect(hwnd)
    if source in MOPIC_SOURCES:
        m = mopic_monitor()
        if m is None:
            raise SystemExit("no Mopic display found")
        l, t, r, b = m
    img = print_window(hwnd, (l, t, r, b)) if source == "window" and on_mopic_monitor((l, t, r, b)) else None
    if img is None:
        with mss.MSS() as sct:
            raw = sct.grab({"left": l, "top": t, "width": r - l, "height": b - t})
        img = Image.frombytes("RGB", raw.size, raw.bgra, "raw", "BGRX")
    scale = 1.0
    if img.width > max_width:
        scale = max_width / img.width
    if source == "mopic-sbs":
        img = sbs_left_eye(img, max_width if scale != 1.0 else img.width, int(img.height * scale))
    elif scale != 1.0:
        img = img.resize((max_width, int(img.height * scale)), Image.LANCZOS)
    meta = {"rect": [l, t, r, b], "scale": scale, "size": [img.width, img.height],
            "source": source, "window": list(window_rect(hwnd)), "time": time.time()}
    return img, meta

# ---------------------------------------------------------------------------------------------------------------
# measurement: the segments perfreport.py cuts the frame-rate data to. Every source is timed in
# QueryPerformanceCounter time scaled to nanoseconds ("QPC ns"): time.perf_counter_ns() here, steady_clock in UEVR,
# os_monotonic_get_ns in monado, PresentMon's --qpc_time (raw ticks, converted with the frequency stored below).

def qpc_ns():
    return time.perf_counter_ns()


def qpc_freq():
    freq = ctypes.c_int64()
    kernel32.QueryPerformanceFrequency(ctypes.byref(freq))
    return freq.value


class DISPLAY_DEVICEW(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("DeviceName", wt.WCHAR * 32), ("DeviceString", wt.WCHAR * 128),
                ("StateFlags", wt.DWORD), ("DeviceID", wt.WCHAR * 128), ("DeviceKey", wt.WCHAR * 128)]


class DEVMODEW(ctypes.Structure):
    # the display variant of the union after dmFields (dmPosition, dmDisplayOrientation, dmDisplayFixedOutput)
    _fields_ = [("dmDeviceName", wt.WCHAR * 32), ("dmSpecVersion", wt.WORD), ("dmDriverVersion", wt.WORD),
                ("dmSize", wt.WORD), ("dmDriverExtra", wt.WORD), ("dmFields", wt.DWORD),
                ("dmPositionX", wt.LONG), ("dmPositionY", wt.LONG), ("dmDisplayOrientation", wt.DWORD),
                ("dmDisplayFixedOutput", wt.DWORD), ("dmColor", ctypes.c_short), ("dmDuplex", ctypes.c_short),
                ("dmYResolution", ctypes.c_short), ("dmTTOption", ctypes.c_short), ("dmCollate", ctypes.c_short),
                ("dmFormName", wt.WCHAR * 32), ("dmLogPixels", wt.WORD), ("dmBitsPerPel", wt.DWORD),
                ("dmPelsWidth", wt.DWORD), ("dmPelsHeight", wt.DWORD), ("dmDisplayFlags", wt.DWORD),
                ("dmDisplayFrequency", wt.DWORD), ("dmICMMethod", wt.DWORD), ("dmICMIntent", wt.DWORD),
                ("dmMediaType", wt.DWORD), ("dmDitherType", wt.DWORD), ("dmReserved1", wt.DWORD),
                ("dmReserved2", wt.DWORD), ("dmPanningWidth", wt.DWORD), ("dmPanningHeight", wt.DWORD)]


class MONITORINFOEXW(ctypes.Structure):
    _fields_ = [("cbSize", wt.DWORD), ("rcMonitor", wt.RECT), ("rcWork", wt.RECT), ("dwFlags", wt.DWORD),
                ("szDevice", wt.WCHAR * 32)]


class SYSTEM_POWER_STATUS(ctypes.Structure):
    _fields_ = [("ACLineStatus", ctypes.c_ubyte), ("BatteryFlag", ctypes.c_ubyte), ("BatteryLifePercent", ctypes.c_ubyte),
                ("SystemStatusFlag", ctypes.c_ubyte), ("BatteryLifeTime", wt.DWORD), ("BatteryFullLifeTime", wt.DWORD)]


# monitor handles are pointer-sized
user32.MonitorFromWindow.restype = ctypes.c_void_p
user32.MonitorFromWindow.argtypes = [wt.HWND, wt.DWORD]
user32.GetMonitorInfoW.argtypes = [ctypes.c_void_p, ctypes.c_void_p]


def displays():
    """Every display on the desktop: GDI name, the adapter that scans it out (on this laptop the Mopic display and
    the internal panel hang off the Intel iGPU, the 240 Hz monitor off the NVIDIA GPU), monitor id (EDID: MPL0291 is
    the Mopic display), current mode."""
    out = []
    i = 0
    while True:
        dev = DISPLAY_DEVICEW()
        dev.cb = ctypes.sizeof(dev)
        if not user32.EnumDisplayDevicesW(None, i, ctypes.byref(dev), 0):
            break
        i += 1
        if not dev.StateFlags & 0x1:  # DISPLAY_DEVICE_ATTACHED_TO_DESKTOP
            continue
        entry = {"device": dev.DeviceName, "adapter": dev.DeviceString, "monitor": "", "primary": bool(dev.StateFlags & 0x4)}
        mon = DISPLAY_DEVICEW()
        mon.cb = ctypes.sizeof(mon)
        if user32.EnumDisplayDevicesW(dev.DeviceName, 0, ctypes.byref(mon), 0):
            parts = mon.DeviceID.split("\\")  # MONITOR\MPL0291\{4d36e96e-...}\0006
            entry["monitor"] = parts[1] if len(parts) > 1 else mon.DeviceID
        mode = DEVMODEW()
        mode.dmSize = ctypes.sizeof(mode)
        if user32.EnumDisplaySettingsW(dev.DeviceName, ctypes.c_uint32(0xFFFFFFFF), ctypes.byref(mode)):  # ENUM_CURRENT_SETTINGS
            entry.update(width=mode.dmPelsWidth, height=mode.dmPelsHeight, refresh_hz=mode.dmDisplayFrequency,
                         left=mode.dmPositionX, top=mode.dmPositionY)
        out.append(entry)
    return out


def window_display(hwnd):
    """The display (see displays()) that has most of the window, plus the window's rect; None if unknown."""
    try:
        hmon = user32.MonitorFromWindow(hwnd, 2)  # MONITOR_DEFAULTTONEAREST
        info = MONITORINFOEXW()
        info.cbSize = ctypes.sizeof(info)
        if not hmon or not user32.GetMonitorInfoW(hmon, ctypes.byref(info)):
            return None
        found = next((d for d in displays() if d["device"] == info.szDevice), {"device": info.szDevice})
        return dict(found, window=list(window_rect(hwnd)))
    except Exception:  # noqa: BLE001 - context only, never fail a step over it
        return None


def power_status():
    """AC or battery (a laptop: the GPU's power limit moves with it)."""
    s = SYSTEM_POWER_STATUS()
    if not kernel32.GetSystemPowerStatus(ctypes.byref(s)):
        return None
    return {"ac": None if s.ACLineStatus == 255 else s.ACLineStatus == 1,
            "battery_pct": None if s.BatteryLifePercent == 255 else s.BatteryLifePercent,
            "saver": s.SystemStatusFlag == 1}


def shot(hwnd, out, max_width, source="window"):
    img, meta = grab(hwnd, max_width, source)
    img.save(out)
    meta["path"] = os.path.abspath(out)
    with open(os.path.join(STATE_DIR, "last_shot.json"), "w") as f:
        json.dump(meta, f)
    return meta


def shot_to_screen(x, y, meta=None):
    """Map a point in a screenshot (default: the last one) to the game window on screen. A Mopic-display shot
    shows the game image letterboxed/pillarboxed into the display, so map through the image's fitted area."""
    if meta is None:
        with open(os.path.join(STATE_DIR, "last_shot.json")) as f:
            meta = json.load(f)
    l, t, r, b = meta["rect"]
    sx, sy = l + x / meta["scale"], t + y / meta["scale"]
    if meta.get("source") not in MOPIC_SOURCES:
        return int(sx), int(sy)
    wl, wt_, wr, wb = meta["window"]
    ww, wh, dw, dh = wr - wl, wb - wt_, r - l, b - t
    fit = min(dw / ww, dh / wh)
    ox, oy = l + (dw - ww * fit) / 2, t + (dh - wh * fit) / 2
    return int(wl + (sx - ox) / fit), int(wt_ + (sy - oy) / fit)

# ---------------------------------------------------------------------------------------------------------------
# checkpoints: a region of a reference screenshot that identifies a screen (a menu title, a HUD element).
# The reference is stored at screenshot scale (the recipe's max_width), so live shots compare 1:1.

MATCH_WIDTH = 64   # compare at this width (grayscale), plenty for menu titles and HUD elements


def mean_color(img):
    from PIL import ImageStat
    return ImageStat.Stat(img.convert("RGB")).mean


def match_score(img, ref, region, margin=8, mode="shape", detail=False):
    """How well img's region matches the reference crop (1 = same).

    shape (default): best normalized cross-correlation, allowing a shift of up to `margin` screenshot pixels, and
    the brightness at that alignment has to agree too. Flat references (no texture) use the mean abs difference.
    highlight: for a menu cursor. The highlight bar's colour decides (it pulses and shimmers, which makes the
    correlation useless against the same item unselected); the text only has to roughly line up.
    `margin` is one number for both axes or (x, y): a UI drawn shifted sideways by Mopic XR's convergence guard
    (checkpoint_margin). detail=True returns (score, dx, dy): the offset of the best alignment in screenshot pixels."""
    from PIL import Image
    if mode == "highlight":
        x, y, w, h = region
        live, want = mean_color(img.crop((x, y, x + w, y + h))), mean_color(ref)
        dist = max(abs(a - b) for a, b in zip(live, want))
        color = 1.0 - max(0.0, dist - 40.0) / 40.0
        ncc, dx, dy = _match(img, ref, region, margin, ncc_only=True, detail=True)
        score = color if ncc >= 0.4 else 0.0
        return (score, dx, dy) if detail else score
    return _match(img, ref, region, margin, detail=detail)


def _match(img, ref, region, margin, ncc_only=False, detail=False):
    import numpy as np
    from numpy.lib.stride_tricks import sliding_window_view
    from PIL import Image
    x, y, w, h = region
    k = max(1.0, w / MATCH_WIDTH)
    rw, rh = max(4, int(round(w / k))), max(4, int(round(h / k)))
    kx, ky = w / rw, h / rh                      # both images are sampled on the same grid
    margin_x, margin_y = margin if isinstance(margin, (tuple, list)) else (margin, margin)
    m_x, m_y = max(1, int(math.ceil(margin_x / k))), max(1, int(math.ceil(margin_y / k)))  # in cells
    r = np.asarray(ref.convert("L").resize((rw, rh), Image.BILINEAR, box=(0, 0, w, h)), dtype=np.float64)
    rc = r - r.mean()
    rnorm = math.sqrt(float((rc * rc).sum()))
    flat = rnorm < 3.0 * math.sqrt(rw * rh)     # no texture: compare brightness only
    gray = img.convert("L")
    aw, ah = rw + 2 * m_x, rh + 2 * m_y
    mx, my = m_x * kx, m_y * ky
    best, best_mad, best_off = -math.inf, 0.0, (0.0, 0.0)
    # Shifts are tried on the downsampled grid; a second pass half a cell over (when cells are more than 2 px)
    # keeps every offset up to `margin` within a quarter cell of a tried one.
    for px in ((0.0, 0.5) if kx > 2 else (0.0,)):
        for py in ((0.0, 0.5) if ky > 2 else (0.0,)):
            bx, by = x - mx + px * kx, y - my + py * ky
            x0, y0 = int(math.floor(bx)), int(math.floor(by))
            x1, y1 = int(math.ceil(bx + w + 2 * mx)), int(math.ceil(by + h + 2 * my))
            area = gray.crop((x0, y0, x1, y1))   # pads outside the image with black
            box = (bx - x0, by - y0, bx - x0 + w + 2 * mx, by - y0 + h + 2 * my)
            a = np.asarray(area.resize((aw, ah), Image.BILINEAR, box=box), dtype=np.float64)
            wins = sliding_window_view(a, (rh, rw))                     # (2m+1, 2m+1, rh, rw)
            # the half-cell pass stays inside +-m cells (its last window would be m + 1/2 cells out)
            wins = wins[:wins.shape[0] - (py > 0), :wins.shape[1] - (px > 0)]
            mads = np.abs(wins - r).mean(axis=(2, 3))
            if flat:
                scores = 1.0 - mads / 64.0
            else:
                wc = wins - wins.mean(axis=(2, 3), keepdims=True)
                wn = np.sqrt((wc * wc).sum(axis=(2, 3)))
                num = (wc * rc).sum(axis=(2, 3))
                scores = np.where(wn > 0, num / np.maximum(wn * rnorm, 1e-9), 0.0)
            i = np.unravel_index(int(np.argmax(scores)), scores.shape)
            if scores[i] > best:
                best, best_mad = float(scores[i]), float(mads[i])
                best_off = ((i[1] - m_x + px) * kx, (i[0] - m_y + py) * ky)
    if ncc_only:
        return (best, *best_off) if detail else best
    # Correlation ignores brightness, so a highlighted menu item (same text on a bright bar) would still match
    # an unselected one; the brightness difference at the best alignment has to be small as well.
    score = min(best, 1.0 - max(0.0, best_mad - 20.0) / 40.0)
    return (score, *best_off) if detail else score


# ---------------------------------------------------------------------------------------------------------------
# UI shift: Mopic XR's convergence guard (and its UI follow) draws the picture / the UI quads shifted sideways in
# each eye, so a checkpoint recorded without it can sit further left or right than the default margin allows
# (12-18: Hogwarts' quit dialog 12 px left in the SBS left eye, score 0.55 at margin 8, 0.98 at 48). While the
# running service has the guard on, every checkpoint without its own "margin" is searched UI_SHIFT_PX further
# sideways (never vertically; the threshold stays).

DEFAULT_MARGIN = 8
UI_SHIFT_PX = 40          # at max_width 1280: 3 x the 12 px measured 12-18; 8 + 40 = the hand-fixed recipe's 48
SERVICE_EXES = ("monado-service.exe", "mopic-openxr-service.exe")


def checkpoint_margin(cp, ui_shift=0):
    """A checkpoint's search margin: its own "margin" when it has one (a per-recipe value always wins), else the
    default, widened sideways by ui_shift (then (x, y)). Never a highlight checkpoint: its colour test with the
    loose shape gate (0.4) matched other menus' items 30-50 px away in the 12-21 sweep of stored screenshots."""
    if "margin" in cp:
        return cp["margin"]
    if not ui_shift or cp.get("mode", "shape") == "highlight":
        return DEFAULT_MARGIN
    return (DEFAULT_MARGIN + ui_shift, DEFAULT_MARGIN)


def guard_state(env):
    """(guard on?, description) from a runtime service's environment. monado's autoconv: MOPIC_AUTOCONV_GUARD unset,
    empty or "off" = off, "on" or a preset name = on; a guard control file (MOPIC_AUTOCONV_GUARD_FILE) can switch
    presets and place UI quads at run time, so it counts as on too. MOPIC_AUTOCONV_UI_FOLLOW (default on with the
    guard) only moves the UI quads further; it is reported, the shift is the same."""
    guard = env.get("MOPIC_AUTOCONV_GUARD")
    gfile = env.get("MOPIC_AUTOCONV_GUARD_FILE")
    on_env = guard is not None and guard.strip() not in ("", "off")
    on = on_env or bool(gfile and gfile.strip())
    parts = [f"MOPIC_AUTOCONV_GUARD={guard if guard is not None else '(unset)'}"]
    if gfile:
        parts.append("MOPIC_AUTOCONV_GUARD_FILE set")
    if on:
        follow = env.get("MOPIC_AUTOCONV_UI_FOLLOW")
        parts.append(f"MOPIC_AUTOCONV_UI_FOLLOW={follow if follow is not None else '(unset: on)'}")
    return on, ", ".join(parts)


def ui_shift_for(cli_value, recipe, services_env, max_width=1280):
    """(shift px in recipe pixels, source text). First that applies: --ui-shift, the recipe's "ui_shift", the
    running service's guard (services_env: [(pid, exe, env or None)])."""
    if cli_value is not None:
        return int(cli_value), "--ui-shift"
    if recipe.get("ui_shift") is not None:
        return int(recipe["ui_shift"]), "recipe ui_shift"
    for pid, exe, env in services_env:
        if env is None:
            continue
        on, desc = guard_state(env)
        if on:
            return int(round(UI_SHIFT_PX * max_width / 1280.0)), f"{exe} pid {pid}: {desc}"
    return 0, ""


class _PBI(ctypes.Structure):
    _fields_ = [("ExitStatus", ctypes.c_void_p), ("PebBaseAddress", ctypes.c_void_p),
                ("AffinityMask", ctypes.c_void_p), ("BasePriority", ctypes.c_void_p),
                ("UniqueProcessId", ctypes.c_void_p), ("InheritedFromUniqueProcessId", ctypes.c_void_p)]


def process_environment(pid):
    """Another 64-bit process's environment block as a dict (its PEB's process parameters), None when it can't be
    read for any reason (no access, 32-bit, gone, an unexpected layout): never raises. The least access that does it
    (PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, read-only), only for a process of the same user, no
    debug privilege. Only the fallback source of the UI shift (ui_shift_for)."""
    try:
        return _process_environment(pid)
    except Exception:  # noqa: BLE001 - fail soft: no environment = no automatic shift
        return None


def _process_environment(pid):
    if ctypes.sizeof(ctypes.c_void_p) != 8:
        return None
    ntdll = ctypes.WinDLL("ntdll")
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | 0x0010, False, pid)  # | PROCESS_VM_READ
    if not h:
        return None
    try:
        wow = wt.BOOL()
        if kernel32.IsWow64Process(wt.HANDLE(h), ctypes.byref(wow)) and wow.value:
            return None

        def read(addr, size):
            buf = ctypes.create_string_buffer(size)
            got = ctypes.c_size_t()
            if not kernel32.ReadProcessMemory(wt.HANDLE(h), ctypes.c_void_p(addr), buf, size, ctypes.byref(got)):
                return None
            return buf.raw[:got.value]

        pbi = _PBI()
        if ntdll.NtQueryInformationProcess(wt.HANDLE(h), 0, ctypes.byref(pbi), ctypes.sizeof(pbi), None) != 0:
            return None
        raw = read(pbi.PebBaseAddress + 0x20, 8)                 # PEB.ProcessParameters
        if not raw:
            return None
        params = int.from_bytes(raw, "little")
        raw = read(params + 0x80, 8)                               # RTL_USER_PROCESS_PARAMETERS.Environment
        size_raw = read(params + 0x3F0, 8)                         # .EnvironmentSize (Windows 10+)
        if not raw or not size_raw:
            return None
        env_addr, size = int.from_bytes(raw, "little"), int.from_bytes(size_raw, "little")
        if not env_addr or not 0 < size <= (1 << 20):
            return None
        block = read(env_addr, size)
        if not block:
            return None
        env = {}
        for entry in block.decode("utf-16-le", errors="replace").split("\0"):
            if not entry or entry.startswith("="):                 # "=C:=C:\\..." drive entries
                continue
            k, sep, v = entry.partition("=")
            if sep:
                env[k.upper()] = v
        return env
    finally:
        kernel32.CloseHandle(h)


# --- look on a miss (run --look-on-miss): files shared with the session that drives the run
CHECKPOINT_STEP_KEYS = ("wait_for", "wait_gone", "seek", "play_until")
LOOK_BASE_KEYS = ("esc", "up", "down", "left", "right")
LOOK_REQUEST, LOOK_ANSWER = "look-request.json", "look-answer.json"
LOOK_SETTLE_S = 2.0


def write_json_atomic(path, data):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2, ensure_ascii=False)
    for attempt in range(20):
        try:
            os.replace(tmp, path)
            return
        except PermissionError:   # a reader has it open
            time.sleep(0.05)
    os.replace(tmp, path)


def read_json_quiet(path):
    """The JSON object in path, or None (missing, half written, not an object)."""
    try:
        with open(path, encoding="utf-8-sig") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


def look_open(req):
    """An open look request that still waits: one past its deadline was left by a pilot that died waiting."""
    return bool(req) and req.get("state") == "open" and time.time() < req.get("deadline", math.inf)


def running_services():
    """[(pid, exe, env or None)] of the runtime services running now."""
    return [(pid, name, process_environment(pid)) for pid, name in processes() if name in SERVICE_EXES]


def load_recipe(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


VAR_RE = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")
# key names and free text: a ${name} there always becomes text
TEXT_FIELDS = {"key", "keys", "press", "idle_press", "note", "shot", "phase"}


def parse_vars(pairs):
    """--var name=value (repeatable) -> {name: value}"""
    variables = {}
    for pair in pairs or []:
        name, sep, value = pair.partition("=")
        name = name.strip()
        if not sep or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
            raise SystemExit(f"--var expects name=value, got {pair!r}")
        variables[name] = value
    return variables


def resolve_vars(recipe, given):
    """The recipe's "vars" ({name: default}, null = no default) filled with the --var values:
    ({name: (text, value)}, [problems]). A --var value is read as JSON when it parses (180, [110, 305], true,
    ["hud", "loading"]), else as text; a default is taken as written. Only declared names are vars: a recipe without
    "vars" takes no --var and its steps are never changed (a literal ${...} in them stays)."""
    declared = recipe.get("vars")
    if declared is None:
        declared = {}  # "vars": null is no vars, as run-test.ps1 / run-ladder.ps1 read it
    if not isinstance(declared, dict):
        return {}, ['the recipe\'s "vars" must be an object {name: default}']
    problems = []
    unknown = sorted(n for n in given if n not in declared)
    if unknown:
        problems.append(f"--var {', '.join(unknown)}: the recipe declares no such var"
                        f" (its \"vars\": {', '.join(declared) or 'none'})")
    resolved = {}
    for name, default in declared.items():
        if name in given:
            text = given[name]
            try:
                value = json.loads(text)
            except ValueError:
                value = text
        elif default is None:
            continue  # required: an error only where a step to run uses it
        else:
            value = default
            text = default if isinstance(default, str) else json.dumps(default, ensure_ascii=False)
        resolved[name] = (text, value)
    return resolved, problems


def substitute_vars(value, resolved, declared, unfilled, field=None):
    """${name} of a declared var in the steps' strings -> its value; any other ${...} stays as written. A string
    that is only "${name}" becomes the value itself (a number for "play" / "timeout", a list for "click" /
    "wait_for"), except in key and text fields; inside a longer string the value is text. Declared names without a
    value are added to `unfilled` and left as they are."""
    if isinstance(value, dict):
        return {k: substitute_vars(v, resolved, declared, unfilled, k) for k, v in value.items()}
    if isinstance(value, list):
        return [substitute_vars(v, resolved, declared, unfilled, field) for v in value]
    if not isinstance(value, str) or "${" not in value:
        return value
    whole = VAR_RE.fullmatch(value)
    if whole and whole.group(1) in resolved and field not in TEXT_FIELDS:
        return resolved[whole.group(1)][1]

    def repl(m):
        name = m.group(1)
        if name not in declared:
            return m.group(0)
        if name not in resolved:
            unfilled.add(name)
            return m.group(0)
        return resolved[name][0]
    return VAR_RE.sub(repl, value)


def recipe_problems(recipe):
    """Recipe-level values the pilot would misread: "ui_shift" (whole px >= 0) and "look_inputs" (key names)."""
    problems = []
    shift = recipe.get("ui_shift")
    if shift is not None and (isinstance(shift, bool) or not isinstance(shift, int) or shift < 0):
        problems.append(f"ui_shift must be a whole number of pixels >= 0, got {shift!r}")
    inputs = recipe.get("look_inputs")
    if inputs is not None and (not isinstance(inputs, list) or
                               not all(isinstance(k, str) and k.strip() and k.strip() not in ("click", "move")
                                       for k in inputs)):
        problems.append(f"look_inputs must be a list of key names (no click / move), got {inputs!r}")
    return problems


def step_problems(steps, first=1, last=None):
    """Steps the pilot would misread, found before they run: a wait_for pokes the game one way only (press, click
    or move; with two it would use one and ignore the other)."""
    problems = []
    for i, step in enumerate(steps, 1):
        if i < first or (last is not None and i > last) or not isinstance(step, dict) or "wait_for" not in step:
            continue
        pokes = [k for k in ("press", "click", "move") if k in step]
        if len(pokes) > 1:
            problems.append(f"step {i}: wait_for takes one of press / click / move, not {' and '.join(pokes)}")
    return problems


def recipe_steps_with_vars(recipe, given):
    """-> (steps, {name: text}, [problems], [set of unfilled names per step]). Without "vars" the steps are the
    recipe's own list, untouched."""
    steps = recipe.get("steps", [])
    resolved, problems = resolve_vars(recipe, given)
    declared = recipe.get("vars") if isinstance(recipe.get("vars"), dict) else {}
    unfilled = [set() for _ in steps]
    if declared:
        steps = [substitute_vars(s, resolved, declared, unfilled[i]) for i, s in enumerate(steps)]
    return steps, {n: t for n, (t, _) in resolved.items()}, problems, unfilled


def save_recipe(path, recipe):
    """One checkpoint / step per line, so recipes stay readable and diffable."""
    lines = ["{"]
    head = [k for k in recipe if k not in ("checkpoints", "steps")]
    for k in head:
        lines.append(f"  {json.dumps(k)}: {json.dumps(recipe[k], ensure_ascii=False)},")
    cps = recipe.get("checkpoints", {})
    lines.append('  "checkpoints": {')
    lines += [f"    {json.dumps(n)}: {json.dumps(c, ensure_ascii=False)}," for n, c in cps.items()]
    if cps:
        lines[-1] = lines[-1].rstrip(",")
    lines.append("  },")
    steps = recipe.get("steps", [])
    lines.append('  "steps": [')
    lines += [f"    {json.dumps(s, ensure_ascii=False)}," for s in steps]
    if steps:
        lines[-1] = lines[-1].rstrip(",")
    lines += ["  ]", "}", ""]
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    os.replace(tmp, path)


def checkpoint_dir(recipe_path, recipe=None):
    """recipes/<Game>.json keeps its images in recipes/<Game>/ ("images" points a variant at another folder)."""
    if recipe and recipe.get("images"):
        return os.path.join(os.path.dirname(recipe_path), recipe["images"])
    return os.path.splitext(recipe_path)[0]


def checkpoint_score(recipe_path, recipe, name, img, ui_shift=0, detail=False):
    """The checkpoint's score on img; detail=True: (score, dx, dy). ui_shift widens the search sideways for a
    checkpoint without its own "margin" (checkpoint_margin)."""
    from PIL import Image
    cp = recipe["checkpoints"][name]
    ref = Image.open(os.path.join(checkpoint_dir(recipe_path, recipe), cp["image"]))
    if list(ref.size) != list(cp["region"][2:]):
        raise ValueError(f"checkpoint {name}: image is {ref.size[0]}x{ref.size[1]} but the region is "
                         f"{cp['region'][2]}x{cp['region'][3]} (re-save it)")
    return match_score(img, ref, cp["region"], checkpoint_margin(cp, ui_shift), cp.get("mode", "shape"), detail)

# ---------------------------------------------------------------------------------------------------------------
# recipes: a recorded way through a game's menus into gameplay and back out, replayed with checkpoints.
# The format (keys, steps, checkpoint modes) is described in README.md.

def recipe_fit(recipe, source):
    """A recipe recorded on the Mopic display replayed from the desktop window (the game without UEVR):
    "window_fit" is where the window's image sits in the Mopic-display screenshot, so checkpoints still match."""
    return recipe.get("window_fit") if source == "window" and recipe.get("source") == "mopic" else None


def recipe_grab(hwnd, recipe, source=None):
    """Screenshot in the recipe's coordinates."""
    source = source or recipe.get("source", "window")
    max_width = recipe.get("max_width", 1280)
    img, meta = grab(hwnd, max_width, source)
    fit = recipe_fit(recipe, source)
    if fit:
        from PIL import Image
        x, y, w, h = fit
        canvas = Image.new("RGB", (max_width, recipe.get("height", 720)))
        canvas.paste(img.resize((w, h), Image.LANCZOS), (x, y))
        img = canvas
    return img, meta


class GameQuit(Exception):
    pass


class GameExiting(Exception):
    """The window went away after the quit started, the process is still shutting down."""


class Failed(Exception):
    def __init__(self, kind, msg):
        super().__init__(msg)
        self.kind = kind


class Pilot:
    def __init__(self, proc, recipe_path, out_dir, status_path, source=None, variables=None, ui_shift=None,
                 look_s=0.0, look_dir=None):
        self.proc = proc
        self.ui_shift_cli = ui_shift   # --ui-shift (None: not given)
        self.ui_shift, self.ui_shift_source, self.services_key = 0, "", None
        self.shift_said = set()        # ui shift lines logged once (a lookup that keeps failing, a shift not used)
        self.last_match = {}           # checkpoint -> (score, dx, dy) of its last evaluation
        self.look_s = float(look_s or 0.0)
        self.look_dir = look_dir or out_dir
        self.looked = False            # the one look of the run was used
        self.last_failed_shot = None
        self.recipe_path = os.path.abspath(recipe_path)
        self.recipe = load_recipe(recipe_path)
        self.recipe["steps"], self.variables, self.var_problems, self.unfilled_vars = \
            recipe_steps_with_vars(self.recipe, dict(variables or {}))
        self.source = source or self.recipe.get("source", "window")
        self.fit = recipe_fit(self.recipe, self.source)
        self.max_width = self.recipe.get("max_width", 1280)
        self.out_dir = out_dir
        os.makedirs(out_dir, exist_ok=True)
        self.status_path = status_path
        self.logf = open(os.path.join(out_dir, "pilot.log"), "a", encoding="utf-8")
        # clock: a QPC / wall-clock pair taken together, so perfreport.py can place wall-clock data (nvidia-smi)
        # on the QPC time line; phases and segments carry QPC times (segments: the measured steps, see do())
        unix_ns = time.time_ns()
        self.status = {"state": "running", "recipe": self.recipe_path, "step": 0, "desc": "", "phase": "",
                       "exit_expected": False, "reached": [], "error": None, "error_kind": None,
                       "vars": self.variables, "started": time.time(), "updated": time.time(),
                       "clock": {"qpc_ns": qpc_ns(), "unix_ns": unix_ns, "qpc_freq": qpc_freq()},
                       "phases": [], "segments": [], "displays": []}
        try:
            self.status["displays"] = displays()
        except Exception:  # noqa: BLE001 - context only
            pass
        self.rng = random.Random(0)  # re-seeded per step in run()
        self.segment = None       # the open segment (a dict in status["segments"])
        self.segment_spans = []    # its screen captures: (start, end) QPC ns, written to captures.csv at its end
        self.segment_cpu = 0.0
        self.write_status()

    def log(self, msg):
        line = f"{time.strftime('%H:%M:%S')} {msg}"
        print(line, flush=True)
        self.logf.write(line + "\n")
        self.logf.flush()

    def write_status(self, **kw):
        self.status.update(kw, updated=time.time())
        if not self.status_path:
            return
        tmp = self.status_path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(self.status, f, indent=2, ensure_ascii=True)
        # the replace is refused while someone else has the file open (the harness reading it, a virus scan)
        for attempt in range(20):
            try:
                os.replace(tmp, self.status_path)
                return
            except PermissionError:
                time.sleep(0.05)
        self.log(f"  warning: could not update {self.status_path}")

    def game_running(self):
        exe = self.proc.lower() + ".exe"
        return any(process_alive(pid) for pid, name in processes() if name == exe)

    def window(self):
        """The game window; handles the lock screen and a window that went away."""
        if is_locked():
            raise Failed("locked", "Windows is showing the lock screen")
        hwnd = find_window(self.proc)
        if not hwnd:
            if self.status["exit_expected"] and not self.game_running():
                raise GameQuit()  # quit through the menu as planned
            if self.status["exit_expected"]:
                raise GameExiting()
            if not self.game_running():
                raise Failed("game_exited", "the game exited before the recipe started quitting")
            raise Failed("no_window", "the game has no visible window")
        return hwnd

    def grab(self):
        hwnd = self.window()
        if self.segment is None:
            return recipe_grab(hwnd, self.recipe, self.source)
        # a capture inside a measured segment (play_until grabs the whole 4K Mopic display every loop): its time
        # goes to captures.csv so perfreport.py can tell hitches that overlap one
        start = qpc_ns()
        try:
            return recipe_grab(hwnd, self.recipe, self.source)
        finally:
            self.segment_spans.append((start, qpc_ns()))

    def measure_label(self, step):
        """The segment label of a step, or None. play / play_until steps are measured as "gameplay" unless
        "measure": false; "measure": true or "<label>" makes any other step a segment too (a wait during a movie)."""
        if "phase" in step:
            return None
        m = step.get("measure", "play" in step or "play_until" in step)
        if m is None or m is False:
            return None
        if m is True:
            return "gameplay"
        if isinstance(m, str):
            return m.strip() or None
        raise Failed("recipe", f"\"measure\" must be true, false or a label, got {m!r}")

    def segment_begin(self, label):
        """Open a measured segment: start time, the window's display and the power source, written at once so a
        crash in the middle still leaves the start in the status."""
        hwnd = find_window(self.proc)
        seg = {"label": label, "phase": self.status["phase"], "step": self.status["step"], "start_qpc_ns": None,
               "end_qpc_ns": None, "ok": None, "captures": 0, "capture_s": 0.0, "cpu_s": None,
               "window": window_display(hwnd) if hwnd else None, "power": power_status()}
        self.status["segments"].append(seg)
        self.segment, self.segment_spans, self.segment_cpu = seg, [], time.process_time()
        seg["start_qpc_ns"] = qpc_ns()
        self.write_status()
        self.log(f"  measuring ({label})")

    def segment_end(self, ok):
        """Close the open segment (no-op when none is open)."""
        seg = self.segment
        if seg is None:
            return
        seg["end_qpc_ns"] = qpc_ns()
        self.segment = None
        seg["ok"] = ok
        seg["cpu_s"] = round(time.process_time() - self.segment_cpu, 3)  # the pilot's own CPU use (GPU power budget)
        spans = self.segment_spans
        seg["captures"] = len(spans)
        seg["capture_s"] = round(sum(e - s for s, e in spans) / 1e9, 3)
        if spans:
            index = self.status["segments"].index(seg)
            path = os.path.join(self.out_dir, "captures.csv")
            try:
                new = not os.path.exists(path)
                with open(path, "a", encoding="utf-8", newline="\n") as f:
                    f.write(("segment,start_qpc_ns,end_qpc_ns\n" if new else "")
                            + "".join(f"{index},{s},{e}\n" for s, e in spans))
            except OSError as e:
                self.log(f"  warning: could not write {path}: {e}")
        self.write_status()
        self.log(f"  measured {(seg['end_qpc_ns'] - seg['start_qpc_ns']) / 1e9:.1f} s ({seg['label']}"
                 f"{'' if ok else ', failed'}, {len(spans)} captures)")

    def save_shot(self, name, img=None):
        if img is None:
            img, _ = self.grab()
        safe = "".join("+" if c == "|" else ("_" if c in '<>:"/\\?*' else c) for c in name)
        path = os.path.join(self.out_dir, f"{self.status['step']:02d}-{safe}.png")
        img.save(path)
        if name.startswith("FAILED"):
            self.last_failed_shot = path
        return path

    def sleep(self, seconds):
        """Sleep, but notice the game going away."""
        end = time.time() + seconds
        while time.time() < end:
            if not self.game_running():
                self.window()  # raises
            time.sleep(min(0.5, max(0.0, end - time.time())))

    def input_ready(self, strict=True):
        """The game window, focused. If it can't be brought to the foreground, input would go to whatever window
        is in front (the terminal that started the harness...): fail (strict), or return None to skip the input."""
        hwnd = self.window()
        for attempt in range(3):
            if focus(hwnd):
                return hwnd
            time.sleep(0.3)
        if strict:
            raise Failed("focus", "could not bring the game window to the foreground")
        self.log("  warning: could not bring the game window to the foreground, skipping this input")
        return None

    def score(self, name, img):
        """The checkpoint's score on img (its offset kept in last_match for the log while a UI shift is on)."""
        if not self.ui_shift:
            return checkpoint_score(self.recipe_path, self.recipe, name, img)
        s, dx, dy = checkpoint_score(self.recipe_path, self.recipe, name, img, self.ui_shift, detail=True)
        self.last_match[name] = (s, dx, dy)
        return s

    def matches(self, name, img):
        cp = self.recipe["checkpoints"][name]
        return self.score(name, img) >= cp.get("threshold", 0.8)

    def match_note(self, name):
        """", or (UI shift on) the score, the found offset and the margin of the checkpoint's last evaluation."""
        if not self.ui_shift or name not in self.last_match:
            return ""
        s, dx, dy = self.last_match[name]
        m = checkpoint_margin(self.recipe["checkpoints"][name], self.ui_shift)
        m = f"{m[0]}x{m[1]}" if isinstance(m, tuple) else f"{m} (own)"
        return f" [score {s:.2f} at dx {dx:+.0f} dy {dy:+.0f}, margin {m}]"

    def say_once(self, msg):
        if msg not in self.shift_said:
            self.shift_said.add(msg)
            self.log(msg)

    def update_ui_shift(self):
        """The UI shift for the next step: --ui-shift, the recipe's "ui_shift", or the running runtime service's guard
        (looked up again whenever the service processes change, or when their environment could not be read). Only for
        screens read from the runtime's output: the game's own window (a "window" recipe, -NoInject) is never drawn
        shifted. Logged only while it is on or when it changes."""
        if self.source not in MOPIC_SOURCES:
            shift, source = ui_shift_for(self.ui_shift_cli, self.recipe, [], self.max_width)
            if shift:
                self.say_once(f"ui shift: {shift} px from {source} not used, the screens are read from the game window")
            return
        if self.ui_shift_cli is not None or self.recipe.get("ui_shift") is not None:
            shift, source = ui_shift_for(self.ui_shift_cli, self.recipe, [], self.max_width)
        else:
            # the fallback: the running service's own environment (runners can pass --ui-shift / -UiShift instead,
            # which needs no look at another process). Any error here = no shift, never a failed run.
            try:
                key = tuple(sorted((pid, name) for pid, name in processes() if name in SERVICE_EXES))
                if key == self.services_key:
                    return
                services = [(pid, name, process_environment(pid)) for pid, name in key]
                shift, source = ui_shift_for(None, self.recipe, services, self.max_width)
                unread = [f"{name} pid {pid}" for pid, name, env in services if env is None]
                self.services_key = None if unread else key     # not read (yet): asked again at the next step
            except Exception as e:  # noqa: BLE001
                self.say_once(f"  ui shift: service lookup failed ({e!r}); no shift")
                self.services_key, unread, shift, source = None, [], 0, ""
            if unread and not shift:
                self.say_once(f"  ui shift: could not read the environment of {', '.join(unread)}; no shift")
        if (shift, source) == (self.ui_shift, self.ui_shift_source):
            return
        was = self.ui_shift
        self.ui_shift, self.ui_shift_source = shift, source
        if shift:
            self.log(f"ui shift: checkpoints without their own margin searched {DEFAULT_MARGIN + shift} px sideways "
                     f"({DEFAULT_MARGIN} up/down), from {source}")
            self.write_status(ui_shift={"px": shift, "margin_x": DEFAULT_MARGIN + shift, "margin_y": DEFAULT_MARGIN,
                                        "source": source})
        elif was:
            self.log(f"ui shift: off ({source or 'no service with the guard on'})")
            self.write_status(ui_shift={"px": 0, "source": source})

    def reached(self, name, img, note=""):
        self.status["reached"].append(name)
        self.write_status()
        self.save_shot(name, img)
        self.log(f"  reached {name}{note}{self.match_note(name)}")

    def seek(self, name, key, max_presses, gap):
        """Press `key` until the checkpoint shows (menu cursors don't always start at the same item). Cursor
        highlights often pulse, so the screen is sampled several times over `gap` after each press."""
        for i in range(max_presses + 1):
            end = time.time() + gap
            while True:
                img, _ = self.grab()
                if self.matches(name, img):
                    self.reached(name, img, f" after {i} x {key}")
                    return
                if time.time() >= end:
                    break
                self.sleep(0.2)
            if i < max_presses and self.input_ready(strict=False):
                press(key)
        self.save_shot(f"FAILED-{name}", img)
        raise Failed("checkpoint", f"{name} not reached after {max_presses} x {key}{self.match_note(name)}")

    def play_until(self, name, timeout, keys, every, hold, while_cp, idle_key, idle_every):
        """Random gameplay keys until the checkpoint shows. With `while`, keys are only pressed while that
        checkpoint (an in-game HUD element) is visible, so they don't act as menu input on result screens."""
        end, last_idle, presses = time.time() + timeout, time.time(), 0
        while True:
            img, _ = self.grab()
            if self.matches(name, img):
                self.segment_end(True)  # gameplay ended at this capture (saving the shot isn't part of it)
                self.reached(name, img, f" after {presses} gameplay keys")
                return
            if time.time() >= end:
                self.save_shot(f"FAILED-{name}", img)
                raise Failed("checkpoint", f"{name} not reached within {timeout} s of gameplay{self.match_note(name)}")
            if keys and (not while_cp or self.matches(while_cp, img)):
                if self.input_ready(strict=False):
                    press(self.rng.choice(keys), hold)
                    presses += 1
            elif idle_key and time.time() - last_idle >= idle_every:
                if self.input_ready(strict=False):
                    press(idle_key)
                last_idle = time.time()
            self.sleep(every)

    def to_screen(self, hwnd, x, y):
        """Recipe coordinates (the screenshot the checkpoints are in) -> screen pixels."""
        start = qpc_ns()
        _, meta = grab(hwnd, self.max_width, self.source)
        if self.segment is not None:
            self.segment_spans.append((start, qpc_ns()))
        if self.fit:  # recipe coordinates -> the unfitted window screenshot
            fx, fy, fw, fh = self.fit
            x, y = (x - fx) * meta["size"][0] / fw, (y - fy) * meta["size"][1] / fh
        return shot_to_screen(x, y, meta)

    def click(self, x, y, button="left", double=False, strict=True):
        """Click at recipe coordinates."""
        hwnd = self.input_ready(strict)
        if not hwnd:
            return
        sx, sy = self.to_screen(hwnd, x, y)
        self.log_click_target(hwnd, sx, sy)
        click_at(sx, sy, button, double)

    def log_click_target(self, hwnd, sx, sy):
        """Log when the window under the click point (or the foreground) is not the game: a topmost window that is
        not click-through swallows the click (suspected cause of the Dead as Disco CONTINUE misses, 10-11)."""
        try:
            under = user32.GetAncestor(user32.WindowFromPoint(wt.POINT(int(sx), int(sy))), 2)  # GA_ROOT
            fg = user32.GetForegroundWindow()
            if under != hwnd or fg != hwnd:
                cls = ctypes.create_unicode_buffer(64)
                user32.GetClassNameW(under, cls, 64)
                self.log(f"  click at ({sx:.0f}, {sy:.0f}): window under point 0x{under or 0:x} [{cls.value}], "
                         f"foreground 0x{fg or 0:x}, game 0x{hwnd:x}")
        except Exception as e:  # diagnostics only
            self.log(f"  click target check failed: {e}")

    def move(self, x, y):
        """Move the mouse to recipe coordinates (hover: menus that highlight under the mouse)."""
        hwnd = self.input_ready()
        mouse_to(*self.to_screen(hwnd, x, y))

    def wait_for(self, names, timeout, press_key=None, every=3.0, poll=1.0, click=None, move=None):
        """Wait until one of the checkpoints shows; optionally press a key (or click a point, or hover one) every
        `every` s meanwhile (skipping movies, poking a scene until it reacts, hovering a button again that a dialog
        still fading in ignored): one of the three, step_problems refuses a step with more. A press only follows a
        check that failed."""
        names = [names] if isinstance(names, str) else list(names)
        label = "|".join(names)
        end, last_press, best = time.time() + timeout, time.time(), -2.0
        best_note = ""
        jiggle = 2
        while True:
            img, _ = self.grab()
            for name in names:
                cp = self.recipe["checkpoints"][name]
                score = self.score(name, img)
                if score > best:
                    best_note = self.match_note(name) and f" {name}{self.match_note(name)}"
                best = max(best, score)
                if score >= cp.get("threshold", 0.8):
                    self.reached(name, img, f" (score {score:.2f})")
                    return name
            if time.time() >= end:
                self.save_shot(f"FAILED-{label}", img)
                raise Failed("checkpoint", f"{label} not reached within {timeout} s (best score {best:.2f}){best_note}")
            if (press_key or click or move) and time.time() - last_press >= every:
                if click:
                    self.click(click[0], click[1], strict=False)
                elif move:
                    # a couple of pixels off each time, so the game sees the mouse move
                    jiggle = -jiggle
                    hwnd = self.input_ready(strict=False)
                    if hwnd:
                        mouse_to(*self.to_screen(hwnd, move[0] + jiggle, move[1]))
                elif self.input_ready(strict=False):
                    press(press_key)
                last_press = time.time()
            self.sleep(poll)

    def wait_gone(self, names, timeout, settle=3.0, poll=0.5):
        """Wait until none of the checkpoints has shown for `settle` seconds in a row (a loading screen going away;
        the settle time rides out frames where an animated screen briefly fails its match)."""
        names = [names] if isinstance(names, str) else list(names)
        label = "|".join(names)
        start = time.time()
        end, gone_since = start + timeout, None
        while True:
            img, _ = self.grab()
            if any(self.matches(n, img) for n in names):
                gone_since = None
            else:
                gone_since = gone_since or time.time()
                if time.time() - gone_since >= settle:
                    self.log(f"  {label} gone after {gone_since - start:.0f} s")
                    return
            if time.time() >= end:
                self.save_shot(f"FAILED-gone-{label}", img)
                raise Failed("checkpoint", f"{label} still showing after {timeout} s")
            self.sleep(poll)

    def do(self, step):
        if "note" in step and len(step) == 1:
            return
        if "if" in step:
            img, _ = self.grab()
            if not self.matches(step["if"], img):
                self.log(f"  skipped ({step['if']} not showing)")
                return
        label = self.measure_label(step)
        if label is None:
            self.do_step(step)
            return
        self.segment_begin(label)
        ok = False
        try:
            self.do_step(step)
            ok = True
        finally:
            self.segment_end(ok)

    def do_step(self, step):
        if "phase" in step:
            self.status["phases"].append({"name": step["phase"], "step": self.status["step"], "qpc_ns": qpc_ns()})
            self.write_status(phase=step["phase"], exit_expected=self.status["exit_expected"] or step["phase"] == "exit")
            self.log(f"phase {step['phase']}")
        elif "wait_for" in step:
            self.wait_for(step["wait_for"], step.get("timeout", 30), step.get("press"), step.get("every", 3.0),
                          click=step.get("click"), move=step.get("move"))
        elif "wait_gone" in step:
            self.wait_gone(step["wait_gone"], step.get("timeout", 60), step.get("for", 3.0))
        elif "seek" in step:
            self.seek(step["seek"], step.get("press", "down"), step.get("max", 8), step.get("gap", 1.2))
        elif "play_until" in step:
            self.play_until(step["play_until"], step.get("timeout", 300), step.get("keys", "").split(),
                            step.get("every", 0.35), step.get("hold", 80), step.get("while"),
                            step.get("idle_press"), step.get("idle_every", 3.0))
        elif "key" in step:
            self.input_ready()
            for i in range(step.get("times", 1)):
                press(step["key"], step.get("hold", 80))
                time.sleep(step.get("gap", 300) / 1000.0)
        elif "keys" in step and "play" not in step:
            self.input_ready()
            for n in step["keys"].split():
                press(n, step.get("hold", 80))
                time.sleep(step.get("gap", 350) / 1000.0)
        elif "click" in step:
            self.click(step["click"][0], step["click"][1], step.get("button", "left"), step.get("double", False))
        elif "move" in step:
            self.move(step["move"][0], step["move"][1])
        elif "wait" in step:
            self.sleep(step["wait"])
        elif "play" in step:
            keys, every = step.get("keys", "").split(), step.get("every", 0.4)
            end = time.time() + step["play"]
            while time.time() < end:
                if keys and self.input_ready(strict=False):
                    press(self.rng.choice(keys), step.get("hold", 80))
                self.sleep(every)
            self.segment_end(True)  # the screenshot after the play isn't part of it
            self.save_shot("play")
        elif "expect_exit" in step:
            start = time.time()
            end, next_log = start + step["expect_exit"], start + 2
            while time.time() < end:
                if not self.game_running():
                    raise GameQuit()
                if time.time() >= next_log:
                    exe = self.proc.lower() + ".exe"
                    pids = [pid for pid, name in processes() if name == exe]
                    self.log(f"  still running after {time.time() - start:.0f} s: pids {pids}, alive {[process_alive(p) for p in pids]}")
                    next_log += 2
                time.sleep(0.5)
            try:
                self.save_shot("still-running")
            except (Failed, GameExiting):
                pass  # usually the window is gone already
            raise Failed("exit_timeout", f"the game was still running {step['expect_exit']} s after quitting through the menu")
        elif "shot" in step:
            self.save_shot(step["shot"])
        elif "fail" in step:
            # with "if": a screen the route can't get past (locked content), named instead of timing out later
            img, _ = self.grab()
            self.save_shot("FAILED-fail", img)
            raise Failed("blocked", step["fail"])
        elif "dismiss_dialog" in step:
            self.dismiss_dialog(step["dismiss_dialog"], step.get("timeout", 30), step.get("optional", True))
        else:
            raise Failed("recipe", f"unknown step {step}")

    def dismiss_dialog(self, title, timeout, optional):
        """Press OK on the game's own message box whose title contains `title` (a player clicks it away): Stellar
        Blade's "The PlayStation(R) PC SDK Runtime cannot start" box stops its main thread until it is answered.
        Waits up to `timeout` s for it; when none comes, an optional step goes on, otherwise the run fails."""
        end = time.time() + timeout
        pressed = 0
        seen = set()
        while True:
            boxes = dialog_windows(self.proc, title)
            for hwnd in boxes:
                # WM_COMMAND BN_CLICKED from its OK button to the box: its own OK handling, no focus or mouse needed
                ok = dialog_ok_button(hwnd)
                cid, button = ok if ok else (1, 0)  # no button found: IDOK
                if hwnd not in seen:
                    # the message goes to the log: the same title also comes with other errors (a missing DLL)
                    self.log(f"  '{title}' box: \"{dialog_text(hwnd)}\"; pressing control {cid}")
                    seen.add(hwnd)
                user32.PostMessageW(wt.HWND(hwnd), 0x0111, wt.WPARAM(cid & 0xFFFF), wt.LPARAM(button))
                pressed += 1
            if boxes:
                self.sleep(1.0)
                if not dialog_windows(self.proc, title):
                    self.log(f"  dismissed {len(seen)} '{title}' box(es) ({pressed} press(es))")
                    return
            if time.time() >= end:
                if pressed == 0 and optional:
                    self.log(f"  no '{title}' box within {timeout} s")
                    return
                raise Failed("checkpoint", f"'{title}' box {'did not go away' if pressed else 'never showed'} within {timeout} s")
            self.sleep(0.5)

    # --- look on a miss (--look-on-miss): one screenshot, one corrective input from whoever drives the run, one
    # re-check. Only ever reached from a checkpoint failure, so a run without a miss is untouched.

    def look_allowed(self, step):
        """The inputs an answer may name: nothing, Esc, the arrows, the failing step's own input (its press key,
        "click" / "move" at its own point) and the recipe's "look_inputs" keys. Never Enter, Space or a free click
        unless the recipe lists the key itself: those can confirm a purchase or accept terms."""
        allowed = ["none"] + list(LOOK_BASE_KEYS)
        for k in ("press", "idle_press"):
            if isinstance(step.get(k), str) and step[k].strip():
                allowed.append(step[k].strip())
        if "seek" in step and "press" not in step:
            allowed.append("down")                 # seek's default key
        for k in ("click", "move"):
            if isinstance(step.get(k), (list, tuple)) and len(step[k]) == 2:
                allowed.append(k)
        allowed += [str(k).strip() for k in self.recipe.get("look_inputs", []) if str(k).strip()]
        return list(dict.fromkeys(allowed))

    def look_recheck(self, step, img):
        """One re-check of the failed step's screen: (passed, name)."""
        if "wait_for" in step:
            names = [step["wait_for"]] if isinstance(step["wait_for"], str) else list(step["wait_for"])
            for n in names:
                if self.matches(n, img):
                    return True, n
            return False, None
        if "wait_gone" in step:
            names = [step["wait_gone"]] if isinstance(step["wait_gone"], str) else list(step["wait_gone"])
            return not any(self.matches(n, img) for n in names), None
        name = step.get("seek") or step.get("play_until")
        return self.matches(name, img), name

    def close_stale_look(self):
        """At the start of a run with looks on: close a request that an earlier pilot, killed while it waited, left
        open in this folder, so nobody answers it. One whose pilot still runs is left alone."""
        path = os.path.join(self.look_dir, LOOK_REQUEST)
        req = read_json_quiet(path)
        if not req or req.get("state") != "open":
            return
        pid = str(req.get("id", "")).split("-")[1:2]
        if look_open(req) and pid and pid[0].isdigit() and int(pid[0]) in [p for p, name in processes()]:
            return
        req["state"], req["outcome"] = "closed", "pilot_died"
        try:
            write_json_atomic(path, req)
            self.log(f"  look: closed a request an earlier pilot left open (id {req.get('id')!r})")
        except OSError as e:
            self.log(f"  warning: could not close {path}: {e}")

    def look_on_miss(self, step, err):
        """True if the failed step's screen showed after one input named by the driving session; False = fail as
        before (look off, already used, not a checkpoint step, no / late / wrong answer, still not showing)."""
        if self.look_s <= 0 or self.looked or err.kind != "checkpoint" or \
                not any(k in step for k in CHECKPOINT_STEP_KEYS):
            return False
        self.looked = True
        os.makedirs(self.look_dir, exist_ok=True)
        req_path = os.path.join(self.look_dir, LOOK_REQUEST)
        ans_path = os.path.join(self.look_dir, LOOK_ANSWER)
        rid = f"{self.status['step']}-{os.getpid()}-{time.time_ns()}"
        allowed = self.look_allowed(step)
        request = {"id": rid, "state": "open", "step": self.status["step"], "desc": self.status["desc"],
                   "error": str(err), "shot": self.last_failed_shot, "allowed": allowed,
                   "points": {k: step[k] for k in ("click", "move") if k in allowed},
                   "answer": ans_path, "deadline": time.time() + self.look_s, "seconds": self.look_s,
                   "recipe": self.recipe_path, "max_width": self.max_width}
        record = {"step": self.status["step"], "id": rid, "shot": self.last_failed_shot, "input": None,
                  "outcome": "no_answer", "waited_s": None}
        self.status.setdefault("looks", []).append(record)
        write_json_atomic(req_path, request)
        self.write_status(look=request)
        self.log(f"  look: waiting up to {self.look_s:.0f} s for {ans_path} (allowed: {' '.join(allowed)})")
        start, answer, said_wrong = time.time(), None, False
        try:
            while time.time() < request["deadline"]:
                got = read_json_quiet(ans_path)
                if got is not None:
                    if got.get("id") == rid:
                        answer = got
                        break
                    if not said_wrong:
                        self.log(f"  look: ignoring {ans_path} (id {got.get('id')!r} is not {rid!r})")
                        said_wrong = True
                self.sleep(0.5)
            record["waited_s"] = round(time.time() - start, 1)
            if answer is None:
                self.log(f"  look: no answer within {self.look_s:.0f} s")
                return False
            inp = str(answer.get("input", "")).strip()
            record["input"] = inp
            if inp not in allowed:
                record["outcome"] = "refused"
                self.log(f"  look: answer {inp!r} is not one of the allowed inputs; failing as before")
                return False
            self.log(f"  look: answer {inp!r} after {record['waited_s']:.1f} s"
                     + (f" ({answer['why']})" if isinstance(answer.get("why"), str) else ""))
            if inp == "click":
                self.click(step["click"][0], step["click"][1], strict=False)
            elif inp == "move":
                self.move(step["move"][0], step["move"][1])
            elif inp != "none" and self.input_ready(strict=False):
                press(inp)
            self.sleep(LOOK_SETTLE_S)
            img, _ = self.grab()
            ok, name = self.look_recheck(step, img)
            record["outcome"] = "recovered" if ok else "still_missing"
            if ok and name:
                self.reached(name, img, " after the look")
            elif ok:
                self.log("  look: the screen is gone now")
            else:
                self.save_shot("FAILED-after-look", img)
                self.log("  look: still not showing after the input")
            return ok
        finally:
            request["state"] = "closed"
            request["outcome"] = record["outcome"]
            try:
                write_json_atomic(req_path, request)
            except OSError as e:
                self.log(f"  warning: could not close {req_path}: {e}")
            self.status.pop("look", None)
            self.write_status()

    def run(self, first=1, last=None):
        steps = self.recipe["steps"]
        last = len(steps) if last is None else min(last, len(steps))
        try:
            # only the steps that run need their vars (run --steps during discovery)
            unfilled = set().union(*self.unfilled_vars[max(first, 1) - 1:last])
            if unfilled:
                names = ", ".join("${" + n + "}" for n in sorted(unfilled))
                self.var_problems.append(f"the steps use {names}, which have no default and no --var")
            problems = self.var_problems + recipe_problems(self.recipe) + step_problems(steps, first, last)
            if problems:
                raise Failed("recipe", "; ".join(problems))
            if self.look_s > 0:
                self.close_stale_look()
            if self.variables:
                self.log(f"vars: {json.dumps(self.variables, ensure_ascii=False)}")
            end = time.time() + self.recipe.get("window_timeout", 180)
            while not find_window(self.proc):
                if time.time() > end:
                    raise Failed("no_window", "the game window never appeared")
                time.sleep(1)
            for i, step in enumerate(steps, 1):
                if i < first or i > last:
                    continue
                desc = json.dumps(step, ensure_ascii=False)
                self.write_status(step=i, desc=desc)
                self.log(f"[{i}/{len(steps)}] {desc}")
                # the random gameplay keys of each step start from the same seed in every run (one seed for the
                # whole recipe would drift: play_until draws as many keys as the game's timing allows)
                self.rng = random.Random(f"{os.path.basename(self.recipe_path)}:{i}")
                if any(k in step for k in CHECKPOINT_STEP_KEYS + ("if",)):
                    self.update_ui_shift()
                try:
                    try:
                        self.do(step)
                    except Failed as e:
                        if not self.look_on_miss(step, e):
                            raise
                except GameExiting:
                    # the rest of the quit path needs no input any more: wait for the process like expect_exit
                    exits = [s for s in steps if "expect_exit" in s]
                    self.log("  the window is gone, waiting for the process to end")
                    self.do(exits[-1] if exits else {"expect_exit": 60})
            self.write_status(state="done")
            self.log("recipe finished")
        except GameQuit:
            self.write_status(state="done")
            self.log("the game quit")
        except Failed as e:
            self.write_status(state="failed", error=str(e), error_kind=e.kind)
            self.log(f"FAILED ({e.kind}): {e}")
        except (Exception, SystemExit) as e:  # noqa: BLE001 - report anything to the harness
            self.write_status(state="failed", error=str(e) or repr(e), error_kind="exception")
            self.log(f"FAILED (exception): {e!r}")
        return self.status["state"] == "done"

def write_dump(proc, out):
    """Thread stacks + module list of the process with this exe name. A launcher stub can share the game's name
    (Hogwarts: HogwartsLegacy.exe starts Phoenix\\Binaries\\Win64\\HogwartsLegacy.exe), so the one with the most
    threads is taken."""
    import msvcrt
    exe = proc.lower() + ".exe"
    threads = process_threads()
    pids = sorted((pid for pid, name in processes() if name == exe), key=lambda p: -threads.get(p, 0))
    if not pids:
        return {"error": f"no process {exe}"}
    h = kernel32.OpenProcess(0x0400 | 0x0010 | 0x0040, False, pids[0])  # QUERY_INFORMATION, VM_READ, DUP_HANDLE
    if not h:
        return {"error": f"OpenProcess failed ({ctypes.get_last_error()})"}
    try:
        dbghelp = ctypes.WinDLL("dbghelp", use_last_error=True)
        with open(out, "wb") as f:
            # MiniDumpNormal | WithUnloadedModules | WithThreadInfo | WithIndirectlyReferencedMemory (objects the
            # stacks point at, e.g. the one a stuck worker waits on)
            ok = dbghelp.MiniDumpWriteDump(h, pids[0], msvcrt.get_osfhandle(f.fileno()), 0x20 | 0x1000 | 0x40, None, None, None)
            err = ctypes.get_last_error()
        if not ok:
            os.remove(out)
            return {"error": f"MiniDumpWriteDump failed ({err})"}
        return {"pid": pids[0], "dump": os.path.abspath(out)}
    finally:
        kernel32.CloseHandle(h)


def checkpoint_cmd(args):
    from PIL import Image
    path = os.path.abspath(args.recipe)
    recipe = load_recipe(path) if os.path.exists(path) else {"process": args.process,
                                                             "source": args.source or "window",
                                                             "max_width": 1280, "checkpoints": {}, "steps": []}
    recipe.setdefault("checkpoints", {})
    if args.action == "save":
        if len(args.region) != 4:
            raise SystemExit("save needs x y w h")
        src = args.src
        if not src:
            with open(os.path.join(STATE_DIR, "last_shot.json")) as f:
                last = json.load(f)
            src = last["path"]
            if not os.path.exists(path) and not args.source:
                recipe["source"] = last.get("source", "window")
        img = Image.open(src).convert("RGB")
        x, y, w, h = args.region
        images = checkpoint_dir(path, recipe)
        os.makedirs(images, exist_ok=True)
        image = f"{args.name}.png"
        img.crop((x, y, x + w, y + h)).save(os.path.join(images, image))
        recipe["checkpoints"][args.name] = {"image": image, "region": [x, y, w, h], "threshold": args.threshold}
        if args.mode != "shape":
            recipe["checkpoints"][args.name]["mode"] = args.mode
        save_recipe(path, recipe)
        score = checkpoint_score(path, recipe, args.name, img)
        print(json.dumps({"saved": args.name, "from": src, "self_score": round(score, 3)}))
    else:
        if args.src:
            img = Image.open(args.src).convert("RGB")
        else:
            if is_locked():
                print(json.dumps({"error": "locked"}))
                sys.exit(3)
            hwnd = find_window(args.process)
            if not hwnd:
                print(json.dumps({"error": f"no window for process {args.process}"}))
                sys.exit(2)
            img, _ = recipe_grab(hwnd, recipe, args.source)
        names = list(recipe["checkpoints"]) if args.name == "all" else [args.name]
        print(json.dumps({n: round(checkpoint_score(path, recipe, n, img, args.ui_shift), 3) for n in names}))


def look_cmd(args):
    """The driving session's side of --look-on-miss. wait: block until the pilot asks (prints the request, exit 0),
    the pilot ends (--status no longer "running", exit 1) or --timeout (exit 2): run it in the background, it only
    wakes the session on a miss. answer: write the answer for the open request (exit 1 if the input isn't allowed)."""
    req_path = os.path.join(args.dir, LOOK_REQUEST)
    if args.action == "wait":
        end = time.time() + args.timeout if args.timeout > 0 else None
        while True:
            req = read_json_quiet(req_path)
            if look_open(req) and (not args.after or req.get("id") != args.after):
                print(json.dumps(req, ensure_ascii=False, indent=2))
                sys.exit(0)
            if args.status:
                st = read_json_quiet(args.status)
                if st and st.get("state") not in (None, "running"):
                    print(json.dumps({"pilot": st.get("state"), "error": st.get("error")}, ensure_ascii=False))
                    sys.exit(1)
            if end and time.time() >= end:
                print(json.dumps({"timeout": args.timeout}))
                sys.exit(2)
            time.sleep(0.5)
    req = read_json_quiet(req_path)
    if not look_open(req):
        print(json.dumps({"error": f"no open request in {req_path}"}))
        sys.exit(1)
    if args.input not in req.get("allowed", []):
        print(json.dumps({"error": f"{args.input!r} is not allowed", "allowed": req.get("allowed", [])}))
        sys.exit(1)
    answer = {"id": req["id"], "input": args.input}
    if args.why:
        answer["why"] = args.why
    write_json_atomic(req.get("answer") or os.path.join(args.dir, LOOK_ANSWER), answer)
    print(json.dumps(answer, ensure_ascii=False))


def matrix_cmd(args):
    """Score every checkpoint against every screenshot: each screen should match only its own checkpoint."""
    import glob
    from PIL import Image
    path = os.path.abspath(args.recipe)
    recipe = load_recipe(path)
    shots = sorted({f for pattern in args.shots for f in glob.glob(pattern)})
    bad = 0
    for shot_path in shots:
        img = Image.open(shot_path).convert("RGB")
        hits, near = [], []
        for name, cp in recipe["checkpoints"].items():
            score = checkpoint_score(path, recipe, name, img, args.ui_shift)
            if score >= cp.get("threshold", 0.8):
                hits.append(f"{name}={score:.2f}")
            elif score >= cp.get("threshold", 0.8) - 0.15:
                near.append(f"{name}={score:.2f}")
        bad += len(hits) > 1
        print(f"{os.path.basename(shot_path):40} {' '.join(hits):40} {('near: ' + ' '.join(near)) if near else ''}")
    print(f"{len(shots)} screenshots, {bad} matched more than one checkpoint (fine when one checks a state of another,"
          " e.g. main_menu + pvc_selected; not fine for two different screens)")

# ---------------------------------------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("process")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("focus")
    sub.add_parser("status")
    s = sub.add_parser("shot"); s.add_argument("--out", default=os.path.join(STATE_DIR, "shot.png")); s.add_argument("--max-width", type=int, default=1280)
    s.add_argument("--source", choices=["window", "mopic", "mopic-sbs"], default="window",
                   help="mopic: capture the Mopic display (what the viewer sees); mopic-sbs: its left eye while monado-service runs with MOPIC_MODE=sbs")
    s = sub.add_parser("key"); s.add_argument("name"); s.add_argument("--times", type=int, default=1); s.add_argument("--hold", type=int, default=80); s.add_argument("--gap", type=int, default=250)
    s = sub.add_parser("keys"); s.add_argument("names"); s.add_argument("--hold", type=int, default=80); s.add_argument("--gap", type=int, default=350)
    s = sub.add_parser("click"); s.add_argument("x", type=float); s.add_argument("y", type=float); s.add_argument("--button", default="left"); s.add_argument("--double", action="store_true")
    s = sub.add_parser("move"); s.add_argument("x", type=float); s.add_argument("y", type=float)
    s = sub.add_parser("type"); s.add_argument("text")
    s = sub.add_parser("dump", help="minidump (thread stacks) of the process, e.g. one stuck while exiting"); s.add_argument("out")
    s = sub.add_parser("run", help="replay a recipe"); s.add_argument("recipe"); s.add_argument("--out", default=os.path.join(STATE_DIR, "run"))
    s.add_argument("--status", default="", help="JSON status file for the harness")
    s.add_argument("--steps", default="", help="only these steps, e.g. 9-12 or 9- (1-based, as in pilot.log)")
    s.add_argument("--source", choices=["window", "mopic", "mopic-sbs"], default=None,
                   help="override the recipe's capture source (window: the game without UEVR; mopic-sbs: a mopic recipe while monado-service runs with MOPIC_MODE=sbs)")
    s.add_argument("--var", action="append", default=[], metavar="NAME=VALUE", help="value for ${NAME} in the recipe's steps (repeatable)")
    s.add_argument("--dry-run", action="store_true", help="print the steps after --var substitution and exit (no game needed)")
    s.add_argument("--ui-shift", type=int, default=None, metavar="PX",
                   help="search checkpoints without their own margin PX further sideways (0 = never; default: the recipe's ui_shift, else 40 while the runtime service has Mopic XR's convergence guard on)")
    s.add_argument("--look-on-miss", type=float, default=0.0, metavar="S",
                   help="on a checkpoint miss wait up to S s for look-answer.json naming one input, then re-check once (default 0: off)")
    s.add_argument("--look-dir", default="", help="folder of look-request.json / look-answer.json (default: --out)")
    s = sub.add_parser("matrix", help="score all checkpoints against screenshots (each screen should match one)")
    s.add_argument("recipe"); s.add_argument("shots", nargs="+", help="screenshot files or globs")
    s.add_argument("--ui-shift", type=int, default=0, metavar="PX", help="as run --ui-shift (default 0)")
    s = sub.add_parser("look", help="the driving session's side of run --look-on-miss")
    s.add_argument("action", choices=["wait", "answer"]); s.add_argument("dir", help="the pilot's --look-dir (its --out by default)")
    s.add_argument("input", nargs="?", default="", help="answer: one of the request's allowed inputs")
    s.add_argument("--timeout", type=float, default=0.0, help="wait: give up after S s (0: never)")
    s.add_argument("--status", default="", help="wait: the pilot's status file; stop when the pilot is no longer running")
    s.add_argument("--after", default="", help="wait: ignore the open request with this id (already answered)")
    s.add_argument("--why", default="", help="answer: a short reason, logged by the pilot")
    s = sub.add_parser("checkpoint", help="save a checkpoint from a screenshot region / test one against the screen")
    s.add_argument("action", choices=["save", "test"]); s.add_argument("recipe"); s.add_argument("name")
    s.add_argument("region", nargs="*", type=int, help="save: x y w h in screenshot pixels")
    s.add_argument("--from", dest="src", default="", help="screenshot to crop/test (default: save uses the last shot, test grabs the screen)")
    s.add_argument("--threshold", type=float, default=0.8)
    s.add_argument("--mode", choices=["shape", "highlight"], default="shape", help="highlight: a menu cursor, decided by the bar's colour")
    s.add_argument("--source", choices=["window", "mopic", "mopic-sbs"], default=None,
                   help="test: capture source (window: the game without UEVR; mopic-sbs: monado-service in MOPIC_MODE=sbs); save: the source of a new recipe")
    s.add_argument("--ui-shift", type=int, default=0, metavar="PX", help="test: as run --ui-shift (default 0)")
    args = ap.parse_args()

    if args.cmd == "matrix":
        matrix_cmd(args)
        return
    if args.cmd == "look":
        look_cmd(args)
        return
    if args.cmd == "dump":
        result = write_dump(args.process, args.out)
        print(json.dumps(result))
        sys.exit(1 if "error" in result else 0)
    if args.cmd == "run":
        # step descriptions and vars can hold text the console code page lacks (Chinese save names on cp949)
        if hasattr(sys.stdout, "reconfigure"):
            sys.stdout.reconfigure(errors="backslashreplace")
        variables = parse_vars(args.var)
        if args.dry_run:
            steps, resolved, problems, unfilled = recipe_steps_with_vars(load_recipe(args.recipe), variables)
            print(f"vars: {json.dumps(resolved, ensure_ascii=False)}")
            for i, step in enumerate(steps, 1):
                print(f"[{i}/{len(steps)}] {json.dumps(step, ensure_ascii=False)}")
            missing = sorted(set().union(*unfilled))
            if missing:
                problems.append(f"the steps use {', '.join('${' + n + '}' for n in missing)}, which have no default and no --var")
            problems += step_problems(steps)
            if problems:
                print(json.dumps({"error": "vars", "problems": problems, "missing": missing}, ensure_ascii=False))
                sys.exit(1)
            return
        first, last = 1, None
        if args.steps:
            a, _, b = args.steps.partition("-")
            first = int(a) if a else 1
            last = int(b) if b else (None if _ else first)
        pilot = Pilot(args.process, args.recipe, args.out, args.status, args.source, variables, args.ui_shift,
                      args.look_on_miss, args.look_dir or None)
        try:
            ok = pilot.run(first, last)
        except BaseException:  # noqa: BLE001 - the harness runs us hidden, keep the reason in pilot.log
            import traceback
            pilot.log("pilot crashed:\n" + traceback.format_exc())
            raise
        sys.exit(0 if ok else 1)
    if args.cmd == "checkpoint":
        checkpoint_cmd(args)
        return

    if is_locked():
        print(json.dumps({"error": "locked", "detail": "Windows is showing the lock screen"}))
        sys.exit(3)

    hwnd = find_window(args.process)
    if args.cmd == "status":
        print(json.dumps({"locked": False, "window": bool(hwnd), "rect": list(window_rect(hwnd)) if hwnd else None,
                          "foreground": bool(hwnd) and user32.GetForegroundWindow() == hwnd}))
        return
    if not hwnd:
        print(json.dumps({"error": f"no window for process {args.process}"}))
        sys.exit(2)

    if args.cmd == "shot":
        print(json.dumps(shot(hwnd, args.out, args.max_width, args.source)))
        return

    focused = focus(hwnd)
    if args.cmd == "focus":
        print(json.dumps({"focused": focused}))
    elif args.cmd == "key":
        for i in range(args.times):
            press(args.name, args.hold)
            if i + 1 < args.times:
                time.sleep(args.gap / 1000.0)
        print(json.dumps({"focused": focused, "key": args.name, "times": args.times}))
    elif args.cmd == "keys":
        names = args.names.split()
        for n in names:
            press(n, args.hold)
            time.sleep(args.gap / 1000.0)
        print(json.dumps({"focused": focused, "keys": names}))
    elif args.cmd in ("click", "move"):
        x, y = shot_to_screen(args.x, args.y)
        if args.cmd == "click":
            click_at(x, y, args.button, args.double)
        else:
            mouse_to(x, y)
        print(json.dumps({"focused": focused, "screen": [x, y]}))
    elif args.cmd == "type":
        for ch in args.text.lower():
            press("space" if ch == " " else ch, 40)
            time.sleep(0.05)
        print(json.dumps({"focused": focused, "typed": args.text}))


if __name__ == "__main__":
    main()
