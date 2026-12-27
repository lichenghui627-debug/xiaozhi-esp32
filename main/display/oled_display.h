#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include "lvgl_display.h"

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

class OledDisplay : public LvglDisplay {
private:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    lv_obj_t* top_bar_ = nullptr;
    lv_obj_t* status_bar_ = nullptr;
    lv_obj_t* content_ = nullptr;
    lv_obj_t* content_left_ = nullptr;
    lv_obj_t* content_right_ = nullptr;
    lv_obj_t* container_ = nullptr;
    lv_obj_t* side_bar_ = nullptr;
    lv_obj_t* emotion_label_ = nullptr;
    lv_obj_t* chat_message_label_ = nullptr;

    // [standby_pages] 128x32 待机双页：眼睛页停 60 秒 / 状态页停 120 秒，上下平移轮换。
    // 两页叠在一块 2 倍高的画布上，切换靠整块 y 位移，不用透明度——
    // 单色 OLED 没有灰度，淡入淡出只会变成黑白抖动，看着就是闪屏。
    lv_obj_t* standby_root_ = nullptr;    // 全屏遮罩层
    lv_obj_t* standby_pages_ = nullptr;   // 高 2*VER_RES 的页面条
    lv_obj_t* standby_eye_page_ = nullptr;
    lv_obj_t* standby_info_page_ = nullptr;
    lv_obj_t* eye_outer_[2] = {nullptr, nullptr};
    lv_obj_t* eye_inner_[2] = {nullptr, nullptr};
    lv_obj_t* standby_emotion_ = nullptr;
    lv_obj_t* standby_time_ = nullptr;

    // [attention_alert] WorkBuddy 提醒遮罩：盖在待机双页之上，黑底白字，平时完全隐藏。
    lv_obj_t* attention_overlay_ = nullptr;

    // [celebration] 任务完成庆祝特效：全屏黑底 + 标题 + 32 颗烟花粒子（4 波 x 8 方向）。
    // 单色屏没有颜色/透明度，烟花用"2px 亮点沿放射方向扩散 + 重力下落 + 尾段缩小"表现。
    static constexpr int kCelebrateDotCount = 32;
    lv_obj_t* celebration_overlay_ = nullptr;
    lv_obj_t* celebration_dot_[kCelebrateDotCount] = {};
    lv_timer_t* celebration_timer_ = nullptr;
    uint32_t celebration_start_ms_ = 0;

    // 眼睛几何量按屏幕尺寸推出来，换屏不用改数值
    int eye_w_ = 0;
    int eye_h_ = 0;
    int eye_gap_ = 0;
    int eye_pupil_ = 0;

    bool standby_visible_ = false;
    int standby_page_ = 0;
    uint32_t standby_switch_ms_ = 0;   // 上一轮换页时刻

    // 眨眼状态机（D4 缓闭快睁 + 回弹）：0 待机 1 闭眼 2 保持 3 睁开 4 过冲回弹
    int blink_state_ = 0;
    uint32_t blink_ms_ = 0;
    uint32_t next_blink_ms_ = 0;
    lv_timer_t* blink_timer_ = nullptr;

    // [eye_emote] 眼睛页调皮表情：eye_emote_ 0 无 1 偷瞄(A1) 2 眯眯笑眼(A3) 3 对眼(A4)
    int eye_emote_ = 0;
    uint32_t emote_start_ms_ = 0;
    uint32_t next_emote_ms_ = 0;   // 下一次 A1/A4 的触发时刻
    int smile_after_blinks_ = 2;   // 还需几次眨眼后插播 A3 笑眼
    int pupil_base_x_ = 0;         // 瞳孔在眼框内的常态偏移
    int pupil_base_y_ = 0;
    static constexpr int kSmileArcPoints = 15;
    lv_obj_t* smile_arc_[2] = {nullptr, nullptr};
    lv_point_precise_t smile_pts_[2][kSmileArcPoints];

    // [greeting_peek] PIR 问候 B4：独立全屏遮罩 + 自己的一组眼睛，盖在待机页之上，
    // 触发时从底边探头张望再沉回去；不打断待机页自己的眨眼/表情状态机。
    lv_obj_t* greet_overlay_ = nullptr;
    lv_obj_t* greet_eye_[2] = {nullptr, nullptr};
    lv_obj_t* greet_pupil_[2] = {nullptr, nullptr};
    lv_timer_t* greet_timer_ = nullptr;
    uint32_t greet_start_ms_ = 0;
    bool greet_active_ = false;

    // [hourly_chime_anim] 整点报时 C3：30px Noto 字体 "HH:MM" 五个字符逐字掉落回弹。
    lv_obj_t* chime_overlay_ = nullptr;
    static constexpr int kChimeChars = 5;
    lv_obj_t* chime_char_[kChimeChars] = {};
    int chime_x_[kChimeChars] = {};
    lv_timer_t* chime_timer_ = nullptr;
    uint32_t chime_start_ms_ = 0;
    int chime_hour_ = 0;
    bool chime_active_ = false;

    // [wechat_notice] 微信新消息：滚动微信图标动画 2s（两枚图标循环右->左，全屏黑底）。
    lv_obj_t* wechat_overlay_ = nullptr;
    static constexpr int kWeChatIconCopies = 2;
    lv_obj_t* wechat_icon_[kWeChatIconCopies] = {};
    lv_timer_t* wechat_timer_ = nullptr;
    uint32_t wechat_start_ms_ = 0;
    bool wechat_active_ = false;

    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

    void SetupUI_128x64();
    void SetupUI_128x32();
    void SetupStandby();
    void ShowStandby(bool show);
    void SwitchStandbyPage(int page);
    void UpdateStandbyTime();
    void SetEyeHeight(int height);
    static void BlinkTimerCb(lv_timer_t* timer);
    void BlinkStep();
    void ResetEyeExpressions();
    void SetPupilOffset(int dx, int dy);
    void SetupSmileArcs();
    void SetupGreetingOverlay();
    void StopGreetingPeek();
    void GreetingStep();
    void GreetingFrame(uint32_t t);
    static void GreetingTimerCb(lv_timer_t* timer);
    void SetupChimeOverlay();
    void StopChimeAnim();
    void ChimeStep();
    void ChimeFrame(uint32_t t);
    static void ChimeTimerCb(lv_timer_t* timer);
    void SetupWeChatOverlay();
    void StopWeChatNotice();
    void WeChatStep();
    void WeChatFrame(uint32_t t);
    static void WeChatTimerCb(lv_timer_t* timer);
    void SetupCelebration();
    void CelebrationFrame();
    static void CelebrationTimerCb(lv_timer_t* timer);

public:
    OledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                int height, bool mirror_x, bool mirror_y);
    ~OledDisplay();

    virtual void SetupUI() override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void RemoveChatMessage(const char* role, const char* content) override;
    virtual void ClearChatMessages() override;
    virtual bool SetEmotion(const char* emotion) override;
    virtual void SetTheme(Theme* theme) override;
    virtual void UpdateStandbyClock(bool update_all) override;
    virtual void ShowAttentionOverlay(bool show) override;
    virtual void ShowCelebration(bool show) override;
    virtual void PlayGreetingPeek() override;
    virtual void PlayHourlyChime(int hour) override;
    virtual void PlayWeChatNotice() override;
    virtual bool IsMonochrome() const override { return true; }
    void SetPowerSaveMode(bool on) override;
};

#endif  // OLED_DISPLAY_H
