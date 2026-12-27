#include "head_motion.h"

#include "application.h"  // 待机偷看要先确认整机处于 idle

#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>

static const char* TAG = "HeadMotion";

// ---- 机械标定（只影响"朝哪个方向动"，接线与引脚在 boards/<board>/config.h）----
// 注意：不要在这里 include 板级 config.h——main/ 不在板级目录的 include 路径里，
// 之前的 presence 模块就是因为这个原因静默回落成 -1。这里只放本模块自用的标定量。
//
// 决定"低头"对应角度变大还是变小。
// 实测反馈（run #20）：命令角增大 -> 低头，所以此处为 +1。
// 与下面 kPitchTrimDeg 的符号是绑定的：两者一起翻，别只改一个。
#define HEAD_PITCH_NOD_SIGN (1)

// 180° 舵机常见行程：500~2500us。若用的是 1000~2000us 的窄行程型号，改这里。
#define HEAD_SERVO_MIN_US 500
#define HEAD_SERVO_MAX_US 2500

namespace {

// LEDC 资源：避开 LED 用的 TIMER_1/CHANNEL_0，也避开 backlight 的 TIMER_0/CHANNEL_0
constexpr ledc_mode_t kSpeedMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kTimer = LEDC_TIMER_2;
constexpr ledc_channel_t kYawChannel = LEDC_CHANNEL_2;
constexpr ledc_channel_t kPitchChannel = LEDC_CHANNEL_3;
constexpr ledc_timer_bit_t kResolution = LEDC_TIMER_13_BIT;
constexpr int kFrequencyHz = 50;                       // 舵机标准 50Hz
constexpr uint32_t kPeriodUs = 1000000 / kFrequencyHz;  // 20000us
constexpr uint32_t kDutyMax = (1u << 13) - 1;           // 8191

constexpr int kTickMs = 20;                  // 动作引擎节拍
constexpr float kCenter = 90.0f;             // 水平（yaw）中位角度
constexpr float kMaxSlewPerTick = 4.5f;      // ≈225°/s，防止换动作时舵机被拽飞

// 俯仰（pitch）静止位标定。
// 实测（run #20）：静止位 125° 比 90° 更低 —— 故障方向确认，这个轴"角度增大 = 低头"。
// 抬头角 = 静止位相对 90° 的偏移：90 + kPitchTrimDeg。
// 2026-12-27 排查结论：静止杂音来自俯仰轴静止保持时的舵机微调（压一下后不响、动作后复现），
// 与角度限位无关；运行时可经 UDP 4210 的 servo 指令在线微调静止位（见 SetPitchRestDeg）。
// 2026-12-27 现场扫掠（72→84° 步进 2°，经 UDP servo 指令）后用 78° 静止位（抬头 12°）杂音最小；
// 运行时可经 UDP 4210 的 servo 指令继续在线微调（见 SetPitchRestDeg）。
// 正数 = 低头方向偏移，负数 = 抬头方向偏移。
// 如果换机重装后方向又变了，这个值和上面的 HEAD_PITCH_NOD_SIGN 要一起翻。
constexpr float kPitchTrimDeg = -12.0f;
// 运行时俯仰静止位（度）：SetPitchRestDeg 可改，默认 90 + kPitchTrimDeg = 78°。
float g_pitch_rest = kCenter + kPitchTrimDeg;

// 唤醒点头：先抬头示意 -> 低头 16° -> 回弹 -> 归中。时长已按需求整体 ×2（2026-12-05）
constexpr float kNodDepth = 16.0f;
constexpr float kNodYaw = 3.0f;
constexpr float kWakeLift = 16.0f;   // 起手的抬头幅度，让"我醒了"能被看见
constexpr int kWakeLiftMs = 400;
constexpr int kNodDownMs = 300;
constexpr int kNodHoldMs = 180;
constexpr int kNodUpMs = 520;

// 说话轻动：水平摆幅按需求 +10°（4 -> 14），时长 ×2。
// 摆幅变大后仍保持"动一下、停一下"，所以间隔也同步放大，不然会连成持续摇头。
constexpr float kSpeakPitch = 3.5f;
constexpr float kSpeakYaw = 10.0f;   // 14 太像"一直在否定你"，回到 10
constexpr int kSpeakMs = 760;
constexpr int kSpeakMinGapMs = 1400;
constexpr int kSpeakMaxGapMs = 3200;
constexpr int kSpeakMaxPerSentence = 3;
// 中文 TTS 大约 5.5 字/秒，用来把"这句多长"换算成动作排布（语速，非动作时长）
constexpr int kMsPerChar = 180;

constexpr int kCenterMs = 840;               // 归中时长 ×2

// 人体感应问候动作：与"早上好呀，我在呢"这类语音（约 1.5~2s）同长度。
// 结构是"抬眼看人 -> 左右各摆一次 -> 回中"，全程不低头：
// 语音在说"我在呢"，头部却往下沉，看起来像心虚，所以这里只往上抬。
constexpr float kGreetLift = 20.0f;          // 抬头幅度，比唤醒的 16° 再明显一点
constexpr float kGreetYaw = 14.0f;           // 左右摆幅
constexpr float kGreetLiftSettle = 12.0f;    // 摆头时保持的抬头量（略回收，避免顶限位）
constexpr int kGreetLookMs = 540;
constexpr int kGreetSwingLMs = 1000;
constexpr int kGreetSwingRMs = 1560;
constexpr int kGreetBackMs = 2200;

// WorkBuddy 人工介入提醒动作：抬头 18° + 左右各 22° 张望，合计 2.9 秒后回中。
// 与提示音同拍触发，每 9 秒重复一轮直到被响应/取消/超时（见 attention_alert.cc）。
constexpr float kAlertLift = 18.0f;
constexpr float kAlertYaw = 22.0f;
constexpr int kAlertLookMs = 520;      // 抬头偏向一侧
constexpr int kAlertSwingRMs = 1040;   // 甩向另一侧
constexpr int kAlertSwingLMs = 1560;   // 再甩回来
constexpr int kAlertSettleMs = 2150;   // 缓一下
constexpr int kAlertTotalMs = 2900;    // 回中收尾

// WorkBuddy 任务完成庆祝动作：仰头左右欢快摇摆两次，最后轻轻点一下头回中，合计 3.0 秒。
// 与完成语音「主人，任务已经完成啦」和 OLED 烟花特效同拍触发（见 attention_alert.cc）。
constexpr float kCelebrateLift = 18.0f;      // 仰头幅度，和提醒一样明显
constexpr float kCelebrateYaw = 16.0f;       // 左右摆幅，小于张望的 22°，是"开心"不是"找人"
constexpr float kCelebrateNodDown = 4.0f;    // 结尾轻点头的低头量
constexpr int kCelebrateSwing1Ms = 420;      // 仰头甩向一侧
constexpr int kCelebrateSwing2Ms = 980;      // 甩向另一侧
constexpr int kCelebrateSwing3Ms = 1540;     // 再摆回来
constexpr int kCelebrateSwing4Ms = 2100;     // 回收一点
constexpr int kCelebrateNodMs = 2500;        // 轻点头
constexpr int kCelebrateTotalMs = 3000;      // 回中收尾

// 电脑端微信新消息提醒：轻点一下头。幅度只有唤醒点头的一半不到，不惊扰人。
constexpr float kWeChatNodDepth = 7.0f;
constexpr int kWeChatNodDownMs = 180;
constexpr int kWeChatNodHoldMs = 120;
constexpr int kWeChatNodTotalMs = 520;

// 待机"偷看"：小动物式的小幅侧头 + 明显抬头，抬到位停 3 秒再缓缓回中，合计 5.1 秒。
// 起手时机不按时间，而是由"完整看过的眼睛页次数"驱动：每出现 5~8 次做一次
// （见 OnStandbyEyePageEnd）。一轮 3 分钟（眼睛 1 分钟 + 时钟 2 分钟），
// 所以实际是 15~24 分钟偷看一次。
constexpr float kPeekTurn = 14.0f;
constexpr float kPeekLift = 20.0f;           // 抬头幅度（原来 13°，实物上几乎看不出来）
constexpr int kPeekRiseMs = 900;             // 抬到位
constexpr int kPeekHoldEndMs = 4200;         // 停留到 4.2s，即抬到位后停约 3.3 秒
constexpr int kPeekTotalMs = 5100;           // 回中收尾
// 眼睛页至少要完整显示这么久才计入"出现一次"。待机页整页 60 s，
// 说话打断后回到待机的那几秒不算，否则聊天一多，偷看就会被刷成每回合一次。
constexpr int kEyePageMinMs = 45000;

// 思考姿态：用户说完话、AI 还没开口的那段空档。
// 慢速小幅仰头 + 左右转向，每段 1.3s，一个循环 3.9s，循环播放直到 TTS 开始。
// 幅度刻意做小：目的是"看得出在想"，不是摇头。
constexpr float kThinkTurn = 9.0f;           // 水平转向幅度
constexpr float kThinkLift = 14.0f;          // 仰头幅度（正值代表抬头），太小会看不出"在想"
constexpr int kThinkSegMs = 1300;
// 起手延迟：静默必须持续这么久才认定"用户说完了"。
// 没有这道过滤，VAD 的 200ms 抖动会让思考姿态反复起手/取消，看着像抽搐。
constexpr int kThinkDelayMs = 800;

inline float PitchAngle(float tilt_down) {
    // tilt_down > 0 表示低头；绕 g_pitch_rest 这个"装配零点"摆动
    return g_pitch_rest + static_cast<float>(HEAD_PITCH_NOD_SIGN) * tilt_down;
}

}  // namespace

