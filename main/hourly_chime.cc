#include "hourly_chime.h"

#include "application.h"
#include "board.h"
#include "settings.h"

#include <esp_log.h>

#include <cstdio>
#include <string>

#define TAG "HourlyChime"

namespace {

constexpr const char* kNvsNamespace = "chime";
constexpr const char* kKeyEnabled = "enabled";
constexpr const char* kKeyQuietStart = "quiet_start";
constexpr const char* kKeyQuietEnd = "quiet_end";

// 早于此时间戳（2025-01-01 00:00:00 UTC）视为时间尚未同步。
// 未同步时 time() 返回 1970 附近的小值，必须在这种状态下保持静默。
constexpr time_t kMinSyncedEpoch = 1735689600;

// 整点触发窗口（秒）：整个 0 分钟都算窗口。
// 实测整点撞上用户对话时会被判忙，15 秒窗口太窄——等设备回到空闲早过了窗口，
// 而且旧逻辑一判忙就占住小时槽，本小时彻底放弃。改为 60 秒窗口 + 不占槽等待。
constexpr int kTriggerWindowSec = 60;
constexpr uint64_t kTickIntervalUs = 5ULL * 1000 * 1000;

// 心跳日志节流：每秒拍一次 tick 时，仅当 tm_sec 小于该值才打印（每分钟一行）。
// 日志用于确认定时器存活、系统时间与输出音量三个关键量。
constexpr int kHeartbeatSecThreshold = 5;

// 注入文本后若服务器迟迟没有把状态推进到 speaking，用一次性定时器兜底回 idle，
// 避免设备卡在 connecting。定时器只创建一次，复用而非每次新建，避免泄漏。
esp_timer_handle_t g_connect_guard = nullptr;

void ConnectGuardCallback(void* /*arg*/) {
    Application::GetInstance().Schedule([]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateConnecting) {
            ESP_LOGW(TAG, "Chime channel timed out, back to idle");
            app.SetDeviceState(kDeviceStateIdle);
        }
    });
}

void ArmConnectGuard() {
    if (g_connect_guard == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = &ConnectGuardCallback;
        args.arg = nullptr;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "chime_guard";
        args.skip_unhandled_events = true;
        if (esp_timer_create(&args, &g_connect_guard) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create connect guard");
            g_connect_guard = nullptr;
            return;
        }
    }
    esp_timer_stop(g_connect_guard);
    esp_timer_start_once(g_connect_guard, 8ULL * 1000 * 1000);
}

}  // namespace

HourlyChime& HourlyChime::GetInstance() {
    static HourlyChime instance;
    return instance;
}

HourlyChime::~HourlyChime() {
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
        esp_timer_delete(timer_);
        timer_ = nullptr;
    }
}

void HourlyChime::Initialize() {
    Settings settings(kNvsNamespace, true);
    enabled_ = settings.GetBool(kKeyEnabled, true);
    quiet_start_ = settings.GetInt(kKeyQuietStart, 23);
    quiet_end_ = settings.GetInt(kKeyQuietEnd, 7);

    if (timer_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = &HourlyChime::TickCallback;
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "hourly_chime";
        args.skip_unhandled_events = true;
        esp_err_t err = esp_timer_create(&args, &timer_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create timer: %s", esp_err_to_name(err));
            timer_ = nullptr;
            return;
        }
    }
    if (!esp_timer_is_active(timer_)) {
        esp_timer_start_periodic(timer_, kTickIntervalUs);
    }
    ESP_LOGI(TAG, "Init enabled=%d quiet=%02d:00-%02d:00", enabled_, quiet_start_, quiet_end_);
}

void HourlyChime::SetEnabled(bool enabled) {
    enabled_ = enabled;
    Settings settings(kNvsNamespace, true);
    settings.SetBool(kKeyEnabled, enabled);
    ESP_LOGI(TAG, "Enabled=%d", enabled);
}

void HourlyChime::SetQuietHours(int start_hour, int end_hour) {
    if (start_hour < 0 || start_hour > 23 || end_hour < 0 || end_hour > 23) {
        ESP_LOGW(TAG, "Invalid quiet hours %d-%d", start_hour, end_hour);
        return;
    }
    quiet_start_ = start_hour;
    quiet_end_ = end_hour;
    Settings settings(kNvsNamespace, true);
    settings.SetInt(kKeyQuietStart, start_hour);
    settings.SetInt(kKeyQuietEnd, end_hour);
    ESP_LOGI(TAG, "Quiet hours=%02d:00-%02d:00", start_hour, end_hour);
}

bool HourlyChime::IsTimeSynced() const {
    return time(nullptr) >= kMinSyncedEpoch;
}

std::string HourlyChime::TimeString() const {
    time_t now = time(nullptr);
    if (now < kMinSyncedEpoch) {
        return std::string();
    }
    struct tm tmv = {};
    gmtime_r(&now, &tmv);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    return std::string(buf);
}

