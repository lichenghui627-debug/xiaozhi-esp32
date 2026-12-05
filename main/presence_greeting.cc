#include "presence_greeting.h"

#include "application.h"
#include "assets/lang_config.h"
#include "hourly_chime.h"
#include "settings.h"

#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_log.h>
#include <esp_timer.h>

#include <cstdlib>
#include <string>
#include <string_view>

// HC-SR505 接线：VCC → 5V，GND → GND，OUT → PRESENCE_PIR_GPIO（本板 GPIO10）。
// 注意：模块标称 3.3V TTL 输出，但克隆版有 5V 直出的，接之前务必用万用表量 OUT。
//
// 为什么不用中断：PIR 输出会被风吹草动触发，中断里只能做最笨的判断；200ms 轮询
// 的功耗代价可以忽略，却能把"上升沿""无感应时长""冷却"这些小状态机写清楚。

#define TAG "PresenceGreeting"

namespace {

constexpr const char* kNvsNamespace = "presence";
constexpr const char* kKeyEnabled = "enabled";
constexpr const char* kKeyLastGreet = "last_greet";

constexpr int kPollIntervalMs = 200;

// 上升沿去抖：真实感应时 HC-SR505 的输出会保持约 8 秒，
// 而插拔杜邦线、共地抖动只会给出一个采样周期（200ms）的尖峰。
// 要求高电平连续维持 600ms 才认作一次到访，避免接线动作白吃冷却。
constexpr int kDebounceMs = 600;

// 悬空判定区间：既不是模块拉低的 0V，也不是模块输出的 ~3.1V。
// OUT 线断开、杜邦线内部断芯、面包板孔没夹紧，都会让引脚浮在这个区间乱飘。
constexpr int kFloatingLowMv = 150;
constexpr int kFloatingHighMv = 2800;

// 诊断心跳：每 10 秒一行电平快照。人坐着不动时也能判断传感器是否在输出。
constexpr int64_t kReportIntervalUs = 10LL * 1000000LL;

// 上电预热：HC-SR505 手册写 30-60 秒，取上限。
constexpr int kWarmupSec = 60;

// 无感应满该秒数才重新武装。人一直在场时输出反复跳变，但上升沿只消费一次。
constexpr int kRearmAbsenceSec = 30;

// 两次问候的最小间隔，用来兜住"人坐着不动被误判为离开"。
constexpr int kMinGapSec = 300;

// 早于该时间戳（2025-01-01 UTC）视为时间未同步：此时既判不了静音时段，也判不了
// 问候语该用早上/下午/晚上，干脆保持静默。
constexpr time_t kMinSyncedEpoch = 1735689600;

// 整点报时占用的时间窗：0 分 0-40 秒内不打招呼，避免两段音挤在一起。
constexpr int kChimeGuardSec = 40;

// 时间段 → 问候语音。符号由 gen_lang.py 从 assets/locales/en-US/greet_*.ogg 生成。
std::string_view GreetingSound(int hour) {
    if (hour >= 5 && hour < 11) {
        return Lang::Sounds::OGG_GREET_MORNING;
    }
    if (hour >= 11 && hour < 18) {
        return Lang::Sounds::OGG_GREET_AFTERNOON;
    }
    return Lang::Sounds::OGG_GREET_EVENING;
}

// 复用整点报时的静音时段配置，两处共用一套用户预期，不必再维护第二份。
bool InQuietHours(int hour) {
    auto& chime = HourlyChime::GetInstance();
    const int start = chime.quiet_start_hour();
    const int end = chime.quiet_end_hour();
    if (start == end) {
        return false;
    }
    if (start < end) {
        return hour >= start && hour < end;
    }
    return hour >= start || hour < end;  // 跨午夜，如 23 → 7
}

int64_t NowUs() { return esp_timer_get_time(); }

}  // namespace

PresenceGreeting& PresenceGreeting::GetInstance() {
    static PresenceGreeting instance;
    return instance;
}

PresenceGreeting::~PresenceGreeting() {
    if (timer_ != nullptr) {
        esp_timer_stop(timer_);
        esp_timer_delete(timer_);
        timer_ = nullptr;
    }
}

