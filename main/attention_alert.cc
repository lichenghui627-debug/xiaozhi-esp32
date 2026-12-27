#include "attention_alert.h"

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "head_motion.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <utility>

static const char* TAG = "AttentionAlert";

namespace {

// 与 tools/notify_xiaozhi.py 的 PORT 保持一致。改端口要两边一起改。
constexpr int kUdpPort = 4210;
constexpr int kDefaultTimeoutSec = 60;
constexpr int kMinTimeoutSec = 10;
constexpr int kMaxTimeoutSec = 300;
// 每轮提醒间隔：提示音约 3s + 动作约 2.9s + 一小段静默，避免变成连续噪音。
constexpr int64_t kRoundGapMs = 9000;
// 一次请求最多提醒 3 轮（动作 + 提示音），之后自动收尾，不等到 TTL。
constexpr int kMaxRounds = 3;
// 最后一轮播报结束后，给动作/遮罩留一点展示时间再清屏。
constexpr int64_t kFinalHoldMs = 5000;

// 任务完成庆祝（celebrate）：只播一次，语音 + 舵机动作 + 烟花，约 3.6 秒后收尾。
constexpr int kCelebrateDefaultTimeoutSec = 30;   // 设备忙时挂起等待的上限
constexpr int kCelebrateMinTimeoutSec = 5;
constexpr int kCelebrateMaxTimeoutSec = 120;
constexpr int64_t kCelebrateDurationMs = 3600;    // 覆盖 3.0s 动作 + 3.2s 烟花
constexpr int64_t kCelebrateDedupMs = 6000;       // 同一条庆祝重复包（脚本连发 2 次，首包播音阻塞约 2s）去重
// 同 id 的重复请求：WorkBuddy 的 Notification 与 PermissionRequest 可能几乎同时触发。
constexpr int64_t kDedupMs = 5000;
constexpr size_t kMaxReasonBytes = 160;

// 电脑端微信新消息（wechat）：用来区分"首次"与"连续消息"的静默窗口。
// 距上次首次提醒不足 10 秒的消息视为连续消息：不再播音、不再点头，只重播 2s 滚动图标。
constexpr int64_t kWeChatBurstMs = 10000;
constexpr int kWeChatAnimSec = 2;

int64_t NowMs() { return esp_timer_get_time() / 1000; }

std::string GetString(const cJSON* root, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return (cJSON_IsString(item) && item->valuestring != nullptr) ? std::string(item->valuestring)
                                                                  : std::string();
}

// 序列化并释放 cJSON 树；返回值可直接放进 std::string 发送。
std::string JsonDump(cJSON* root) {
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : "{}";
    if (text != nullptr) {
        cJSON_free(text);
    }
    cJSON_Delete(root);
    return out;
}

}  // namespace

AttentionAlert& AttentionAlert::GetInstance() {
    static AttentionAlert instance;
    return instance;
}

