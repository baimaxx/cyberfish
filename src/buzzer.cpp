#include "buzzer.h"
#include "board.h"
#include "exio.h"
#include "i2c.h"

#include <Arduino.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

struct Sfx {
  const uint16_t *n;  // (Hz, ms) 交替，Hz=0 是静音
  int cnt;
  const char *rtttl;  // 非空时改播 RTTTL 简谱，n/cnt 不用
};

struct Note {
  uint16_t hz;  // 0 = 休止
  uint16_t ms;
};

// 蜂鸣器挂在 TCA9554 上，每次翻转都要走一次 400kHz I2C 写（70~150us）。
// 所以只能用半周期远大于这个开销的频率——普通音效不超过 1000Hz；
// 配乐里最高的 G6(1568Hz) 半周期 318us 也够一次翻转，再高就降八度。
static const uint16_t S_ALERT[] = {440, 90, 0, 40, 440, 90, 0, 40, 440, 140};
static const uint16_t S_BTN[] = {880, 24, 988, 24};
static const uint16_t S_SHAKE[] = {200, 60, 160, 60, 220, 60, 180, 90};
static const uint16_t S_BOOT[] = {392, 80, 523, 80, 659, 80, 784, 80, 988, 220};
// 欢乐颂第一句：E E F G | G F E D | C C D E | E. D D，一八分音符 170ms
static const uint16_t S_ODE[] = {330, 170, 330, 170, 349, 170, 392, 170, 392, 170, 349, 170,
                                 330, 170, 294, 170, 262, 170, 262, 170, 294, 170, 330, 170,
                                 330, 255, 294, 85,  294, 340};

// 事件配乐用 RTTTL 简谱写（诺基亚铃声记法）：d=默认时值 o=默认八度 b=速度，冒号后是音符
// 超级玛丽开场：E E 停 E 停 C E 停 G，约 1.25 秒
static const char R_MARIO[] = "mario:d=8,o=5,b=240:e,e,p,e,p,c,e,p,4g";
// 超级玛丽死亡曲：C5 C#5 D5 三个短音，停顿后 B4 F5 F5 F5 E5 D5 C5 E4 E4 C4，约 3.3 秒
static const char R_DIE[] =
    "die:d=32,o=4,b=355:c.5,p,c#.5,p,16d.5,p,2p,1p,8b.,p.,8f.5,p.,4p,"
    "8f.5,p.,4f5,16p,4e5,16p,4d5,16p,8c.5,p.,8e.,p.,4p,8e.,p.,8c.,p.";
// 超级玛丽 1-up：E5 G5 E6 C6 D6 G6，约 0.75 秒
static const char R_LIFE[] =
    "life:d=8,o=4,b=450:e.5,32p.,g.5,32p.,e.6,32p.,c.6,32p.,d.6,32p.,g.6,32p.";
// 超级玛丽金币：B5 → E6，约 0.36 秒
static const char R_COIN[] = "coin:d=8,o=5,b=250:b,4e6";
// 吃食彩蛋旋律：五声音阶 C D E G A 拼的短句，约 0.6~1.1 秒
// 小星星：C C G G A A G
static const char R_TWINKLE[] = "twinkle:d=8,o=4,b=260:c,c,g,g,a,a,g,2p";
// 两只老虎：C D E C
static const char R_TIGER[] = "tiger:d=8,o=4,b=260:c,d,e,c,4p";
// 五声上行：C E G A C5
static const char R_ARP_UP[] = "arpu:d=8,o=4,b=300:c,e,g,a,c5,4p";
// 五声下行：C5 A G E C
static const char R_ARP_DOWN[] = "arpd:d=8,o=4,b=300:c5,a,g,e,c,4p";
// 五声合奏：C E G A C5 E5 G5 A5 琶音
static const char R_ENSEMBLE[] = "ens:d=8,o=4,b=280:c,e,g,a,c5,e5,g5,4a5,4p";
// 图鉴首次发现：8 个品种各一段五声短句
static const char R_KIND0[] = "k0:d=8,o=4,b=300:c,e,g,e,4c";
static const char R_KIND1[] = "k1:d=8,o=4,b=300:g,a,g,e,4g";
static const char R_KIND2[] = "k2:d=8,o=4,b=280:e,g,c5,g,4e";
static const char R_KIND3[] = "k3:d=8,o=4,b=260:d,e,g,e,4d";
static const char R_KIND4[] = "k4:d=8,o=4,b=320:c5,a,g,a,4c5";
static const char R_KIND5[] = "k5:d=8,o=4,b=300:a,c5,a,g,4a";
static const char R_KIND6[] = "k6:d=8,o=4,b=290:e,g,a,c5,4a";
static const char R_KIND7[] = "k7:d=8,o=4,b=250:c,e,d,g,4e";
// 图鉴 8 种集齐彩蛋
static const char R_CODEX[] = "codex:d=8,o=4,b=300:c,e,g,c5,e5,g5,4c6,4p";

