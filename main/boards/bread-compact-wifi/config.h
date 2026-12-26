#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE  16000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// 如果使用 Duplex I2S 模式，请注释下面一行
#define AUDIO_I2S_METHOD_SIMPLEX

#ifdef AUDIO_I2S_METHOD_SIMPLEX

#define AUDIO_I2S_MIC_GPIO_WS   GPIO_NUM_4
#define AUDIO_I2S_MIC_GPIO_SCK  GPIO_NUM_5
#define AUDIO_I2S_MIC_GPIO_DIN  GPIO_NUM_6
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_7
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_15
#define AUDIO_I2S_SPK_GPIO_LRCK GPIO_NUM_16

#else

#define AUDIO_I2S_GPIO_WS GPIO_NUM_4
#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_5
#define AUDIO_I2S_GPIO_DIN  GPIO_NUM_6
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_7

#endif


#define BUILTIN_LED_GPIO        GPIO_NUM_48
#define BOOT_BUTTON_GPIO        GPIO_NUM_0
#define TOUCH_BUTTON_GPIO       GPIO_NUM_47
#define VOLUME_UP_BUTTON_GPIO   GPIO_NUM_40
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_39

#define DISPLAY_SDA_PIN GPIO_NUM_41
#define DISPLAY_SCL_PIN GPIO_NUM_42
#define DISPLAY_WIDTH   128

#if CONFIG_OLED_SSD1306_128X32
#define DISPLAY_HEIGHT  32
#elif CONFIG_OLED_SSD1306_128X64
#define DISPLAY_HEIGHT  64
#elif CONFIG_OLED_SH1106_128X64
#define DISPLAY_HEIGHT  64
#define SH1106
#else
#error "OLED display type is not selected"
#endif

#define DISPLAY_MIRROR_X true
#define DISPLAY_MIRROR_Y true


// A MCP Test: Control a lamp
#define LAMP_GPIO GPIO_NUM_18

// [head_motion] 双舵机云台（180° 舵机 × 2，初始 90°）
// 接线：两台舵机 VCC(红) -> 独立 5V 电源正极；GND(棕) -> 公共地
//       （必须与主板 GND 连在一起）；SIG(橙) -> 下面两个 GPIO。
// 舵机电源绝不从主板 5V 引脚取，否则一起动就把板子拉复位。
#define HEAD_YAW_GPIO   GPIO_NUM_8   // 水平舵机（左右）
#define HEAD_PITCH_GPIO GPIO_NUM_9   // 俯仰舵机（点头）
// 点头方向与脉宽行程在 main/head_motion.cc 顶部标定（不是这里——board 目录
// 不在 main/ 的 include 路径里，写在这边模块那头读不到）。

// [presence_greeting] 人体红外感应（2026-12-07 更换新模块后恢复测试）
// 接线：VCC(+) -> 独立 5V 电源正极；GND(-) -> 公共地（必须与主板 GND 连在一起）；
//       OUT -> GPIO10，检测到人时输出高电平。
// 电压提示：GPIO10 同时是 ADC1_CH9，固件会顺带采样做诊断。若心跳日志里的 mv
// 接近 3000（12dB 衰减的满量程），说明模块输出是 5V 电平——ESP32 的 GPIO 不能
// 直接承受 5V，必须加分压或把模块改到 3.3V 供电后再用。
#define PRESENCE_PIR_GPIO GPIO_NUM_10

#endif // _BOARD_CONFIG_H_