void AttentionAlert::Initialize() {
    if (initialized_) {
        return;
    }
    initialized_ = true;
    net_running_ = true;
    if (xTaskCreate(&AttentionAlert::NetTaskEntry, "attn_udp", 4096, this, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create UDP task; attention alerts disabled");
        net_running_ = false;
        initialized_ = false;
        return;
    }
    ESP_LOGI(TAG, "Attention alert ready: udp_port=%d ttl=%d..%ds repeat=%llds max_rounds=%d celebrate=%llds",
             kUdpPort, kMinTimeoutSec, kMaxTimeoutSec,
             static_cast<long long>(kRoundGapMs / 1000), kMaxRounds,
             static_cast<long long>(kCelebrateDurationMs / 1000));
}

void AttentionAlert::Tick() {
    if (!initialized_) {
        return;
    }
    const int64_t now = NowMs();
    Evaluate(now);
    EvaluateCelebration(now);
}

void AttentionAlert::OnStateChanged(DeviceState state) {
    // 挂起请求不算：设备本来就忙，等它回到 idle 再提醒；
    // 只有"正在提醒"时离开 idle 才说明有人主动唤醒了设备（或设备开始说话），视为已响应。
    if (state == kDeviceStateIdle) {
        return;
    }
    if (active_) {
        StopAlert("device left idle (user responded or busy)");
    }
    if (celebrate_active_) {
        StopCelebration("device left idle (user responded or busy)");
    }
}

// ---------------------------------------------------------------------------
// 网络任务：只负责收包 + 把处理投递回主任务
// ---------------------------------------------------------------------------

void AttentionAlert::NetTaskEntry(void* arg) {
    static_cast<AttentionAlert*>(arg)->NetTask();
    vTaskDelete(nullptr);
}

void AttentionAlert::NetTask() {
    int sock = -1;
    // 任务可能比 lwip 更早跑到（比如网络初始化较慢），socket 失败就短重试。
    for (int attempt = 0; attempt < 30 && net_running_; ++attempt) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
        if (sock >= 0) {
            break;
        }
        ESP_LOGW(TAG, "socket() failed (errno=%d), retry in 500ms", errno);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (sock < 0) {
        ESP_LOGE(TAG, "UDP socket unavailable; attention alerts disabled");
        net_running_ = false;
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kUdpPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind udp/%d failed (errno=%d); attention alerts disabled", kUdpPort, errno);
        close(sock);
        net_running_ = false;
        return;
    }
    // 500ms 接收超时：让任务有机会看到 net_running_ 的变化，不永久阻塞。
    struct timeval rcv_timeout = {};
    rcv_timeout.tv_sec = 0;
    rcv_timeout.tv_usec = 500 * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout, sizeof(rcv_timeout));
    sock_ = sock;
    ESP_LOGI(TAG, "Alert UDP listener on port %d", kUdpPort);

    char buf[512];
    while (net_running_) {
        struct sockaddr_in src = {};
        socklen_t src_len = sizeof(src);
        int len = recvfrom(sock, buf, sizeof(buf) - 1, 0, reinterpret_cast<struct sockaddr*>(&src),
                           &src_len);
        if (len <= 0) {
            continue;
        }
        buf[len] = '\0';
        char ip[16] = {0};
        inet_ntoa_r(src.sin_addr, ip, sizeof(ip));
        const int port = ntohs(src.sin_port);
        std::string payload(buf, static_cast<size_t>(len));
        // 不在网络任务里碰音频/显示/状态机，统一切回主任务处理。
        Application::GetInstance().Schedule(
            [payload = std::move(payload), ip = std::string(ip), port]() {
                AttentionAlert::GetInstance().HandlePacket(payload, ip.c_str(), port);
            });
    }
    sock_ = -1;
    close(sock);
}

void AttentionAlert::SendReply(const char* ip, int port, const std::string& json) {
    const int sock = sock_.load();
    if (sock < 0) {
        return;
    }
    struct sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, ip, &dst.sin_addr) != 1) {
        return;
    }
    sendto(sock, json.data(), json.size(), 0, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
}

// ---------------------------------------------------------------------------
// 报文处理 & 提醒状态机（全部运行在主任务）
// ---------------------------------------------------------------------------

