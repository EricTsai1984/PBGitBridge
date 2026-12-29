# -*- coding: utf-8 -*-
"""Green (non-admin) installer / uninstaller for PBGitBridge.

Run via install.bat / uninstall.bat. Everything is relative to this file's
folder; only HKCU and the current user's Startup folder are touched.
"""
import os
import subprocess
import sys
import winreg

TOOL = os.path.dirname(os.path.abspath(__file__))
INI = os.path.join(TOOL, "bridge.ini")
DLL = os.path.join(TOOL, "PBGitBridge.dll")
AGENT_PY = os.path.join(TOOL, "pbgitbridge_agent.py")
PYW = os.path.join(TOOL, "python64", "pythonw.exe")
STARTUP = os.path.join(os.environ.get("APPDATA", ""), "Microsoft", "Windows",
                       "Start Menu", "Programs", "Startup")
LNK = os.path.join(STARTUP, "PBGitAgent.lnk")
SYSROOT = os.environ.get("SystemRoot", r"C:\Windows")
PS_EXE = os.path.join(SYSROOT, "System32", "WindowsPowerShell", "v1.0", "powershell.exe")
if not os.path.isfile(PS_EXE):
    PS_EXE = os.path.join(SYSROOT, "System32", "powershell.exe")
PROV_NAME = "PB Git Bridge"
PROV_KEY = r"Software\PBGitBridge\PB Git Bridge"

# HKLM entity key path is DERIVED from PROV_KEY, never hand-written:
# a 32-bit process reading HKLM\Software\X is redirected by WOW64 to
# HKLM\SOFTWARE\WOW6432Node\X (the literal "Software" prefix of the
# logical path is REPLACED by "SOFTWARE\WOW6432Node", not nested under it).
# Wrong: HKLM\SOFTWARE\WOW6432Node\Software\PBGitBridge\... (invisible to
# 32-bit PB -> "Unable to Read Registry Value" -> SCC init failed, 12-29).
LM_ENTITY = "SOFTWARE\\WOW6432Node\\" + PROV_KEY[len("Software\\"):]


def _reg_write_hklm():
    """HKLM 32-bit dual registration.

    PB9 reads the provider LIST from HKLM (WOW6432Node). Registering the
    name there WITHOUT the entity key creates a dangling pointer that
    crashes PB9 (silent exit) whenever a workspace with SCC config opens
    its target Properties dialog. Both entries must be written together,
    or neither.
    """
    lm_list = (r"SOFTWARE\WOW6432Node\SourceCodeControlProvider"
               r"\InstalledSCCProviders")
    lm_entity = LM_ENTITY
    with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, lm_entity,
                            0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, "SCCServerName", 0, winreg.REG_SZ, PROV_NAME)
        winreg.SetValueEx(k, "SCCServerPath", 0, winreg.REG_SZ, DLL)
    with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, lm_list,
                            0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, PROV_NAME, 0, winreg.REG_SZ, lm_entity)


def _reg_remove_hklm():
    lm_list = (r"SOFTWARE\WOW6432Node\SourceCodeControlProvider"
               r"\InstalledSCCProviders")
    lm_entity = LM_ENTITY
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, lm_list,
                            0, winreg.KEY_SET_VALUE) as k:
            winreg.DeleteValue(k, PROV_NAME)
    except OSError:
        pass
    try:
        winreg.DeleteKey(winreg.HKEY_LOCAL_MACHINE, lm_entity)
    except OSError:
        pass


def reg_write():
    # Per-user registration (portable baseline, no admin needed).
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER,
                            r"Software\SourceCodeControlProvider\InstalledSCCProviders",
                            0, winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, PROV_NAME, 0, winreg.REG_SZ, PROV_KEY)
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, PROV_KEY, 0,
                            winreg.KEY_SET_VALUE) as k:
        winreg.SetValueEx(k, "SCCServerName", 0, winreg.REG_SZ, PROV_NAME)
        winreg.SetValueEx(k, "SCCServerPath", 0, winreg.REG_SZ, DLL)
    # HKLM dual registration (PB9 reads the list from HKLM). Requires admin;
    # if unavailable, warn instead of leaving a dangling name entry.
    try:
        _reg_write_hklm()
        print("  HKLM dual registration OK")
    except PermissionError:
        print("  [WARN] HKLM registration needs admin. Run as administrator")
        print("         or execute manually (BOTH, never the name alone):")
        print('  reg add "HKLM\\%s" '
              '/v SCCServerName /t REG_SZ /d "%s" /f' % (LM_ENTITY, PROV_NAME))
        print('  reg add "HKLM\\%s" '
              '/v SCCServerPath /t REG_SZ /d "%s" /f' % (LM_ENTITY, DLL))
        print('  reg add "HKLM\\SOFTWARE\\WOW6432Node\\SourceCodeControlProvider\\InstalledSCCProviders" '
              '/v "%s" /t REG_SZ /d "Software\\PBGitBridge\\PB Git Bridge" /f' % PROV_NAME)


def reg_remove():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER,
                            r"Software\SourceCodeControlProvider\InstalledSCCProviders",
                            0, winreg.KEY_SET_VALUE) as k:
            winreg.DeleteValue(k, PROV_NAME)
    except OSError:
        pass
    try:
        winreg.DeleteKey(winreg.HKEY_CURRENT_USER, PROV_KEY)
    except OSError:
        pass
    _reg_remove_hklm()


