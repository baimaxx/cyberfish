#pragma once
#include <stdint.h>

// TCA9554PWR：8 路 IO 扩展，板上的 LCD 复位/触摸复位/LCD 片选/蜂鸣器都挂在它上面
bool exio_init();
void exio_write(uint8_t pin, bool level);   // pin: 1..8
uint8_t exio_read_outputs();
void buzzer_pulse(uint16_t ms);