void AttentionAlert::HandlePacket(const std::string& payload, const char* ip, int port) {
    cJSON* root = cJSON_ParseWithLength(payload.data(), payload.size());
    if (root == nullptr) {
        ESP_LOGW(TAG, "Bad JSON from %s:%d (%u bytes), ignored", ip, port,
                 static_cast<unsigned>(payload.size()));
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", false);
        cJSON_AddStringToObject(r, "error", "bad_json");
        SendReply(ip, port, JsonDump(r));
        return;
    }

    const std::string cmd = GetString(root, "cmd");
    const int64_t now = NowMs();

    if (cmd == "ping") {
        SendReply(ip, port, StatusJson());
    } else if (cmd == "attention") {
        if (celebrate_active_ || celebrate_pending_) {
            StopCelebration("superseded by attention");
        }
        std::string reason = GetString(root, "reason");
        if (reason.size() > kMaxReasonBytes) {
            reason.resize(kMaxReasonBytes);
        }
        if (reason.empty()) {
            reason = "WorkBuddy needs your confirmation";
        }
        int timeout = kDefaultTimeoutSec;
        const cJSON* jt = cJSON_GetObjectItemCaseSensitive(root, "timeout");
        if (cJSON_IsNumber(jt)) {
            timeout = jt->valueint;
        }
        timeout = std::clamp(timeout, kMinTimeoutSec, kMaxTimeoutSec);
        const std::string id = GetString(root, "id");
        const int64_t deadline = now + static_cast<int64_t>(timeout) * 1000;

        bool duplicate = false;
        bool extended = false;
        if (active_ || pending_) {
            if (!id.empty() && id == last_request_id_ && now - last_request_ms_ < kDedupMs) {
                duplicate = true;
                ESP_LOGI(TAG, "Duplicate attention ignored (id=%s)", id.c_str());
            } else {
                extended = true;
                if (active_) {
                    if (deadline > expire_ms_) {
                        expire_ms_ = deadline;
                    }
                } else {
                    if (deadline > pending_expire_ms_) {
                        pending_expire_ms_ = deadline;
                    }
                    pending_reason_ = reason;
                }
                last_request_ms_ = now;
                last_request_id_ = id;
                ESP_LOGI(TAG, "Attention extended (%s, %.100s)",
                         active_ ? "active" : "pending", reason.c_str());
            }
        } else {
            pending_ = true;
            pending_reason_ = reason;
            pending_expire_ms_ = deadline;
            last_request_ms_ = now;
            last_request_id_ = id;
            ESP_LOGI(TAG, "Attention queued: %.100s (timeout=%ds state=%d)", reason.c_str(),
                     timeout, static_cast<int>(Application::GetInstance().GetDeviceState()));
        }

        // 空闲时立刻起手，不等下一个 CLOCK_TICK，尽量缩短"弹出确认框 → 机器开口"的延迟。
        Evaluate(now);

        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", true);
        cJSON_AddStringToObject(r, "cmd", "attention");
        cJSON_AddStringToObject(r, "state",
                                active_ ? "active" : (pending_ ? "pending" : "idle"));
        cJSON_AddBoolToObject(r, "duplicate", duplicate);
        cJSON_AddBoolToObject(r, "extended", extended);
        cJSON_AddNumberToObject(r, "rounds", round_count_);
        const int64_t until = active_ ? expire_ms_ : (pending_ ? pending_expire_ms_ : now);
        cJSON_AddNumberToObject(r, "ttl_s",
                                static_cast<double>(std::max<int64_t>(0, until - now) / 1000));
        SendReply(ip, port, JsonDump(r));
    } else if (cmd == "celebrate") {
        std::string reason = GetString(root, "reason");
        if (reason.size() > kMaxReasonBytes) {
            reason.resize(kMaxReasonBytes);
        }
        if (reason.empty()) {
            reason = "WorkBuddy task done";
        }
        int timeout = kCelebrateDefaultTimeoutSec;
        const cJSON* jt = cJSON_GetObjectItemCaseSensitive(root, "timeout");
        if (cJSON_IsNumber(jt)) {
            timeout = jt->valueint;
        }
        timeout = std::clamp(timeout, kCelebrateMinTimeoutSec, kCelebrateMaxTimeoutSec);
        const std::string id = GetString(root, "id");
        const int64_t deadline = now + static_cast<int64_t>(timeout) * 1000;

        bool duplicate = false;
        if ((celebrate_active_ || celebrate_pending_) && !id.empty() && id == last_celebrate_id_ &&
            now - last_celebrate_ms_ < kCelebrateDedupMs) {
            duplicate = true;
            ESP_LOGI(TAG, "Duplicate celebrate ignored (id=%s)", id.c_str());
        } else {
            if (celebrate_active_ || celebrate_pending_) {
                StopCelebration("restarted by new celebrate");
            }
            // 任务已完成，之前的人工介入提醒不再需要（例如用户点完允许后任务跑完）
            if (active_ || pending_) {
                StopAlert("superseded by celebrate");
            }
            celebrate_pending_ = true;
            celebrate_reason_ = reason;
            celebrate_pending_expire_ms_ = deadline;
            last_celebrate_ms_ = now;
            last_celebrate_id_ = id;
            ESP_LOGI(TAG, "Celebrate queued: %.100s (timeout=%ds state=%d)", reason.c_str(), timeout,
                     static_cast<int>(Application::GetInstance().GetDeviceState()));
            // 空闲时立刻起手，不等下一个 CLOCK_TICK
            EvaluateCelebration(now);
        }

        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", true);
        cJSON_AddStringToObject(r, "cmd", "celebrate");
        cJSON_AddStringToObject(r, "state",
                                celebrate_active_ ? "active" : (celebrate_pending_ ? "pending" : "idle"));
        cJSON_AddBoolToObject(r, "duplicate", duplicate);
        const int64_t until = celebrate_active_
                                  ? celebrate_stop_ms_
                                  : (celebrate_pending_ ? celebrate_pending_expire_ms_ : now);
        cJSON_AddNumberToObject(r, "ttl_s",
                                static_cast<double>(std::max<int64_t>(0, until - now) / 1000));
        SendReply(ip, port, JsonDump(r));
    } else if (cmd == "wechat") {
        // 电脑端微信新消息（tools/wechat_watch.py）：
        //   首次（距上次首次 >= 10s）：提示音「来微信了」+ 云台轻点头 + OLED 滚动图标 2s；
        //   连续消息（10s 内）：不重复播报/点头，只让滚动图标重新滚 2s。
        //   设备忙（聆听/说话/配网/升级）时忽略，不打断当前交互，也不消耗"首次"资格。
        const DeviceState state = Application::GetInstance().GetDeviceState();
        const bool idle = (state == kDeviceStateIdle);
        const bool first = idle && (!has_wechat_alert_ || (now - last_wechat_alert_ms_ >= kWeChatBurstMs));
        int anim_s = 0;
        if (idle) {
            auto display = Board::GetInstance().GetDisplay();
            if (display != nullptr) {
                display->PlayWeChatNotice();
                anim_s = kWeChatAnimSec;
            }
            if (first) {
                has_wechat_alert_ = true;
                last_wechat_alert_ms_ = now;
                wechat_count_++;
                HeadMotion::GetInstance().OnWeChatNod();
            }
        }

        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", true);
        cJSON_AddStringToObject(r, "cmd", "wechat");
        cJSON_AddBoolToObject(r, "idle", idle);
        cJSON_AddBoolToObject(r, "first", first);
        cJSON_AddBoolToObject(r, "audio", first);
        cJSON_AddNumberToObject(r, "anim_s", anim_s);
        cJSON_AddNumberToObject(r, "count", wechat_count_);
        if (!idle) {
            cJSON_AddStringToObject(r, "note", "device busy; ignored");
        }
        // 先回包再播语音：PlaySound 会阻塞主任务约 1~2 秒，避免 PC 端等超时。
        SendReply(ip, port, JsonDump(r));

        if (idle && first) {
            ESP_LOGI(TAG, "WeChat first: sound + nod + icon (count=%d)", wechat_count_);
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_WECHAT_MSG);
        } else if (idle) {
            ESP_LOGI(TAG, "WeChat repeat: icon only (%.1fs since last)",
                     static_cast<double>(now - last_wechat_alert_ms_) / 1000.0);
        } else {
            ESP_LOGI(TAG, "WeChat ignored: device busy (state=%d)", static_cast<int>(state));
        }
    } else if (cmd == "servo") {
        // 调试用：在线调整俯仰静止位（度）。不带参数则只查当前值。
        const cJSON* jr = cJSON_GetObjectItemCaseSensitive(root, "pitch_rest");
        cJSON* r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "cmd", "servo");
        if (cJSON_IsNumber(jr)) {
            double want = jr->valuedouble;
            if (want < 10.0) want = 10.0;
            if (want > 170.0) want = 170.0;
            HeadMotion::GetInstance().SetPitchRestDeg(static_cast<float>(want));
            cJSON_AddBoolToObject(r, "ok", true);
            cJSON_AddNumberToObject(r, "pitch_rest", want);
        } else {
            cJSON_AddBoolToObject(r, "ok", false);
            cJSON_AddStringToObject(r, "error", "missing_pitch_rest");
        }
        cJSON_AddNumberToObject(r, "current_pitch_rest",
                                static_cast<double>(HeadMotion::GetInstance().PitchRestDeg()));
        SendReply(ip, port, JsonDump(r));
    } else if (cmd == "cancel") {
        const bool was_active = active_;
        const bool was_pending = pending_;
        const bool was_celebrating = celebrate_active_ || celebrate_pending_;
        StopAlert("cancelled by WorkBuddy");
        StopCelebration("cancelled by WorkBuddy");
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", true);
        cJSON_AddStringToObject(r, "cmd", "cancel");
        cJSON_AddBoolToObject(r, "was_active", was_active);
        cJSON_AddBoolToObject(r, "was_pending", was_pending);
        cJSON_AddBoolToObject(r, "was_celebrating", was_celebrating);
        SendReply(ip, port, JsonDump(r));
    } else {
        ESP_LOGW(TAG, "Unknown cmd '%.32s' from %s:%d", cmd.c_str(), ip, port);
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", false);
        cJSON_AddStringToObject(r, "error", "unknown_cmd");
        SendReply(ip, port, JsonDump(r));
    }

    cJSON_Delete(root);
}

