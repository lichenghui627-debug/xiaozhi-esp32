#include "oled_display.h"
#include "application.h"  // [big_clock] standby clock needs the device state
#include "assets/lang_config.h"
#include "head_motion.h"  // [standby_peek] 眼睛页出现次数用于触发舵机偷看
#include "lvgl_font.h"
#include "lvgl_theme.h"
#include "settings.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <material_symbols.h>
#include <noto_emoji.h>

#define TAG "OledDisplay"

// [standby_pages] 页 1（眼睛）停留 60 s，页 2（表情 + 时间）停留 120 s。
// 两页一轮共 3 分钟，舵机的"偷看"以眼睛页出现次数计数，所以这个节奏直接
// 决定了偷看的最小间隔。
static constexpr uint32_t kEyePageMs = 60000;
static constexpr uint32_t kClockPageMs = 120000;

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_material_symbols_30_1);
LV_FONT_DECLARE(font_noto_emoji_30_1);
// [big_clock] 30 px Noto Sans: digits only need ~68 px at this size, which
// still fits the 96 px strip left of the 32 px emotion icon on a 128x32 panel.
LV_FONT_DECLARE(font_noto_sans_basic_30_4);

OledDisplay::OledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                         int width, int height, bool mirror_x, bool mirror_y)
    : panel_io_(panel_io), panel_(panel) {
    width_ = width;
    height_ = height;

    auto text_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_TEXT_FONT);
    auto icon_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_ICON_FONT);
    auto large_icon_font = std::make_shared<LvglBuiltInFont>(&font_material_symbols_30_1);
    auto emoji_font = std::make_shared<LvglBuiltInFont>(&font_noto_emoji_30_1);

    auto dark_theme = new LvglTheme("dark");
    dark_theme->set_text_font(text_font);
    dark_theme->set_icon_font(icon_font);
    dark_theme->set_large_icon_font(large_icon_font);
    dark_theme->set_emoji_font(emoji_font);

    auto& theme_manager = LvglThemeManager::GetInstance();
    theme_manager.RegisterTheme("dark", dark_theme);
    current_theme_ = dark_theme;

    ESP_LOGI(TAG, "Initialize LVGL");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.task_stack = 6144;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding OLED display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * height_),
        .double_buffer = false,
        .trans_size = 0,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = true,
        .rotation =
            {
                .swap_xy = false,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = 1,
                .buff_spiram = 0,
                .sw_rotate = 0,
                .full_refresh = 0,
                .direct_mode = 0,
            },
    };

    display_ = lvgl_port_add_disp(&display_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    // Note: SetupUI() should be called by Application::Initialize(), not in constructor
    // to ensure lvgl objects are created after the display is fully initialized.
}

void OledDisplay::SetupUI() {
    // Prevent duplicate calls - if already called, return early
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();  // Mark SetupUI as called
    if (height_ == 64) {
        SetupUI_128x64();
    } else {
        SetupUI_128x32();
    }
}

OledDisplay::~OledDisplay() {
    // 眨眼定时器带 this 指针，必须在对象销毁前删掉，否则回调会踩野指针。
    if (blink_timer_ != nullptr) {
        lv_timer_delete(blink_timer_);
        blink_timer_ = nullptr;
    }
    if (celebration_timer_ != nullptr) {
        lv_timer_delete(celebration_timer_);
        celebration_timer_ = nullptr;
    }
    if (standby_root_ != nullptr) {
        lv_obj_del(standby_root_);
        standby_root_ = nullptr;
        standby_pages_ = nullptr;
        standby_eye_page_ = nullptr;
        standby_info_page_ = nullptr;
        eye_outer_[0] = eye_outer_[1] = nullptr;
        eye_inner_[0] = eye_inner_[1] = nullptr;
        standby_emotion_ = nullptr;
        standby_time_ = nullptr;
    }
    if (attention_overlay_ != nullptr) {
        lv_obj_del(attention_overlay_);
        attention_overlay_ = nullptr;
    }
    if (celebration_overlay_ != nullptr) {
        lv_obj_del(celebration_overlay_);
        celebration_overlay_ = nullptr;
    }
    if (content_ != nullptr) {
        lv_obj_del(content_);
    }

    bool is_128x64_layout = (top_bar_ != nullptr);
    if (status_bar_ != nullptr && is_128x64_layout) {
        status_label_ = nullptr;
        notification_label_ = nullptr;
        lv_obj_del(status_bar_);
    }
    if (top_bar_ != nullptr) {
        network_label_ = nullptr;
        mute_label_ = nullptr;
        battery_label_ = nullptr;
        lv_obj_del(top_bar_);
    }
    if (side_bar_ != nullptr) {
        if (!is_128x64_layout) {
            status_label_ = nullptr;
            notification_label_ = nullptr;
            network_label_ = nullptr;
            mute_label_ = nullptr;
            battery_label_ = nullptr;
        }
        lv_obj_del(side_bar_);
    }
    if (container_ != nullptr) {
        lv_obj_del(container_);
    }

    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
    }
    if (panel_io_ != nullptr) {
        esp_lcd_panel_io_del(panel_io_);
    }
    lvgl_port_deinit();
}