void HeadMotion::Initialize(gpio_num_t yaw_pin, gpio_num_t pitch_pin) {
    if (initialized_) {
        return;
    }
    if (yaw_pin == GPIO_NUM_NC || pitch_pin == GPIO_NUM_NC) {
        ESP_LOGW(TAG, "Head motion disabled (yaw=%d pitch=%d)", static_cast<int>(yaw_pin),
                 static_cast<int>(pitch_pin));
        return;
    }

    ledc_timer_config_t timer_cfg = {};
    timer_cfg.speed_mode = kSpeedMode;
    timer_cfg.duty_resolution = kResolution;
    timer_cfg.timer_num = kTimer;
    timer_cfg.freq_hz = kFrequencyHz;
    timer_cfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    const ledc_channel_t channels[2] = {kYawChannel, kPitchChannel};
    const gpio_num_t pins[2] = {yaw_pin, pitch_pin};
    for (int i = 0; i < 2; i++) {
        ledc_channel_config_t channel_cfg = {};
        channel_cfg.gpio_num = pins[i];
        channel_cfg.speed_mode = kSpeedMode;
        channel_cfg.channel = channels[i];
        channel_cfg.intr_type = LEDC_INTR_DISABLE;
        channel_cfg.timer_sel = kTimer;
        channel_cfg.duty = 0;
        channel_cfg.hpoint = 0;
        ESP_ERROR_CHECK(ledc_channel_config(&channel_cfg));
    }

    // 上电先给静止位，舵机从"无信号"切到"有信号"时的冲击最小。
    // 俯仰用 g_pitch_rest（含抬高补偿），不是裸 90°，否则开机就是低头姿态。
    yaw_ = written_yaw_ = kCenter;
    pitch_ = written_pitch_ = g_pitch_rest;
    WriteChannel(kYawChannel, kCenter);
    WriteChannel(kPitchChannel, g_pitch_rest);

    initialized_ = true;

    xTaskCreate(&HeadMotion::TaskEntry, "head_motion", 3072, this, 3, &task_);
    ESP_LOGI(TAG, "Head motion ready: yaw=GPIO%d pitch=GPIO%d pulse=%d~%dus nod_sign=%d trim=%.0f",
             static_cast<int>(yaw_pin), static_cast<int>(pitch_pin), HEAD_SERVO_MIN_US,
             HEAD_SERVO_MAX_US, HEAD_PITCH_NOD_SIGN, kPitchTrimDeg);
}

