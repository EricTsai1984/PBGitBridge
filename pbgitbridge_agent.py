# -*- coding: utf-8 -*-
"""64-bit out-of-process git agent for PBGitBridge (portable edition).

When PB9 (32-bit) runs inside a restricted job/session, MSYS2 git.exe (64-bit)
launched from PB9 fails immediately with exit code 5 and empty stderr. This
agent runs as a standalone 64-bit process and serves git commands over the
named pipe used by the bridge.

Wire protocol (identical to the C agent):
  request:  b"PB9GIT01" + DWORD cmd_len + cmd_len UTF-8 bytes
  response: b"PB9RSP01" + DWORD exit_code
            + DWORD out_len + out_len UTF-8 bytes
            + DWORD err_len + err_len UTF-8 bytes

All paths are relative to this script's directory; git is auto-detected.
"""
import ctypes
import os
import struct
import subprocess
import sys
import threading
import time
from ctypes import wintypes

TOOL_DIR = os.path.dirname(os.path.abspath(__file__))
PIPE_NAME = r"\\.\pipe\pbgitbridge_agent_v1"
MUTEX_NAME = r"Local\PB9GitAgentSingletonPy"
INI_PATH = os.path.join(TOOL_DIR, "bridge.ini")
LOG_PATH = os.path.join(os.environ.get("TEMP", TOOL_DIR), "pbgitbridge_agent_py.log")
MAX_CMD = 65536
TIMEOUT = 180

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
sh32 = ctypes.WinDLL("shell32", use_last_error=True)

k32.CreateNamedPipeW.restype = wintypes.HANDLE
k32.CreateNamedPipeW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                                 wintypes.DWORD, wintypes.LPVOID]
k32.ConnectNamedPipe.restype = wintypes.BOOL
k32.ConnectNamedPipe.argtypes = [wintypes.HANDLE, wintypes.LPVOID]
k32.DisconnectNamedPipe.restype = wintypes.BOOL
k32.DisconnectNamedPipe.argtypes = [wintypes.HANDLE]
k32.CloseHandle.restype = wintypes.BOOL
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.ReadFile.restype = wintypes.BOOL
k32.ReadFile.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
                         ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
k32.WriteFile.restype = wintypes.BOOL
k32.WriteFile.argtypes = [wintypes.HANDLE, wintypes.LPVOID, wintypes.DWORD,
                          ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
k32.FlushFileBuffers.restype = wintypes.BOOL
k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
k32.CreateMutexW.restype = wintypes.HANDLE
k32.CreateMutexW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR]
sh32.CommandLineToArgvW.restype = ctypes.POINTER(wintypes.LPWSTR)
sh32.CommandLineToArgvW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]

PIPE_ACCESS_DUPLEX = 0x00000003
PIPE_TYPE_BYTE = 0x00000000
PIPE_READMODE_BYTE = 0x00000000
PIPE_WAIT = 0x00000000
PIPE_UNLIMITED_INSTANCES = 255
ERROR_PIPE_CONNECTED = 232
ERROR_ALREADY_EXISTS = 183

# Idle auto-exit: after this many seconds without any git request the agent
# quits by itself, so it never stays resident on machines using the bridge.
# The DLL restarts it on demand at the next git command. 0 = disabled.
# Configurable via bridge.ini: AgentIdleExitSec=<seconds>
DEFAULT_IDLE_EXIT_SEC = 600
_last_activity = time.time()


def log(msg):
    try:
        with open(LOG_PATH, "a", encoding="utf-8") as f:
            f.write(time.strftime("[%H:%M:%S] ") + msg + "\r\n")
    except Exception:
        pass


def read_exact(h, n):
    buf = bytearray()
    got = wintypes.DWORD()
    while len(buf) < n:
        chunk = ctypes.create_string_buffer(n - len(buf))
        if not k32.ReadFile(h, chunk, n - len(buf), ctypes.byref(got), None) or got.value == 0:
            return None
        buf.extend(chunk.raw[:got.value])
    return bytes(buf)


