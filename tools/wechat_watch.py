#!/usr/bin/env python3
"""电脑端微信新消息监听 → 小智提醒（UDP 4210 wechat 指令）。

检测原理（WeChat 4.x 的本地库是加密的，不能直读）：
  * 空载实测 70 秒 message/*.db 零写入；收到/发出消息时 message_*.db 及其 -wal
    会立刻写入（size 或 mtime 变化）。
  * session/session.db 一直在写（心跳），不参与判断；fts 索引变化与主库同步，也不单独算。
  * 一次消息 = 立即写 -wal，约 10 秒后一次 checkpoint（主库 .db 与 -wal 同时变）。
    因此只有「仅 -wal 变化」才算新消息，带主库变化的一律视为 checkpoint 忽略；
    再以「最后一次 -wal 写入后静默 QUIET_SEC 秒」合并抖动。

防误报：
  * 前台窗口属于 Weixin.exe（用户正在微信里打字/看消息）时跳过本次提醒。
  * 设备端还会按 10 秒窗口区分首次（提示音+点头+滚动图标）与连续消息（只重播图标）。

用法：
  python tools/wechat_watch.py            # 常驻监听（Ctrl+C 退出）
  python tools/wechat_watch.py --once     # 只跑一轮（调试/自检）
  python tools/wechat_watch.py --debug    # 打印每次写入事件
"""

import argparse
import ctypes
import ctypes.wintypes as wt
import csv
import glob
import io
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import notify_xiaozhi as nx  # noqa: E402

# WeChat 4.x 本地数据目录（账号目录可按需用环境变量覆盖）
DEFAULT_DB_DIR = r"C:\Users\Administrator\Documents\xwechat_files\wxid_9b3fjd8ctbvm51_67b1\db_storage"
DB_DIR = os.environ.get("WECHAT_DB_DIR", DEFAULT_DB_DIR)
MSG_DIR = os.path.join(DB_DIR, "message")

POLL_SEC = 0.25
# 最后一次写入后再静默这么久才认为一条消息结束
QUIET_SEC = 2.0
# 同一事件最多等这么久就强制上报（连续刷屏消息时不至于一直不报）
MAX_HOLD_SEC = 4.0

user32 = ctypes.windll.user32
EnumProc = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)

# 单实例互斥锁句柄：必须保存在模块级，否则函数返回后句柄被回收、锁失效
_instance_mutex = None


def acquire_single_instance():
    """同用户会话只允许一个监听实例（开机自启 + 手动启动不会重复提醒）。

    返回 True=拿到锁；False=已有实例在跑；None=创建互斥体失败（不阻塞运行）。
    """
    try:
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.CreateMutexW.restype = wt.HANDLE
        k32.CreateMutexW.argtypes = [ctypes.c_void_p, wt.BOOL, wt.LPCWSTR]
        h = k32.CreateMutexW(None, False, "Local\\XiaozhiWeChatWatch")
        if not h:
            return None
        if ctypes.get_last_error() == 183:  # ERROR_ALREADY_EXISTS
            return False
        return h
    except Exception:
        return None


def log(msg):
    nx.log(f"[wechat-watch] {msg}")


# 电脑版微信的进程名（4.x 为 Weixin.exe，旧版为 WeChat.exe）
WEIXIN_EXE_NAMES = {"weixin.exe", "wechat.exe"}

_k32 = ctypes.WinDLL("kernel32", use_last_error=True)
_k32.OpenProcess.restype = wt.HANDLE
_k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
_k32.QueryFullProcessImageNameW.restype = wt.BOOL
_k32.QueryFullProcessImageNameW.argtypes = [wt.HANDLE, wt.DWORD, wt.LPWSTR, ctypes.POINTER(wt.DWORD)]
_k32.CloseHandle.argtypes = [wt.HANDLE]


def proc_basename(pid):
    """取指定 PID 的可执行文件名（小写）。用 Win32 API 而不是 tasklist：
    pythonw 无控制台运行时 subprocess 继承的标准句柄无效，会抛 WinError 6 导致取不到进程列表。"""
    h = _k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(512)
        size = wt.DWORD(512)
        if _k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            return os.path.basename(buf.value).lower()
        return ""
    finally:
        _k32.CloseHandle(h)


def weixin_pids():
    """枚举所有 Weixin.exe / WeChat.exe 的 PID（tasklist 兜底）。"""
    try:
        out = subprocess.check_output(
            ["tasklist", "/FI", "IMAGENAME eq Weixin.exe", "/FO", "CSV", "/NH"],
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            creationflags=0x08000000,  # CREATE_NO_WINDOW
        ).decode("gbk", "replace")
    except Exception:
        return set()
    return {int(r[1]) for r in csv.reader(io.StringIO(out)) if len(r) >= 2 and r[1].isdigit()}


def foreground_info():
    """返回 (是否微信在前台, 可读描述)。描述用于日志排查。"""
    hwnd = user32.GetForegroundWindow()
    if not hwnd:
        return False, "foreground=<none>"
    pid = wt.DWORD()
    user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
    cls = ctypes.create_unicode_buffer(128)
    user32.GetClassNameW(hwnd, cls, 128)
    n = user32.GetWindowTextLengthW(hwnd)
    title = ctypes.create_unicode_buffer(n + 2)
    user32.GetWindowTextW(hwnd, title, n + 2)
    exe = proc_basename(pid.value)
    if exe:
        in_wx = exe in WEIXIN_EXE_NAMES
    else:
        # 拿不到进程名时退回 PID 列表比对
        in_wx = pid.value in weixin_pids()
    desc = f"foreground=pid:{pid.value} exe={exe or '?'} cls={cls.value} title={title.value!r}"
    return in_wx, desc


