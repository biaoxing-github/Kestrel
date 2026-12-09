"""剪贴板故障夹具：用独立窗口持锁，按标准输入显式释放，不读取或改写内容。"""
import ctypes
from ctypes import wintypes
import sys

user = ctypes.WinDLL("user32", use_last_error=True)
user.CreateWindowExW.argtypes = [
    wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
    ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
]
user.CreateWindowExW.restype = wintypes.HWND
user.OpenClipboard.argtypes = [wintypes.HWND]
window = user.CreateWindowExW(0, "STATIC", "Kestrel clipboard fixture", 0, 0, 0, 0, 0, None, None, None, None)
if not window:
    raise ctypes.WinError(ctypes.get_last_error())
locked = False
try:
    for command in sys.stdin:
        if command.strip() == "lock":
            locked = bool(user.OpenClipboard(window))
            print("locked" if locked else f"failed:{ctypes.get_last_error()}", flush=True)
        else:
            closed = user.CloseClipboard()
            locked = False
            print("released" if closed else "failed", flush=True)
finally:
    if locked:
        user.CloseClipboard()
    user.DestroyWindow.argtypes = [wintypes.HWND]
    user.DestroyWindow(window)
