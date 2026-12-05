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
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>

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

        // [presence_greeting] 人体感应问候的开关与状态查询
        mcp_server.AddTool(
            "self.presence.set_enabled",
            "Enable or disable the presence greeting (greets when someone walks up)",
            PropertyList({Property("enabled", kPropertyTypeBoolean)}),
            [](const PropertyList& properties) -> ReturnValue {
                bool on = properties["enabled"].value<bool>();
                PresenceGreeting::GetInstance().SetEnabled(on);
                return on;
            });

        mcp_server.AddTool(
            "self.presence.status",
            "Get presence sensor status: sensor level, armed state, warm-up and cooldown",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& presence = PresenceGreeting::GetInstance();
                std::string status = presence.sensor_high() ? "sensor=high" : "sensor=low";
                status += " armed=" + std::to_string(presence.armed() ? 1 : 0);
                status += " warmup_done=" + std::to_string(presence.warmed_up() ? 1 : 0);
                status += " ready_in=" + std::to_string(presence.seconds_until_ready()) + "s";
                status += " enabled=" + std::to_string(presence.enabled() ? 1 : 0);
                return status;
            });

        // [presence_greeting] 手动触发一次问候：用来单独验证播放通道，不依赖传感器。
        mcp_server.AddTool(
            "self.presence.greet_now",
            "Say one greeting right now. Use this to test the speaker; it waits until the "
            "device is idle before playing",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                bool ok = PresenceGreeting::GetInstance().GreetNow();
                return std::string(ok ? "greeting armed, will play once idle"
                                      : "greeting rejected");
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
        // [presence_greeting] PIR 轮询从这里开始计时，所以 60 秒预热从开机算起。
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