void HeadMotion::TaskEntry(void* arg) {
    auto self = static_cast<HeadMotion*>(arg);
    while (true) {
        self->Step();
        vTaskDelay(pdMS_TO_TICKS(kTickMs));
    }
}

void HeadMotion::OnWake() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    const Key keys[4] = {
        // 先抬头：这是"被叫到"的第一反应，比直接低头更像有反应
        {kCenter + kNodYaw * 0.6f, PitchAngle(-kWakeLift), kWakeLiftMs},
        {kCenter + kNodYaw, PitchAngle(kNodDepth), kWakeLiftMs + kNodDownMs},
        {kCenter + kNodYaw * 0.5f, PitchAngle(kNodDepth * 0.15f),
         kWakeLiftMs + kNodDownMs + kNodHoldMs},
        {kCenter, g_pitch_rest, kWakeLiftMs + kNodDownMs + kNodHoldMs + kNodUpMs},
    };
    if (StartGesture(keys, 4, kPriorityNod)) {
        ESP_LOGI(TAG, "Wake nod");
    }
}

void HeadMotion::OnPresenceGreet() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    const Key keys[4] = {
        // 先抬眼"看到人"，再左右各摆一次，最后回中。
        {kCenter + 3.0f, PitchAngle(-kGreetLift), kGreetLookMs},
        {kCenter + kGreetYaw, PitchAngle(-kGreetLiftSettle), kGreetSwingLMs},
        {kCenter - kGreetYaw, PitchAngle(-kGreetLiftSettle), kGreetSwingRMs},
        {kCenter, g_pitch_rest, kGreetBackMs},
    };
    if (StartGesture(keys, 4, kPriorityNod)) {
        ESP_LOGI(TAG, "Presence greet motion");
    }
}