std::string AttentionAlert::StatusJson() const {
    const int64_t now = NowMs();
    cJSON* r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddStringToObject(r, "cmd", "ping");
    cJSON_AddStringToObject(r, "fw", "attention-4");
    cJSON_AddNumberToObject(r, "state", static_cast<int>(Application::GetInstance().GetDeviceState()));
    cJSON_AddBoolToObject(r, "active", active_);
    cJSON_AddBoolToObject(r, "pending", pending_);
    cJSON_AddNumberToObject(r, "rounds", round_count_);
    cJSON_AddNumberToObject(r, "max_rounds", kMaxRounds);
    const int64_t until = active_ ? expire_ms_ : (pending_ ? pending_expire_ms_ : now);
    cJSON_AddNumberToObject(r, "ttl_s",
                            static_cast<double>(std::max<int64_t>(0, until - now) / 1000));
    if (active_) {
        cJSON_AddStringToObject(r, "reason", active_reason_.c_str());
    } else if (pending_) {
        cJSON_AddStringToObject(r, "reason", pending_reason_.c_str());
    }
    cJSON_AddNumberToObject(r, "pitch_rest",
                            static_cast<double>(HeadMotion::GetInstance().PitchRestDeg()));
    cJSON_AddNumberToObject(r, "wechat_count", wechat_count_);
    cJSON_AddBoolToObject(r, "wechat_first_armed",
                          !has_wechat_alert_ || (now - last_wechat_alert_ms_ >= kWeChatBurstMs));
    cJSON_AddStringToObject(r, "celebrate",
                            celebrate_active_ ? "active" : (celebrate_pending_ ? "pending" : "idle"));
    if (celebrate_active_ || celebrate_pending_) {
        const int64_t c_until = celebrate_active_ ? celebrate_stop_ms_ : celebrate_pending_expire_ms_;
        cJSON_AddNumberToObject(r, "celebrate_ttl_s",
                                static_cast<double>(std::max<int64_t>(0, c_until - now) / 1000));
        cJSON_AddStringToObject(r, "celebrate_reason", celebrate_reason_.c_str());
    }
    return JsonDump(r);
}