bool OledDisplay::Lock(int timeout_ms) { return lvgl_port_lock(timeout_ms); }

void OledDisplay::Unlock() { lvgl_port_unlock(); }

void OledDisplay::SetChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        return;
    }

    // Replace all newlines with spaces
    std::string content_str = content;
    std::replace(content_str.begin(), content_str.end(), '\n', ' ');

    lv_anim_delete(chat_message_label_, nullptr);
    if (content_right_ == nullptr) {
        lv_label_set_text(chat_message_label_, content_str.c_str());
    } else {
        if (content == nullptr || content[0] == '\0') {
            lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(chat_message_label_, content_str.c_str());
            lv_obj_remove_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void OledDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || content == nullptr) {
        return;
    }
    // OLED has one text slot and does not distinguish message roles.
    std::string content_str = content;
    std::replace(content_str.begin(), content_str.end(), '\n', ' ');
    if (content_str != lv_label_get_text(chat_message_label_)) {
        return;
    }
    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, "");
    if (content_right_ != nullptr) {
        lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
    }
}

void OledDisplay::SetupUI_128x64() {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lv_color_black(), 0);

    /* Container */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_row(container_, 0, 0);

    /* Layer 1: Top bar - for status icons */
    top_bar_ = lv_obj_create(container_);
    lv_obj_set_size(top_bar_, LV_HOR_RES, 16);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);

    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);

    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);

    /* Layer 2: Status bar - for center text labels */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, 16);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);  // Transparent background
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);  // Use absolute positioning
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);        // Overlap with top_bar_

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

    /* Content */
    content_ = lv_obj_create(container_);
    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_width(content_, LV_HOR_RES);
    lv_obj_set_flex_grow(content_, 1);
    lv_obj_set_flex_flow(content_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_flex_main_place(content_, LV_FLEX_ALIGN_CENTER, 0);

    content_left_ = lv_obj_create(content_);
    lv_obj_set_size(content_left_, 32, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(content_left_, 0, 0);
    lv_obj_set_style_border_width(content_left_, 0, 0);

    emotion_label_ = lv_label_create(content_left_);
    lv_obj_set_style_text_font(emotion_label_, large_icon_font, 0);
    lv_label_set_text(emotion_label_, MATERIAL_SYMBOLS_ROBOT_2);
    lv_obj_center(emotion_label_);
    lv_obj_set_style_pad_top(emotion_label_, 8, 0);

    content_right_ = lv_obj_create(content_);
    lv_obj_set_size(content_right_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(content_right_, 0, 0);
    lv_obj_set_style_border_width(content_right_, 0, 0);
    lv_obj_set_flex_grow(content_right_, 1);
    lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);

    chat_message_label_ = lv_label_create(content_right_);
    lv_label_set_text(chat_message_label_, "");
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_width(chat_message_label_, width_ - 32);
    lv_obj_set_style_pad_top(chat_message_label_, 14, 0);

    // Start scrolling subtitle after a delay
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(low_battery_popup_, lv_color_black(), 0);
    lv_obj_set_style_radius(low_battery_popup_, 10, 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
}

void OledDisplay::SetupUI_128x32() {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);

    /* Container */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_column(container_, 0, 0);

    /* Emotion label on the left side */
    content_ = lv_obj_create(container_);
    lv_obj_set_size(content_, 32, 32);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_radius(content_, 0, 0);

    emotion_label_ = lv_label_create(content_);
    lv_obj_set_style_text_font(emotion_label_, large_icon_font, 0);
    lv_label_set_text(emotion_label_, MATERIAL_SYMBOLS_ROBOT_2);
    lv_obj_center(emotion_label_);

    /* Right side */
    side_bar_ = lv_obj_create(container_);
    lv_obj_set_size(side_bar_, width_ - 32, 32);
    lv_obj_set_flex_flow(side_bar_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(side_bar_, 0, 0);
    lv_obj_set_style_border_width(side_bar_, 0, 0);
    lv_obj_set_style_radius(side_bar_, 0, 0);
    lv_obj_set_style_pad_row(side_bar_, 0, 0);

    /* Status bar */
    status_bar_ = lv_obj_create(side_bar_);
    lv_obj_set_size(status_bar_, width_ - 32, 16);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_flex_flow(status_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_column(status_bar_, 0, 0);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_flex_grow(status_label_, 1);
    lv_obj_set_style_pad_left(status_label_, 2, 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_flex_grow(notification_label_, 1);
    lv_obj_set_style_pad_left(notification_label_, 2, 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    mute_label_ = lv_label_create(status_bar_);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);

    network_label_ = lv_label_create(status_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);

    battery_label_ = lv_label_create(status_bar_);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);

    chat_message_label_ = lv_label_create(side_bar_);
    lv_obj_set_size(chat_message_label_, width_ - 32, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_left(chat_message_label_, 2, 0);
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(chat_message_label_, "");

    // Start scrolling subtitle after a delay
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);

    /* [standby_pages] 双页待机画面。替换了原来的单个大时钟：
       页 1 = 两只大眼 + 眨眼（停 60 s），页 2 = 当前表情 + 实时时间（停 120 s）。 */
    SetupStandby();

    /* [attention_alert] WorkBuddy 人工介入提醒遮罩。最后创建，保证盖在待机页之上；
       只在提醒进行期间显示，隐藏时不改变任何既有画面。文字只用 ASCII，
       因为当前 UI 语言是 en-US、字体不保证含中文字形。 */
    attention_overlay_ = lv_obj_create(screen);
    lv_obj_remove_style_all(attention_overlay_);
    lv_obj_set_size(attention_overlay_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(attention_overlay_, 0, 0);
    lv_obj_set_style_bg_color(attention_overlay_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(attention_overlay_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(attention_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(attention_overlay_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* attention_text = lv_label_create(attention_overlay_);
    // 不要在这里显式绑定 text_font：SetupUI 时还是默认主题，随后资源包会调用
    // SetTheme() 换字体并释放旧字体，显式绑定的标签会在 LVGL 布局刷新时解引用
    // 悬空字体指针直接崩溃（实测 LoadProhibited）。只设颜色、字体继承 screen。
    lv_obj_set_style_text_color(attention_text, lv_color_white(), 0);
    lv_label_set_text(attention_text, "! ATTENTION !");
    lv_obj_center(attention_text);

    SetupCelebration();
}

// [celebration] WorkBuddy 任务完成烟花特效层。放在 attention 遮罩之后创建，默认隐藏，
// 只在收到 celebrate 指令时显示约 3 秒；不显示时对现有待机/对话画面零影响。
void OledDisplay::SetupCelebration() {
    celebration_overlay_ = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(celebration_overlay_);
    lv_obj_set_size(celebration_overlay_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(celebration_overlay_, 0, 0);
    lv_obj_set_style_bg_color(celebration_overlay_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(celebration_overlay_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(celebration_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(celebration_overlay_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(celebration_overlay_, LV_OBJ_FLAG_HIDDEN);

    // 粒子：32 个 2x2 小白点，全部预先创建并隐藏，动画时只改坐标/尺寸/显隐，
    // 播放过程中不动态分配对象，避免在 LVGL 任务里制造内存碎片。
    for (int i = 0; i < kCelebrateDotCount; i++) {
        celebration_dot_[i] = lv_obj_create(celebration_overlay_);
        lv_obj_remove_style_all(celebration_dot_[i]);
        lv_obj_set_size(celebration_dot_[i], 2, 2);
        lv_obj_set_pos(celebration_dot_[i], -4, -4);
        lv_obj_set_style_bg_color(celebration_dot_[i], lv_color_white(), 0);
        lv_obj_set_style_bg_opa(celebration_dot_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(celebration_dot_[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_remove_flag(celebration_dot_[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(celebration_dot_[i], LV_OBJ_FLAG_HIDDEN);
    }

    // 标题：和提醒遮罩一样不显式绑字体，继承 screen，避免主题切换后悬空字体指针。
    lv_obj_t* title = lv_label_create(celebration_overlay_);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_style_pad_all(title, 0, 0);
    lv_label_set_text(title, "DONE!");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    celebration_timer_ = lv_timer_create(&OledDisplay::CelebrationTimerCb, 33, this);
    lv_timer_pause(celebration_timer_);
}

void OledDisplay::CelebrationTimerCb(lv_timer_t* timer) {
    auto self = static_cast<OledDisplay*>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->CelebrationFrame();
    }
}

void OledDisplay::CelebrationFrame() {
    // 4 波烟花，每波 8 个方向。坐标是 128x32 屏幕上的爆发中心与扩散半径。
    struct BurstSpec {
        uint32_t at_ms;
        int cx;
        int cy;
        int radius;
    };
    static const BurstSpec kBursts[4] = {
        {0, 26, 26, 15},
        {500, 102, 25, 17},
        {980, 64, 20, 23},
        {1480, 44, 17, 12},
    };
    static const float kDir[8][2] = {
        {1.0f, 0.0f},          {0.7071f, 0.7071f}, {0.0f, 1.0f},       {-0.7071f, 0.7071f},
        {-1.0f, 0.0f},         {-0.7071f, -0.7071f}, {0.0f, -1.0f},    {0.7071f, -0.7071f},
    };
    constexpr uint32_t kAnimMs = 3200;
    constexpr uint32_t kExpandMs = 360;   // 快速放射
    constexpr uint32_t kLifeMs = 1050;    // 单波粒子寿命（含下落）
    constexpr float kGravity = 90.0f;     // px/s^2，让火花先炸开再向下坠

    const uint32_t elapsed = lv_tick_get() - celebration_start_ms_;
    if (elapsed >= kAnimMs) {
        for (int i = 0; i < kCelebrateDotCount; i++) {
            if (celebration_dot_[i] != nullptr) {
                lv_obj_add_flag(celebration_dot_[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (celebration_timer_ != nullptr) {
            lv_timer_pause(celebration_timer_);
        }
        return;
    }

    for (int i = 0; i < kCelebrateDotCount; i++) {
        lv_obj_t* dot = celebration_dot_[i];
        if (dot == nullptr) {
            continue;
        }
        const BurstSpec& b = kBursts[i / 8];
        const int k = i % 8;
        if (elapsed < b.at_ms) {
            lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const uint32_t t = elapsed - b.at_ms;
        if (t >= kLifeMs) {
            lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        // 前 360ms 按 ease-out 放射到最大半径，之后继续按惯性漂移并受重力下坠。
        float u = static_cast<float>(t) / static_cast<float>(kExpandMs);
        if (u > 1.0f) {
            u = 1.0f;
        }
        const float ease = 1.0f - (1.0f - u) * (1.0f - u);
        float x = static_cast<float>(b.cx) + kDir[k][0] * static_cast<float>(b.radius) * ease;
        float y = static_cast<float>(b.cy) + kDir[k][1] * static_cast<float>(b.radius) * ease;
        if (t > kExpandMs) {
            const float dt = static_cast<float>(t - kExpandMs) / 1000.0f;
            x += kDir[k][0] * 4.0f * dt;
            y += 0.5f * kGravity * dt * dt;
        }
        int px = static_cast<int>(x + 0.5f);
        int py = static_cast<int>(y + 0.5f);
        if (px < 0) px = 0;
        if (py < 0) py = 0;
        if (px > LV_HOR_RES - 2) px = LV_HOR_RES - 2;
        if (py > LV_VER_RES - 2) {
            lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        // 尾段由 2px 缩成 1px，模拟火花变暗收缩。
        const int size = (t < 720) ? 2 : 1;
        lv_obj_set_size(dot, size, size);
        lv_obj_set_pos(dot, px, py);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_HIDDEN);
    }
}

void OledDisplay::ShowCelebration(bool show) {
    DisplayLockGuard lock(this);
    if (celebration_overlay_ == nullptr) {
        return;
    }
    if (show) {
        celebration_start_ms_ = lv_tick_get();
        lv_obj_move_foreground(celebration_overlay_);
        lv_obj_remove_flag(celebration_overlay_, LV_OBJ_FLAG_HIDDEN);
        CelebrationFrame();
        if (celebration_timer_ != nullptr) {
            lv_timer_resume(celebration_timer_);
        }
    } else {
        if (celebration_timer_ != nullptr) {
            lv_timer_pause(celebration_timer_);
        }
        for (int i = 0; i < kCelebrateDotCount; i++) {
            if (celebration_dot_[i] != nullptr) {
                lv_obj_add_flag(celebration_dot_[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
        lv_obj_add_flag(celebration_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

void OledDisplay::ClearChatMessages() {
    // Display::ClearChatMessages() is a no-op by default, so without this
    // override the last recognised sentence stayed on screen after listening
    // timed out and collided with the standby clock.
    DisplayLockGuard lock(this);
    if (chat_message_label_ != nullptr) {
        lv_anim_delete(chat_message_label_, nullptr);
        lv_label_set_text(chat_message_label_, "");
    }
    if (content_right_ != nullptr) {
        lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
    }
}

// 待机双页的静态几何：眼睛宽度取屏高的 1.2 倍，给"大眼"留足存在感；
// 上下留 3 px 边距，闭眼时缩到 3 px 仍居中。
void OledDisplay::SetupStandby() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto icon_font = lvgl_theme->large_icon_font()->font();

    eye_h_ = LV_VER_RES - 6;
    eye_w_ = (LV_VER_RES * 6) / 5;
    eye_gap_ = LV_VER_RES / 4;
    // 瞳孔放大到屏高的 3/5：描边眼是空心的，瞳孔太小会像两个空心环，没有眼神。
    eye_pupil_ = eye_h_ * 3 / 5;

    standby_root_ = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(standby_root_);
    lv_obj_set_size(standby_root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(standby_root_, 0, 0);
    lv_obj_set_style_bg_color(standby_root_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(standby_root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(standby_root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(standby_root_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(standby_root_, LV_OBJ_FLAG_HIDDEN);

    // 页面条：高度是两屏，子对象在条内按屏高绝对定位。
    standby_pages_ = lv_obj_create(standby_root_);
    lv_obj_remove_style_all(standby_pages_);
    lv_obj_set_size(standby_pages_, LV_HOR_RES, LV_VER_RES * 2);
    lv_obj_set_pos(standby_pages_, 0, 0);
    lv_obj_set_style_bg_opa(standby_pages_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(standby_pages_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(standby_pages_, LV_SCROLLBAR_MODE_OFF);

    /* ---- 页 1：两只眼睛 ---- */
    standby_eye_page_ = lv_obj_create(standby_pages_);
    lv_obj_remove_style_all(standby_eye_page_);
    lv_obj_set_size(standby_eye_page_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(standby_eye_page_, 0, 0);
    lv_obj_set_style_bg_opa(standby_eye_page_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(standby_eye_page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(standby_eye_page_, LV_SCROLLBAR_MODE_OFF);

    const int eye_left_x = LV_HOR_RES / 2 - eye_gap_ / 2 - eye_w_;
    const int eye_slot_x[2] = {eye_left_x, LV_HOR_RES / 2 + eye_gap_ / 2};
    const int eye_y = (LV_VER_RES - eye_h_) / 2;

    for (int i = 0; i < 2; i++) {
        eye_outer_[i] = lv_obj_create(standby_eye_page_);
        lv_obj_remove_style_all(eye_outer_[i]);
        lv_obj_set_size(eye_outer_[i], eye_w_, eye_h_);
        lv_obj_set_pos(eye_outer_[i], eye_slot_x[i], eye_y);
        /* [standby_eyes] 黑底描边眼。
           原来是"整块白眼球 + 黑瞳孔"，在 32 px 高的单色屏上白色占了大半屏，
           观感就是整屏反显，眼睛反而变成两块扎眼的白斑。现在改成：
           屏幕保持黑色，眼睛只用 2 px 白色轮廓勾出来，靠轮廓发亮。
           闭眼时高度压到 3 px，上下两条边框并成一根横线，天然就是"闭眼"的形。 */
        lv_obj_set_style_bg_opa(eye_outer_[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(eye_outer_[i], 2, 0);
        lv_obj_set_style_border_color(eye_outer_[i], lv_color_white(), 0);
        lv_obj_set_style_border_opa(eye_outer_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye_outer_[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_remove_flag(eye_outer_[i], LV_OBJ_FLAG_SCROLLABLE);

        // 瞳孔：白圆，落在黑色眼窝里才有"眼神"。眨眼时被父对象裁掉，不用额外遮罩。
        // LVGL 的子对象坐标以"内容区"为原点，而内容区已经内缩了边框宽度，
        // 所以居中要按去掉 2 px 边框后的尺寸算，否则瞳孔整体会偏右下 2 px。
        constexpr int kEyeBorder = 2;
        eye_inner_[i] = lv_obj_create(eye_outer_[i]);
        lv_obj_remove_style_all(eye_inner_[i]);
        lv_obj_set_size(eye_inner_[i], eye_pupil_, eye_pupil_);
        lv_obj_set_pos(eye_inner_[i], (eye_w_ - 2 * kEyeBorder - eye_pupil_) / 2,
                       (eye_h_ - 2 * kEyeBorder - eye_pupil_) / 2);
        lv_obj_set_style_bg_color(eye_inner_[i], lv_color_white(), 0);
        lv_obj_set_style_bg_opa(eye_inner_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(eye_inner_[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_remove_flag(eye_inner_[i], LV_OBJ_FLAG_SCROLLABLE);
    }

    /* ---- 页 2：表情 + 时间 ---- */
    standby_info_page_ = lv_obj_create(standby_pages_);
    lv_obj_remove_style_all(standby_info_page_);
    lv_obj_set_size(standby_info_page_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(standby_info_page_, 0, LV_VER_RES);
    lv_obj_set_style_bg_opa(standby_info_page_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(standby_info_page_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(standby_info_page_, LV_SCROLLBAR_MODE_OFF);

    standby_emotion_ = lv_label_create(standby_info_page_);
    lv_obj_set_style_text_font(standby_emotion_, icon_font, 0);
    lv_obj_set_style_text_color(standby_emotion_, lv_color_white(), 0);
    lv_obj_set_style_pad_all(standby_emotion_, 0, 0);
    lv_label_set_text(standby_emotion_, MATERIAL_SYMBOLS_ROBOT_2);
    // 32 px 图标塞在 32 px 屏高里：按行框中线对齐，别用固定 y。
    lv_obj_align(standby_emotion_, LV_ALIGN_LEFT_MID, 1, 0);

    standby_time_ = lv_label_create(standby_info_page_);
    lv_obj_set_style_text_font(standby_time_, &font_noto_sans_basic_30_4, 0);
    lv_obj_set_style_text_color(standby_time_, lv_color_white(), 0);
    lv_obj_set_style_pad_all(standby_time_, 0, 0);
    lv_obj_set_width(standby_time_, LV_HOR_RES - 32);
    lv_obj_set_style_text_align(standby_time_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(standby_time_, LV_LABEL_LONG_CLIP);
    lv_label_set_text(standby_time_, "--:--");
    // 30 px 字面 + 43 px 行框（30 上伸 / 13 下伸），行框比屏高还高，
    // 所以垂直居中后再下压 2 px 才视觉居中；左边 32 px 留给表情图标。
    lv_obj_align(standby_time_, LV_ALIGN_LEFT_MID, 32, 2);

    // 眨眼驱动：60 ms 一拍，够密到看不出台阶，又不会把 LVGL 任务拖忙。
    blink_timer_ = lv_timer_create(&OledDisplay::BlinkTimerCb, 60, this);
    lv_timer_pause(blink_timer_);
}

void OledDisplay::BlinkTimerCb(lv_timer_t* timer) {
    auto self = static_cast<OledDisplay*>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->BlinkStep();
    }
}

// 只有眼睛页可见时才眨眼；状态页停留期间不做无谓重绘。
void OledDisplay::BlinkStep() {
    if (!standby_visible_ || standby_page_ != 0) {
        return;
    }
    constexpr uint32_t kCloseMs = 90;
    constexpr uint32_t kHoldMs = 60;
    constexpr uint32_t kOpenMs = 130;
    const int closed_h = 3;

    const uint32_t now = lv_tick_get();
    switch (blink_state_) {
        case 0:
            if (now >= next_blink_ms_) {
                blink_state_ = 1;
                blink_ms_ = now;
            }
            break;
        case 1: {  // 闭眼
            const uint32_t dt = now - blink_ms_;
            if (dt >= kCloseMs) {
                SetEyeHeight(closed_h);
                blink_state_ = 2;
                blink_ms_ = now;
            } else {
                SetEyeHeight(static_cast<int>(eye_h_ - (eye_h_ - closed_h) * dt / kCloseMs));
            }
            break;
        }
        case 2:  // 闭住的瞬间
            if (now - blink_ms_ >= kHoldMs) {
                blink_state_ = 3;
                blink_ms_ = now;
            }
            break;
        case 3: {  // 睁开
            const uint32_t dt = now - blink_ms_;
            if (dt >= kOpenMs) {
                SetEyeHeight(eye_h_);
                blink_state_ = 0;
                if (blink_double_ > 0) {
                    // 连眨的第二次收尾，回到正常间隔
                    blink_double_ = 0;
                    next_blink_ms_ = now + 7000 + (lv_rand(0, 6000));
                } else if (lv_rand(0, 99) < 12) {
                    // 偶尔连眨两下：固定节奏的眨眼像节拍器，不像活的。
                    // 概率从 18% 降到 12%，配合拉长的间隔，一分钟里只连眨一次左右。
                    blink_double_ = 1;
                    next_blink_ms_ = now + 180;
                } else {
                    // 7~13 秒一次。原来 2.2~5.4 秒，眼睛页停留 60 秒里要眨十几次，
                    // 看着像在抽搐；现在一页只眨 4~8 次，接近人发呆时的频率。
                    next_blink_ms_ = now + 7000 + (lv_rand(0, 6000));
                }
            } else {
                SetEyeHeight(static_cast<int>(closed_h + (eye_h_ - closed_h) * dt / kOpenMs));
            }
            break;
        }
        default:
            blink_state_ = 0;
            break;
    }
}

// 改变眼球高度导致视觉中心偏移，所以同步改 y；瞳孔由父对象裁剪，不用跟着改。
void OledDisplay::SetEyeHeight(int height) {
    const int h = height < 2 ? 2 : (height > eye_h_ ? eye_h_ : height);
    const int y = (LV_VER_RES - h) / 2;
    for (auto* eye : eye_outer_) {
        if (eye == nullptr) {
            continue;
        }
        lv_obj_set_height(eye, h);
        lv_obj_set_y(eye, y);
    }
    // 眼缝窄到装不下瞳孔时直接藏掉，否则会在缝里挤出一小块白斑，像卡了纸屑。
    const bool show_pupil = h >= eye_pupil_ + 4;
    for (auto* pupil : eye_inner_) {
        if (pupil == nullptr) {
            continue;
        }
        if (show_pupil) {
            lv_obj_remove_flag(pupil, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(pupil, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void OledDisplay::UpdateStandbyTime() {
    if (standby_time_ == nullptr) {
        return;
    }
    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char time_str[16];
    if (tm_now.tm_year < 2025 - 1900) {
        // RTC 还没同步，宁可显示占位符也不要把 1970 年糊上去
        snprintf(time_str, sizeof(time_str), "--:--");
    } else {
        snprintf(time_str, sizeof(time_str), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    }
    const char* current = lv_label_get_text(standby_time_);
    if (current == nullptr || strcmp(current, time_str) != 0) {
        lv_label_set_text(standby_time_, time_str);
    }
}

void OledDisplay::SwitchStandbyPage(int page) {
    if (standby_pages_ == nullptr) {
        return;
    }
    const int target_y = -page * LV_VER_RES;
    const int cur_y = lv_obj_get_y(standby_pages_);
    standby_page_ = page;
    if (cur_y == target_y) {
        return;
    }

    if (page == 0) {
        // 眼睛页出现：偷看若已攒够次数，就在这一页开头起手；否则只是记下起始时刻。
        HeadMotion::GetInstance().OnStandbyEyePageStart();
    } else {
        // 离开眼睛页时才结算"是否完整看过一页"，短停留不计。
        HeadMotion::GetInstance().OnStandbyEyePageEnd();
    }

    // 上一段动画没走完就再切，会两个动画抢同一属性，先清掉。
    lv_anim_delete(standby_pages_, nullptr);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, standby_pages_);
    lv_anim_set_values(&a, cur_y, target_y);
    lv_anim_set_duration(&a, 460);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&a, reinterpret_cast<lv_anim_exec_xcb_t>(lv_obj_set_y));
    lv_anim_start(&a);
}

void OledDisplay::ShowStandby(bool show) {
    if (standby_root_ == nullptr || show == standby_visible_) {
        return;
    }
    standby_visible_ = show;

    if (show) {
        // 普通待机界面（表情图标 + 状态栏 + 字幕）整体让位，避免两层叠在一起。
        if (container_ != nullptr) {
            lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_anim_delete(standby_pages_, nullptr);
        lv_obj_set_y(standby_pages_, 0);
        standby_page_ = 0;
        standby_switch_ms_ = lv_tick_get();
        SetEyeHeight(eye_h_);
        UpdateStandbyTime();
        lv_obj_remove_flag(standby_root_, LV_OBJ_FLAG_HIDDEN);
        // 本次待机直接从眼睛页开始，交给舵机侧记录这一页的起始时刻。
        HeadMotion::GetInstance().OnStandbyEyePageStart();
        if (blink_timer_ != nullptr) {
            blink_state_ = 0;
            next_blink_ms_ = lv_tick_get() + 1500;
            lv_timer_resume(blink_timer_);
        }
    } else {
        // 离开待机：如果正停在眼睛页，按实际停留时长结算这一页（够 45 秒才算一次）。
        HeadMotion::GetInstance().OnStandbyEyePageEnd();
        lv_anim_delete(standby_pages_, nullptr);
        lv_obj_add_flag(standby_root_, LV_OBJ_FLAG_HIDDEN);
        if (container_ != nullptr) {
            lv_obj_remove_flag(container_, LV_OBJ_FLAG_HIDDEN);
        }
        if (blink_timer_ != nullptr) {
            lv_timer_pause(blink_timer_);
        }
    }
}
void OledDisplay::UpdateStandbyClock(bool update_all) {
    // 128x64 面板没有双页待机，走基类的状态栏时钟。
    if (standby_root_ == nullptr) {
        LvglDisplay::UpdateStandbyClock(update_all);
        return;
    }

    auto state = Application::GetInstance().GetDeviceState();
    if (state != kDeviceStateIdle) {
        DisplayLockGuard lock(this);
        ShowStandby(false);
        last_displayed_clock_min_ = -1;
        return;
    }

    time_t now = time(nullptr);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    DisplayLockGuard lock(this);
    ShowStandby(true);
    if (tm_now.tm_year >= 2025 - 1900) {
        UpdateStandbyTime();
    }
    // 时间没同步时也照常轮换：否则刚开机没对上时分会永远卡在眼睛页，
    // 连舵机偷看的计数都推不动（它按眼睛页出现次数计）。

    // 眼睛页 1 分钟、时钟页 2 分钟。用 lv_tick 而不是比较分钟数，
    // 这样页面切换和整分钟无关，不会在每小时开头连着跳两次。
    const uint32_t now_ms = lv_tick_get();
    const uint32_t page_ms = (standby_page_ == 0) ? kEyePageMs : kClockPageMs;
    if (now_ms - standby_switch_ms_ >= page_ms) {
        standby_switch_ms_ = now_ms;
        SwitchStandbyPage(standby_page_ == 0 ? 1 : 0);
        ESP_LOGI(TAG, "Standby page -> %d", standby_page_);
    }
}

void OledDisplay::ShowAttentionOverlay(bool show) {
    DisplayLockGuard lock(this);
    if (attention_overlay_ == nullptr) {
        return;
    }
    if (show) {
        // 待机切页时可能重排过子对象顺序，显示前再提一次到最顶层。
        lv_obj_move_foreground(attention_overlay_);
        lv_obj_remove_flag(attention_overlay_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(attention_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

bool OledDisplay::SetEmotion(const char* emotion) {    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    const char* utf8 = noto_emoji_get_utf8(emotion);
    const lv_font_t* emotion_font = lvgl_theme->emoji_font()->font();
    if (utf8 == nullptr) {
        utf8 = material_symbols_get_utf8(emotion);
        emotion_font = lvgl_theme->large_icon_font()->font();
    }
    DisplayLockGuard lock(this);
    if (emotion_label_ == nullptr) {
        return false;
    }
    if (utf8 != nullptr) {
        lv_obj_set_style_text_font(emotion_label_, emotion_font, 0);
        lv_label_set_text(emotion_label_, utf8);
        // 待机页 2 要显示"系统当前表情"，必须跟着同一份结果走，
        // 否则会出现"平时是笑脸、待机页还挂着机器人"的割裂。
        if (standby_emotion_ != nullptr) {
            lv_obj_set_style_text_font(standby_emotion_, emotion_font, 0);
            lv_label_set_text(standby_emotion_, utf8);
        }
        return true;
    }
    // Neither font has a glyph for this name, so what is shown is the neutral placeholder and
    // not the emotion that was asked for.
    lv_obj_set_style_text_font(emotion_label_, lvgl_theme->emoji_font()->font(), 0);
    lv_label_set_text(emotion_label_, NOTO_EMOJI_NEUTRAL);
    if (standby_emotion_ != nullptr) {
        lv_obj_set_style_text_font(standby_emotion_, lvgl_theme->emoji_font()->font(), 0);
        lv_label_set_text(standby_emotion_, NOTO_EMOJI_NEUTRAL);
    }
    return false;
}

void OledDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(theme);
    auto text_font = lvgl_theme->text_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
}

void OledDisplay::SetPowerSaveMode(bool on) {
    if (panel_) {
        Settings settings("wifi", false);
        if (settings.GetBool("power_save_display_off", false)) {
            esp_lcd_panel_disp_on_off(panel_, !on);
        }
    }
    LvglDisplay::SetPowerSaveMode(on);
}