def write_all(h, data):
    got = wintypes.DWORD()
    view = memoryview(data)
    while len(view):
        chunk = ctypes.create_string_buffer(bytes(view[:65536]))
        n = len(view[:65536])
        if not k32.WriteFile(h, chunk, n, ctypes.byref(got), None) or got.value == 0:
            return False
        view = view[got.value:]
    return True


def read_ini_value(key):
    """Read a key= value from bridge.ini, tolerating GBK/UTF-8."""
    try:
        raw = open(INI_PATH, "rb").read()
    except Exception:
        return ""
    for enc in ("utf-8-sig", "gbk", "latin-1"):
        try:
            text = raw.decode(enc)
            break
        except UnicodeDecodeError:
            continue
    else:
        return ""
    prefix = key.lower() + "="
    for line in text.splitlines():
        s = line.strip()
        if s.lower().startswith(prefix):
            return s[len(prefix):].strip().strip('"')
    return ""


def _git_from_root(root):
    """Return (git_core_exe, git_root) if a usable MSYS2 git exists under root."""
    core = os.path.join(root, "mingw64", "libexec", "git-core", "git.exe")
    if os.path.isfile(core):
        return core, root
    core2 = os.path.join(root, "usr", "libexec", "git-core", "git.exe")
    if os.path.isfile(core2):
        return core2, root
    return None, None


def detect_git():
    """Locate git.exe from bridge.ini, env override, PATH, or common roots."""
    override = os.environ.get("PB9GIT_GIT_EXE") or read_ini_value("GitExe")
    if override:
        p = override.strip().strip('"')
        if os.path.isfile(p):
            root = os.path.dirname(p)
            for _ in range(5):
                exe, rt = _git_from_root(root)
                if exe:
                    return exe, rt
                parent = os.path.dirname(root)
                if parent == root:
                    break
                root = parent
            return p, os.path.dirname(os.path.dirname(os.path.dirname(p)))
        log("GitExe override not found: %s" % p)

    # Derive install root from git.exe on PATH (e.g. C:\Program Files\Git\cmd\git.exe)
    for d in os.environ.get("PATH", "").split(";"):
        d = d.strip().strip('"').rstrip('\\/')
        if not d:
            continue
        cand = os.path.join(d, "git.exe")
        if os.path.isfile(cand):
            parent = os.path.dirname(d)
            for root in (os.path.dirname(parent), parent, d):
                exe, rt = _git_from_root(root)
                if exe:
                    return exe, rt
            return cand, parent

    for root in (r"C:\Program Files\Git", r"C:\Program Files (x86)\Git",
                 r"E:\Git", r"D:\Git", r"C:\Git", r"F:\Git"):
        exe, rt = _git_from_root(root)
        if exe:
            return exe, rt
    return None, None


GIT_EXE, GIT_ROOT = detect_git()


def clean_env():
    temp = os.environ.get("TEMP", os.path.join(os.environ.get("USERPROFILE", TOOL_DIR), "AppData", "Local", "Temp"))
    home = os.environ.get("USERPROFILE", TOOL_DIR)
    git_path = ""
    if GIT_ROOT:
        git_path = ";".join(os.path.join(GIT_ROOT, sub) for sub in
                            ("bin", "mingw64\\bin", "cmd", "usr\\bin") if
                            os.path.isdir(os.path.join(GIT_ROOT, sub)))
    return {
        "PATH": r"C:\Windows\system32;C:\Windows;C:\Windows\system32\wbem" +
                (";" + git_path if git_path else ""),
        "SystemRoot": r"C:\Windows",
        "WINDIR": r"C:\Windows",
        "COMSPEC": r"C:\Windows\system32\cmd.exe",
        "PATHEXT": ".COM;.EXE;.BAT;.CMD",
        "TEMP": temp,
        "TMP": temp,
        "HOME": home,
        "USERPROFILE": home,
        "GIT_TERMINAL_PROMPT": "0",
        "LC_ALL": "C",
    }