void HeadMotion::OnAlert() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    // WorkBuddy 人工介入提醒：先抬头，再快速左右张望两次，像在找人帮忙，
    // 最后回中。幅度明显大于说话轻动，但仍在安全行程内（抬头 18°、摆幅 22°），
    // 全程 smoothstep，起止速度为零，不会突兀跳变。
    const Key keys[5] = {
        {kCenter - kAlertYaw, PitchAngle(-kAlertLift), kAlertLookMs},
        {kCenter + kAlertYaw, PitchAngle(-kAlertLift * 0.8f), kAlertSwingRMs},
        {kCenter - kAlertYaw, PitchAngle(-kAlertLift), kAlertSwingLMs},
        {kCenter + kAlertYaw * 0.35f, PitchAngle(-kAlertLift * 0.55f), kAlertSettleMs},
        {kCenter, g_pitch_rest, kAlertTotalMs},
    };
    if (StartGesture(keys, 5, kPriorityAlert)) {
        ESP_LOGI(TAG, "Attention alert motion");
    }
}

void HeadMotion::OnCelebrate() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    // 任务完成庆祝：抬头左右摇摆两下（开心），最后轻轻点一下头收尾。
    // 全程 smoothstep、起止速度为零；角度都在已验证的安全行程内。
    const Key keys[6] = {
        {kCenter + kCelebrateYaw * 0.55f, PitchAngle(-kCelebrateLift), kCelebrateSwing1Ms},
        {kCenter - kCelebrateYaw, PitchAngle(-kCelebrateLift * 0.7f), kCelebrateSwing2Ms},
        {kCenter + kCelebrateYaw, PitchAngle(-kCelebrateLift * 0.7f), kCelebrateSwing3Ms},
        {kCenter - kCelebrateYaw * 0.5f, PitchAngle(-kCelebrateLift * 0.9f), kCelebrateSwing4Ms},
        {kCenter, PitchAngle(kCelebrateNodDown), kCelebrateNodMs},
        {kCenter, g_pitch_rest, kCelebrateTotalMs},
    };
    if (StartGesture(keys, 6, kPriorityCelebrate)) {
        ESP_LOGI(TAG, "Celebrate motion (task done)");
    }
}

void HeadMotion::OnWeChatNod() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    // 轻点一下头：低头 7° -> 停 120ms -> 抬回静止位，总 520ms，全程 smoothstep。
    const Key keys[3] = {
        {kCenter, PitchAngle(kWeChatNodDepth), kWeChatNodDownMs},
        {kCenter, PitchAngle(kWeChatNodDepth), kWeChatNodDownMs + kWeChatNodHoldMs},
        {kCenter, g_pitch_rest, kWeChatNodTotalMs},
    };
    if (StartGesture(keys, 3, kPriorityNod)) {
        ESP_LOGI(TAG, "WeChat notice nod");
    }
}

void HeadMotion::OnStandbyEyePageStart() {
    if (!initialized_ || !enabled_) {
        return;
    }
    eye_page_visible_ = true;
    eye_page_start_ms_ = esp_timer_get_time() / 1000;
    // 计数已经攒够的话，动作就落在这一页的开头——正是"偷偷抬眼看一下"的时机。
    // 真正写 PWM 交给动作任务的下一拍，这里跑在 LVGL 任务里。
}