bool PresenceGreeting::Initialize(gpio_num_t pin) {
    if (pin == GPIO_NUM_NC) {
        ESP_LOGI(TAG, "No PIR pin defined for this board, presence greeting disabled");
        return false;
    }
    if (timer_ != nullptr) {
        return true;
    }
    pin_ = pin;

    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << static_cast<int>(pin_);
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    // 不下拉：模块是推挽输出，自己会把引脚拉到 0V。开下拉会掩盖"OUT 线断开"
    // 这种故障——断线和模块静默都会读成稳定的 0，只有悬空才表现为漂移。
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&cfg));
    digital_cfg_ = cfg;

    // [diag] 同一引脚再挂一路 ADC1，心跳里打印实际电压。
    // 数字量只能看出 0/1；悬空漂移在 1.xV、模块没供电恒 0V、输出卡在 5V 这几种
    // 故障在数字量上看起来完全一样，必须靠电压区分。
    const int pin_num = static_cast<int>(pin_);
    if (pin_num >= 1 && pin_num <= 10) {  // GPIO1..10 = ADC1_CH0..CH9
        adc_oneshot_unit_init_cfg_t adc_init = {};
        adc_init.unit_id = ADC_UNIT_1;
        if (adc_oneshot_new_unit(&adc_init, &adc_handle_) == ESP_OK) {
            adc_oneshot_chan_cfg_t chan = {};
            chan.atten = ADC_ATTEN_DB_12;
            chan.bitwidth = ADC_BITWIDTH_12;
            adc_channel_ = static_cast<adc_channel_t>(pin_num - 1);
            adc_ready_ = adc_oneshot_config_channel(adc_handle_, adc_channel_, &chan) == ESP_OK;
        }
    }

    Settings settings(kNvsNamespace, true);
    enabled_ = settings.GetBool(kKeyEnabled, true);
    const std::string stored = settings.GetString(kKeyLastGreet, "0");
    last_greet_epoch_ = static_cast<int64_t>(strtoll(stored.c_str(), nullptr, 10));

    start_us_ = NowUs();

    esp_timer_create_args_t args = {};
    args.callback = &PresenceGreeting::TickCallback;
    args.arg = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "presence_greet";
    args.skip_unhandled_events = true;
    ESP_ERROR_CHECK(esp_timer_create(&args, &timer_));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer_, kPollIntervalMs * 1000ULL));

    ESP_LOGI(TAG,
             "PIR on GPIO%d, enabled=%d, warm-up %ds, re-arm after %ds absence, min gap %ds, "
             "last greet epoch=%lld, adc=%d",
             static_cast<int>(pin_), enabled_, kWarmupSec, kRearmAbsenceSec,
             kMinGapSec, static_cast<long long>(last_greet_epoch_), adc_ready_ ? 1 : 0);
    return true;
}

int PresenceGreeting::ReadPinMillivolts() {
    if (!adc_ready_) {
        return -1;
    }
    int raw = 0;
    const esp_err_t err = adc_oneshot_read(adc_handle_, adc_channel_, &raw);
    // ADC 通道可能把 pin 切到模拟功能，读完立刻恢复数字输入，
    // 否则下一次 gpio_get_level 会一直读到 0，把真实信号抹掉。
    gpio_config(&digital_cfg_);
    if (err != ESP_OK) {
        return -1;
    }
    // 12 dB 衰减下满量程约 3100 mV。用来分辨"有没有信号"，不做精密测量。
    return raw * 3100 / 4095;
}

int PresenceGreeting::MedianMv() {
    int a = ReadPinMillivolts();
    int b = ReadPinMillivolts();
    int c = ReadPinMillivolts();
    // 三数取中，避开单次 ADC 噪声。
    if (a > b) { const int t = a; a = b; b = t; }
    if (b > c) { const int t = b; b = c; c = t; }
    if (a > b) { const int t = a; a = b; b = t; }
    return b;
}

void PresenceGreeting::SetEnabled(bool enabled) {
    enabled_ = enabled;
    Settings settings(kNvsNamespace, true);
    settings.SetBool(kKeyEnabled, enabled);
    ESP_LOGI(TAG, "Set enabled=%d", enabled);
}

void PresenceGreeting::TickCallback(void* arg) {
    if (arg != nullptr) {
        static_cast<PresenceGreeting*>(arg)->OnTick();
    }
}

