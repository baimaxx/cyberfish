#pragma once
#include <stdint.h>

enum TouchEvent {
  TOUCH_NONE = 0,  // 没有新报文（手指状态不变）
  TOUCH_DOWN,      // 有触摸点
  TOUCH_UP,        // 抬手
};

bool touch_init();
TouchEvent touch_poll(uint16_t *x, uint16_t *y);
