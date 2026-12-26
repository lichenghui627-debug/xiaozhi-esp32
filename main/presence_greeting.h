#ifndef PRESENCE_GREETING_H
#define PRESENCE_GREETING_H

#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_timer.h>

#include <cstdint>

// 人体感应问候（HC-SR505 一类 PIR 传感器 + 本地语音）
//
// 行为约定：
//  1) 上电预热 60 秒。PIR 模块刚上电时输出全是噪声，不屏蔽会在开机时自己跟
//     自己打招呼。预热从 ESP32 启动开始计（保守：ESP32 重启也重新屏蔽一分钟）。
//  2) 重新武装只有一个条件：检测到人离开，并且从离开那一刻起连续 300 秒无感应。
//     人在场、离开不满 300 秒、或中途又回来（上升沿会清零计时），都不会再次打招呼。
//  3) 开机那次例外：预热结束时若人已在场，直接招呼一次，不受冷却限制；
//     若视野清空则进入武装状态，第一个人进来即视为开机第一次招呼。
//  4) 复用整点报时的静音时段：静音时段内只记日志不出声（开机补播在静音时段直接丢弃）。
//  5) 上次问候时刻写入 NVS，但开机那一次会清掉内存里的冷却起点，所以重启必打招呼。
//
// 播放走 Application::PlaySound（内嵌 ogg），不联网、不进入聆听、不碰状态机。
class PresenceGreeting {
public:
    static PresenceGreeting& GetInstance();

    // 配置 GPIO、读取 NVS 配置并启动 200ms 轮询。
    // 引脚由板级代码传入（本模块不 include 板级 config.h）；传 GPIO_NUM_NC 表示不启用。
    bool Initialize(gpio_num_t pin = GPIO_NUM_NC);

    bool enabled() const { return enabled_; }
    void SetEnabled(bool enabled);

    // 调试用：立即问候一次，忽略冷却与静音时段。
    // 如果设备正忙（聆听/说话），会挂起到回到空闲再播，避免自己拦自己。
    bool GreetNow();

    bool sensor_high() const { return last_level_; }
    bool armed() const { return armed_; }
    bool warmed_up() const { return warmup_done_; }
    // 距离下次可以问候还有多少秒。
    // 0 = 已就绪（已武装或开机补播待发）；-1 = 人在场，尚未进入"离开"计时。
    int seconds_until_ready() const;

private:
    PresenceGreeting() = default;
    ~PresenceGreeting();
    PresenceGreeting(const PresenceGreeting&) = delete;
    PresenceGreeting& operator=(const PresenceGreeting&) = delete;

    static void TickCallback(void* arg);
    void OnTick();
    void OnPresence();
    // 开机补播：预热结束时人已在场，播一次且不受冷却限制。
    void MaybeBootGreet();
    // 统一出口：记账（armed/冷却/NVS）+ 派发到主任务播放，附带云台问候动作。
    void DispatchGreeting(bool boot);

    void PersistLastGreet(int64_t epoch);
    int64_t CooldownRemainingSec(int64_t now_us) const;

    // 诊断用：读引脚上的实际电压（mV），-1 表示 ADC 不可用。
    // 数字量只能看出 0/1，看不出"悬空在 1 点几伏"或"卡在 4.xV"这类故障。
    int ReadPinMillivolts();
    // 连采三次取中值，压掉 ADC 底噪；用于判断"悬空（漂移）"还是"被模块主动拉低"。
    int MedianMv();

    bool enabled_ = true;
    bool warmup_done_ = false;
    bool armed_ = false;
    bool last_level_ = false;
    gpio_num_t pin_ = GPIO_NUM_NC;

    int64_t start_us_ = 0;        // 启动时刻（单调时钟）
    int64_t low_since_us_ = 0;    // 本次连续低电平的起点
    int64_t high_since_us_ = 0;   // 本次高电平起点，0 表示当前处于低电平
    int64_t last_greet_us_ = 0;   // 上次问候的单调时刻（本次运行内）
    int64_t last_greet_epoch_ = 0;  // 上次问候的墙钟时刻（跨重启，存 NVS）
    int64_t last_report_us_ = 0;    // 上次心跳日志的时刻

    bool pending_trigger_ = false;  // 已见到上升沿，正在等待去抖确认
    bool pending_greet_ = false;  // 手动测试：等设备空闲后补播
    bool boot_greet_pending_ = false;  // 开机补播：预热结束时人在场，等空闲后播一次
    int pending_greet_hour_ = 12;

    // [diag] 引脚电压采样。GPIO1..10 对应 ADC1_CH0..CH9。
    adc_oneshot_unit_handle_t adc_handle_ = nullptr;
    adc_channel_t adc_channel_ = ADC_CHANNEL_0;
    bool adc_ready_ = false;
    gpio_config_t digital_cfg_ = {};  // 采样后用来把引脚恢复成数字输入

    esp_timer_handle_t timer_ = nullptr;
};

#endif  // PRESENCE_GREETING_H
