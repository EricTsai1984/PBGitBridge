# -*- coding: utf-8 -*-
r"""PB9GitBridge Add Source / Check In 实测脚本.

用法:
  python probe_add_checkin.py simulate            # 全自动模拟，不 commit / 不 push
  python probe_add_checkin.py simulate --ws-copy  # 同上，但预先把新对象放进 ws_objects
  python probe_add_checkin.py checkin --push-ok   # 真实 SccCheckin（会 commit + push！）
  python probe_add_checkin.py pb9                 # 人工在 PB9 里操作，自动抓日志与提交差异

说明:
  simulate 会在 E:\pb9src 下造一个临时对象 z_probe_add.srf 和一份改过的 samplelib.pbg
  （追加一行对象归属），然后以 PB9 的调用方式执行 SccAdd，检查桥接是否把 .pbg
  一并 git add。脚本结束会自动清理所有临时文件与暂存区改动，不触碰远端。
"""
import ctypes
import os
import re
import shutil
import stat
import subprocess
import sys


def ensure_writable(path):
    if os.path.exists(path):
        os.chmod(path, stat.S_IWRITE | stat.S_IREAD)

GIT = r"E:\Git\mingw64\libexec\git-core\git.exe"
REPO = r"E:\MYREPO\myproject"
WS = os.path.join(REPO, "src", "PB9", "sample", "示例业务系统", "demoapp", "ws_objects")
FLAT = r"E:\pb9src"
HARNESS = r"C:\Users\username\WorkBuddy\2026-12-24-15-09-19\pb9git\test_add_checkin.exe"
LOG = os.path.join(os.environ.get("TEMP", r"C:\Users\username\AppData\Local\Temp"), "pb9git.log")
PROBE = "z_probe_add.srf"
PBG = "samplelib.pbg"
LIB = "samplelib.pbl"
SAMPLE = "f_open_usr_win.srf"


def git(*args):
    p = subprocess.run([GIT, "-C", REPO] + list(args), capture_output=True)
    return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def log_offset():
    return os.path.getsize(LOG) if os.path.exists(LOG) else 0


def log_delta(off):
    if not os.path.exists(LOG):
        return ""
    with open(LOG, "rb") as f:
        f.seek(off)
        return f.read().decode("utf-8", "replace").replace("\x00", "")


def show_log(off, title="=== 桥接日志增量 ==="):
    text = log_delta(off)
    print(title)
    if text.strip():
        for line in text.splitlines():
            if re.search(r"SccAdd|SccCheckin|synced PB9|synced|git add|commit|push|failed|staged", line, re.I):
                print(" ", line)
    else:
        print("  (无新增日志)")


def make_probe_files(with_ws_copy=False):
    src_flat = os.path.join(FLAT, PROBE)
    src_sample = os.path.join(FLAT, SAMPLE)
    if not os.path.exists(src_sample):
        src_sample = os.path.join(WS, SAMPLE)
    ensure_writable(src_flat)
    shutil.copyfile(src_sample, src_flat)

    pbg_git = os.path.join(WS, PBG)
    pbg_flat = os.path.join(FLAT, PBG)
    ensure_writable(pbg_flat)
    data = open(pbg_git, "rb").read().decode("utf-8", "replace")
    entry = '"%s" "%s";\r\n' % (PROBE, LIB)
    if entry.strip() not in data:
        marker = "@end;"
        idx = data.find(marker, data.find("@begin Objects"))
        if idx < 0:
            raise RuntimeError("PBG 中找不到 @begin Objects / @end;")
        data = data[:idx] + entry + data[idx:]
    open(pbg_flat, "wb").write(data.encode("utf-8"))

    if with_ws_copy:
        shutil.copyfile(src_flat, os.path.join(WS, PROBE))
    print("已生成临时文件: %s, %s (ws_copy=%s)" % (src_flat, pbg_flat, with_ws_copy))