void PresenceGreeting::OnTick() {
    const int64_t now_us = NowUs();
    // 先无条件采样：预热期间的波形也要看得见，否则"没反应"时无法区分
    // "传感器没输出"和"平台把它当噪声丢了"。
    const bool level = gpio_get_level(pin_) != 0;

    if (!warmup_done_) {
        if (now_us - start_us_ < static_cast<int64_t>(kWarmupSec) * 1000000LL) {
            if (now_us - last_report_us_ >= kReportIntervalUs) {
                last_report_us_ = now_us;
                ESP_LOGI(TAG, "Warm-up %llds/%ds, level=%d mv=%d",
                         static_cast<long long>((now_us - start_us_) / 1000000LL), kWarmupSec,
                         level ? 1 : 0, MedianMv());
            }
            return;
        }
        warmup_done_ = true;
        // 预热结束时的电平当作基线，避免把预热期间残留的高电平当成一次到访。
        last_level_ = level;
        high_since_us_ = level ? now_us : 0;
        pending_trigger_ = false;
        low_since_us_ = now_us;
        armed_ = false;
        last_report_us_ = now_us;
        ESP_LOGI(TAG, "Warm-up done (%ds), level=%d. Waiting %ds of absence to arm.", kWarmupSec,
                 level ? 1 : 0, kRearmAbsenceSec);
        return;
    }

    if (level != last_level_) {
        if (level) {
            // 上升沿先记下来，等去抖确认后再消费武装状态。
            high_since_us_ = now_us;
            pending_trigger_ = true;
            ESP_LOGI(TAG, "PIR rise (debouncing %dms, armed=%d)", kDebounceMs, armed_ ? 1 : 0);
        } else {
            // 高电平结束：太短的直接丢弃，不消耗武装、不写冷却。
            const int64_t pulse_ms = high_since_us_ != 0 ? (now_us - high_since_us_) / 1000LL : 0;
            if (pending_trigger_) {
                ESP_LOGW(TAG, "PIR pulse %lldms < %dms, ignored as glitch",
                         static_cast<long long>(pulse_ms), kDebounceMs);
            } else {
                ESP_LOGI(TAG, "PIR fall (held %lldms)", static_cast<long long>(pulse_ms));
            }
            high_since_us_ = 0;
            pending_trigger_ = false;
            low_since_us_ = now_us;
        }
        last_level_ = level;
    }

    // 去抖确认：高电平持续足够久，才认定是真实到访。
    if (pending_trigger_ && high_since_us_ != 0 &&
        now_us - high_since_us_ >= static_cast<int64_t>(kDebounceMs) * 1000LL) {
        pending_trigger_ = false;
        const int mv = MedianMv();
        if (mv > kFloatingLowMv && mv < kFloatingHighMv) {
            // 引脚在中间电压，只能是悬空。丢掉，别把干扰当成人。
            ESP_LOGW(TAG, "Rise ignored: pin floating (%dmV), check the OUT wire", mv);
            return;
        }
        ESP_LOGI(TAG, "PIR rise confirmed after %dms (mv=%d)", kDebounceMs, mv);
        OnPresence();
    }

    if (!level && !armed_ &&
        now_us - low_since_us_ >= static_cast<int64_t>(kRearmAbsenceSec) * 1000000LL) {
        armed_ = true;
        ESP_LOGI(TAG, "Re-armed after %ds of absence", kRearmAbsenceSec);
    }

    // 心跳：坐着不动时也能从日志看出传感器到底有没有在输出，以及卡在哪一条规则。
    if (now_us - last_report_us_ >= kReportIntervalUs) {
        last_report_us_ = now_us;
        const int mv = MedianMv();
        const bool floating = mv > kFloatingLowMv && mv < kFloatingHighMv;
        ESP_LOGI(TAG, "Poll level=%d mv=%d%s armed=%d cooldown=%llds state=%d", level ? 1 : 0, mv,
                 floating ? " FLOATING(out wire?)" : "", armed_ ? 1 : 0,
                 static_cast<long long>(CooldownRemainingSec(now_us)),
                 static_cast<int>(Application::GetInstance().GetDeviceState()));
    }

    // 手动测试挂起：等设备从聆听/说话回到空闲再补播，否则"打个招呼"永远被自己拦下。
    if (pending_greet_ &&
        Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        pending_greet_ = false;
        const time_t now = time(nullptr);
        if (now >= kMinSyncedEpoch) {
            last_greet_epoch_ = static_cast<int64_t>(now);
            PersistLastGreet(last_greet_epoch_);
        }
        last_greet_us_ = now_us;
        const std::string_view sound = GreetingSound(pending_greet_hour_);
        ESP_LOGI(TAG, "GreetNow playing (hour=%d)", pending_greet_hour_);
        Application::GetInstance().Schedule([sound]() {
            Application::GetInstance().PlaySound(sound);
            ESP_LOGI(TAG, "GreetNow played");
        });
    }
}