void HeadMotion::OnStandbyEyePageEnd() {
    if (eye_page_start_ms_ == 0) {
        return;
    }
    const int64_t shown_ms = esp_timer_get_time() / 1000 - eye_page_start_ms_;
    eye_page_start_ms_ = 0;
    eye_page_visible_ = false;

    // 短停留不计：说完一句话回到待机也会从眼睛页开头重来，几秒钟就被打断，
    // 这种"半页"如果也计数，聊天频繁时偷看会变成每个回合一次。
    if (shown_ms < kEyePageMinMs) {
        return;
    }
    if (peek_target_ <= 0) {
        peek_target_ = 5 + static_cast<int>(esp_random() % 4);
    }
    if (++eye_page_count_ < peek_target_) {
        ESP_LOGI(TAG, "Eye page %d/%d (%d ms)", eye_page_count_, peek_target_,
                 static_cast<int>(shown_ms));
        return;
    }
    // 攒够了：清零并把目标重新抽签，动作挂起到下一次眼睛页出现。
    eye_page_count_ = 0;
    peek_target_ = 5 + static_cast<int>(esp_random() % 4);
    peek_pending_ = true;
    ESP_LOGI(TAG, "Eye pages done, peek armed (next in %d pages)", peek_target_);
}

void HeadMotion::StartStandbyPeek() {
    // "偷偷观察主人"：慢慢侧头抬眼看 -> 停住打量 -> 微调 -> 缓缓回位。
    // 抬到位后停约 3.3 秒，是"看了一会儿"，而不只是扫一眼；这是本次改动的重点。
    // 停留段留 1~2° 的呼吸式微动：完全静止像卡住，动多了又变成摇头。
    const Key keys[5] = {
        {kCenter - kPeekTurn, PitchAngle(-kPeekLift), kPeekRiseMs},
        {kCenter - kPeekTurn - 2.0f, PitchAngle(-kPeekLift - 1.5f), 1900},
        {kCenter - kPeekTurn + 1.5f, PitchAngle(-kPeekLift + 1.0f), 3200},
        {kCenter - kPeekTurn, PitchAngle(-kPeekLift), kPeekHoldEndMs},
        {kCenter, g_pitch_rest, kPeekTotalMs},
    };
    if (StartGesture(keys, 5, kPriorityPeek)) {
        ESP_LOGI(TAG, "Standby peek (lift %.0f deg)", kPeekLift);
    }
}

void HeadMotion::OnSpeakingStart() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    thinking_ = false;  // 有结果了，思考姿态到此为止
    speaking_ = true;
    speak_budget_ = 1;
    speak_gap_ms_ = kSpeakMinGapMs;
    // 留一点起手时间：TTS 刚开始那一瞬间经常还在等首包（时长 ×2 后改为 600ms）
    next_speak_ms_ = esp_timer_get_time() / 1000 + 600;
}

void HeadMotion::OnSentenceStart(int char_count) {
    if (!initialized_ || !enabled_ || !speaking_) {
        return;
    }
    if (char_count <= 0) {
        char_count = 1;
    }
    // 这句大概会被念多久 -> 排布动作次数与间隔，让动作跟着句子走而不是一直抖。
    int frame_ms = std::min(std::max(char_count * kMsPerChar, 900), 6000);
    int budget = std::clamp(char_count / 10 + 1, 1, kSpeakMaxPerSentence);
    speak_budget_ = budget;
    speak_gap_ms_ = std::clamp(frame_ms / budget, kSpeakMinGapMs, kSpeakMaxGapMs);
}

void HeadMotion::OnQuiet() {
    speaking_ = false;
    speak_budget_ = 0;
    thinking_ = false;
}

void HeadMotion::OnIdle() {
    if (!initialized_) {
        return;
    }
    speaking_ = false;
    speak_budget_ = 0;
    thinking_ = false;
    // 思考姿态属于"可以随时打断"的动作：回合结束了就立刻归位，不必把这一段演完
    if (playing_ && gesture_priority_ == kPriorityThink) {
        playing_ = false;
        gesture_priority_ = 0;
    }
    if (!playing_ || gesture_priority_ <= kPriorityCenter) {
        StartCenter();
    } else {
        // 点头/自检还没做完，等它做完再归中
        center_pending_ = true;
    }
}

void HeadMotion::OnThinking() {
    if (!initialized_ || !enabled_ || thinking_) {
        return;
    }
    // 只置标志，由动作任务在下一个 20ms 节拍起手，避免在音频/协议回调里写 PWM
    thinking_ = true;
    think_at_ms_ = esp_timer_get_time() / 1000 + kThinkDelayMs;
    center_pending_ = false;
    ESP_LOGI(TAG, "Thinking armed (%.1fs)", kThinkDelayMs / 1000.0f);
}