def cleanup():
    rel_probe = os.path.relpath(os.path.join(WS, PROBE), REPO).replace("\\", "/")
    rel_pbg = os.path.relpath(os.path.join(WS, PBG), REPO).replace("\\", "/")
    git("reset", "-q", "HEAD", "--", rel_probe, rel_pbg)
    for p in (os.path.join(FLAT, PROBE), os.path.join(FLAT, PBG), os.path.join(WS, PROBE)):
        ensure_writable(p)
        if os.path.exists(p):
            os.remove(p)
    git("checkout", "HEAD", "--", rel_pbg)
    print("已清理临时文件与暂存区改动")


def run_harness(args):
    p = subprocess.run([HARNESS] + args, cwd=os.path.dirname(HARNESS), capture_output=True)
    out = (p.stdout + p.stderr).decode("utf-8", "replace")
    print("=== 自检程序输出 ===")
    print(out.strip())
    return p.returncode


def simulate(with_ws_copy=False, do_checkin=False, dll=None):
    if not os.path.exists(HARNESS):
        print("缺少自检程序: %s" % HARNESS)
        return 1
    off = log_offset()
    print("=== 模拟 PB9 Add Source%s ===" % (" + Check In" if do_checkin else ""))
    make_probe_files(with_ws_copy)

    prefix = ["--dll", dll] if dll else []
    if do_checkin:
        rc = run_harness(prefix + ["checkin", "PB9GitBridge probe add/checkin",
                                   "e:\\pb9src\\" + PROBE, "e:\\pb9src\\" + PBG])
    else:
        rc = run_harness(prefix + ["add", "e:\\pb9src\\" + PROBE, "e:\\pb9src\\" + PBG])
    show_log(off)

    _, staged, _ = git("diff", "--cached", "--name-only")
    print("=== 暂存区文件 ===")
    print(staged.strip() or "(空)")
    has_pbg = PBG.lower() in staged.lower()
    has_probe = PROBE.lower() in staged.lower()
    print("结论: 新对象=%s, .pbg=%s" % ("已暂存" if has_probe else "未暂存", "已暂存" if has_pbg else "未暂存"))

    if not do_checkin:
        cleanup()
    else:
        print("注意: 本次为真实 Check In，已产生 commit 并 push；如需撤销请手动处理。")
    return rc


def pb9_mode():
    off = log_offset()
    _, head_before, _ = git("rev-parse", "--short", "HEAD")
    print("=== PB9 真实操作实测 ===")
    print("起始 HEAD = %s" % head_before.strip())
    print("请按以下步骤在 PB9 中操作：")
    print("  1. 在 Library Painter 中打开 samplelib.pbl，新建一个临时对象（如 Function f_bridge_probe）并保存；")
    print("  2. 右键该对象 → Add Source；")
    print("  3. 右键该对象 → Check In（填写注释）；")
    print("  4. 回到本窗口按 Enter 继续分析。")
    try:
        input()
    except EOFError:
        pass
    show_log(off)
    _, head_after, _ = git("rev-parse", "--short", "HEAD")
    print("=== 提交变化 ===")
    print("HEAD: %s -> %s" % (head_before.strip(), head_after.strip()))
    if head_before.strip() != head_after.strip():
        _, stat, _ = git("show", "--stat", "--oneline", "HEAD")
        print(stat.strip())
        print("结论: .pbg 是否随本次提交 = %s" % ("是" if PBG.lower() in stat.lower() else "否"))
    else:
        print("(HEAD 未变化，Check In 可能未产生提交)")


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "simulate"
    dll = None
    if "--dll" in sys.argv:
        i = sys.argv.index("--dll")
        if i + 1 < len(sys.argv):
            dll = sys.argv[i + 1]
    if mode == "simulate":
        return simulate("--ws-copy" in sys.argv, dll=dll)
    if mode == "checkin":
        if "--push-ok" not in sys.argv:
            print("警告: checkin 模式会真实 commit + push 到远端，请显式加 --push-ok 确认。")
            return 2
        return simulate(with_ws_copy=True, do_checkin=True, dll=dll)
    if mode == "pb9":
        return pb9_mode()
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
