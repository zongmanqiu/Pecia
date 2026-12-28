#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""发版前 Gitee 单源 GUI 自动更新实测（0.0.1 临时版本 → 真网下载 → 自动重启）。

用法（在项目根或任意目录）：
    python tools/build/check_update_gui.py

必须在推送源码与上传 zip 之前运行：此时线上清单仍指向上一已发布版本，
本实测验的是更新功能本身，而不是本版新包的可达性。所有产物只落 temp/update-smoke/，
绝不改 main/ 工作树、绝不覆盖 build/ 正式产物。
"""
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

MAIN = Path(__file__).resolve().parents[2]
ROOT = MAIN.parent
BUILD = ROOT / "build"
SMOKE = ROOT / "temp" / "update-smoke"
SRC = SMOKE / "src"
SBUILD = SMOKE / "build"
RUN = SMOKE / "gitee"
CACHE_MANIFEST = "https://gitee.com/qiuzongman/pecia/raw/main/docs/update.json"
UPDATE_OK_VERSION = None

try:
    import pyautogui
    import win32api
    import win32con
    import win32gui
    import win32process
except ImportError as exc:
    sys.exit("缺少 GUI 自动化依赖（pyautogui / pywin32）：%s" % exc)

pyautogui.FAILSAFE = False
ctypes.windll.shcore.SetProcessDpiAwareness(2)
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")


def fail(step, message):
    try:
        pyautogui.screenshot().save(str(SMOKE / ("fail_" + step + ".png")))
    except Exception:
        pass
    sys.exit("[FAIL] %s: %s\n现场保留在 %s" % (step, message, SMOKE))


def run(cmd, cwd=None, timeout=900):
    proc = subprocess.run(cmd, cwd=str(cwd) if cwd else None,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace",
                          timeout=timeout)
    if proc.returncode != 0:
        raise RuntimeError("命令失败 (%d): %s\n%s" % (proc.returncode, cmd, proc.stdout[-4000:]))
    return proc.stdout


def file_version(path):
    base = str(path)
    try:
        trans = win32api.GetFileVersionInfo(base, "\\VarFileInfo\\Translation")
        for lang, cp in trans:
            for key in ("FileVersion", "ProductVersion"):
                val = win32api.GetFileVersionInfo(
                    base, "\\StringFileInfo\\%04x%04x\\%s" % (lang, cp, key))
                if val:
                    return val
    except Exception:
        pass
    return ""


def cmake_version(text):
    m = re.search(r"project\(Pecia\s+VERSION\s+([0-9]+(?:\.[0-9]+)*)", text)
    return m.group(1) if m else None


def enum_windows(pid):
    res = []
    def cb(hwnd, _):
        _, wpid = win32process.GetWindowThreadProcessId(hwnd)
        if wpid == pid and win32gui.IsWindowVisible(hwnd):
            res.append((hwnd, win32gui.GetWindowText(hwnd),
                        win32gui.GetClassName(hwnd), win32gui.GetWindowRect(hwnd)))
    win32gui.EnumWindows(cb, None)
    return res


def bring_top(hwnd):
    win32gui.ShowWindow(hwnd, win32con.SW_RESTORE)
    u = ctypes.windll.user32
    k = ctypes.windll.kernel32
    # Only our own isolated copy is made TOPMOST; it dies with the process.
    win32gui.SetWindowPos(hwnd, win32con.HWND_TOPMOST, 0, 0, 0, 0,
                          win32con.SWP_NOMOVE | win32con.SWP_NOSIZE | win32con.SWP_SHOWWINDOW)
    fg = win32gui.GetForegroundWindow()
    cur = k.GetCurrentThreadId()
    fgt = win32process.GetWindowThreadProcessId(fg)[0]
    tgt = win32process.GetWindowThreadProcessId(hwnd)[0]
    u.AttachThreadInput(cur, fgt, True)
    u.AttachThreadInput(cur, tgt, True)
    try:
        u.BringWindowToTop(hwnd)
        u.SetForegroundWindow(hwnd)
    except Exception:
        pass
    u.AttachThreadInput(cur, fgt, False)
    u.AttachThreadInput(cur, tgt, False)
    time.sleep(0.4)


def post_click(hwnd, rx, ry):
    # Deliver real Win32 mouse messages directly to the FLTK widget window:
    # SendInput physical clicks can be swallowed by an active desktop session's
    # foreground lock, whereas FLTK consumes these messages identically.
    if not win32gui.IsWindow(hwnd):
        raise RuntimeError("stale window handle before post_click")
    lp = (ry << 16) | (rx & 0xffff)
    u = ctypes.windll.user32
    u.PostMessageW(hwnd, win32con.WM_MOUSEMOVE, 0, lp)
    time.sleep(0.05)
    u.PostMessageW(hwnd, win32con.WM_LBUTTONDOWN, win32con.MK_LBUTTON, lp)
    time.sleep(0.08)
    u.PostMessageW(hwnd, win32con.WM_LBUTTONUP, 0, lp)


def click_rel(hwnd, rx, ry, step):
    bring_top(hwnd)
    post_click(hwnd, rx, ry)


def wait_for(predicate, timeout, interval=0.4):
    end = time.time() + timeout
    while time.time() < end:
        val = predicate()
        if val:
            return val
        time.sleep(interval)
    return None


def main_window(pid):
    return next((w for w in enum_windows(pid)
                 if w[2] == "FLTK" and "Pecia" in w[1]), None)


def smoke_pecia_pids():
    out = subprocess.run(
        ["powershell", "-NoProfile", "-Command",
         "Get-CimInstance Win32_Process -Filter \"Name='Pecia.exe'\" | "
         "ForEach-Object { \"$($_.ProcessId)`t$($_.ExecutablePath)\" }"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        text=True, encoding="utf-8", errors="replace").stdout
    prefix = str(RUN).lower() + "\\"
    pids = []
    for line in out.splitlines():
        parts = line.split("\t", 1)
        if len(parts) == 2 and parts[1].strip().lower().startswith(prefix):
            try:
                pids.append(int(parts[0].strip()))
            except ValueError:
                pass
    return pids


def update_dialog(pid):
    return next((w for w in enum_windows(pid)
                 if w[2] == "FLTK" and w[1] != ""
                 and "Pecia" not in w[1]
                 and 540 <= w[3][2] - w[3][0] <= 580
                 and 380 <= w[3][3] - w[3][1] <= 460), None)


def preserve_previous_smoke():
    if not SMOKE.exists():
        return
    stamp = time.strftime("%Y%m%d-%H%M%S")
    prev = ROOT / "temp" / ("update-smoke-prev-" + stamp)
    if prev.exists():
        prev = ROOT / "temp" / ("update-smoke-prev-%s-%d" % (stamp, os.getpid()))
    SMOKE.rename(prev)
    print("旧现场已保留在 %s" % prev)


def prepare_isolated_001(original_version):
    preserve_previous_smoke()
    SMOKE.mkdir(parents=True)
    shutil.copytree(MAIN, SRC, ignore=shutil.ignore_patterns(
        ".git", "__pycache__", "*.pyc", ".superpowers", "Testing"))

    # CMakeLists resolves ../.thirdparty and ../build relative to CMAKE_SOURCE_DIR;
    # a junction keeps the isolated build on the same prebuilt libraries.
    thirdparty_link = SMOKE / ".thirdparty"
    run(["cmd", "/c", "mklink", "/J", str(thirdparty_link), str(ROOT / ".thirdparty")])

    cm = SRC / "CMakeLists.txt"
    text = cm.read_text(encoding="utf-8")
    new_text, n = re.subn(r"(project\(Pecia\s+VERSION\s+)[0-9]+(?:\.[0-9]+)*",
                          r"\g<1>0.0.1", text, count=1)
    if n != 1:
        fail("prepare", "隔离副本 CMakeLists.txt 未能改写成 0.0.1")
    cm.write_text(new_text, encoding="utf-8", newline="\n")

    common = MAIN / "tools" / "build" / "_common.bat"
    build_bat = SMOKE / "build_001.bat"
    build_bat.write_text(
        "@echo off\r\n"
        "call \"%s\"\r\n"
        "if errorlevel 1 exit /b 1\r\n"
        "cmake -S \"%s\" -B \"%s\" -G \"NMake Makefiles\" -DCMAKE_BUILD_TYPE=Release\r\n"
        "if errorlevel 1 exit /b 1\r\n"
        "cmake --build \"%s\" --target Pecia\r\n"
        % (common, SRC, SBUILD, SBUILD), encoding="utf-8", newline="\r\n")
    run(["cmd", "/c", str(build_bat)], timeout=900)

    exe = SBUILD / "Pecia.exe"
    if not exe.is_file():
        fail("prepare", "0.0.1 隔离构建未产出 Pecia.exe")
    ver = file_version(exe)
    if ver != "0.0.1":
        fail("prepare", "隔离 exe 版本为 %r，期望 0.0.1" % ver)
    print("[1/5] 0.0.1 隔离构建成功：%s (版本 %s，原版 %s)" % (exe, ver, original_version))

    RUN.mkdir()
    shutil.copy2(exe, RUN / "Pecia.exe")
    for name in ("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
        src = BUILD / name
        if src.is_file():
            shutil.copy2(src, RUN / name)
    for name in ("lang", "theme", "script", "docs", "licenses"):
        src = BUILD / name
        if src.is_dir():
            shutil.copytree(src, RUN / name)
    for name in ("LICENSE", "THIRD-PARTY-NOTICES.md"):
        src = BUILD / name
        if src.is_file():
            shutil.copy2(src, RUN / name)
    (RUN / "settings.ini").write_text(
        "[Settings]\nupdate_source=0\n"
        "update_url_gitee=https://gitee.com/qiuzongman/pecia/raw/main/docs/update.json\n"
        "update_url_github=\n", encoding="utf-8", newline="\r\n")
    cache = RUN / "update.cache.json"
    if cache.exists():
        cache.unlink()
    return exe


def fetch_online_version():
    with urllib.request.urlopen(CACHE_MANIFEST, timeout=25) as resp:
        body = resp.read().decode("utf-8")
    m = json.loads(body)
    ver = m.get("version", "")
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+)*", ver):
        fail("manifest", "线上清单版本不合法：%r" % ver)
    print("[2/5] Gitee 线上清单版本：%s，url_gitee=%s" % (ver, m.get("url_gitee")))
    return ver, m.get("url_gitee", "")


def drive_gui_update(online_version):
    exe = RUN / "Pecia.exe"
    p = subprocess.Popen([str(exe)], cwd=str(RUN))
    old_pid = p.pid
    try:
        win = wait_for(lambda: main_window(old_pid), 20)
        if not win:
            fail("launch", "0.0.1 副本主窗口未出现，窗口=%r" % enum_windows(old_pid))
        bring_top(win[0])
        click_rel(win[0], 310, 38, "help_menu")
        popup = wait_for(lambda: next((w for w in enum_windows(old_pid)
                                       if w[2] == "FLTK" and w[1] == ""
                                       and 0 < w[3][2] - w[3][0] < 200
                                       and 0 < w[3][3] - w[3][1] < 200), None), 5)
        if not popup:
            fail("help_menu", "帮助菜单未弹出")
        post_click(popup[0], 35, 11)
        dlg = wait_for(lambda: update_dialog(old_pid), 12)
        if not dlg:
            fail("update_dialog", "检查更新对话框未出现，窗口=%r" % enum_windows(old_pid))
        bring_top(dlg[0])

        click_rel(dlg[0], 247, 99, "check_button")
        cache = RUN / "update.cache.json"
        def checked():
            if not cache.is_file():
                return None
            try:
                obj = json.loads(cache.read_text(encoding="utf-8"))
            except Exception:
                return None
            return obj.get("version") if obj.get("version") == online_version else None
        got = wait_for(checked, 45)
        if not got:
            fail("check", "联网检查未取得线上版本 %s（update.cache.json=%r）"
                 % (online_version, cache.read_text(encoding="utf-8", errors="replace")
                    if cache.is_file() else "不存在"))
        print("[3/5] GUI 联网检查成功：缓存清单版本=%s" % got)

        click_rel(dlg[0], 451, 403, "update_button")
        bat = RUN / "pecia_update.bat"
        zipfile = RUN / ("Pecia_x64_%s.zip" % online_version)
        def download_started():
            return bat.is_file() or zipfile.is_file() or (RUN / "pecia_update_tmp").exists()
        if not wait_for(download_started, 150, 1.0):
            fail("download", "点更新后未观察到下载/解压产物，窗口=%r" % enum_windows(old_pid))
        print("[4/5] GUI 更新已触发下载/解压")

        if not wait_for(lambda: not any(
                win32process.GetWindowThreadProcessId(w[0])[1] == old_pid
                for w in enum_windows(old_pid)), 180, 1.0):
            fail("restart", "旧进程 %d 未退出（更新脚本未接管）" % old_pid)

        new_pids = wait_for(lambda: next((p for p in smoke_pecia_pids()
                                          if p != old_pid), None), 90, 1.0)
        if not new_pids:
            fail("restart", "未观察到更新脚本重启隔离目录中的 Pecia.exe")
        new_ver = file_version(RUN / "Pecia.exe")
        if new_ver != online_version:
            fail("version", "重启后 exe 版本为 %r，期望线上版本 %r" % (new_ver, online_version))
        print("[5/5] 自动重启成功：新 PID=%s，exe 版本=%s（原测试版 0.0.1）"
              % (new_pids, new_ver))
    finally:
        for pid in {old_pid} | set(smoke_pecia_pids()):
            subprocess.run(["taskkill", "/PID", str(pid), "/F"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    cm = MAIN / "CMakeLists.txt"
    original_version = cmake_version(cm.read_text(encoding="utf-8"))
    before = run(["git", "-C", str(MAIN), "status", "--porcelain"]).strip()
    online_version, url = fetch_online_version()
    if online_version == "0.0.1" or not url.startswith("https://"):
        fail("manifest", "线上清单版本/地址异常：%s / %s" % (online_version, url))
    prepare_isolated_001(original_version)
    drive_gui_update(online_version)

    after = run(["git", "-C", str(MAIN), "status", "--porcelain"]).strip()
    if after != before or cmake_version(cm.read_text(encoding="utf-8")) != original_version:
        fail("cleanup", "main/ 工作树或版本号发生变化，请人工核对")
    shutil.rmtree(SMOKE)
    print("PASS: Gitee 单源 GUI 自动更新（0.0.1 → %s）全链路通过，工作树无残留" % online_version)


if __name__ == "__main__":
    main()
