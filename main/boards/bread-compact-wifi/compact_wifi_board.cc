#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "hourly_chime.h"  // [hourly_chime]
#include "presence_greeting.h"  // [presence_greeting]
#include "head_motion.h"  // [head_motion]
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>

#include <cstdio>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    // 物联网初始化，逐步迁移到 MCP 协议
    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);

        // [hourly_chime] 整点报时的语音开关与静音时段，同时供 MCP 调用
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool(
            "self.chime.set_enabled",
            "Enable or disable the hourly time announcement",
            PropertyList({Property("enabled", kPropertyTypeBoolean)}),
            [](const PropertyList& properties) -> ReturnValue {
                bool on = properties["enabled"].value<bool>();
                HourlyChime::GetInstance().SetEnabled(on);
                return on;
            });

        mcp_server.AddTool(
            "self.chime.set_quiet_hours",
            "Set quiet hours for the hourly chime, 24h clock, end is exclusive",
            PropertyList({Property("start_hour", kPropertyTypeInteger, 23, 0, 23),
                           Property("end_hour", kPropertyTypeInteger, 7, 0, 23)}),
            [](const PropertyList& properties) -> ReturnValue {
                int start = properties["start_hour"].value<int>();
                int end = properties["end_hour"].value<int>();
                HourlyChime::GetInstance().SetQuietHours(start, end);
                return true;
            });

        mcp_server.AddTool(
            "self.chime.now",
            "Get the current local time as HH:MM. Returns the time text so you can phrase "
            "the reply yourself; when the device is idle it also announces the time aloud.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& chime = HourlyChime::GetInstance();
                if (!chime.IsTimeSynced()) {
                    return std::string("time_not_synced");
                }
                std::string now_text = chime.TimeString();
                // 空闲态才主动播报；正在回复用户时只把时间交给模型措辞，
                // 避免在 speaking 状态下打断自己的 TTS 而触发非法状态转换。
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    chime.ChimeNow();
                }
                return now_text;
            });

        // [head_motion] 云台调试与开关。接线完成后先用 self.head.test 扫一遍行程，
        // 确认点头方向；如果方向反了，把 main/head_motion.cc 顶部的 HEAD_PITCH_NOD_SIGN
        // 改成 1（那个文件里有详细说明，别改 config.h，模块那边读不到）。
        mcp_server.AddTool(
            "self.head.test",
            "Sweep the pan-tilt head slowly (left, right, slight nod) and return to center. "
            "Use this to verify servo wiring and nod direction.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                HeadMotion::GetInstance().SelfTest();
                return true;
            });

        mcp_server.AddTool(
            "self.head.set_enabled",
            "Enable or disable the pan-tilt head. When disabled the head is parked at center",
            PropertyList({Property("enabled", kPropertyTypeBoolean)}),
            [](const PropertyList& properties) -> ReturnValue {
                bool on = properties["enabled"].value<bool>();
                HeadMotion::GetInstance().SetEnabled(on);
                return on;
            });

        // [presence_greeting] 人体感应问候。2026-12-07 换新模块后恢复启用，
        // 接线为 VCC->独立5V、GND->公共地、OUT->GPIO10。
        // greet_now 是排障入口：它绕过冷却与静音时段，用来单独验证"能不能出声"；
        // status 用来区分"没检测到人"和"检测到了但被冷却拦下"。
        mcp_server.AddTool(
            "self.presence.set_enabled",
            "Enable or disable presence greeting (PIR-based auto greeting).",
            PropertyList({Property("enabled", kPropertyTypeBoolean)}),
            [](const PropertyList& properties) -> ReturnValue {
                bool on = properties["enabled"].value<bool>();
                PresenceGreeting::GetInstance().SetEnabled(on);
                return on;
            });

        mcp_server.AddTool(
            "self.presence.status",
            "Report PIR state: enabled, warmed_up, armed, sensor_high, ready_in_s.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& p = PresenceGreeting::GetInstance();
                char buf[192];
                snprintf(buf, sizeof(buf),
                         "{\"enabled\":%d,\"warmed_up\":%d,\"armed\":%d,\"sensor_high\":%d,"
                         "\"ready_in_s\":%d}",
                         p.enabled() ? 1 : 0, p.warmed_up() ? 1 : 0, p.armed() ? 1 : 0,
                         p.sensor_high() ? 1 : 0, p.seconds_until_ready());
                return std::string(buf);
            });

        mcp_server.AddTool(
            "self.presence.greet_now",
            "Greet immediately, ignoring cooldown and quiet hours. For testing the greeting sound.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                return PresenceGreeting::GetInstance().GreetNow();
            });
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();
        // [head_motion] 双舵机云台。放在这里是因为要在音频/网络起来之前就把
        // 两路 PWM 定到 90° 中位，避免舵机上电后无信号乱摆。
        HeadMotion::GetInstance().Initialize(HEAD_YAW_GPIO, HEAD_PITCH_GPIO);
        // [presence_greeting] 人体感应：上电预热 60 秒；开机那次不受冷却限制；
        // 之后必须"人离开 + 从离开时刻起连续 300 秒无感应"才允许下一次问候。
        PresenceGreeting::GetInstance().Initialize(PRESENCE_PIR_GPIO);
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