static const Sfx SFX[SFX_COUNT] = {
    {S_ALERT, 10, nullptr},       {S_BTN, 4, nullptr},        {S_SHAKE, 8, nullptr},
    {nullptr, 0, R_DIE},          {nullptr, 0, R_LIFE},       {S_BOOT, 10, nullptr},
    {nullptr, 0, R_MARIO},        {nullptr, 0, R_COIN},       {S_ODE, 30, nullptr},
    {nullptr, 0, R_TWINKLE},      {nullptr, 0, R_TIGER},      {nullptr, 0, R_ARP_UP},
    {nullptr, 0, R_ARP_DOWN},     {nullptr, 0, R_ENSEMBLE},   {nullptr, 0, R_KIND0},
    {nullptr, 0, R_KIND1},        {nullptr, 0, R_KIND2},      {nullptr, 0, R_KIND3},
    {nullptr, 0, R_KIND4},        {nullptr, 0, R_KIND5},      {nullptr, 0, R_KIND6},
    {nullptr, 0, R_KIND7},        {nullptr, 0, R_CODEX},
};

static constexpr int MAX_TUNE = 64;
static constexpr int MAX_HZ = 1600;
static Note s_tune[MAX_TUNE];

// 解析 RTTTL：name:d=4,o=5,b=120:8e6,4c,...
// 音高和时值全用整数查表算，不碰浮点——蜂鸣器任务只有 2KB 栈
static int parse_rtttl(const char *s, Note *out, int max) {
  const char *defs = strchr(s, ':');
  if (!defs) return 0;
  const char *notes = strchr(defs + 1, ':');
  if (!notes) return 0;
  defs++;
  notes++;

  int def_dur = 4, def_oct = 5, bpm = 120;
  while (defs < notes) {
    const char *eq = static_cast<const char *>(memchr(defs, '=', notes - defs));
    if (eq) {
      const int val = atoi(eq + 1);
      switch (*defs) {
        case 'd': def_dur = val; break;
        case 'o': def_oct = val; break;
        case 'b': bpm = val; break;
        default: break;
      }
    }
    const char *comma = static_cast<const char *>(memchr(defs, ',', notes - defs));
    defs = comma ? comma + 1 : notes;
  }
  if (bpm < 1) bpm = 1;

  int count = 0;
  const char *p = notes;
  while (*p && count < max) {
    while (*p == ',' || *p == ' ') p++;
    if (!*p) break;
    const char *end = strchr(p, ',');
    if (!end) end = p + strlen(p);

    const char *t = p;
    int dur = 0;
    while (t < end && isdigit(static_cast<unsigned char>(*t))) dur = dur * 10 + (*t++ - '0');
    char name = t < end ? static_cast<char>(tolower(static_cast<unsigned char>(*t++))) : 'p';
    bool sharp = false;
    if (t < end && (*t == '#' || *t == '_')) {
      sharp = true;
      t++;
    }
    bool dotted = false;
    if (t < end && *t == '.') {
      dotted = true;
      t++;
    }
    int oct = def_oct;
    if (t < end && isdigit(static_cast<unsigned char>(*t))) oct = *t++ - '0';
    if (t < end && *t == '.') dotted = true;  // 也认 e.5 这种把附点写在八度前的写法

    if (dur <= 0) dur = def_dur;
    // 全音符 = 60000/bpm 毫秒，四分音符是全音符的 1/4，附点再乘 1.5
    out[count].ms = static_cast<uint16_t>((dotted ? 360000 : 240000) / (dur * bpm));

    uint16_t hz = 0;
    if (name >= 'a' && name <= 'g') {
      static const uint8_t kSemi[7] = {9, 11, 0, 2, 4, 5, 7};  // a b c d e f g
      static const uint16_t kC4[12] = {262, 277, 294, 311, 330, 349,
                                       370, 392, 415, 440, 466, 494};
      // 标准 RTTTL 八度：o=4 的 c 是中央 C（262Hz），midi 69 是 A4=440Hz
      const int midi = kSemi[name - 'a'] + (sharp ? 1 : 0) + (oct + 1) * 12;
      const int sh = midi / 12 - 5;
      int f = sh >= 0 ? kC4[midi % 12] << sh : kC4[midi % 12] >> -sh;
      while (f > MAX_HZ) f >>= 1;  // 半周期不够一次 I2C 翻转的音降八度
      hz = static_cast<uint16_t>(f);
    }
    out[count].hz = hz;
    count++;
    p = end;
  }
  return count;
}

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

// 休止和长停顿：拆成小段睡，每段都能被抢占、也能把 I2C 让给主循环。
// 死亡曲中间有近 1 秒的停顿，整段 vTaskDelay 的话这期间按屏幕会没反应
static void rest(int ms) {
  const uint32_t t_end = micros() + (uint32_t)ms * 1000u;
  while (!s_abort && (int32_t)(t_end - micros()) > 0) {
    bus_gap();
    vTaskDelay(pdMS_TO_TICKS(8));
  }
}

static void tone(int hz, int ms) {
  if (hz <= 0) {
    rest(ms);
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
      if (s->rtttl) {
        const int n = parse_rtttl(s->rtttl, s_tune, MAX_TUNE);
        for (int i = 0; i < n && !s_abort; i++) {
          tone(s_tune[i].hz, s_tune[i].ms);
          bus_gap();
        }
      } else {
        for (int i = 0; i < s->cnt && !s_abort; i += 2) {
          tone(s->n[i], s->n[i + 1]);
          bus_gap();
        }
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

void buzzer_set_mute(bool m) {
  s_mute = m;
  if (!m) return;
  // 静音立刻生效：正在响的配乐马上收尾，排队的音效和待弹单音一并丢掉
  s_abort = true;
  portENTER_CRITICAL(&s_spin);
  s_qn = 0;
  s_note_pend = false;
  s_busy = false;
  portEXIT_CRITICAL(&s_spin);
}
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
