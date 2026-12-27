# WorkBuddy → 小智 人工介入提醒（attention alert）

当 WorkBuddy 执行任务时需要人工确认/介入，小智机器人会播放提示音、做"抬头张望"动作并在 OLED 显示 `! ATTENTION !`。

## 组成模块

| 模块 | 位置 | 职责 |
|---|---|---|
| 设备端提醒模块 | `main/attention_alert.{h,cc}`（固件源 `D:/xiaozhi-src`） | UDP 4210 收包、去重、挂起/TTL/重复轮次状态机；`attention` 人工介入提醒 + `celebrate` 任务完成庆祝 |
| 提示音资源 | `scripts/gen_chime_audio.py` → `alert_attention.ogg`（CI 生成） | 文案「主人，有任务需要你确认一下」，符号 `OGG_ALERT_ATTENTION` |
| 舵机动作 | `main/head_motion.cc` `OnAlert()` | 抬头 18° + 左右各 22° 张望，2.9s 回中；优先级高于点头/问候、低于自检 |
| 完成庆祝 | `main/head_motion.cc` `OnCelebrate()` / `oled_display.cc` `ShowCelebration()` / `scripts/gen_chime_audio.py` `complete_done` | 语音「主人，任务已经完成啦」+ 仰头左右摇摆两下再轻点头 3.0s + OLED `DONE!` 与 4 波烟花 3.2s |
| 屏幕遮罩 | `main/display/oled_display.cc` `ShowAttentionOverlay()` | 黑底白字 `! ATTENTION !`，仅在提醒期间盖在待机页上 |
| 挂接点 | `main/application.cc` | `Initialize()` 起动监听；`CLOCK_TICK` 调 `Tick()`；状态切换调 `OnStateChanged()` |
| PC 桥接脚本 | `tools/notify_xiaozhi.py` | WorkBuddy hook 入口 + 手动 `attention/cancel/status` 命令 |
| hook 安装器 | `tools/install_hooks.py` | 幂等写入 `~/.workbuddy/settings.json` 的 `hooks`（先备份，可 `--remove`） |

## 事件触发条件（WorkBuddy hook）

| 事件 | 动作 | 说明 |
|---|---|---|
| `PermissionRequest` / `Elicitation` | attention | 工具权限/输入确认，脚本不区分 matcher 全部转提醒 |
| `Notification`（matcher=`permission_prompt`） | attention | 与上一条可能同时触发，设备按 `id` 5 秒内去重 |
| `Stop` | celebrate | 任务完成 → 庆祝（不再取消提醒；见下方 celebrate 一节） |
| `UserPromptSubmit` / `StopFailure` / `SessionEnd` / `PermissionDenied` / `ElicitationResult` | cancel | 人已回到键盘或任务异常结束，停止呼叫与庆祝 |
| 其他事件 | 忽略 | 不写日志噪音（仅记录一行 ignored） |

`idle_prompt` 默认不提醒；需要时设环境变量 `XIAOZHI_ATTN_IDLE=1`。

## 设备响应流程

1. 收到 `{"cmd":"attention","reason":"...","timeout":60,"id":"..."}`：空闲 → 立刻开始；忙碌（聆听/说话/配网/升级）→ 挂起，等回到 idle，挂起期间 TTL 照常计时。
2. 每轮：`HeadMotion::OnAlert()` → `PlaySound(OGG_ALERT_ATTENTION)` → 显示遮罩。每 9 秒一轮，**最多 3 轮**（第 3 轮播完约 5 秒后自动收尾清屏）。
3. 停止条件（任一）：已播满 3 轮；人唤醒/按键使设备离开 idle；PC 发来 `cancel`；TTL 到期（默认 60 秒，允许 10~300 秒）。停后自动关闭遮罩；动作按关键帧自然回中。
4. 重复请求（同 `id`，5 秒内）忽略；不同 `id` 的新请求只顺延截止时间，不会打断当前轮次。
5. 播放本地 ogg 不改变设备状态，不会误触发"说话节拍"或打断对话。