bool HourlyChime::InQuietHours(int hour) const {
    if (quiet_start_ == quiet_end_) {
        return false;
    }
    if (quiet_start_ < quiet_end_) {
        return hour >= quiet_start_ && hour < quiet_end_;
    }
    // 跨午夜，例如 23 → 7
    return hour >= quiet_start_ || hour < quiet_end_;
}

void HourlyChime::TickCallback(void* arg) {
    auto* self = static_cast<HourlyChime*>(arg);
    if (self == nullptr) {
        return;
    }

    time_t now = time(nullptr);
    struct tm tmv = {};
    // 注意：不使用 localtime_r。OTA 同步阶段已把时区偏移并入时间戳。
    gmtime_r(&now, &tmv);
    const bool synced = (now >= kMinSyncedEpoch);

    // 心跳：首次执行必打一行（证明定时器真的跑了），之后每分钟一行。
    // 顺带把输出音量打出来，便于排查“有动作但没声音”。
    if (!self->first_tick_logged_ || tmv.tm_sec < kHeartbeatSecThreshold) {
        self->first_tick_logged_ = true;
        int volume = -1;
        AudioCodec* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            volume = codec->output_volume();
        }
        ESP_LOGI(TAG, "Tick %02d:%02d:%02d epoch=%lld synced=%d enabled=%d state=%d vol=%d",
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (long long)now, synced ? 1 : 0,
                 self->enabled_ ? 1 : 0, (int)Application::GetInstance().GetDeviceState(), volume);
    }

    if (!self->enabled_ || !synced) {
        self->was_synced_ = false;
        return;
    }

    const bool just_synced = !self->was_synced_;
    if (just_synced) {
        self->was_synced_ = true;
        ESP_LOGI(TAG, "Time became available at %02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }

    if (!self->ShouldChime(tmv, now)) {
        return;
    }
    self->DoChime(tmv.tm_hour);
}

bool HourlyChime::ShouldChime(const struct tm& tmv, time_t now) {
    const time_t slot = now / 3600;

    if (tmv.tm_min != 0) {
        // 离开整点分钟：本小时始终没报成，说明整个窗口设备都忙，放弃而不是无限等
        if (tmv.tm_min == 1 && tmv.tm_sec < 10 && slot != last_chime_slot_) {
            last_chime_slot_ = slot;
            ESP_LOGW(TAG, "Give up this hour: device busy through the whole window");
        }
        return false;
    }
    if (tmv.tm_sec >= kTriggerWindowSec) {
        return false;
    }

    if (slot == last_chime_slot_) {
        return false;  // 本小时已处理过，防重复触发
    }

    if (InQuietHours(tmv.tm_hour)) {
        last_chime_slot_ = slot;
        ESP_LOGI(TAG, "Skip: quiet hours");
        return false;
    }

    // 关键改动：忙的时候只等待，不占槽。
    // 旧逻辑一判忙就占住小时槽，整点正好在对话就直接丢掉这一小时。
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(TAG, "Waiting for idle: state=%d at %02d:%02d:%02d",
                 (int)Application::GetInstance().GetDeviceState(),
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        return false;
    }

    return true;
}

void HourlyChime::DoChime(int hour) {
    const time_t now = time(nullptr);
    last_chime_slot_ = now / 3600;

    char text[192];
    // 措辞要明确：这是系统播报而不是用户提问，否则服务器 LLM 会去调用
    // self.chime.now 工具，形成"报时触发报时"的递归。缓冲区按 UTF-8 预留。
    std::snprintf(text, sizeof(text),
                  "系统整点自动播报。现在是%d点整，请直接播报当前时间，不要调用任何工具。", hour);

    // esp_timer 回调运行在定时器任务里，协议与状态机只能在主任务操作，必须切线程
    Application::GetInstance().Schedule([message = std::string(text)]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGW(TAG, "Chime dropped: state changed before dispatch");
            return;
        }
        if (!app.EnsureAudioChannel()) {
            ESP_LOGW(TAG, "Chime dropped: audio channel unavailable");
            return;
        }
        ArmConnectGuard();
        if (!app.InjectUserText(message)) {
            ESP_LOGW(TAG, "Chime dropped: inject failed");
        }
    });

    ESP_LOGI(TAG, "Chime queued: %s", text);
}

bool HourlyChime::ChimeNow() {
    if (!IsTimeSynced()) {
        ESP_LOGW(TAG, "Chime now refused: time not synced");
        return false;
    }
    // 防自我递归：服务器 LLM 可能把播报请求解读成"调用 self.chime.now"，
    // 若此时放行就会在报时进行中再排一次报时。只有空闲态才允许触发。
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGW(TAG, "Chime now skipped: device busy");
        return false;
    }
    time_t now = time(nullptr);
    struct tm tmv = {};
    gmtime_r(&now, &tmv);
    DoChime(tmv.tm_hour);
    return true;
}
