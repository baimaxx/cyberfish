// 板级引脚定义：Waveshare ESP32-S3-Touch-LCD-2.8B
// 480x640 RGB 屏(ST7701) + GT911 触摸 + QMI8658 + PCF85063 + TCA9554 + 蜂鸣器
#pragma once

// ---------------- LCD 480x640 RGB ----------------
#define LCD_H_RES 480
#define LCD_V_RES 640

// ST7701 初始化用的 3 线 SPI（只用来写初始化序列）
#define PIN_LCD_SPI_SCLK 2
#define PIN_LCD_SPI_MOSI 1

// 背光 PWM
#define PIN_LCD_BL 6

// RGB 并口时序线
#define PIN_LCD_HSYNC 38
#define PIN_LCD_VSYNC 39
#define PIN_LCD_DE 40
#define PIN_LCD_PCLK 41

// RGB 数据线 D0..D15
static const int LCD_DATA_PINS[16] = {
    5, 45, 48, 47, 21, 14, 13, 12, 11, 10, 9, 46, 3, 8, 18, 17};

// ---------------- I2C 总线 ----------------
#define PIN_I2C_SDA 15
#define PIN_I2C_SCL 7
#define I2C_FREQ 400000

// ---------------- TCA9554 IO 扩展 ----------------
#define TCA9554_ADDR 0x20
#define EXIO_LCD_RST 1
#define EXIO_TP_RST 2
#define EXIO_LCD_CS 3
#define EXIO_SD_D3 4
#define EXIO_BUZZER 8

// ---------------- 触摸 GT911 ----------------
#define GT911_ADDR 0x5D
#define PIN_TP_INT 16

// ---------------- 其它外设 ----------------
#define PIN_BTN_BOOT 0  // BOOT 键，按下接地
#define PIN_BAT_ADC 4
#define QMI8658_ADDR 0x6B
#define PCF85063_ADDR 0x51
