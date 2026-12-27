#!/usr/bin/env python3
"""把"WorkBuddy 人工介入提醒"钩子合并进 ~/.workbuddy/settings.json。

为什么单独用脚本而不是手改：
  * 会先备份原配置，再合并 hooks，不覆盖其他设置与其他已有 hooks；
  * 幂等：重复运行只会保留一份 notify_xiaozhi.py 的钩子；
  * 任何一步失败都不会留下半截配置（tmp + replace，失败回退直接写）。

用法：
  python tools/install_hooks.py            # 安装/更新
  python tools/install_hooks.py --remove   # 卸载本功能注册的钩子
  python tools/install_hooks.py --check    # 只检查当前是否已注册
"""

import json
import os
import shutil
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
NOTIFIER = os.path.join(HERE, "notify_xiaozhi.py").replace("\\", "/")
MARKER = "notify_xiaozhi.py"
SETTINGS = os.path.join(os.path.expanduser("~"), ".workbuddy", "settings.json")

# 事件 → 是否带 matcher
HOOK_EVENTS = [
    ("PermissionRequest", None),
    ("Elicitation", None),
    ("Notification", "permission_prompt"),
    ("UserPromptSubmit", None),
    ("Stop", None),
    ("SessionEnd", None),
    ("PermissionDenied", None),
]


def python_exe():
    """WorkBuddy 在便携 Git bash 里执行 hook，PATH 里没有 python，必须用绝对路径。"""
    exe = sys.executable if sys.executable and os.path.exists(sys.executable) else "python"
    return exe.replace("\\", "/")


def command_for(event):
    return f'"{python_exe()}" "{NOTIFIER}" hook {event}'


def group_for(event, matcher):
    entry = {"hooks": [{"type": "command", "command": command_for(event), "timeout": 5}]}
    if matcher:
        entry = {"matcher": matcher, "hooks": entry["hooks"]}
    return entry


def strip_ours(event_groups):
    """从某事件的 matcher 分组里移除由本脚本注册的钩子，返回清理后的列表。"""
    out = []
    for group in event_groups:
        if not isinstance(group, dict):
            continue
        hooks = [h for h in group.get("hooks", []) if MARKER not in str(h.get("command", ""))]
        if hooks:
            if "matcher" in group:
                out.append({"matcher": group["matcher"], "hooks": hooks})
            else:
                out.append({"hooks": hooks})
    return out


def load(path):
    if not os.path.exists(path):
        return {}
    with open(path, "r", encoding="utf-8") as fh:
        data = json.load(fh)
    return data if isinstance(data, dict) else {}


def save(path, data):
    tmp = path + ".tmp-notify"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(data, fh, ensure_ascii=False, indent=2)
    try:
        os.replace(tmp, path)
    except OSError:
        # 文件被 WorkBuddy 占用时 replace 可能失败：退回直接覆写
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(data, fh, ensure_ascii=False, indent=2)
        try:
            os.remove(tmp)
        except OSError:
            pass


def main(argv):
    mode = argv[1] if len(argv) > 1 else "install"
    if not os.path.exists(NOTIFIER):
        print(f"找不到 {NOTIFIER}")
        return 1
    if not os.path.exists(SETTINGS):
        print(f"找不到 {SETTINGS}，请先确认 WorkBuddy 安装并登录过")
        return 1

    data = load(SETTINGS)
    hooks = data.get("hooks") if isinstance(data.get("hooks"), dict) else {}

    installed = any(
        MARKER in str(h.get("command", ""))
        for event_groups in hooks.values() if isinstance(event_groups, list)
        for group in event_groups if isinstance(group, dict)
        for h in group.get("hooks", []) if isinstance(h, dict)
    )
    if mode == "--check":
        print("installed" if installed else "not installed")
        return 0

    for event, _ in HOOK_EVENTS:
        if isinstance(hooks.get(event), list):
            hooks[event] = strip_ours(hooks[event])
            if not hooks[event]:
                del hooks[event]

    if mode == "--remove":
        if hooks:
            data["hooks"] = hooks
        else:
            data.pop("hooks", None)
        save(SETTINGS, data)
        print("removed notify_xiaozhi hooks")
        return 0

    # install
    for event, matcher in HOOK_EVENTS:
        groups = hooks.get(event, [])
        if not isinstance(groups, list):
            groups = []
        groups.append(group_for(event, matcher))
        hooks[event] = groups
    data["hooks"] = hooks

    backup = f"{SETTINGS}.bak-{time.strftime('%Y%m%d-%H%M%S')}"
    shutil.copy2(SETTINGS, backup)
    save(SETTINGS, data)

    check = load(SETTINGS).get("hooks", {})
    ok = all(any(MARKER in str(h.get("command", "")) for group in check.get(ev, [])
                 for h in group.get("hooks", [])) for ev, _ in HOOK_EVENTS)
    print(f"backup : {backup}")
    print(f"events : {', '.join(ev for ev, _ in HOOK_EVENTS)}")
    print("verify :", "ok" if ok else "MISMATCH")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