void PresenceGreeting::OnPresence() {
    const int64_t now_us = NowUs();

    if (!armed_) {
        // 人还在场：这次跳变属于同一个人的连续动作，静默丢弃。
        ESP_LOGI(TAG, "Motion ignored: not armed (already greeted this visit)");
        return;
    }

    // 只有"用户确实关掉了/确实在冷却/确实是深夜"这三种情况才消费掉武装状态；
    // 设备忙、时间没同步、撞上整点报时这类临时原因一律不消费，否则人站着不动
    // 就再也不会产生上升沿，一次"刚好在忙"会把整次到访永久吃掉。
    if (!enabled_) {
        armed_ = false;
        ESP_LOGI(TAG, "Skip: greeting disabled");
        return;
    }

    const int64_t cooldown_left = CooldownRemainingSec(now_us);
    if (cooldown_left > 0) {
        armed_ = false;
        ESP_LOGI(TAG, "Skip: cooldown %llds left", static_cast<long long>(cooldown_left));
        return;
    }

    const time_t now = time(nullptr);
    if (now < kMinSyncedEpoch) {
        ESP_LOGW(TAG, "Skip: time not synced (epoch=%lld), keeping armed",
                 static_cast<long long>(now));
        return;
    }

    // 时间戳在 ota.cc 里已经并入时区偏移，等价于"本地墙钟"，所以必须用 gmtime_r，
    // 用 localtime_r 会再叠加一次时区（与 hourly_chime 同一个坑）。
    struct tm tmv = {};
    gmtime_r(&now, &tmv);

    if (InQuietHours(tmv.tm_hour)) {
        armed_ = false;
        ESP_LOGI(TAG, "Skip: quiet hours (%02d:%02d)", tmv.tm_hour, tmv.tm_min);
        return;
    }
    if (tmv.tm_min == 0 && tmv.tm_sec < kChimeGuardSec) {
        ESP_LOGI(TAG, "Skip: hourly chime window, keeping armed");
        return;
    }
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(TAG, "Skip: device busy (state=%d), keeping armed",
                 static_cast<int>(Application::GetInstance().GetDeviceState()));
        return;
    }

    // 到这里才真正兑现这次到访：本次到访只问候一次，必须重新满足 30 秒无感应才再武装。
    armed_ = false;
    last_greet_us_ = now_us;
    last_greet_epoch_ = static_cast<int64_t>(now);
    PersistLastGreet(last_greet_epoch_);

    const int hour = tmv.tm_hour;
    const std::string_view sound = GreetingSound(hour);
    ESP_LOGI(TAG, "Greeting queued: %02d:%02d (local ogg playback)", hour, tmv.tm_min);

    // 定时器任务里不直接播音频，切回主任务，避免跟音频线程抢锁（与整点报时一致）。
    Application::GetInstance().Schedule([sound]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGW(TAG, "Greeting dropped: state changed before dispatch");
            return;
        }
        app.PlaySound(sound);
        ESP_LOGI(TAG, "Greeting played");
    });
}

bool PresenceGreeting::GreetNow() {
    const time_t now = time(nullptr);
    int hour = 12;
    if (now >= kMinSyncedEpoch) {
        struct tm tmv = {};
        gmtime_r(&now, &tmv);
        hour = tmv.tm_hour;
    }
    pending_greet_ = true;
    pending_greet_hour_ = hour;
    ESP_LOGI(TAG, "GreetNow queued (hour=%d), will play once idle", hour);
    return true;
}

int64_t PresenceGreeting::CooldownRemainingSec(int64_t now_us) const {
    const time_t now = time(nullptr);
    // 时间已同步且上次问候也留下了墙钟时间 → 用墙钟算，跨重启有效。
    if (now >= kMinSyncedEpoch && last_greet_epoch_ >= kMinSyncedEpoch) {
        const int64_t elapsed = static_cast<int64_t>(now) - last_greet_epoch_;
        const int64_t left = static_cast<int64_t>(kMinGapSec) - elapsed;
        return left > 0 ? left : 0;
    }
    // 时间没同步（刚开机）→ 退回单调时钟，保证同一次运行内不会连刷。
    const int64_t elapsed = (now_us - last_greet_us_) / 1000000LL;
    const int64_t left = static_cast<int64_t>(kMinGapSec) - elapsed;
    return left > 0 ? left : 0;
}

int PresenceGreeting::seconds_until_ready() const {
    if (!warmup_done_) {
        const int64_t elapsed = (NowUs() - start_us_) / 1000000LL;
        const int64_t left = static_cast<int64_t>(kWarmupSec) - elapsed;
        return left > 0 ? static_cast<int>(left) : 0;
    }
    return static_cast<int>(CooldownRemainingSec(NowUs()));
}

void PresenceGreeting::PersistLastGreet(int64_t epoch) {
    Settings settings(kNvsNamespace, true);
    // 用字符串存 64 位时间戳，绕开 2038 与 int32 溢出。
    settings.SetString(kKeyLastGreet, std::to_string(epoch));
}
