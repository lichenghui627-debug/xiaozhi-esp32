#!/usr/bin/env python3
"""WorkBuddy → 小智机器人：人工介入提醒桥。

链路：WorkBuddy hook（或手动命令）→ 本脚本 → 局域网 UDP 4210 → ESP32
      attention_alert 模块 →
        attention：提示音 + 头部张望动作 + OLED 提醒遮罩（最多 3 轮）
        celebrate：任务完成语音 + 舵机庆祝动作 + OLED 烟花特效（一次性）
        wechat：电脑端微信新消息（首次：提示音"来微信了"+轻点头+滚动微信图标 2s；
                10 秒内连续消息只重播滚动图标，不重复音/动作）

协议（UDP 4210，UTF-8 JSON，一问一答）：
  请求 {"cmd":"attention","reason":"...","timeout":60,"id":"<uuid>"}
  请求 {"cmd":"celebrate","reason":"...","timeout":30,"id":"<uuid>"}
  请求 {"cmd":"cancel","id":"<uuid>"}
  请求 {"cmd":"servo","pitch_rest":70}   # 调试：在线改俯仰静止位（度，10~170）
  请求 {"cmd":"wechat"}                   # 电脑端微信新消息（由 tools/wechat_watch.py 触发）
  请求 {"cmd":"ping"}
  应答 {"ok":true,"cmd":"...", ...}

用法：
  # WorkBuddy hook 用（事件名由参数给出，事件 JSON 从 stdin 读）
  python tools/notify_xiaozhi.py hook PermissionRequest
  # 手动/验证用
  python tools/notify_xiaozhi.py attention --reason "需要确认是否继续"
  python tools/notify_xiaozhi.py celebrate --reason "任务完成"
  python tools/notify_xiaozhi.py wechat
  python tools/notify_xiaozhi.py cancel
  python tools/notify_xiaozhi.py status
  python tools/notify_xiaozhi.py servo --pitch-rest 70
  echo '{"notification_type":"permission_prompt"}' | python tools/notify_xiaozhi.py hook Notification --dry-run

设计约束：
  * hook 模式永远返回 0、stdout 保持空（UserPromptSubmit 的 stdout 会被注入上下文），
    任何异常只写 attention.log，绝不阻塞或改变 WorkBuddy 的任务流程。
  * attention/cancel 是 fire-and-forget（不依赖设备回包）；status 才等待应答。
  * 设备没开机/不在线时发出去没人收，脚本仍然秒级返回，不重试、不等待。
"""

import json
import os
import socket
import sys
import threading
import time
import uuid

PORT = int(os.environ.get("XIAOZHI_ATTN_PORT", "4210"))
DEFAULT_TIMEOUT = 60
CELEBRATE_TIMEOUT = 30
BROADCAST = "255.255.255.255"

HERE = os.path.dirname(os.path.abspath(__file__))
STATE_FILE = os.path.join(HERE, ".attention_state.json")
LOG_FILE = os.path.join(HERE, "attention.log")
LOG_MAX_BYTES = 256 * 1024

# 触发"需要人工介入"的 WorkBuddy hook 事件（其余事件一律忽略）
ATTENTION_EVENTS = {"PermissionRequest", "Elicitation"}
# 任务完成 → 播一次庆祝（语音 + 舵机动作 + OLED 烟花）
CELEBRATE_EVENTS = {"Stop"}
# 说明人工已回到电脑前 / 任务异常结束的事件 → 让机器人停止呼叫与庆祝
# 注意：Stop 已改为 celebrate，不在这里，否则刚播的庆祝会被同一事件取消。
CANCEL_EVENTS = {
    "UserPromptSubmit",
    "StopFailure",
    "SessionEnd",
    "PermissionDenied",
    "ElicitationResult",
}


def log(line):
    """追加一行日志；日志本身出任何问题都不允许抛异常。"""
    try:
        if os.path.exists(LOG_FILE) and os.path.getsize(LOG_FILE) > LOG_MAX_BYTES:
            old = LOG_FILE + ".old"
            try:
                os.replace(LOG_FILE, old)
            except OSError:
                pass
        stamp = time.strftime("%Y-%m-%d %H:%M:%S")
        with open(LOG_FILE, "a", encoding="utf-8") as fh:
            fh.write(f"[{stamp}] {line}\n")
    except Exception:
        pass


