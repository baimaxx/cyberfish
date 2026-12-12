#include "touch.h"
#include "board.h"
#include "exio.h"
#include "i2c.h"

#include <Arduino.h>
#include <Wire.h>

#define REG_STATUS 0x814E
#define REG_POINT1 0x8150

static bool rd(uint16_t reg, uint8_t *buf, uint32_t len) {
  i2c_lock();
  Wire.beginTransmission(GT911_ADDR);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  if (Wire.endTransmission(true) != 0) {
    i2c_unlock();
    return false;
  }
  if (Wire.requestFrom((int)GT911_ADDR, (int)len) != (int)len) {
    i2c_unlock();
    return false;
  }
  for (uint32_t i = 0; i < len; i++) buf[i] = Wire.read();
  i2c_unlock();
  return true;
}

static bool wr8(uint16_t reg, uint8_t val) {
  i2c_lock();
  Wire.beginTransmission(GT911_ADDR);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  Wire.write(val);
  bool ok = Wire.endTransmission(true) == 0;
  i2c_unlock();
  return ok;
}

bool touch_init() {
  // INT 保持低电平复位 -> GT911 地址选 0x5D
  pinMode(PIN_TP_INT, OUTPUT);
  digitalWrite(PIN_TP_INT, LOW);

  exio_write(EXIO_TP_RST, false);
  delay(10);
  exio_write(EXIO_TP_RST, true);
  delay(200);

  digitalWrite(PIN_TP_INT, HIGH);
  pinMode(PIN_TP_INT, INPUT);
  delay(50);

  uint8_t id[4] = {0};
  if (!rd(0x8140, id, 4)) return false;
  Serial.printf("[touch] GT911 id=%c%c%c%c\n", id[0], id[1], id[2], id[3]);

  uint8_t res[4] = {0};
  if (rd(0x8146, res, 4)) {
    Serial.printf("[touch] x_max=%u y_max=%u\n", (unsigned)((res[1] << 8) | res[0]),
                  (unsigned)((res[3] << 8) | res[2]));
  }
  return true;
}

TouchEvent touch_poll(uint16_t *x, uint16_t *y) {
  uint8_t st = 0;
  if (!rd(REG_STATUS, &st, 1)) return TOUCH_NONE;
  if ((st & 0x80) == 0) return TOUCH_NONE;  // 没有新报文

  uint8_t cnt = st & 0x0F;
  TouchEvent ev = TOUCH_UP;

  if (cnt > 0 && cnt <= 5) {
    uint8_t p[8] = {0};
    if (rd(REG_POINT1, p, 8)) {
      // 0x8150: x_l, x_h, y_l, y_h, size_l, size_h, ...
      *x = (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
      *y = (uint16_t)(((uint16_t)p[3] << 8) | p[2]);
      ev = TOUCH_DOWN;
    }
  }
  wr8(REG_STATUS, 0x00);
  return ev;
}
