#ifndef HEAD_MOTION_H
#define HEAD_MOTION_H

#include <driver/gpio.h>
#include <driver/ledc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>

// 双舵机（水平 + 俯仰）云台动作引擎
//
// 设计原则，都是为了"像人"而不是"像坏了的风扇"：
// 1) 只在三个明确时机出手：唤醒（一次完整点头）、TTS 每句字幕（一次轻微动作）、
//    回到空闲（平滑归中）。其余时间输出恒定占空比，舵机静止不动。
// 2) 每个动作都是一段有起点、有终点、起止速度为零的关键帧插值（smoothstep），
//    不是持续正弦激励——这样不会出现连续抖动。
// 3) 单执行器 + 优先级：唤醒点头 > 说话轻动 > 归中。低优先级永远不打断高优先级，
//    所以快速连续的状态切换不会让两个动作互相撕扯。
// 4) 20ms 固定节拍跑在独立任务里，主循环只投递事件、不阻塞音频路径。
class HeadMotion {
public:
    static HeadMotion& GetInstance() {
        static HeadMotion instance;
        return instance;
    }

    HeadMotion(const HeadMotion&) = delete;
    HeadMotion& operator=(const HeadMotion&) = delete;

    // 上电立即把两路 PWM 定到 1500us（90°），避免舵机无信号时乱摆。
    void Initialize(gpio_num_t yaw_pin, gpio_num_t pitch_pin);

    // 唤醒：抬头示意 -> 低头 -> 回弹 -> 归中，约 1.4s。
    void OnWake();
    // 人体感应问候：抬眼看人 -> 左右各摆一次 -> 归中，约 2.2s，与问候语音同起同落。
    // 与唤醒点头的区别：唤醒是"被叫到"的回应（先抬头再低头），
    // 这里是"看见有人来"的招呼（抬头 + 摆头），不需要低头，避免像在认错。
    void OnPresenceGreet();
    // WorkBuddy 人工介入提醒：抬头 + 左右张望的"呼喊"动作，约 2.9s，与提示音配合。
    // 可打断点头/问候，但不打断自检；动作结束自动回中，不影响后续状态。
    void OnAlert();
    // WorkBuddy 任务完成庆祝：抬头左右欢快摇摆两下 + 轻轻点头，约 3s，与完成语音/烟花同拍。
    void OnCelebrate();
    // 电脑端微信新消息：轻点一下头（低头 7° 即回），约 0.5s；仅首次提醒时触发。
    void OnWeChatNod();
    // TTS 开始播放：打开"说话节拍"，动作由句间节奏驱动，不自己做振荡。
    void OnSpeakingStart();
    // 每收到一句字幕：按字数估算这句会被念多久，据此排布 1~3 次轻微动作。
    void OnSentenceStart(int char_count);
    // 回到空闲：停止一切节拍，平滑归中并保持静止。
    void OnIdle();
    // 等待 AI 回复（用户说完 -> TTS 首包之间）：慢速仰头 + 转向的"思考"姿态，循环到有结果。
    void OnThinking();
    // 用户又开始说话 / 结果已到 / 离开等待窗口：停止思考姿态并平滑归位。
    void OnThinkingCancel();
    // 进入聆听/播报通知这类"不该有动作"的状态：只关掉说话节拍，位置原地保持。
    // 必须在自动模式 TTS 结束 -> listening 时调用，否则说话动作会漏进用户说话窗口。
    void OnQuiet();
    // 待机画面切到眼睛页 / 离开眼睛页时由显示层调用。偷看只在眼睛页可见时发生，
    // 并且"完整看过一会儿"的眼睛页才计入次数（见实现里的 kEyePageMinMs），
    // 否则每次对话结束回到待机都会从眼睛页开头重来，次数会被快速刷满。
    void OnStandbyEyePageStart();
    void OnStandbyEyePageEnd();

    void SetEnabled(bool on);
    bool enabled() const { return enabled_; }
    bool initialized() const { return initialized_; }

    // 调试用：缓慢扫一遍行程再归中，用来确认接线与低头方向。
    void SelfTest();
    // 立即归中（打断当前动作）。
    void CenterNow();
    // 调试用：运行时改俯仰静止位（度，10~170，默认 70°=抬头 20°），并平滑归中到新位置。
    void SetPitchRestDeg(float deg);
    float PitchRestDeg() const;

private:
    struct Key {
        float yaw;    // 0~180，90 为中位
        float pitch;  // 0~180；静止位 = 90 + 装配补偿（见 head_motion.cc 的 kPitchTrimDeg）
        int t_ms;     // 相对动作起点的到达时刻
    };

    static constexpr int kMaxKeys = 8;

    enum : int {
        kPriorityCenter = 0,
        kPriorityThink = 1,     // 思考姿态：可被说话动作直接顶掉
        kPriorityPeek = 1,      // 待机偷看：与思考互斥（一个在待机、一个在聆听）
        kPrioritySpeak = 2,
        kPriorityNod = 3,
        kPriorityAlert = 4,     // 人工介入提醒：比点头/问候更优先，低于自检
        kPriorityCelebrate = 5, // 任务完成庆祝：比提醒更优先，低于自检
        kPrioritySelfTest = 6,
    };

    HeadMotion() = default;

    static void TaskEntry(void* arg);
    void Step();
    bool StartGesture(const Key* keys, int count, int priority);
    void StartCenter();
    void PlaySpeakGesture(int64_t now);
    void PlayThinkStep();
    void StartStandbyPeek();
    void WriteBoth();
    void WriteChannel(ledc_channel_t channel, float angle);

    bool initialized_ = false;
    std::atomic<bool> enabled_{true};
    TaskHandle_t task_ = nullptr;

    // 当前逻辑位置与已输出位置（已输出位置受斜率限制，两者分离是为了防止越程）
    // 真实初值由 Initialize() 设定（含俯仰装配补偿），这里的 90 只是占位。
    float yaw_ = 90.0f;
    float pitch_ = 90.0f;
    float written_yaw_ = 90.0f;
    float written_pitch_ = 90.0f;

    // 关键帧播放器
    Key keys_[kMaxKeys] = {};
    int key_count_ = 0;
    int64_t gesture_start_ms_ = 0;
    int gesture_priority_ = 0;
    bool playing_ = false;

    // 说话节拍
    bool speaking_ = false;
    int speak_budget_ = 0;   // 这句还剩几次动作
    int speak_gap_ms_ = 900;
    int64_t next_speak_ms_ = 0;
    int speak_dir_ = 1;

    // 思考姿态：循环播放慢速仰头/转向，直到 TTS 开始或离开等待窗口
    bool thinking_ = false;
    int think_phase_ = 0;
    int64_t think_at_ms_ = 0;   // 起手时刻（含静默去抖延迟）

    // 归中请求（被更高优先级动作挡住时先挂起）
    bool center_pending_ = false;

    // 待机偷看：按"完整看过的眼睛页次数"计数，攒够 peek_target_ 次才起手一次。
    // peek_target_ 每次在 5~8 之间重新抽签，所以间隔不会像节拍器。
    int eye_page_count_ = 0;
    int peek_target_ = 0;          // 0 = 尚未抽签
    bool peek_pending_ = false;    // 已攒够次数，等下一次眼睛页出现时起手
    bool eye_page_visible_ = false;
    int64_t eye_page_start_ms_ = 0;
};

#endif  // HEAD_MOTION_H