### 任务完成庆祝（celebrate）

- 触发：WorkBuddy hook `Stop`（`tools/notify_xiaozhi.py hook Stop`）发 `{"cmd":"celebrate","reason":"...","timeout":30,"id":"..."}`；不再当作 cancel。
- 设备空闲时立刻执行：`OLED ShowCelebration(true)`（`DONE!` + 4 波×8 粒子烟花，3.2s）→ `HeadMotion::OnCelebrate()`（仰头左右摇摆两下 + 轻点头，3.0s）→ `PlaySound(OGG_COMPLETE_DONE)`（「主人，任务已经完成啦」）。整段 3.6s 后自动收尾清屏，不循环。
- 设备忙时挂起，回到 idle 再播；挂起超过 `timeout`（默认 30s，5~120s）丢弃。
- 与 `attention` 互斥：新的庆祝会停掉未完成的提醒，新的提醒也会停掉庆祝；`cancel` / 离开 idle / `UserPromptSubmit` 会立即停止。
- 同 `id` 6 秒内重复包忽略（脚本连发两次去重）。

### 电脑端微信新消息（wechat）

- 触发：常驻脚本 `tools/wechat_watch.py` 监测 `%USERPROFILE%\Documents\xwechat_files\<账号>\db_storage\message\message_*.db` 与 `-wal`。微信 4.x 的库是加密的，不能直读内容，但实测**空载 70 秒 0 写入、收消息立刻写 `-wal`**，所以用文件写入时间当信号（`session.db` 一直在心跳，不参与）。
- 规则：只有「仅 `-wal` 变化」算新消息；主库 `.db` 同时变化的是约 10 秒一次的 checkpoint，忽略。一次写入后静默 `QUIET_SEC=2s` 才上报，合并同一条消息的多次写。
- 防误报：在消息库写入的**那一刻**采样前台窗口，若属于微信进程（`Weixin.exe`/`WeChat.exe`，用 Win32 API 读进程名，不依赖 `tasklist`）则视为「自己发的/正在看微信」直接跳过。注意：别人发消息时若微信窗口正好在前台也会跳过（你已经在看它了）。
- 无控制台运行注意：监听由 `pythonw` 隐藏运行，`subprocess` 继承的标准句柄无效会抛 `WinError 6`，所以进程名校验不能用 `tasklist` 的输出。
- 设备响应（空闲时）：首次（距上次首次 ≥10s）→ 轻点头 `HeadMotion::OnWeChatNod()`（低头 7°，0.52s）+ 播 `OGG_WECHAT_MSG`「来微信了」+ OLED 两枚微信图标右→左滚动 2s；10s 内连续消息 → **不播音、不点头，只重播滚动图标 2s**。设备忙（聆听/说话/配网/升级）时忽略，不打断对话。
- 上报为单包发送（`tries=1`）：重发会被设备当成「连续消息」再滚一次图标。

## 异常处理

- 设备离线 / 无接收方：UDP 无连接，脚本约 0.25 秒内返回；hook 永远以退出码 0 结束、不向 stdout 输出（`UserPromptSubmit` 的 stdout 会被注入上下文）。
- hook 事件 JSON 乱码或 stdin 未关闭：读取带 1 秒超时，解析失败按空对象处理，仍会发出通用原因的提醒。
- 设备收到非法 JSON / 未知 `cmd` / 超过 512 字节的报文：只记日志并回 `{"ok":false,"error":...}`，不影响正在进行的提醒。
- 脚本监听端口创建/绑定失败：重试 30 次 × 500ms 后放弃并在串口打错误，固件其余功能不受影响；`status` 无回包提示设备离线。
- UDP 丢包：PC 端每条请求连发 2 次（间隔 50ms），设备按 `id` 去重；同时向广播地址和上次学到的设备 IP 发送。
- 遮罩显示时若设备离开 idle：遮罩随提醒一起收起，不会卡在屏幕上。
- `attention.log` 超过 256KB 自动轮转为 `.old`；日志写入失败静默忽略。