def split_cmd(cmd_u8):
    """Parse Windows-style command line using the same rules as CreateProcessW."""
    line = "git " + cmd_u8.decode("utf-8", "replace")
    argc = ctypes.c_int()
    argv = sh32.CommandLineToArgvW(line, ctypes.byref(argc))
    if not argv:
        return None
    args = [argv[i] for i in range(1, argc.value)]
    k32.LocalFree.argtypes = [wintypes.HANDLE]
    k32.LocalFree(ctypes.cast(argv, wintypes.HANDLE))
    return args


def run_git(cmd_u8):
    if not GIT_EXE:
        return 1, b"", b"git executable not found; set GitExe in bridge.ini"
    args = split_cmd(cmd_u8)
    if not args:
        return 1, b"", b"bad command line"
    env = clean_env()
    try:
        p = subprocess.run([GIT_EXE] + args, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=env, timeout=TIMEOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, b"", b"timeout"
    except Exception as e:
        return -1, b"", str(e).encode("utf-8", "replace")


def handle_client(h):
    global _last_activity
    _last_activity = time.time()
    try:
        magic = read_exact(h, 8)
        if magic != b"PB9GIT01":
            log("bad magic")
            return
        raw = read_exact(h, 4)
        if not raw:
            return
        cmd_len = struct.unpack("<I", raw)[0]
        if cmd_len == 0 or cmd_len > MAX_CMD:
            log("bad cmd_len=%d" % cmd_len)
            return
        cmd_u8 = read_exact(h, cmd_len)
        if cmd_u8 is None:
            return
        rc, out, err = run_git(cmd_u8)
        _last_activity = time.time()
        log("rc=%d out=%d err=%d cmd=%s" % (rc, len(out), len(err),
                                            cmd_u8[:160].decode("utf-8", "replace")))
        if err:
            log("stderr: " + err[:500].decode("utf-8", "replace"))
        resp = (b"PB9RSP01" + struct.pack("<I", rc & 0xFFFFFFFF) +
                struct.pack("<I", len(out)) + out +
                struct.pack("<I", len(err)) + err)
        write_all(h, resp)
        k32.FlushFileBuffers(h)
        # Give the client time to read the response before disconnecting;
        # DisconnectNamedPipe discards any unread data still in the pipe.
        time.sleep(0.25)
    except Exception as e:
        log("exception: " + repr(e))
    finally:
        k32.DisconnectNamedPipe(h)
        k32.CloseHandle(h)


def idle_exit_sec():
    try:
        v = int(read_ini_value("AgentIdleExitSec") or "")
        if v >= 0:
            return v
    except Exception:
        pass
    return DEFAULT_IDLE_EXIT_SEC


def watchdog():
    while True:
        time.sleep(30)
        limit = idle_exit_sec()
        if limit and time.time() - _last_activity > limit:
            log("idle %ds >= %ds limit, exiting (DLL will restart on demand)"
                % (int(time.time() - _last_activity), limit))
            os._exit(0)


def main():
    mutex = k32.CreateMutexW(None, False, MUTEX_NAME)
    if ctypes.get_last_error() == ERROR_ALREADY_EXISTS:
        k32.CloseHandle(mutex)
        return 0
    log("=== pbgitbridge_agent_py started PID=%d bits=%d git=%s idle_exit=%ds ===" %
        (os.getpid(), struct.calcsize("P") * 8, GIT_EXE, idle_exit_sec()))
    threading.Thread(target=watchdog, daemon=True).start()
    while True:
        h = k32.CreateNamedPipeW(PIPE_NAME, PIPE_ACCESS_DUPLEX,
                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                 PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, None)
        if h == wintypes.HANDLE(-1).value or not h:
            log("CreateNamedPipe failed %d" % ctypes.get_last_error())
            time.sleep(1)
            continue
        if k32.ConnectNamedPipe(h, None) or ctypes.get_last_error() == ERROR_PIPE_CONNECTED:
            t = threading.Thread(target=handle_client, args=(h,), daemon=True)
            t.start()
        else:
            k32.CloseHandle(h)
    return 0


if __name__ == "__main__":
    sys.exit(main())