void HeadMotion::OnThinkingCancel() {
    if (!initialized_ || !thinking_) {
        return;
    }
    thinking_ = false;
    ESP_LOGI(TAG, "Thinking cancelled");
    // 正在演思考姿态时直接切回静止，不硬切角度：StartCenter 从当前位置平滑插值
    if (playing_ && gesture_priority_ == kPriorityThink) {
        playing_ = false;
        StartCenter();
    }
}

void HeadMotion::SetEnabled(bool on) {
    enabled_ = on;
    ESP_LOGI(TAG, "Head motion %s", on ? "enabled" : "disabled");
    if (!on) {
        speaking_ = false;
        speak_budget_ = 0;
        thinking_ = false;
        center_pending_ = false;
        playing_ = false;
        yaw_ = kCenter;
        pitch_ = g_pitch_rest;
        WriteChannel(kYawChannel, kCenter);
        WriteChannel(kPitchChannel, g_pitch_rest);
        written_yaw_ = kCenter;
        written_pitch_ = g_pitch_rest;
    }
}

void HeadMotion::SelfTest() {
    if (!initialized_ || !enabled_) {
        return;
    }
    center_pending_ = false;
    const Key keys[4] = {
        {kCenter - 25.0f, g_pitch_rest, 1200},
        {kCenter + 25.0f, PitchAngle(12.0f), 2600},
        {kCenter, PitchAngle(-6.0f), 3800},
        {kCenter, g_pitch_rest, 5000},
    };
    StartGesture(keys, 4, kPrioritySelfTest);
    ESP_LOGI(TAG, "Self test sweep");
}

void HeadMotion::CenterNow() {
    if (!initialized_) {
        return;
    }
    playing_ = false;
    center_pending_ = false;
    yaw_ = kCenter;
    pitch_ = g_pitch_rest;
    written_yaw_ = kCenter;
    written_pitch_ = g_pitch_rest;
    WriteChannel(kYawChannel, kCenter);
    WriteChannel(kPitchChannel, g_pitch_rest);
}

void HeadMotion::SetPitchRestDeg(float deg) {
    if (!initialized_) {
        return;
    }
    deg = std::clamp(deg, 10.0f, 170.0f);
    g_pitch_rest = deg;
    ESP_LOGI(TAG, "Pitch rest set to %.1f deg", deg);
    // 说话/思考/归中这类低优先级动作直接让位，平滑归到新静止位；
    // 点头/提醒/庆祝/自检让它演完，自然回新静止位，不硬切。
    if (!playing_ || gesture_priority_ <= kPrioritySpeak) {
        playing_ = false;
        center_pending_ = false;
        StartCenter();
    }
}

float HeadMotion::PitchRestDeg() const {
    return g_pitch_rest;
}

bool HeadMotion::StartGesture(const Key* keys, int count, int priority) {
    if (!initialized_ || !enabled_ || count <= 0 || count > kMaxKeys - 1) {
        return false;
    }
    // 低优先级不打断高优先级：点头不会被说话轻动撕碎
    if (playing_ && priority < gesture_priority_) {
        return false;
    }
    keys_[0] = {yaw_, pitch_, 0};
    for (int i = 0; i < count; i++) {
        keys_[i + 1] = keys[i];
    }
    key_count_ = count + 1;
    gesture_start_ms_ = esp_timer_get_time() / 1000;
    gesture_priority_ = priority;
    playing_ = true;
    return true;
}

void HeadMotion::StartCenter() {
    if (std::fabs(yaw_ - kCenter) < 0.2f && std::fabs(pitch_ - g_pitch_rest) < 0.2f) {
        playing_ = false;
        yaw_ = kCenter;
        pitch_ = g_pitch_rest;
        return;
    }
    const Key keys[1] = {{kCenter, g_pitch_rest, kCenterMs}};
    StartGesture(keys, 1, kPriorityCenter);
}

void HeadMotion::PlaySpeakGesture(int64_t now) {
    speak_budget_--;
    next_speak_ms_ = now + speak_gap_ms_;
    speak_dir_ = -speak_dir_;
    float yaw_offset = (speak_dir_ > 0 ? 1.0f : -1.0f) * kSpeakYaw;
    const Key keys[2] = {
        {kCenter + yaw_offset, PitchAngle(kSpeakPitch), kSpeakMs / 2},
        {kCenter, g_pitch_rest, kSpeakMs},
    };
    StartGesture(keys, 2, kPrioritySpeak);
}

