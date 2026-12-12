// QMI8658 三轴加速度：只用来检测「摇晃鱼缸」。
#include "imu.h"
#include "board.h"
#include "i2c.h"

#include <Arduino.h>
#include <Wire.h>

#define QMI_WHO_AM_I 0x00
#define QMI_CTRL1 0x02
#define QMI_CTRL2 0x03
#define QMI_CTRL7 0x08
#define QMI_AX_L 0x35

static uint8_t s_addr = 0;

static bool rd(uint8_t reg, uint8_t *buf, int len) {
  i2c_lock();
  Wire.beginTransmission(s_addr);
  Wire.write(reg);
  if (Wire.endTransmission(true) != 0) {
    i2c_unlock();
    return false;
  }
  bool ok = Wire.requestFrom((int)s_addr, len) == len;
  for (int i = 0; ok && i < len; i++) buf[i] = Wire.read();
  i2c_unlock();
  return ok;
}

static bool wr(uint8_t reg, uint8_t val) {
  i2c_lock();
  Wire.beginTransmission(s_addr);
  Wire.write(reg);
  Wire.write(val);
  bool ok = Wire.endTransmission(true) == 0;
  i2c_unlock();
  return ok;
}

bool imu_init() {
  const uint8_t cand[2] = {0x6B, 0x6A};
  for (int i = 0; i < 2; i++) {
    s_addr = cand[i];
    uint8_t who = 0;
    if (rd(QMI_WHO_AM_I, &who, 1) && who == 0x05) break;
    s_addr = 0;
  }
  if (!s_addr) return false;
  wr(QMI_CTRL1, 0x40);  // 内部 2MHz 振荡器 + 地址自增
  wr(QMI_CTRL2, 0x13);  // ±4g / 1000Hz
  wr(QMI_CTRL7, 0x03);  // 加速度 + 陀螺仪使能
  return true;
}

bool imu_read(float *ax, float *ay, float *az) {
  uint8_t b[6];
  if (!rd(QMI_AX_L, b, 6)) return false;
  const float k = 4.0f / 32768.0f;
  *ax = (int16_t)(b[1] << 8 | b[0]) * k;
  *ay = (int16_t)(b[3] << 8 | b[2]) * k;
  *az = (int16_t)(b[5] << 8 | b[4]) * k;
  return true;
}