def load_state():
    try:
        with open(STATE_FILE, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def save_state(patch):
    try:
        state = load_state()
        state.update(patch)
        tmp = STATE_FILE + ".tmp"
        with open(tmp, "w", encoding="utf-8") as fh:
            json.dump(state, fh, ensure_ascii=False, indent=2)
        os.replace(tmp, STATE_FILE)
    except Exception:
        pass


def targets():
    """发送目标：优先显式/上次学到的单播地址，其次全局广播。"""
    env_host = os.environ.get("XIAOZHI_ATTN_HOST", "").strip()
    if env_host:
        return [env_host]
    out = []
    cached = str(load_state().get("device_ip", "")).strip()
    if cached:
        out.append(cached)
    out.append(BROADCAST)
    return out


def send(payload, wait=0.0, tries=2):
    """发送一条 JSON 报文；wait>0 时等待设备应答（返回 (replies, sent_to)）。"""
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    replies = []
    sent_to = []
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(0.2)
        for attempt in range(tries):
            for host in targets():
                try:
                    sock.sendto(body, (host, PORT))
                    sent_to.append(host)
                except OSError:
                    continue
            if attempt + 1 < tries:
                time.sleep(0.05)
        if wait > 0:
            deadline = time.time() + wait
            seen = set()
            while time.time() < deadline:
                try:
                    data, addr = sock.recvfrom(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                key = (addr[0], data)
                if key in seen:
                    continue
                seen.add(key)
                try:
                    reply = json.loads(data.decode("utf-8", "replace"))
                except Exception:
                    continue
                replies.append((addr[0], reply))
                # 记住设备 IP，下次可以直接单播（广播在部分路由器/省电模式下可能被丢）
                if reply.get("fw", "").startswith("attention-"):
                    save_state({"device_ip": addr[0]})
    finally:
        sock.close()
    return replies, sorted(set(sent_to))


def summarize(data):
    """从 hook 事件 JSON 中提取一句可读的原因（只写串口日志，不上屏）。"""
    for key in ("message", "prompt", "reason"):
        val = data.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip().replace("\n", " ")[:100]
    tool = data.get("tool_name")
    if tool:
        return f"WorkBuddy 请求权限：{tool}"[:100]
    return ""


def decide(event_name, data):
    """根据事件名 + 事件 JSON 决定动作：('attention', reason) / ('cancel', why) / (None, '')"""
    ev = (event_name or data.get("hook_event_name") or "").strip()
    if ev in ATTENTION_EVENTS:
        return "attention", summarize(data) or f"WorkBuddy 需要你确认（{ev}）"
    if ev in CELEBRATE_EVENTS:
        return "celebrate", summarize(data) or "WorkBuddy 任务完成"
    if ev == "Notification":
        ntype = str(data.get("notification_type") or "").strip().lower()
        if ntype == "permission_prompt":
            return "attention", summarize(data) or "WorkBuddy 需要你确认权限"
        # idle_prompt（空闲 60 秒）默认不提醒，避免"人只是没说话"也被叫；
        # 需要的话设环境变量 XIAOZHI_ATTN_IDLE=1。
        if ntype == "idle_prompt" and os.environ.get("XIAOZHI_ATTN_IDLE") == "1":
            return "attention", "WorkBuddy 正在等待你的下一步指示"
        return None, ""
    if ev in CANCEL_EVENTS:
        return "cancel", ev
    return None, ""


def read_stdin(timeout=1.0):
    """读 hook 传入的 JSON；stdin 没关闭时也不能把 hook 挂死。"""
    try:
        if sys.stdin is None or sys.stdin.isatty():
            return ""
    except Exception:
        return ""
    box = []

    def reader():
        try:
            box.append(sys.stdin.buffer.read())
        except Exception:
            pass

    try:
        th = threading.Thread(target=reader, daemon=True)
        th.start()
        th.join(timeout)
    except Exception:
        return ""
    if not box:
        return ""
    try:
        return box[0].decode("utf-8", "replace")
    except Exception:
        return ""


def do_attention(reason, timeout, wait=0.3, alert_id=None):
    alert_id = alert_id or uuid.uuid4().hex
    payload = {
        "cmd": "attention",
        "reason": reason[:160],
        "timeout": int(timeout),
        "id": alert_id,
    }
    replies, sent = send(payload, wait=wait)
    save_state({"last_alert_id": alert_id, "last_alert_ts": int(time.time())})
    return alert_id, payload, replies, sent


def do_celebrate(reason, timeout=CELEBRATE_TIMEOUT, wait=0.3, alert_id=None):
    """任务完成庆祝：一次性语音 + 舵机动作 + OLED 烟花。"""
    alert_id = alert_id or uuid.uuid4().hex
    payload = {
        "cmd": "celebrate",
        "reason": reason[:160],
        "timeout": int(timeout),
        "id": alert_id,
    }
    replies, sent = send(payload, wait=wait)
    save_state({"last_celebrate_id": alert_id, "last_alert_ts": int(time.time())})
    return alert_id, payload, replies, sent


def do_wechat(wait=2.0, alert_id=None):
    """电脑端微信新消息：首次提示音+轻点头+滚动图标 2s；连续消息只重播滚动图标。"""
    alert_id = alert_id or uuid.uuid4().hex
    payload = {"cmd": "wechat", "id": alert_id}
    # 单发不重试：重发会被设备当成"连续消息"再触发一次图标滚动
    replies, sent = send(payload, wait=wait, tries=1)
    save_state({"last_wechat_id": alert_id, "last_wechat_ts": int(time.time())})
    return alert_id, payload, replies, sent


def do_cancel(wait=0.25):
    payload = {"cmd": "cancel", "id": load_state().get("last_alert_id", "")}
    replies, sent = send(payload, wait=wait)
    return payload, replies, sent


def do_status(wait=2.5):
    payload = {"cmd": "ping"}
    return send(payload, wait=wait)


def do_servo(pitch_rest=None, wait=1.0):
    """调试：读取/设置俯仰静止位（度，10~170）。"""
    payload = {"cmd": "servo"}
    if pitch_rest is not None:
        payload["pitch_rest"] = float(pitch_rest)
    replies, sent = send(payload, wait=wait)
    return payload, replies, sent


# ---------------------------------------------------------------------------
# 模式入口
# ---------------------------------------------------------------------------


def run_hook(event_name, dry_run=False):
    """WorkBuddy hook 入口。除了 --dry-run 调试，不向 stdout 输出任何内容。"""
    raw = read_stdin(1.0)
    data = {}
    if raw.strip():
        try:
            parsed = json.loads(raw)
            if isinstance(parsed, dict):
                data = parsed
        except Exception:
            data = {}
    action, detail = decide(event_name, data)
    if action == "attention":
        alert_id, payload, replies, sent = do_attention(detail, DEFAULT_TIMEOUT, wait=0.6)
        log(f"hook {event_name}/{data.get('notification_type', '')} -> attention id={alert_id[:8]} "
            f"reason={detail!r} sent={sent} replies={len(replies)}")
        if dry_run:
            print(json.dumps({"action": "attention", "payload": payload, "sent": sent,
                              "replies": [r for _, r in replies]}, ensure_ascii=False))
    elif action == "celebrate":
        alert_id, payload, replies, sent = do_celebrate(detail, CELEBRATE_TIMEOUT, wait=0.6)
        log(f"hook {event_name} -> celebrate id={alert_id[:8]} reason={detail!r} "
            f"sent={sent} replies={len(replies)}")
        if dry_run:
            print(json.dumps({"action": "celebrate", "payload": payload, "sent": sent,
                              "replies": [r for _, r in replies]}, ensure_ascii=False))
    elif action == "cancel":
        payload, replies, sent = do_cancel(wait=0.2)
        log(f"hook {event_name} -> cancel why={detail} sent={sent} replies={len(replies)}")
        if dry_run:
            print(json.dumps({"action": "cancel", "payload": payload, "sent": sent,
                              "replies": [r for _, r in replies]}, ensure_ascii=False))
    else:
        log(f"hook {event_name} -> ignored")
        if dry_run:
            print(json.dumps({"action": "ignore", "event": event_name}, ensure_ascii=False))
    return 0


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]

    if cmd == "hook":
        event = argv[2] if len(argv) > 2 else ""
        dry = "--dry-run" in argv[3:]
        try:
            return run_hook(event, dry_run=dry)
        except Exception as exc:  # hook 绝不能把异常抛回 WorkBuddy
            log(f"hook {event} error: {exc!r}")
            if dry:
                print(json.dumps({"action": "error", "error": str(exc)}, ensure_ascii=False))
            return 0

    if cmd == "attention":
        reason = "WorkBuddy 需要你确认"
        timeout = DEFAULT_TIMEOUT
        args = argv[2:]
        i = 0
        while i < len(args):
            if args[i] == "--reason" and i + 1 < len(args):
                reason = args[i + 1]
                i += 2
            elif args[i] == "--timeout" and i + 1 < len(args):
                timeout = max(10, min(300, int(args[i + 1])))
                i += 2
            else:
                i += 1
        alert_id, payload, replies, sent = do_attention(reason, timeout)
        log(f"cli attention id={alert_id[:8]} reason={reason!r} sent={sent} replies={len(replies)}")
        print(f"attention sent id={alert_id[:8]} -> {', '.join(sent)}")
        for ip, r in replies:
            print(f"  reply {ip}: {json.dumps(r, ensure_ascii=False)}")
        if not replies:
            print("  (no reply; UDP is fire-and-forget — use `status` to confirm the device is reachable)")
        return 0

    if cmd == "celebrate":
        reason = "WorkBuddy 任务完成"
        timeout = CELEBRATE_TIMEOUT
        args = argv[2:]
        i = 0
        while i < len(args):
            if args[i] == "--reason" and i + 1 < len(args):
                reason = args[i + 1]
                i += 2
            elif args[i] == "--timeout" and i + 1 < len(args):
                timeout = max(5, min(120, int(args[i + 1])))
                i += 2
            else:
                i += 1
        alert_id, payload, replies, sent = do_celebrate(reason, timeout)
        log(f"cli celebrate id={alert_id[:8]} reason={reason!r} sent={sent} replies={len(replies)}")
        print(f"celebrate sent id={alert_id[:8]} -> {', '.join(sent)}")
        for ip, r in replies:
            print(f"  reply {ip}: {json.dumps(r, ensure_ascii=False)}")
        if not replies:
            print("  (no reply; UDP is fire-and-forget — use `status` to confirm the device is reachable)")
        return 0

    if cmd == "servo":
        pitch_rest = None
        args = argv[2:]
        i = 0
        while i < len(args):
            if args[i] in ("--pitch-rest", "--pitch") and i + 1 < len(args):
                pitch_rest = max(10.0, min(170.0, float(args[i + 1])))
                i += 2
            else:
                i += 1
        payload, replies, sent = do_servo(pitch_rest)
        log(f"cli servo pitch_rest={pitch_rest} sent={sent} replies={len(replies)}")
        if pitch_rest is None:
            print(f"servo query sent -> {', '.join(sent)}")
        else:
            print(f"servo pitch_rest={pitch_rest:g} sent -> {', '.join(sent)}")
        for ip, r in replies:
            print(f"  reply {ip}: {json.dumps(r, ensure_ascii=False)}")
        if not replies:
            print("  (no reply; use `status` to confirm the device is reachable)")
        return 0

    if cmd == "wechat":
        alert_id, payload, replies, sent = do_wechat()
        log(f"cli wechat id={alert_id[:8]} sent={sent} replies={len(replies)}")
        print(f"wechat sent id={alert_id[:8]} -> {', '.join(sent)}")
        for ip, r in replies:
            print(f"  reply {ip}: {json.dumps(r, ensure_ascii=False)}")
        if not replies:
            print("  (no reply; use `status` to confirm the device is reachable)")
        return 0

    if cmd == "cancel":
        payload, replies, sent = do_cancel()
        log(f"cli cancel sent={sent} replies={len(replies)}")
        print(f"cancel sent -> {', '.join(sent)}")
        for ip, r in replies:
            print(f"  reply {ip}: {json.dumps(r, ensure_ascii=False)}")
        return 0

    if cmd == "status":
        replies, sent = do_status()
        if not replies:
            print(f"no reply (tried {', '.join(sent)} udp/{PORT}); device offline, Wi-Fi down, or firewall")
            return 1
        for ip, r in replies:
            print(f"{ip}: {json.dumps(r, ensure_ascii=False)}")
        return 0

    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