## 基本验证

```bash
# 1. 安装 hooks（需退出沙箱/在普通终端执行，会先备份 settings.json）
python tools/install_hooks.py
python tools/install_hooks.py --check

# 2. 设备在线探测（应返回 fw=attention-4，含 wechat_count / wechat_first_armed）
python tools/notify_xiaozhi.py status

# 3. 手动触发一轮提醒：应听到「主人，有任务需要你确认一下」，云台抬头左右张望，屏幕出现 ! ATTENTION !
python tools/notify_xiaozhi.py attention --reason "手动验证"

# 3b. 手动触发任务完成庆祝：应听到「主人，任务已经完成啦」，云台摇摆点头，屏幕显示 DONE! 与烟花
python tools/notify_xiaozhi.py celebrate --reason "手动验证"

# 4. 取消：说"Hi,ESP"唤醒，或在 PC 上执行
python tools/notify_xiaozhi.py cancel

# 5. 调试俯仰静止位（度，10~170，默认 70=抬头 20°；用于找俯仰舵机静止杂音最小的角度）
python tools/notify_xiaozhi.py servo --pitch-rest 78
python tools/notify_xiaozhi.py servo            # 只查当前值

# 6. 电脑端微信新消息（首次：来微信了 + 轻点头 + 滚动图标；10s 内再发只滚图标）
python tools/notify_xiaozhi.py wechat
python tools/wechat_watch.py --debug   # 常驻监听，debug 打印每次写入与上报

# 7. 模拟 WorkBuddy 权限确认事件（hook 同款入口）
echo '{"notification_type":"permission_prompt","message":"需要确认权限"}' | \
  python tools/notify_xiaozhi.py hook Notification
```

串口侧（`fw/watch.py`）应看到：
`Attention queued` → `Alert start` → `HeadMotion: Attention alert motion` → `Alert round 1/3: sound + motion + overlay` → `Max rounds reached; will stop after this round (~5s)` → `Alert stopped: ttl expired (was_active=1 rounds=3)`。

完成庆祝：`Celebrate queued` → `Celebrate start` → `HeadMotion: Celebrate motion (task done)` → `Celebrate sound done` → `Celebrate stopped: done (was_active=1)`。

## 可调参数

- 固件 `main/attention_alert.cc` 顶部：`kUdpPort=4210`、`kRoundGapMs=9000`、`kMaxRounds=3`、`kFinalHoldMs=5000`、`kDefaultTimeoutSec=60`、`kMinTimeoutSec=10`、`kMaxTimeoutSec=300`、`kDedupMs=5000`、`kCelebrateDurationMs=3600`、`kCelebrateDedupMs=6000`
- 动作 `main/head_motion.cc`：`kAlertLift`、`kAlertYaw`、`kAlertTotalMs`；庆祝 `kCelebrateLift`、`kCelebrateYaw`、`kCelebrateTotalMs`
- 烟花 `main/display/oled_display.cc` `CelebrationFrame()`：`kBursts`（爆发时刻/中心/半径）、`kAnimMs=3200`
- 庆祝语音文案 `scripts/gen_chime_audio.py` 的 `CELEBRATIONS`（`complete_done`）
- 脚本 `tools/notify_xiaozhi.py`：`PORT`、`DEFAULT_TIMEOUT`；环境变量 `XIAOZHI_ATTN_HOST`（强制单播）、`XIAOZHI_ATTN_PORT`、`XIAOZHI_ATTN_IDLE=1`
- 微信监听 `tools/wechat_watch.py`：`DB_DIR`（可用环境变量 `WECHAT_DB_DIR` 覆盖 account 目录）、`QUIET_SEC=2`、`MAX_HOLD_SEC=4`、`POLL_SEC=0.25`
- 设备端微信参数 `main/attention_alert.cc`：`kWeChatBurstMs=10000`（首次/连续分界）、`kWeChatAnimSec=2`；动作 `main/head_motion.cc`：`kWeChatNodDepth=7`、`kWeChatNodTotalMs=520`