def shortcut_create():
    os.makedirs(STARTUP, exist_ok=True)
    ps = (
        "$s=(New-Object -ComObject WScript.Shell).CreateShortcut('%s');"
        "$s.TargetPath='%s';"
        "$s.Arguments='\"%s\"';"
        "$s.WorkingDirectory='%s';"
        "$s.WindowStyle=7;"
        "$s.Description='PBGitBridge git agent';"
        "$s.Save()"
    ) % (LNK.replace("'", "''"), PYW.replace("'", "''"),
         AGENT_PY.replace("'", "''"), TOOL.replace("'", "''"))
    subprocess.run([PS_EXE, "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-Command", ps], check=False,
                   creationflags=subprocess.CREATE_NO_WINDOW)


def read_ini():
    raw = open(INI, "rb").read()
    for enc in ("utf-8-sig", "gbk", "latin-1"):
        try:
            return raw.decode(enc), enc
        except UnicodeDecodeError:
            continue
    return "", "utf-8"


def update_ini():
    if not os.path.isfile(INI):
        print("  [WARN] bridge.ini not found; create one before using PB9")
        return
    text, enc = read_ini()
    replacements = {
        "excludefile": os.path.join(TOOL, "import_exclude.txt"),
        "syncexe": os.path.join(TOOL, "PBGitSync.exe"),
        "statefile": os.path.join(TOOL, "import_state.txt"),
        "importer": os.path.join(TOOL, "pbgit_import.exe"),
        "gitexe": "",  # comment out: agent auto-detects Git installation
    }
    lines = text.splitlines()
    out = []
    seen = set()
    for line in lines:
        s = line.strip()
        if s and not s.startswith(";") and "=" in s:
            key, val = s.split("=", 1)
            kl = key.strip().lower()
            if kl in replacements:
                seen.add(kl)
                if replacements[kl]:
                    out.append("%s=%s" % (key.strip(), replacements[kl]))
                else:
                    # Comment out hard-coded GitExe so the agent auto-detects
                    out.append(";GitExe=  ; auto-detected by pbgitbridge_agent.py")
                continue
        out.append(line)
    for k, v in replacements.items():
        if k not in seen and v:
            out.append("%s=%s" % (k, v))
    with open(INI, "w", encoding=enc if enc != "utf-8-sig" else "utf-8") as f:
        f.write("\n".join(out) + "\n")


def agent_start():
    flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NO_WINDOW
    subprocess.Popen([PYW, AGENT_PY], cwd=TOOL, stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     creationflags=flags)
    print("  agent started (exits immediately if already running)")


def shortcut_wanted():
    """Startup shortcut is opt-in: the DLL lazy-starts the agent on demand,
    and the agent exits itself after the idle timeout (AgentIdleExitSec)."""
    try:
        raw = open(INI_PATH, "rb").read()
    except Exception:
        return False
    for enc in ("utf-8-sig", "gbk", "latin-1"):
        try:
            text = raw.decode(enc)
            break
        except UnicodeDecodeError:
            continue
    else:
        return False
    for line in text.splitlines():
        s = line.strip()
        if s.lower().startswith("agentstartuplnk="):
            return s[16:].strip().strip('"') in ("1", "true", "yes", "on")
    return False


def install():
    missing = [p for p in (DLL, AGENT_PY, PYW) if not os.path.isfile(p)]
    if missing:
        print("[ERROR] Missing files: " + ", ".join(missing))
        return 1
    print("[1/4] Registering per-user MSSCCI provider ...")
    reg_write()
    print("[2/4] Startup shortcut ...")
    if shortcut_wanted():
        shortcut_create()
        print("  created (AgentStartupLnk=1)")
    else:
        print("  skipped: agent starts on demand from the DLL; set AgentStartupLnk=1")
        print("  in bridge.ini if you prefer a Startup shortcut")
    print("[3/4] Updating bridge.ini tool paths ...")
    update_ini()
    print("[4/4] Starting 64-bit git agent ...")
    agent_start()
    print("\nOK. Restart PB9, then select 'PB Git Bridge' in Source Control.")
    print("If your PB workspace path contains Chinese characters, create a")
    print("junction (no admin needed), e.g. mklink /J E:\\pb9src \"<workspace>\"")
    return 0


def uninstall():
    print("[1/3] Removing Startup shortcut ...")
    if os.path.isfile(LNK):
        os.remove(LNK)
    print("[2/3] Removing per-user MSSCCI registration ...")
    reg_remove()
    print("[3/3] Stopping git agent ...")
    ps = ("Get-CimInstance Win32_Process -Filter \"Name='pythonw.exe'\" | "
          "Where-Object { $_.CommandLine -like '*pbgitbridge_agent.py*' } | "
          "ForEach-Object { Stop-Process -Id $_.ProcessId -Force }")
    subprocess.run([PS_EXE, "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-Command", ps], capture_output=True,
                   creationflags=subprocess.CREATE_NO_WINDOW)
    print("OK. Close PB9 before moving/removing this folder.")
    return 0


if __name__ == "__main__":
    sys.exit(install() if len(sys.argv) < 2 or sys.argv[1].lower() == "install"
             else uninstall())