void AttentionAlert::Evaluate(int64_t now_ms) {
    const DeviceState state = Application::GetInstance().GetDeviceState();

    if (!active_ && pending_) {
        if (now_ms >= pending_expire_ms_) {
            StopAlert("expired while waiting for idle");
            return;
        }
        if (state != kDeviceStateIdle) {
            // 设备在聆听/说话/配网/升级：不打断现有流程，等回到 idle。
            return;
        }
        active_ = true;
        pending_ = false;
        active_reason_ = pending_reason_;
        expire_ms_ = pending_expire_ms_;
        round_count_ = 0;
        next_round_ms_ = now_ms;
        ESP_LOGI(TAG, "Alert start: %.100s (ttl=%llds)", active_reason_.c_str(),
                 static_cast<long long>((expire_ms_ - now_ms) / 1000));
    }

    if (!active_) {
        return;
    }
    if (state != kDeviceStateIdle) {
        StopAlert("device left idle (user responded or busy)");
        return;
    }
    if (now_ms >= expire_ms_) {
        StopAlert("ttl expired");
        return;
    }
    if (now_ms >= next_round_ms_) {
        StartRound(now_ms);
    }
}

void AttentionAlert::StartRound(int64_t now_ms) {
    round_count_++;
    next_round_ms_ = now_ms + kRoundGapMs;
    // 先起动作再播音：声音首包有几十毫秒延迟（与问候音同一经验）。
    HeadMotion::GetInstance().OnAlert();
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_ALERT_ATTENTION);
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        display->ShowAttentionOverlay(true);
    }
    ESP_LOGI(TAG, "Alert round %d/%d: sound + motion + overlay (%.80s)", round_count_,
             kMaxRounds, active_reason_.c_str());
    if (round_count_ >= kMaxRounds) {
        // 第 3 轮已经开始播放：把过期点提前到本轮结束后，由 Evaluate 统一停掉。
        expire_ms_ = std::min(expire_ms_, now_ms + kFinalHoldMs);
        ESP_LOGI(TAG, "Max rounds reached; will stop after this round (~%llds)",
                 static_cast<long long>(kFinalHoldMs / 1000));
    }
}

