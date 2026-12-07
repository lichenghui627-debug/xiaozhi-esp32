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

    // 眼睛几何量按屏幕尺寸推出来，换屏不用改数值
    int eye_w_ = 0;
    int eye_h_ = 0;
    int eye_gap_ = 0;
    int eye_pupil_ = 0;

    bool standby_visible_ = false;
    int standby_page_ = 0;
    uint32_t standby_switch_ms_ = 0;   // 上一轮换页时刻

    // 眨眼状态机：0 待机 1 闭眼 2 保持 3 睁开
    int blink_state_ = 0;
    uint32_t blink_ms_ = 0;
    uint32_t next_blink_ms_ = 0;
    int blink_double_ = 0;
    lv_timer_t* blink_timer_ = nullptr;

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
    virtual bool IsMonochrome() const override { return true; }
    void SetPowerSaveMode(bool on) override;
};

#endif  // OLED_DISPLAY_H
