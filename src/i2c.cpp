#include "i2c.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static SemaphoreHandle_t s_mtx;

// 递归锁：蜂鸣器任务先拿锁再调 exio_write，而 exio_write 内部还会再拿一次。
void i2c_init() { s_mtx = xSemaphoreCreateRecursiveMutex(); }

void i2c_lock() {
  if (s_mtx) xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY);
}

void i2c_unlock() {
  if (s_mtx) xSemaphoreGiveRecursive(s_mtx);
}
