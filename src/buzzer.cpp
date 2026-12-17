#include "buzzer.h"
#include "board.h"
#include "exio.h"
#include "i2c.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

struct Sfx {
  const uint16_t *n;  // (Hz, ms) 交替，Hz=0 是静音
  int cnt;
};

// 蜂鸣器挂在 TCA9554 上，每次翻转都要走一次 400kHz I2C 写（70~150us）。
// 所以只能用半周期远大于这个开销的频率——表里一律不超过 1000Hz，
// 再高写延迟就占了半个周期，听起来就是一片刺啦声。
static const uint16_t S_ALERT[] = {440, 90, 0, 40, 440, 90, 0, 40, 440, 140};
static const uint16_t S_BTN[] = {880, 24, 988, 24};
static const uint16_t S_SHAKE[] = {200, 60, 160, 60, 220, 60, 180, 90};
static const uint16_t S_DIE[] = {392, 120, 330, 120, 262, 240};
static const uint16_t S_REVIVE[] = {392, 60, 494, 60, 587, 60, 784, 130};
static const uint16_t S_BOOT[] = {392, 80, 523, 80, 659, 80, 784, 80, 988, 220};
static const uint16_t S_WATER[] = {300, 90, 400, 90, 500, 90, 600, 90, 700, 160};
static const uint16_t S_LEVEL[] = {659, 70, 784, 70, 988, 70, 988, 190};
// 欢乐颂第一句：E E F G | G F E D | C C D E | E. D D，一八分音符 170ms
static const uint16_t S_ODE[] = {330, 170, 330, 170, 349, 170, 392, 170, 392, 170, 349, 170,
                                 330, 170, 294, 170, 262, 170, 262, 170, 294, 170, 330, 170,
                                 330, 255, 294, 85,  294, 340};

static const Sfx SFX[SFX_COUNT] = {
    {S_ALERT, 10}, {S_BTN, 4},    {S_SHAKE, 8},  {S_DIE, 6},   {S_REVIVE, 8},
    {S_BOOT, 10},  {S_WATER, 10}, {S_LEVEL, 8},  {S_ODE, 30},
};

static portMUX_TYPE s_spin = portMUX_INITIALIZER_UNLOCKED;
static int8_t s_queue[4];
static uint8_t s_qn = 0;
static TaskHandle_t s_task = nullptr;
static volatile bool s_busy = false;
static volatile bool s_mute = true;  // 默认静音：要出声用串口 'M' 打开
static volatile bool s_abort = false;      // 让正在响的音提前收尾
static volatile bool s_note_pend = false;  // 有一个待弹的单音
static volatile int s_note_hz = 0, s_note_ms = 0;
static volatile bool s_bus_req = false;   // 主循环想在音符间隙借 I2C 总线
static volatile bool s_bus_hold = false;  // 蜂鸣器任务已停在两个音之间，总线归主循环

// 只在两次 tone 之间调用：主循环借总线时停一下，等它用完再接着响。
// 停在音与音之间不占任何半周期，零点几毫秒的停顿听不出来。
static void bus_gap() {
  if (!s_bus_req) return;
  s_bus_hold = true;
  while (s_bus_req) taskYIELD();
  s_bus_hold = false;
}

static void tone(int hz, int ms) {
  if (hz <= 0) {
    vTaskDelay(pdMS_TO_TICKS(ms));
    return;
  }
  const int half = 500000 / hz;
  const uint32_t t_end = micros() + (uint32_t)ms * 1000u;
  uint32_t next = micros();
  bool on = true;
  while (micros() < t_end) {
    if (s_abort) break;
    i2c_lock();
    exio_write(EXIO_BUZZER, on);
    i2c_unlock();
    on = !on;
    // 按绝对时间点等下一次翻转：累加 delay 会把每次 I2C 的耗时差放大成整段音高漂移。
    // 忙等而不是 delayMicroseconds——后者超过 1ms 会落到 tick 上，粒度太粗。
    next += half;
    uint32_t now = micros();
    if ((int32_t)(next - now) < 0) next = now;
    while ((int32_t)(next - micros()) > 0) {}
  }
  i2c_lock();
  exio_write(EXIO_BUZZER, false);
  i2c_unlock();
}

static void buzzer_task(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
      // 单音优先于排队里的音效：弹琴要跟手，音效可以等
      int hz = 0, ms = 0;
      portENTER_CRITICAL(&s_spin);
      if (s_note_pend) {
        s_note_pend = false;
        hz = s_note_hz;
        ms = s_note_ms;
      }
      portEXIT_CRITICAL(&s_spin);
      if (hz > 0) {
        s_abort = false;
        tone(hz, ms);
        bus_gap();
        continue;
      }

      int id = -1;
      bool idle = false;
      portENTER_CRITICAL(&s_spin);
      if (s_qn) {
        id = s_queue[0];
        for (int i = 1; i < s_qn; i++) s_queue[i - 1] = s_queue[i];
        s_qn--;
      } else if (!s_note_pend) {
        // 清 busy 和「队列空」判定放在同一个临界区：主循环刚好入队的音效不会被这里写丢 busy
        s_busy = false;
        idle = true;
      }
      portEXIT_CRITICAL(&s_spin);
      if (id < 0) {
        if (idle) break;
        continue;  // 刚入队了单音，回到循环顶先取它
      }
      s_abort = false;
      const Sfx *s = &SFX[id];
      for (int i = 0; i < s->cnt; i += 2) {
        tone(s->n[i], s->n[i + 1]);
        bus_gap();
      }
    }
  }
}

void buzzer_init() {
  xTaskCreatePinnedToCore(buzzer_task, "buzz", 2048, nullptr, 1, &s_task, 0);
}

void buzzer_sfx(int id) {
  if (id < 0 || id >= SFX_COUNT || !s_task || s_mute) return;
  portENTER_CRITICAL(&s_spin);
  if (s_qn < 4) s_queue[s_qn++] = (int8_t)id;
  s_busy = true;  // 和入队同在一个临界区，避免被任务收尾时的清 busy 写丢
  portEXIT_CRITICAL(&s_spin);
  xTaskNotifyGive(s_task);
}

void buzzer_set_mute(bool m) { s_mute = m; }
bool buzzer_muted() { return s_mute; }

bool buzzer_busy() { return s_busy; }

void buzzer_bus_request() { s_bus_req = true; }
bool buzzer_bus_hold() { return s_bus_hold; }
void buzzer_bus_release() { s_bus_req = false; }

void buzzer_note(int hz, int ms) {
  if (hz <= 0 || !s_task || s_mute) return;
  portENTER_CRITICAL(&s_spin);
  s_note_hz = hz;
  s_note_ms = ms;
  s_note_pend = true;  // 只留最新一个：连点时前面的音直接被顶掉
  s_busy = true;
  portEXIT_CRITICAL(&s_spin);
  s_abort = true;  // 正在响的音效提前收尾
  xTaskNotifyGive(s_task);
}
