#include "exio.h"
#include "board.h"
#include "i2c.h"
#include <Arduino.h>
#include <Wire.h>

#define REG_INPUT 0x00
#define REG_OUTPUT 0x01
#define REG_CONFIG 0x03

static uint8_t s_out = 0x00;  // 输出寄存器缓存，避免每次都读改写

static bool write_reg(uint8_t reg, uint8_t val) {
  i2c_lock();
  Wire.beginTransmission(TCA9554_ADDR);
  Wire.write(reg);
  Wire.write(val);
  bool ok = Wire.endTransmission() == 0;
  i2c_unlock();
  return ok;
}

bool exio_init() {
  // 全部配置为输出，初始全低
  if (!write_reg(REG_OUTPUT, 0x00)) return false;
  if (!write_reg(REG_CONFIG, 0x00)) return false;
  s_out = 0x00;
  return true;
}

void exio_write(uint8_t pin, bool level) {
  if (pin < 1 || pin > 8) return;
  uint8_t mask = 1u << (pin - 1);
  uint8_t next = level ? (s_out | mask) : (s_out & ~mask);
  if (next == s_out) return;
  if (write_reg(REG_OUTPUT, next)) s_out = next;
}

uint8_t exio_read_outputs() { return s_out; }

void buzzer_pulse(uint16_t ms) {
  exio_write(EXIO_BUZZER, true);
  delay(ms);
  exio_write(EXIO_BUZZER, false);
}