void AttentionAlert::StopAlert(const char* why) {
    if (!active_ && !pending_) {
        return;
    }
    const bool was_active = active_;
    const int rounds = round_count_;
    active_ = false;
    pending_ = false;
    expire_ms_ = 0;
    pending_expire_ms_ = 0;
    next_round_ms_ = 0;
    round_count_ = 0;
    if (was_active) {
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->ShowAttentionOverlay(false);
        }
    }
    ESP_LOGI(TAG, "Alert stopped: %s (was_active=%d rounds=%d)", why, was_active ? 1 : 0, rounds);
}

// ---------------------------------------------------------------------------
// 任务完成庆祝（celebrate）：一次性流程，不循环、不遮挡太久
// ---------------------------------------------------------------------------

void AttentionAlert::EvaluateCelebration(int64_t now_ms) {
    const DeviceState state = Application::GetInstance().GetDeviceState();

    if (!celebrate_active_ && celebrate_pending_) {
        if (now_ms >= celebrate_pending_expire_ms_) {
            StopCelebration("expired while waiting for idle");
            return;
        }
        if (state != kDeviceStateIdle) {
            // 设备在聆听/说话/配网/升级：不打断，等回到 idle 再播
            return;
        }
        StartCelebration(now_ms);
        return;
    }

    if (!celebrate_active_) {
        return;
    }
    if (state != kDeviceStateIdle) {
        StopCelebration("device left idle (user responded or busy)");
        return;
    }
    if (now_ms >= celebrate_stop_ms_) {
        StopCelebration("done");
    }
}

void AttentionAlert::StartCelebration(int64_t now_ms) {
    celebrate_active_ = true;
    celebrate_pending_ = false;
    celebrate_stop_ms_ = now_ms + kCelebrateDurationMs;
    ESP_LOGI(TAG, "Celebrate start: %.100s (ttl=%llds)", celebrate_reason_.c_str(),
             static_cast<long long>(kCelebrateDurationMs / 1000));

    // 顺序：先起烟花和舵机动作，再播语音（PlaySound 会阻塞主任务约 2 秒，
    // LVGL 烟花动画在独立任务里照常跑；声音播完回来刚好接着收尾）。
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        display->ShowCelebration(true);
    }
    HeadMotion::GetInstance().OnCelebrate();
    Application::GetInstance().PlaySound(Lang::Sounds::OGG_COMPLETE_DONE);
    ESP_LOGI(TAG, "Celebrate sound done");
}

void AttentionAlert::StopCelebration(const char* why) {
    if (!celebrate_active_ && !celebrate_pending_) {
        return;
    }
    const bool was_active = celebrate_active_;
    celebrate_active_ = false;
    celebrate_pending_ = false;
    celebrate_stop_ms_ = 0;
    celebrate_pending_expire_ms_ = 0;
    if (was_active) {
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->ShowCelebration(false);
        }
    }
    ESP_LOGI(TAG, "Celebrate stopped: %s (was_active=%d)", why, was_active ? 1 : 0);
}
