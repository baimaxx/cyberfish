#pragma once
#include <stdint.h>
#include "esp_lcd_panel_ops.h"

// 每个 bounce buffer 的行数（必须能整除 640）。两块共 2 * 32 * 480 * 2 = 60KB 内部 RAM。
// 行数越多，单次回调的 DMA 窗口越长（32 行 → 两倍于 16 行的窗口），用来吸收鱼群聚团时的单块尖峰。
#define BOUNCE_LINES 32

extern esp_lcd_panel_handle_t panel_handle;

// pclk_hz 只是请求值，LCD_CAM 只能整数分频（240MHz / n），实际值用 display_actual_pclk() 查
bool display_init(uint32_t pclk_hz);
void display_set_backlight(uint8_t percent);
// 开机用：从全黑渐亮到 percent，避免背光一次性跳亮
void display_backlight_fade_in(uint8_t percent, int steps, int step_ms);
uint32_t display_actual_pclk();
uint32_t display_refresh_hz();
uint32_t display_block_us();
uint32_t display_vsync_count();

// 由 main.cpp 实现：往 DMA 的 bounce buffer 里填像素。
// 在 ISR 里被调用，pos_px 是这一帧已经送出的像素数。
bool render_bounce(void *buf, int pos_px, int len_bytes);