def weixin_in_foreground():
    """当前前台窗口是否属于微信（用户正在用电脑版微信）。"""
    return foreground_info()[0]


def snap():
    """采集 message_*.db 与其 -wal 的 (size, mtime_ms)。"""
    out = {}
    for pat in ("message_*.db", "message_*.db-wal"):
        for f in glob.glob(os.path.join(MSG_DIR, pat)):
            name = os.path.basename(f)
            if name.startswith("message_fts") or name.startswith("message_resource"):
                continue
            try:
                st = os.stat(f)
                out[name] = (st.st_size, int(st.st_mtime * 1000))
            except OSError:
                pass
    return out


def handle_event(reason):
    """上报一次微信新消息，返回设备应答/None。"""
    alert_id, payload, replies, sent = nx.do_wechat(wait=2.0)
    reply = None
    for ip, r in replies:
        if r.get("cmd") == "wechat":
            reply = (ip, r)
            break
    log(f"notify id={alert_id[:8]} reason={reason} sent={len(sent)} reply={reply[1] if reply else None}")
    return alert_id, reply


def run_once(debug=False):
    prev = snap()
    deadline = time.time() + 60
    while time.time() < deadline:
        time.sleep(POLL_SEC)
        cur = snap()
        changed = [k for k in cur if prev.get(k) != cur[k]] + [k for k in prev if k not in cur]
        if changed:
            if debug:
                print("change:", changed, flush=True)
            return changed
        prev = cur
    return None


def main():
    ap = argparse.ArgumentParser(description="电脑端微信新消息 → 小智提醒")
    ap.add_argument("--once", action="store_true", help="只等一轮写入事件后退出（调试用）")
    ap.add_argument("--debug", action="store_true", help="打印每次文件写入变化")
    args = ap.parse_args()

    global _instance_mutex
    _instance_mutex = acquire_single_instance()
    if _instance_mutex is False:
        log("another instance already running; exit")
        if not args.once:
            print("微信新消息监听已在运行，本次启动跳过")
        return 0

    if not os.path.isdir(MSG_DIR):
        log(f"message dir not found: {MSG_DIR} (WeChat not installed or wrong account dir)")
        print(f"未找到微信消息库目录: {MSG_DIR}")
        return 2

    if args.once:
        changed = run_once(args.debug)
        print("changed files:", changed)
        return 0 if changed else 1

    log(f"watch start db_dir={DB_DIR} poll={POLL_SEC}s quiet={QUIET_SEC}s")
    print(f"微信新消息监听已启动（{MSG_DIR}），Ctrl+C 退出")
    prev = snap()
    pending = False       # 是否已观测到写入但尚未上报
    self_sent = False     # 本轮事件里写入发生的那一刻，前台是否属于微信
    first_change = 0.0    # 本轮事件第一次写入的时刻
    last_change = 0.0     # 本轮事件最近一次写入的时刻
    last_report = 0.0

    try:
        while True:
            time.sleep(POLL_SEC)
            cur = snap()
            changed = [k for k in set(cur) | set(prev) if prev.get(k) != cur.get(k)]
            now = time.time()
            if changed:
                # 实测：1 条消息 = 立即写 -wal（仅 wal 的 mtime 变） + 约 10 秒后一次的
                # checkpoint（主库 message_N.db 与 -wal 同时变）。只有 wal 单独变化才算新消息，
                # 带主库变化的是落盘维护，忽略，否则一条消息会提醒两次。
                db_touched = any(k.endswith(".db") for k in changed)
                wal_touched = any(k.endswith("-wal") for k in changed)
                if args.debug:
                    print(time.strftime("%H:%M:%S") + f" write {[(k, prev.get(k), cur.get(k)) for k in changed]}"
                          + (" [db touched: checkpoint]" if db_touched else ""), flush=True)
                if not db_touched and wal_touched:
                    # 关键：在"写入发生的那一刻"采样前台窗口。之前是在静默 2 秒后采样，
                    # 用户发完消息立刻切回别的窗口就会漏判，自己发的消息也被提醒。
                    in_wx, fg_desc = foreground_info()
                    if not pending:
                        first_change = now
                        self_sent = in_wx
                        # 每次消息写入都记一行前台采样，便于事后核对"自己发 vs 别人发"
                        log(f"msg write: in_weixin={int(in_wx)} {fg_desc} files={[k for k in changed]}")
                    elif in_wx:
                        self_sent = True
                    pending = True
                    last_change = now
                    if args.debug:
                        print(f"  -> in_weixin_foreground={in_wx} {fg_desc}", flush=True)
                elif args.debug and db_touched:
                    print("  -> ignored (checkpoint)", flush=True)
            prev = cur

            if pending and (now - last_change >= QUIET_SEC or now - first_change >= MAX_HOLD_SEC):
                pending = False
                if self_sent:
                    log(f"skip: message was sent/received while Weixin was in foreground ({fg_desc})")
                    if args.debug:
                        print("skip: self-sent in Weixin", flush=True)
                    self_sent = False
                    continue
                self_sent = False
                # 两次上报至少隔 1.5 秒，防止 checkpoint 抖动造成连发
                if now - last_report < 1.5:
                    continue
                last_report = now
                try:
                    alert_id, reply = handle_event("wechat message DB write")
                    if args.debug:
                        print("reported:", alert_id[:8], reply, flush=True)
                except Exception as e:  # 监听进程不能因为一次发送失败退出
                    log(f"notify error: {e!r}")
    except KeyboardInterrupt:
        print("\n已停止")
        log("watch stopped by user")
    return 0


if __name__ == "__main__":
    sys.exit(main())
