#ifndef HOURLY_CHIME_H
#define HOURLY_CHIME_H

#include <esp_timer.h>

#include <ctime>

// 整点报时。
//
// 设计要点：
// 1) 时间来源是 OTA 握手下发的 server_time（见 ota.cc）。该流程在 settimeofday()
//    之前已经把 timezone_offset 并入时间戳，因此 time() 返回的就是“本地墙钟时间”，
//    读取字段必须用 gmtime_r 而不是 localtime_r，否则会再叠加一次时区偏移。
// 2) 触发靠 esp_timer 周期轮询，不在回调里做任何阻塞操作，实际动作切回主任务。
// 3) 同一小时用小时槽（epoch/3600）去重，任何路径失败也占住该槽，避免反复重试。
class HourlyChime {
public:
    static HourlyChime& GetInstance();

    // 读取 NVS 配置并启动周期定时器。进程内幂等。
    void Initialize();

    void SetEnabled(bool enabled);
    bool enabled() const { return enabled_; }

    // end_hour 使用开区间语义：[start_hour, end_hour)。支持跨午夜（如 23 到 7）。
    // start_hour == end_hour 表示关闭静音时段。
    void SetQuietHours(int start_hour, int end_hour);
    int quiet_start_hour() const { return quiet_start_; }
    int quiet_end_hour() const { return quiet_end_; }

    // 立即报时一次（忽略小时与静音判断，但仍要求时间已同步），供调试与 MCP 使用。
    bool ChimeNow();

    bool IsTimeSynced() const;

private:
    HourlyChime() = default;
    ~HourlyChime();
    HourlyChime(const HourlyChime&) = delete;
    HourlyChime& operator=(const HourlyChime&) = delete;

    static void TickCallback(void* arg);

    bool InQuietHours(int hour) const;
    bool ShouldChime(const struct tm& tmv, time_t now);
    void DoChime(int hour);

    bool enabled_ = true;
    int quiet_start_ = 23;
    int quiet_end_ = 7;
    time_t last_chime_slot_ = 0;  // 已处理的小时槽（epoch / 3600）
    esp_timer_handle_t timer_ = nullptr;
};

#endif  // HOURLY_CHIME_H
