#ifndef ATTENTION_ALERT_H
#define ATTENTION_ALERT_H

#include <atomic>
#include <cstdint>
#include <string>

#include "device_state.h"

// WorkBuddy 人工介入提醒（attention alert）
//
// 场景：WorkBuddy 执行任务时需要人工确认/介入（权限弹窗、等待输入等），
// PC 侧 hook 通过局域网 UDP 发来一条 JSON 请求；设备在空闲时播放提示音、
// 执行"抬头四处张望"的呼喊动作，并在 OLED 上显示提醒遮罩，直到：
//   - 人主动唤醒/按键与设备交互（设备离开 idle）
//   - PC 侧发来 cancel（用户提交了新消息 / 任务结束）
//   - 请求 TTL 到期（默认 60s，范围 10~300s）
//
// 设计约束：
// 1) 网络任务只负责 recvfrom，所有状态改动都 Schedule 回主任务，避免和
//    LVGL / 音频 / 状态机抢锁。
// 2) 设备忙（聆听/说话/配网/升级）时不打断现有流程：请求挂起等回到 idle，
//    挂起期间 TTL 照样计时，过期直接丢弃。
// 3) 播放本地 ogg 不改变设备状态（与整点报时、问候音一致），所以不会误触发
//    说话节拍或打断对话。
// 4) 协议是纯文本 JSON（UDP 4210，与 tools/notify_xiaozhi.py 对应），任何非法
//    报文只记日志并回复错误，不影响正在运行的提醒。
class AttentionAlert {
public:
    static AttentionAlert& GetInstance();

    // 幂等。启动 UDP 接收任务；socket 在任务内创建（调用时机在网络栈初始化之后）。
    void Initialize();

    // 主任务每拍调用（CLOCK_TICK，1 秒一次）：推进提醒轮次、超时与挂起请求。
    void Tick();

    // 主任务状态切换时调用：提醒进行中离开 idle 视为"人已响应"，立即停止。
    void OnStateChanged(DeviceState state);

private:
    AttentionAlert() = default;
    ~AttentionAlert() = default;
    AttentionAlert(const AttentionAlert&) = delete;
    AttentionAlert& operator=(const AttentionAlert&) = delete;

    static void NetTaskEntry(void* arg);
    void NetTask();
    void HandlePacket(const std::string& payload, const char* ip, int port);
    void SendReply(const char* ip, int port, const std::string& json);
    void Evaluate(int64_t now_ms);
    void StartRound(int64_t now_ms);
    void StopAlert(const char* why);
    // 任务完成庆祝（celebrate）：一次性语音 + 舵机庆祝动作 + OLED 烟花，不循环。
    void EvaluateCelebration(int64_t now_ms);
    void StartCelebration(int64_t now_ms);
    void StopCelebration(const char* why);
    std::string StatusJson() const;

    bool initialized_ = false;
    std::atomic<bool> net_running_{false};
    std::atomic<int> sock_{-1};

    // 以下状态只在主任务里读写
    bool active_ = false;        // 正在提醒（已起手）
    bool pending_ = false;       // 已收到请求，等待设备回到 idle
    int64_t pending_expire_ms_ = 0;
    int64_t expire_ms_ = 0;
    int64_t next_round_ms_ = 0;
    int round_count_ = 0;
    std::string pending_reason_;
    std::string active_reason_;
    int64_t last_request_ms_ = 0;
    std::string last_request_id_;

    // 任务完成庆祝（与人工介入提醒互斥：后到的指令会停掉先到的那个）
    bool celebrate_active_ = false;   // 正在播庆祝语音/动作/烟花
    bool celebrate_pending_ = false;  // 收到 celebrate，等设备回到 idle 再播
    int64_t celebrate_pending_expire_ms_ = 0;
    int64_t celebrate_stop_ms_ = 0;   // 庆祝 effect 的结束时刻
    std::string celebrate_reason_;
    int64_t last_celebrate_ms_ = 0;
    std::string last_celebrate_id_;

    // 电脑端微信新消息（wechat）：首次提示音+点头+滚动图标；连续消息（10s 内）仅滚动图标。
    bool has_wechat_alert_ = false;
    int64_t last_wechat_alert_ms_ = 0;
    int wechat_count_ = 0;
};

#endif  // ATTENTION_ALERT_H