void HeadMotion::PlayThinkStep() {
    // 每轮换一个方向起手，免得看起来像被风吹的单摆
    think_phase_ ^= 1;
    const float dir = (think_phase_ == 0) ? 1.0f : -1.0f;
    const Key keys[3] = {
        // 先慢速抬头并向一侧转
        {kCenter + dir * kThinkTurn, PitchAngle(-kThinkLift), kThinkSegMs},
        // 再缓缓移到另一侧，仰头略多一点点
        {kCenter - dir * kThinkTurn * 0.7f, PitchAngle(-kThinkLift * 1.25f), kThinkSegMs * 2},
        // 收在中间偏一点，方便下一轮接着摆
        {kCenter + dir * kThinkTurn * 0.25f, PitchAngle(-kThinkLift * 0.85f), kThinkSegMs * 3},
    };
    StartGesture(keys, 3, kPriorityThink);
}

void HeadMotion::Step() {
    if (!initialized_ || !enabled_) {
        return;
    }
    const int64_t now = esp_timer_get_time() / 1000;

    // 1) 空闲时决定是否起一个新动作；不做任何"自动振荡"
    if (!playing_) {
        if (center_pending_) {
            center_pending_ = false;
            StartCenter();
        } else if (speaking_ && speak_budget_ > 0 && now >= next_speak_ms_) {
            PlaySpeakGesture(now);
        } else if (thinking_ && !speaking_ && now >= think_at_ms_) {
            // 思考姿态是"慢循环"，只在没有更高优先级动作时续上
            PlayThinkStep();
        } else if (peek_pending_ && eye_page_visible_) {
            // 待机偷看：只在眼睛页显示期间起手。攒够次数后一直挂着，
            // 等到下一次眼睛页出现再动，不在时钟页上来抬头。
            peek_pending_ = false;
            StartStandbyPeek();
        }
    }

    // 2) 推进关键帧；smoothstep 保证每段起止速度都为零
    if (playing_) {
        int t = static_cast<int>(now - gesture_start_ms_);
        const Key& last = keys_[key_count_ - 1];
        if (t >= last.t_ms) {
            yaw_ = last.yaw;
            pitch_ = last.pitch;
            playing_ = false;
            gesture_priority_ = 0;
        } else {
            int i = 1;
            while (i < key_count_ - 1 && t >= keys_[i].t_ms) {
                i++;
            }
            const Key& a = keys_[i - 1];
            const Key& b = keys_[i];
            float u = (b.t_ms > a.t_ms)
                          ? static_cast<float>(t - a.t_ms) / static_cast<float>(b.t_ms - a.t_ms)
                          : 1.0f;
            float s = u * u * (3.0f - 2.0f * u);
            yaw_ = a.yaw + (b.yaw - a.yaw) * s;
            pitch_ = a.pitch + (b.pitch - a.pitch) * s;
        }
    }

    // 3) 输出（带斜率限制，换动作时不会被拽飞）
    float dy = std::clamp(yaw_ - written_yaw_, -kMaxSlewPerTick, kMaxSlewPerTick);
    float dp = std::clamp(pitch_ - written_pitch_, -kMaxSlewPerTick, kMaxSlewPerTick);
    if (std::fabs(dy) > 0.01f || std::fabs(dp) > 0.01f) {
        written_yaw_ += dy;
        written_pitch_ += dp;
        WriteChannel(kYawChannel, written_yaw_);
        WriteChannel(kPitchChannel, written_pitch_);
    }
}

void HeadMotion::WriteChannel(ledc_channel_t channel, float angle) {
    const float clamped = std::clamp(angle, 0.0f, 180.0f);
    const float span = static_cast<float>(HEAD_SERVO_MAX_US - HEAD_SERVO_MIN_US);
    uint32_t pulse_us =
        static_cast<uint32_t>(HEAD_SERVO_MIN_US + clamped * span / 180.0f + 0.5f);
    uint32_t duty = static_cast<uint32_t>(static_cast<uint64_t>(pulse_us) * kDutyMax / kPeriodUs);
    ledc_set_duty(kSpeedMode, channel, duty);
    ledc_update_duty(kSpeedMode, channel);
}
