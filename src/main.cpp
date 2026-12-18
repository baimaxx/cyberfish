// 赛博鱼缸：主循环 + ISR 供数 + 调试串口。
#include <Arduino.h>
#include <Wire.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <stdio.h>
#include <xtensa/core-macros.h>

#include "board.h"
#include "buzzer.h"
#include "display.h"
#include "exio.h"
#include "game.h"
#include "i2c.h"
#include "imu.h"
#include "render.h"
#include "touch.h"

// ---------------- 性能统计 ----------------
static volatile uint32_t s_cc_sum = 0;
static volatile uint32_t s_px_sum = 0;  // 累计像素数：cyc/px 的分母，不能用常量猜块大小
static volatile uint32_t s_max_cc = 0;
static volatile uint32_t s_miss = 0;    // pos_px 不连续 = 有块被丢掉
static volatile uint32_t s_badframe = 0;
static volatile uint32_t s_over = 0;    // 单次回调超过 DMA 窗口：这一块会被撕
static uint32_t s_expect_px = 0;
static volatile uint32_t s_blk_cc[NBLOCKS];   // 每块累计的 ISR 周期（按块首所在 16 行格归档），'g' 打印
static volatile uint32_t s_blk_n[NBLOCKS];    // 每块回调次数：一帧里被重画多次说明 DMA 饿过
static volatile uint32_t s_blk_over[NBLOCKS]; // 每块超窗口的次数：定位尖峰出在哪

// 调试：记录一帧内每次回调要的 (pos_px, len_bytes)，串口 't' 触发
#define TRACE_MAX 96
static int32_t s_trace[TRACE_MAX][2];
static volatile uint16_t s_trace_n = 0;
static volatile bool s_trace_on = false;
static volatile bool s_trace_arm = false;

static volatile bool s_hold = false;  // dump 整帧时让 ISR 别碰渲染状态，否则两边互相踩
static volatile uint32_t s_budget_cc = 0;  // DMA 读完一块 bounce buffer 的周期数

// 中断入口延迟：DMA 每隔一个块周期（约 330us）要一次数据，理想情况下两次回调入口正好相隔一个周期。
// 被别的高优先级中断（I2C、蜂鸣器任务）抢先时，入口会晚，晚太多 + 自身执行时间 > 周期就撕裂，
// 而 s_over 只看执行时间，看不到这一段。
static volatile uint32_t s_prev_t0 = 0;
static volatile uint32_t s_prev_px = 0;
static volatile uint32_t s_lat_max = 0;
static volatile int32_t s_lat_px[2];  // 出现最大延迟的那次回调：上一次和这一次的 pos_px
static volatile uint32_t s_blk0_gap_max = 0;  // 帧首那一块的入口间隔最大值（周期数）
volatile int32_t g_lcd_px = 0;       // ISR 当前供数位置

// 抓帧：在 ISR 里把 bounce buffer 原样抄进 PSRAM，主循环再慢慢发串口。
// 以前是 s_hold 暂停渲染再重画一遍——暂停期间 ISR 直接返回，DMA 拿到的是没填的旧缓冲，
// 屏幕必然出横条。抄一份的代价只有每块十几微秒，画面全程正常。
// 顺带一个好处：抄到的是 DMA 真正拿到的东西，不是"应该显示"的东西。
static uint16_t *s_cap_buf = nullptr;
static size_t s_cap_cap = 0;            // s_cap_buf 实际分了多少字节
static volatile int s_cap_n = 1;        // 这次要抓几帧
static volatile int s_cap_idx = 0;      // 正在抄第几帧
static uint32_t s_cap_f0 = 0;            // 挂钩子时的帧号
static uint64_t s_loop_cc = 0;
static uint64_t s_loop_upd_cc = 0, s_loop_pub_cc = 0;  // 临时埋点：game_update / publish 分别用了多少
static uint32_t s_prof_build = 0, s_prof_hudrb = 0;    // 临时埋点：publish 内部 game_build / HUD 重画
static uint32_t s_loop_max = 0, s_loop_n = 0;  // 主循环一次 update+publish 的耗时
static uint64_t s_poll_cc = 0;
static uint32_t s_poll_max = 0, s_poll_n = 0;  // 触摸+陀螺仪轮询的耗时
static uint32_t s_period_sum = 0, s_period_n = 0, s_last_loop_us = 0;  // 主循环间隔
static volatile bool s_cap_armed = false;
static volatile bool s_cap_done = false;
static volatile bool s_cap_go = false;   // 已等到帧首，可以开始抄
static volatile uint32_t s_cap_px = 0;  // 这次抓帧实际抄了多少像素
// 采样抓帧：每 4 行取 1 行、每 4 列取 1 列。整帧抄 614KB 进 PSRAM 要几十毫秒，
// 比一帧还长，ISR 把 CPU 占死、主循环饿死，抓回来的几帧一模一样——量不到「闪」。
// 采样只有 1/16 的量，ISR 几乎不花时间，游戏照跑，才抓得到相邻帧的真实差别。
#define CAP_STEP 4
#define CAP_W (SCR_W / CAP_STEP)
#define CAP_H (SCR_H / CAP_STEP)

static inline void IRAM_ATTR copy_px(uint16_t *d, const uint16_t *s, size_t px) {
  uint32_t *d32 = (uint32_t *)d;
  const uint32_t *s32 = (const uint32_t *)s;
  for (size_t i = 0; i < px / 2; i++) d32[i] = s32[i];
}

// 开机诊断：前 BOOT_FR 帧逐帧记录「送给 DMA 的画面」平均亮度（0..186，三通道直接相加）。
// 抓帧会卡住主循环，看不到逐帧变化；这里在 ISR 里采样，才能定位开机闪屏到底出在哪一帧。
#define BOOT_FR 300
static volatile uint32_t s_fsum = 0, s_fcnt = 0;
static volatile uint32_t s_blk_sum[NBLOCKS];
static uint16_t s_boot_mean[BOOT_FR];
static uint16_t s_boot_blk[BOOT_FR][NBLOCKS];  // 每帧每块的采样和/2（整块最大 120000）：整帧均值会漏掉局部带状闪
static uint8_t s_boot_act[BOOT_FR];             // 这一帧显示的是哪块快照
static uint16_t s_boot_pub[BOOT_FR];            // 到这一帧为止主循环发布了几次
static volatile uint32_t s_boot_n = 0;
static volatile uint32_t s_pub_cnt = 0;

// 供数回调：整条链路必须在 IRAM，写/擦 flash 期间也要照常供数
bool IRAM_ATTR render_bounce(void *buf, int pos_px, int len_bytes) {
  if (s_hold) return false;
  const uint32_t t0 = xthal_get_ccount();
  // 帧头 4 块不测：驱动会在帧首把下一帧的缓冲先要过来，跨过垂直消隐（1679us），
  // 这个假象会把 s_lat_max 顶到天花板，真实的几百微秒延迟就被它盖住了。
  if (pos_px >= 4 * BOUNCE_LINES * SCR_W && s_prev_t0 && s_budget_cc) {
    const uint32_t late = (t0 - s_prev_t0) - s_budget_cc;
    if ((int32_t)late > (int32_t)s_lat_max) {
      s_lat_max = late;
      s_lat_px[0] = (int32_t)s_prev_px;
      s_lat_px[1] = pos_px;
    }
  }
  // 帧首那一块的入口间隔：正常是「上一帧最后一块的扫描 + 垂直消隐」，约 2.2ms。
  // 写 flash 压到下一帧帧首时这个间隔会明显变长，顶部 HUD 那一块就会放旧数据。
  if (pos_px == 0 && s_prev_t0) {
    const uint32_t gap = t0 - s_prev_t0;
    if (gap > s_blk0_gap_max) s_blk0_gap_max = gap;
  }
  s_prev_t0 = t0;
  s_prev_px = (uint32_t)pos_px;
  g_lcd_px = pos_px;

  if (pos_px == 0) {  // 帧首：切快照
    if (s_boot_n < BOOT_FR && s_fcnt) {  // 上一帧收尾：先把它的亮度记进日志
      s_boot_mean[s_boot_n] = (uint16_t)(s_fsum / s_fcnt);
      s_boot_act[s_boot_n] = (uint8_t)(render_active_snapshot() ? 1 : 0);
      s_boot_pub[s_boot_n] = (uint16_t)s_pub_cnt;
      for (int b = 0; b < NBLOCKS; b++) {
        // 整块 960 个采样点的和最大 120000，右移一位存才不饱和
        s_boot_blk[s_boot_n][b] = (uint16_t)(s_blk_sum[b] >> 1);
        s_blk_sum[b] = 0;
      }
      s_boot_n++;
      s_fsum = 0;
      s_fcnt = 0;
    }
    if (s_trace_arm) {
      s_trace_arm = false;
      s_trace_n = 0;
      s_trace_on = true;
    }
    render_frame_start();
  }

  if (s_trace_on) {
    if (s_trace_n < TRACE_MAX) {
      s_trace[s_trace_n][0] = pos_px;
      s_trace[s_trace_n][1] = len_bytes;
      s_trace_n++;
    }
    if (s_trace_n >= TRACE_MAX) s_trace_on = false;
  }

  // 供数完整性：正常时 pos_px 从 0 开始逐块递增，跳块就是 DMA 饿了。
  const int px_len = len_bytes / 2;
  if (pos_px == 0) {
    if (s_expect_px != 0 && s_expect_px != SCR_W * SCR_H) s_badframe++;
    s_expect_px = 0;
  }
  if (pos_px != s_expect_px) s_miss++;
  s_expect_px = pos_px + px_len;

  render_rows((uint16_t *)buf, pos_px / SCR_W, len_bytes / (SCR_W * 2), s_budget_cc);

  if (s_boot_n < BOOT_FR) {  // 开机诊断采样：每 8 像素取一个，只在头 300 帧做
    const uint16_t *p = (const uint16_t *)buf;
    uint32_t sum = 0;
    for (int i = 0; i < px_len; i += 8) {
      const uint32_t v = p[i];
      sum += (v & 31) + ((v >> 5) & 63) + ((v >> 11) & 31);
    }
    s_fsum += sum;
    s_fcnt += (uint32_t)((px_len + 7) / 8);
    const int b = (pos_px / SCR_W) / BIN_LINES;
    if (b < NBLOCKS) s_blk_sum[b] += sum;
  }

  if (s_cap_armed && s_cap_buf) {  // 抓帧：抄进 PSRAM，画面照常刷新
    if (pos_px == 0) {
      if (s_cap_go) {  // 抄完一帧：下一个帧首到了
        if (++s_cap_idx >= s_cap_n) {
          s_cap_armed = false;
          s_cap_go = false;
          s_cap_done = true;
        }
      } else {
        s_cap_go = true;  // 从这一帧的帧首开始抄
        s_cap_idx = 0;
      }
    }
    if (s_cap_go) {
      // 回调一次给的是一整块，要在这个块里逐行挑，不能只挑块首那一行
      const int y0 = pos_px / SCR_W;
      const int rows = len_bytes / (SCR_W * 2);
      for (int r = 0; r < rows; r++) {
        const int y = y0 + r;
        if ((y % CAP_STEP) != 0) continue;
        const uint16_t *src = (const uint16_t *)buf + (size_t)r * SCR_W;
        uint16_t *dst =
            s_cap_buf + (size_t)s_cap_idx * CAP_W * CAP_H + (size_t)(y / CAP_STEP) * CAP_W;
        for (int x = 0; x < CAP_W; x++) dst[x] = src[x * CAP_STEP];
        s_cap_px += (uint32_t)CAP_W;
      }
    }
  }

  const uint32_t used = xthal_get_ccount() - t0;
  s_cc_sum += used;
  s_px_sum += px_len;
  if (used > s_max_cc) s_max_cc = used;
  if (used > s_budget_cc) s_over++;
  const int blk = (pos_px / SCR_W) / BIN_LINES;
  if (blk < NBLOCKS) {
    s_blk_cc[blk] += used;
    s_blk_n[blk]++;
    if (used > s_budget_cc) s_blk_over[blk]++;
  }
  return false;
}

// DMA 读完一块 bounce buffer 要多久：这段时间内必须把下一块填好，否则会撕
static float dma_budget_us() { return (float)display_block_us(); }

// ---------------- 主循环 → ISR ----------------
// 每个 ISR 帧只发布一次：发布后 ISR 下一帧切到这份，主循环再等一帧才写另一份，
// 所以永远不会出现「主循环在写、ISR 在读同一份」。
static uint32_t s_pub_frame = 0;
static uint32_t s_hud_sig = 0;

static void publish() {
  const uint32_t f = render_frame_count();
  if (f == s_pub_frame) return;
  Snapshot *s = render_begin();
  if (!s) return;  // 上一次提交还没被帧首切走，等下一次帧首再试
  s_pub_frame = f;
  s_pub_cnt++;
  const uint32_t sig = game_hud_sig();
  const bool hud_same = (sig == s_hud_sig);
  const uint32_t a = xthal_get_ccount();
  game_build(s, hud_same);
  const uint32_t b = xthal_get_ccount();
  render_commit();
  if (!hud_same) {
    s_hud_sig = sig;
    render_hud_rebuild(s);
  }
  s_prof_build += b - a;
  s_prof_hudrb += xthal_get_ccount() - b;
}

// 把 DMA 实际收到的那几帧回传电脑（no_fb 模式下没有 framebuffer 可看）。
// 抓的时候不能卡住主循环：一卡鱼就不动了，抓回来的几帧一模一样，什么都看不出来。
// 所以分两步：cap_arm 只挂上钩子就返回，ISR 自己抄；抄完再 cap_send 传。
static void cap_arm(int n) {
  const size_t bytes = (size_t)CAP_W * CAP_H * 2;
  const size_t total = bytes * (size_t)n;
  if (!s_cap_buf || s_cap_cap < total) {
    if (s_cap_buf) heap_caps_free(s_cap_buf);
    s_cap_buf = (uint16_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
    s_cap_cap = s_cap_buf ? total : 0;
    if (!s_cap_buf) {
      Serial.println("[dump] malloc failed");
      return;
    }
  }
  memset(s_cap_buf, 0, total);  // PSRAM 跨复位不清零，不清掉会看到上一个固件留下的画面
  s_cap_n = n;
  s_cap_idx = 0;
  s_cap_px = 0;
  s_cap_go = false;
  s_cap_done = false;
  s_cap_armed = true;
  s_cap_f0 = render_frame_count();
  Serial.printf("[caparm] n=%d frame=%lu\n", n, (unsigned long)s_cap_f0);
}

static void cap_send() {
  if (!s_cap_buf) {
    Serial.println("[dump] 没抓过");
    return;
  }
  if (!s_cap_done) {
    Serial.printf("[dump] 还没抄完 idx=%d/%d px=%lu\n", s_cap_idx, s_cap_n, (unsigned long)s_cap_px);
    return;
  }
  const int n = s_cap_n;
  const size_t bytes = (size_t)CAP_W * CAP_H * 2;
  s_cap_armed = false;
  Serial.setTxTimeoutMs(1000);
  Serial.printf("[capn] %d idx=%d px=%lu frames=%lu\n", n, s_cap_idx, (unsigned long)s_cap_px,
                (unsigned long)(render_frame_count() - s_cap_f0));
  for (int f = 0; f < n; f++) {
    Serial.printf("[img] %d %d\n", CAP_W, CAP_H);
    // 分块发：USB CDC 一次塞太多会被驱动丢掉
    const uint8_t *p = (const uint8_t *)s_cap_buf + (size_t)f * bytes;
    size_t left = bytes;
    while (left) {
      const size_t k = left > 8192 ? 8192 : left;
      Serial.write(p, k);
      p += k;
      left -= k;
      delay(2);
    }
    Serial.println();
    Serial.println("[imgend]");
  }
  Serial.setTxTimeoutMs(0);
}

static void dump_frame() {
  cap_arm(1);
  const uint32_t t0 = millis();
  while (!s_cap_done && millis() - t0 < 1500) delay(1);
  cap_send();
}

// 'g'：每 32 行块的平均 ISR 开销。只打最慢的几块——全打会把串口输出撑爆，
// 反而什么都读不全。
#define WORST_N 6
static uint32_t s_blk_last[NBLOCKS];
static uint32_t s_blk_nlast[NBLOCKS];
static uint32_t s_blk_overlast[NBLOCKS];
static uint32_t s_blk_f0 = 0;

static void print_block_profile() {
  const uint32_t f = render_frame_count();
  const uint32_t df = f - s_blk_f0;
  s_blk_f0 = f;

  struct Item { int b; float us; float cyc; uint32_t over; uint32_t cb; };
  static Item items[NBLOCKS];
  int n = 0;
  for (int b = 0; b < NBLOCKS; b++) {
    const uint32_t c = s_blk_cc[b] - s_blk_last[b];
    const uint32_t k = s_blk_n[b] - s_blk_nlast[b];
    const uint32_t o = s_blk_over[b] - s_blk_overlast[b];
    s_blk_last[b] = s_blk_cc[b];
    s_blk_nlast[b] = s_blk_n[b];
    s_blk_overlast[b] = s_blk_over[b];
    if (!k) continue;
    const float per_cb = (float)c / (float)k;
    items[n].b = b;
    items[n].us = per_cb / 240.0f;
    items[n].cyc = per_cb / (SCR_W * BOUNCE_LINES);
    items[n].over = o;
    items[n].cb = k;
    n++;
  }
  for (int i = 0; i < n; i++)  // 选择排序取最慢的 WORST_N 个
    for (int j = i + 1; j < n; j++)
      if (items[j].us > items[i].us) {
        const Item t = items[i];
        items[i] = items[j];
        items[j] = t;
      }

  Serial.setTxTimeoutMs(300);
  const float budget = dma_budget_us();
  Serial.printf("[blk] frames=%lu n=%d budget=%.0f\n", (unsigned long)df, n, budget);
  for (int i = 0; i < n && i < WORST_N; i++)
    Serial.printf("[blk] y=%d us=%.0f cyc=%.2f over=%lu n=%lu%s\n", items[i].b * BIN_LINES,
                  items[i].us, items[i].cyc, (unsigned long)items[i].over,
                  (unsigned long)items[i].cb, items[i].us > budget * 0.85f ? " <<<" : "");
  Serial.setTxTimeoutMs(0);
}

// ---------------- 初始化 ----------------
// 内存分配固定顺序（内部 RAM 紧，顺序不能改）：
//   1 render_init      字形表/位图（内部 RAM）
//   2 display_init     LCD 面板对象 + 2×bounce（内部 RAM，IDF 在驱动里分配）
//   3 render_alloc_hud 顶/底 HUD 缓存（内部 RAM 76.8KB，必须排在 bounce 之后）
//   4 render_alloc_bake 烘焙暂存（PSRAM）
//   5 game_init        NVS + 存档暂存（PSRAM）
//   6 touch/imu 初始化
static void mem_log(const char *stage) {
  Serial.printf("[mem] %-7s int_free=%u int_max=%u psram_free=%u\n", stage,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void setup() {
  // 面板初始化这几百毫秒里背光引脚没人驱动，驱动芯片会在阈值附近随机亮灭，
  // 表现为开机闪屏。先把它压低，等有稳定画面了再渐亮。
  pinMode(PIN_LCD_BL, OUTPUT);
  digitalWrite(PIN_LCD_BL, LOW);

  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);
  delay(200);

  Serial.println("\n=== CYBER AQUARIUM ===");
  Serial.printf("[sys] reset=%d  flash=%uMB psram=%uKB\n", (int)esp_reset_reason(),
                (unsigned)(ESP.getFlashChipSize() >> 20), (unsigned)(ESP.getPsramSize() >> 10));

  i2c_init();
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, I2C_FREQ);
  Wire.setTimeOut(50);
  if (!exio_init()) Serial.println("[exio] TCA9554 init failed");
  pinMode(PIN_BTN_BOOT, INPUT_PULLUP);  // BOOT 键：按一下关屏/亮屏
  buzzer_init();

  mem_log("boot");
  render_init();
  mem_log("glyphs");

  // LCD_CAM 只能把 240MHz 整数分频。面板官方时序行 548 / 场 668，11 分频 → 21.8MHz、
  // 59.7Hz，每个 32 行块的 DMA 窗口约 806us；10 分频 65.5Hz 窗口只有 730us，
  // 鱼群扎堆在沙底吃食时单块会超窗，一超就是横条撕裂。
  if (!display_init(240000000 / 11)) {
    Serial.println("[lcd] init failed");
    return;
  }
  mem_log("display");
  render_alloc_hud();
  mem_log("hud");
  render_alloc_bake();
  mem_log("bake");
  game_init();
  mem_log("game");
  if (!touch_init()) Serial.println("[touch] init failed");
  if (!imu_init()) Serial.println("[imu] QMI8658 init failed");
  mem_log("io");

  Serial.printf("[mem] plan: snapshot=%uB fpool=%uB hud=%uB bounce=%uB bake=%uB\n",
                (unsigned)(2 * sizeof(Snapshot)), (unsigned)(2 * FISH_POOL_WORDS * 4),
                (unsigned)((HUD_CACHE_Y1 + SCR_H - HUD_CACHE_Y2) * SCR_W * 2),
                (unsigned)(2 * BOUNCE_LINES * SCR_W * 2),
                (unsigned)(sizeof(int16_t) * (4 * FISH_ROWS + 4 * PLANT_ROWS)));
  Serial.printf("[lcd] pclk=%lu Hz  refresh=%lu Hz  internal_free=%u\n",
                (unsigned long)display_actual_pclk(), (unsigned long)display_refresh_hz(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  s_budget_cc = (uint32_t)(dma_budget_us() * 240.0f);
  // 预算在 display_init 之后才知道，这之前的回调全被算成超时。统计从这一刻起算。
  Serial.printf("[boot] panel-start phase: over=%lu miss=%lu bad=%lu max=%luus\n",
                (unsigned long)s_over, (unsigned long)s_miss, (unsigned long)s_badframe,
                (unsigned long)(s_max_cc / 240));
  s_over = 0;
  s_max_cc = 0;
  s_loop_cc = 0; s_loop_max = 0; s_loop_n = 0;
  s_poll_cc = 0; s_poll_max = 0; s_poll_n = 0;
  s_period_sum = 0; s_period_n = 0;
  s_cc_sum = 0;
  s_px_sum = 0;
  for (int b = 0; b < NBLOCKS; b++) {
    s_blk_cc[b] = 0;
    s_blk_n[b] = 0;
    s_blk_over[b] = 0;
  }
  {  // ccount 校准：ISR 的 us 数全靠它，CPU 频率不是 240MHz 的话所有计时都要重算
    const uint32_t c0 = xthal_get_ccount();
    const uint32_t u0 = micros();
    delay(100);
    const uint32_t dc = xthal_get_ccount() - c0;
    const uint32_t du = micros() - u0;
    Serial.printf("[sys] cpu=%luMHz  ccount=%lu over %luus => %lu cyc/us\n",
                  (unsigned long)getCpuFrequencyMhz(), (unsigned long)dc, (unsigned long)du,
                  (unsigned long)(dc / du));
  }
  Serial.println("[sys] ready");

  // 面板已经扫过几帧黑屏画面了，这时才把背光渐亮起来
  game_apply_mute();
  display_backlight_fade_in(game_brightness(), 12, 20);
}

// 诊断输出协议：`[tag] key=value key=value ...`，tools/regress.py 按 key 名解析，key 名冻结。
// 每个字段一行自描述，新增字段只加一行，不用再维护超长 printf 的格式串和参数顺序。
// 缓冲区静态（只在主循环用，ISR 不碰），不占循环栈。
struct Diag {
  static char s_buf[1024];
  int n;
  explicit Diag(const char *tag) { n = snprintf(s_buf, sizeof(s_buf), "[%s]", tag); }
  void u(const char *k, unsigned long v) {
    if (n < (int)sizeof(s_buf) - 24) n += snprintf(s_buf + n, sizeof(s_buf) - n, " %s=%lu", k, v);
  }
  void f(const char *k, float v, int prec) {
    if (n < (int)sizeof(s_buf) - 32)
      n += snprintf(s_buf + n, sizeof(s_buf) - n, " %s=%.*f", k, prec, (double)v);
  }
  void emit() { Serial.println(s_buf); }
};
char Diag::s_buf[1024];

static bool save_stress = false;
static uint32_t save_stress_due = 0;

void loop() {
  {  // 主循环两次进来的间隔（自己量，不受串口打印阻塞影响）
    const uint32_t t = micros();
    if (s_last_loop_us) { s_period_sum += t - s_last_loop_us; s_period_n++; }
    s_last_loop_us = t;
  }
  static uint32_t s_loops = 0;
  s_loops++;

  static uint32_t last_ms = 0, last_frame = 0, last_cc = 0, last_px = 0;
  static uint32_t last_miss = 0, last_bad = 0, last_loops = 0, last_over = 0;
  if (last_ms == 0) {  // 统计基准从第一次循环算起，不把 setup 的耗时摊进帧率
    last_ms = millis();
    last_frame = render_frame_count();
    last_cc = s_cc_sum;
    last_px = s_px_sum;
    last_miss = s_miss;
    last_bad = s_badframe;
    last_over = s_over;
    last_loops = s_loops;
  }

  static uint32_t s_us = 0;
  const uint32_t now_us = micros();

  // 只在有新画面要发布时才推进游戏：一帧里多跑的那些次 update 画面上根本看不到，
  // 43fps 下每帧曾空转 50 次、烧掉近一半 CPU。
  if (render_frame_count() != s_pub_frame) {
    float dt = (now_us - s_us) * 1e-6f;
    if (dt > 0.05f) dt = 0.05f;
    s_us = now_us;
    const uint32_t t0 = xthal_get_ccount();
    game_update(dt);
    const uint32_t t1 = xthal_get_ccount();
    publish();
    const uint32_t t2 = xthal_get_ccount();
    const uint32_t used = t2 - t0;
    s_loop_cc += used;
    s_loop_upd_cc += t1 - t0;
    s_loop_pub_cc += t2 - t1;
    s_loop_n++;
    if (used > s_loop_max) s_loop_max = used;
  }

  // ---- 触摸 / 摇一摇 ----
  // 出声时蜂鸣器每半个周期（0.5~2ms）就要写一次扩展芯片，被这里抢一次锁，
  // 那个半周期就会被拉长，听起来就是刺啦声。所以不硬抢，在音符间隙向蜂鸣器任务借总线：
  // 任务停在两个音之间，主循环轮询完再还回去。停顿只有零点几毫秒，听不出来；
  // 孵化曲长达 2.7s，这样出声期间触摸也不会失灵。
  static uint32_t last_touch_us = 0;
  static uint32_t last_imu_us = 0;
  static uint32_t shake_cd_ms = 0;
  static bool touching = false;
  static uint8_t bus_state = 0;  // 0 空闲 / 1 已请求 / 2 已借到（本轮轮询完释放）
  bool borrowed = false;
  bool may_poll = false;
  if (!buzzer_busy()) {
    may_poll = true;
    bus_state = 0;
  } else if (bus_state == 0) {
    buzzer_bus_request();
    bus_state = 1;
  } else if (bus_state == 1) {
    if (buzzer_bus_hold()) {
      may_poll = true;
      borrowed = true;
      bus_state = 2;
    }
  } else if (!buzzer_bus_hold()) {
    bus_state = 0;
  }
  if (may_poll) {
    const uint32_t p0 = xthal_get_ccount();
    if (now_us - last_touch_us >= 4000) {
      last_touch_us = now_us;
      uint16_t tx = 0, ty = 0;
      const TouchEvent ev = touch_poll(&tx, &ty);
      if (ev == TOUCH_DOWN) {
        if (!touching) {
          touching = true;
          game_touch_down(tx, ty);
        } else {
          game_touch_move(tx, ty);
        }
      } else if (ev == TOUCH_UP) {
        if (touching) game_touch_up();
        touching = false;
      }
    }

    if (now_us - last_imu_us >= 20000) {
      last_imu_us = now_us;
      float ax, ay, az;
      if (imu_read(&ax, &ay, &az)) {
        const float d = fabsf(sqrtf(ax * ax + ay * ay + az * az) - 1.0f);
        if (d > 0.7f && millis() > shake_cd_ms) {
          shake_cd_ms = millis() + 1500;
          game_shake(d > 2.0f ? 1.0f : d * 0.5f);
        }
      }
    }
    const uint32_t pused = xthal_get_ccount() - p0;
    s_poll_cc += pused;
    s_poll_n++;
    if (pused > s_poll_max) s_poll_max = pused;
  }
  if (borrowed) buzzer_bus_release();

  // ---- BOOT 键：按一下关屏/亮屏 ----
  {
    static bool s_boot_raw = false, s_boot_stable = false;
    static uint32_t s_boot_ms = 0;
    const uint32_t t = millis();
    const bool raw = digitalRead(PIN_BTN_BOOT) == LOW;
    if (raw != s_boot_raw) {  // 电平变了：重新计消抖时间
      s_boot_raw = raw;
      s_boot_ms = t;
    } else if (raw != s_boot_stable && t - s_boot_ms >= 20) {
      s_boot_stable = raw;
      if (s_boot_stable) game_toggle_screen();
    }
  }

  // ---- 串口 ----
  static bool want_stats = false;
  if (Serial.available()) {
    const int ch = Serial.read();
    if (ch == 'i') dump_frame();
    else if (ch == 'I') cap_arm(4);  // 调试：挂上钩子抓连续 4 帧（不卡主循环），抄完用 J 传
    else if (ch == 'J') cap_send();
    else if (ch == 'p') want_stats = true;
    else if (ch == 'H') render_hole_print();  // 调试：打印鱼身中间空行的现场
    else if (ch == 'S') render_span_print(render_cur_snapshot());  // 调试：打印第一条鱼的色块
    else if (ch == 'Q') game_fish_states();  // 调试：打印每条鱼的状态
    else if (ch == 'W') game_save_now();  // 调试：立刻存一次
    else if (ch == 'E') game_save_erase();  // 调试：擦掉裸存档区
    else if (ch == 'C') {  // 调试：存档压测开关（每 0.5s 存一次，8 次擦一个扇区）
      save_stress = !save_stress;
      save_stress_due = millis();
      Serial.printf("[save] stress=%d\n", (int)save_stress);
    }
    else if (ch == 'Y') {  // 调试：把时刻跳到黄昏前 2 秒（0.55 开始黄昏，渐变 26 秒）
      game_set_tod(0.542f);
      Serial.printf("[tod] %.3f night=%.2f\n", game_tod(), game_night());
    }
    else if (ch == 'G') {  // 开机某几帧的逐块原始采样和，用来定位是哪几条带在交替
      Serial.printf("[fr] n=%lu\n", (unsigned long)s_boot_n);
      for (uint32_t i = 110; i < s_boot_n && i < 132; i++) {
        Serial.printf("f%lu a%d p%u:", (unsigned long)i, s_boot_act[i], s_boot_pub[i]);
        for (int b = 0; b < NBLOCKS; b++) Serial.printf(" %u", s_boot_blk[i][b]);
        Serial.println();
      }
    }
    else if (ch == 'F') {  // 开机逐帧亮度日志：每帧打「帧号:均值 最大块间跳变@块号」
      Serial.printf("[fr] n=%lu\n", (unsigned long)s_boot_n);
      for (uint32_t i = 1; i < s_boot_n; i++) {
        int worst = 0, wb = -1;
        for (int b = 0; b < NBLOCKS; b++) {
          const int d = (int)s_boot_blk[i][b] - (int)s_boot_blk[i - 1][b];
          if (d < 0) { if (-d > worst) { worst = -d; wb = b; } }
          else if (d > worst) { worst = d; wb = b; }
        }
        Serial.printf("%lu:%u %d@%d\n", (unsigned long)i, s_boot_mean[i], worst, wb);
      }
    }
    else if (ch == 'g') print_block_profile();
    else if (ch == 'Z') render_selftest();  // 调试：自检向量拷贝/填充
    else if (ch == 'd') render_dbg_print();
    else if (ch == 'o') {  // 调试：切换屏幕背光（和 BOOT 键同一入口）
      game_toggle_screen();
      Serial.printf("[screen] on=%d\n", game_screen_on() ? 1 : 0);
    }
    else if (ch == 'M') {  // 调试：切换静音（屏幕上也有「声音」按钮）
      game_toggle_mute();
      Serial.printf("[buz] mute=%d\n", (int)buzzer_muted());
    }
    else if (ch == 't') { s_trace_n = 0; s_trace_on = false; s_trace_arm = true; }
    else if (ch == 'b') {
      static uint16_t *tb = (uint16_t *)heap_caps_malloc(SCR_W * BIN_LINES * 2, MALLOC_CAP_INTERNAL);
      static int row = 528;
      s_hold = true;
      delay(60);
      const uint32_t a = xthal_get_ccount();
      for (int k = 0; k < 20; k++) render_rows(tb, row, BIN_LINES, 0);
      const uint32_t c = xthal_get_ccount() - a;
      s_hold = false;
      Serial.printf("[t] rows%d-%d x20: %.0f us each\n", row, row + BIN_LINES - 1, c / 240.0f / 20.0f);
      row = (row + BIN_LINES) % SCR_H;  // 每次敲都换下一块
    }
    else if (ch == 'f') game_touch_down(240, 300);
    else if (ch == 'w') game_touch_down(60, 620);   // 图鉴
    else if (ch == 'r') game_wipe_save();
    else if (ch == 's') game_shake(1.0f);
    else if (ch == 'l') game_touch_down(180, 620);  // 灯光
    else if (ch == 'h') game_touch_down(300, 620);  // 孵化
    else if (ch == 'B') game_touch_down(420, 620);  // 设置
    else if (ch == 'V') game_touch_down(200, 474);  // 面板里的声音开关
    else if (ch == 'T') {  // 调试：模拟一次触摸，格式 "T320 550\n"
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int x, y;
      if (sscanf(buf, "%d %d", &x, &y) == 2) {
        game_touch_down(x, y);
        game_touch_up();
      }
    } else if (ch == 'R') {  // 调试：把活着的鱼的品种全部重新随机
      game_debug_roll_kind();
      Serial.println("[fish] kind re-rolled");
    } else if (ch == 'N') {  // 调试：试听五声音阶里的一个音，格式 "N3\n"
      char buf[16];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      const int idx = atoi(buf);
      if (idx >= 0 && idx < 10) {
        static const uint16_t PENTA[10] = {262, 294, 330, 392, 440, 523, 587, 659, 784, 880};
        buzzer_note(PENTA[idx], 200);
        Serial.printf("[note] %d -> %dHz\n", idx, PENTA[idx]);
      }
    } else if (ch == 'O') {  // 调试：模拟吃食音序，格式 "O0 1 2 0\n"；"Oc\n" 清空已发现旋律
      char buf[64];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      game_debug_melody_seq(buf);
    } else if (ch == 'D') {  // 调试：图鉴，""=打印 / "Dc"=清空 / "D3"=强制孵化 3 号 / "Db3"=指定购买 3 号
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      game_debug_codex(buf);
    } else if (ch == 'L') {  // 调试：设饥饿，格式 "L100\n"（全部）或 "L2 100\n"（只第 2 条）
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int idx = -1;
      float hunger = -1;
      if (sscanf(buf, "%d %f", &idx, &hunger) == 2) {
        game_debug_set_hunger(idx, hunger);
      } else if (sscanf(buf, "%f", &hunger) == 1 && hunger >= 0) {
        game_debug_set_hunger(-1, hunger);
      }
    } else if (ch == 'X') {  // 调试：设品种，格式 "X2 6\n"
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int idx, kind;
      if (sscanf(buf, "%d %d", &idx, &kind) == 2) game_debug_set_kind(idx, kind);
    } else if (ch == 'K') {  // 调试：设体长，格式 "K300\n"（全部）或 "K2 300\n"（只第 2 条）
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int idx = -1;
      float len = 0;
      if (sscanf(buf, "%d %f", &idx, &len) == 2) {
        game_debug_set_len(idx, len);
      } else if (sscanf(buf, "%f", &len) == 1 && len > 0) {
        game_debug_set_len(-1, len);
      }
    } else if (ch == 'A') {  // 调试：设心情，格式 "A100\n"（全部）或 "A2 20\n"（只第 2 条）
      char buf[32];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int idx = -1;
      float happy = -1;
      if (sscanf(buf, "%d %f", &idx, &happy) == 2) {
        game_debug_set_happy(idx, happy);
      } else if (sscanf(buf, "%f", &happy) == 1 && happy >= 0) {
        game_debug_set_happy(-1, happy);
      }
    } else if (ch == 'U') {  // 调试：模拟从 (x1,y1) 滑到 (x2,y2)，格式 "U100 300 380 300\n"
      char buf[48];
      const size_t n = Serial.readBytesUntil('\n', buf, sizeof(buf) - 1);
      buf[n] = 0;
      int x1, y1, x2, y2;
      if (sscanf(buf, "%d %d %d %d", &x1, &y1, &x2, &y2) == 4) {
        game_touch_down(x1, y1);
        const int steps = 24;
        for (int k = 1; k <= steps; k++) {
          game_touch_move(x1 + (x2 - x1) * k / steps, y1 + (y2 - y1) * k / steps);
          delay(4);
        }
        game_touch_up();
      }
    }
  }

  if (!s_trace_on && s_trace_n) {
    Serial.setTxTimeoutMs(200);
    Serial.printf("[tr] n=%u\n", (unsigned)s_trace_n);
    int32_t total = 0;
    for (uint16_t i = 0; i < s_trace_n; i++) {
      const int32_t px = s_trace[i][1] / 2;
      total += px;
      Serial.printf("  %ld %ld (%ld rows)\n", (long)s_trace[i][0], (long)s_trace[i][1],
                    (long)(px / SCR_W));
    }
    Serial.printf("[tr] total_px=%ld  frame_px=%ld\n", (long)total, (long)(SCR_W * SCR_H));
    s_trace_n = 0;
    Serial.setTxTimeoutMs(0);
  }

  if (want_stats) {
    want_stats = false;
    const uint32_t f = render_frame_count(), cc = s_cc_sum, px = s_px_sum;
    const uint32_t mi = s_miss, bf = s_badframe;
    const float cyc = px > last_px ? (float)(cc - last_cc) / (float)(px - last_px) : 0.0f;
    const uint32_t ms = millis();
    float secs = (ms - last_ms) * 1e-3f;
    if (secs < 0.2f) secs = 0.2f;
    Serial.setTxTimeoutMs(100);
    Diag lb("lb");
    lb.u("t", (unsigned long)ms);
    lb.f("fps", (f - last_frame) / secs, 1);
    lb.f("isr", cyc, 2);
    lb.f("cpf", (f > last_frame) ? (float)(cc - last_cc) / 240.0f / (float)(f - last_frame) : 0.0f, 1);
    lb.u("max", (unsigned long)(s_max_cc / 240));
    lb.u("lat", (unsigned long)(s_lat_max / 240));
    lb.u("lat_px0", (unsigned long)s_lat_px[0]);
    lb.u("lat_px1", (unsigned long)s_lat_px[1]);
    lb.u("blk0", (unsigned long)(s_blk0_gap_max / 240));
    lb.u("over", (unsigned long)(s_over - last_over));
    lb.u("miss", (unsigned long)(mi - last_miss));
    lb.u("bad", (unsigned long)(bf - last_bad));
    lb.u("fish", (unsigned long)game_fish_alive());
    lb.u("food", (unsigned long)game_food_count());
    lb.u("coins", (unsigned long)game_coins());
    lb.u("screen", game_screen_on() ? 1u : 0u);
    lb.u("happy_coin", (unsigned long)game_happy_coin());
    lb.u("alert_cnt", (unsigned long)game_alert_count());
    lb.u("melody", (unsigned long)game_melody_count());
    lb.u("ensemble", (unsigned long)game_ensemble_found());
    lb.u("codex", (unsigned long)game_codex_count());
    lb.u("codex_all", (unsigned long)game_codex_all());
    lb.u("heap", (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    lb.u("ovf", (unsigned long)render_bin_overflow());
    lb.u("fpool", (unsigned long)render_fpool_peak());
    lb.u("fpool_cap", FISH_POOL_WORDS);
    lb.u("hudrace", (unsigned long)render_hud_race());
    lb.u("hudempty", (unsigned long)render_hud_empty());
    lb.u("hudms", (unsigned long)render_hud_rebuild_max());
    lb.u("fishskip", (unsigned long)render_fish_skip_rows());
    lb.u("fishskip_pool", (unsigned long)render_fish_skip_pool());
    lb.u("fishband", (unsigned long)game_fish_band_missing());
    lb.u("fishhud", (unsigned long)game_fish_in_hud());
    lb.u("sideflip", (unsigned long)game_side_flip());
    lb.u("straddle", (unsigned long)game_hud_straddle());
    lb.u("loopavg", (unsigned long)(s_loop_n ? (uint32_t)(s_loop_cc / s_loop_n / 240) : 0));
    lb.u("loopmax", (unsigned long)(s_loop_max / 240));
    lb.u("pollavg", (unsigned long)(s_poll_n ? (uint32_t)(s_poll_cc / s_poll_n / 240) : 0));
    lb.u("pollmax", (unsigned long)(s_poll_max / 240));
    lb.u("period", (unsigned long)(s_period_n ? s_period_sum / s_period_n : 0));
    lb.u("fishhole", (unsigned long)render_fish_hole());
    {
      uint32_t dg[4];
      render_deg_counts(dg);
      lb.u("deg_spark", (unsigned long)dg[0]);
      lb.u("deg_ripple", (unsigned long)dg[1]);
      lb.u("deg_glow", (unsigned long)dg[2]);
      lb.u("deg_part", (unsigned long)dg[3]);
    }
    lb.u("rowblk", (unsigned long)render_bake_peak());
    lb.u("rowblk_cap", 15);
    lb.f("tod", game_tod(), 3);
    lb.f("night", game_night(), 2);
    lb.emit();
    Serial.printf("[lb2] loops=%.0f/s\n", (s_loops - last_loops) / secs);
    {
      uint32_t gp[10], rp[20];
      game_prof(gp, true);
      render_prof(rp, true);
      const uint32_t nn = s_loop_n ? s_loop_n : 1;
      uint32_t bk[4];
      game_bake_stat(bk, true);
      Diag pf("pf");
      pf.u("n", nn);
      pf.u("upd", (unsigned long)(s_loop_upd_cc / nn / 240));
      pf.u("pub", (unsigned long)(s_loop_pub_cc / nn / 240));
      pf.u("build", (unsigned long)(s_prof_build / nn / 240));
      pf.u("hudrb", (unsigned long)(s_prof_hudrb / nn / 240));
      pf.u("gf", (unsigned long)(gp[0] / nn / 240));
      pf.u("gw", (unsigned long)(gp[1] / nn / 240));
      pf.u("gs", (unsigned long)(gp[2] / nn / 240));
      pf.u("gsv", (unsigned long)(gp[3] / nn / 240));
      pf.u("gtot", (unsigned long)(gp[4] / nn / 240));
      pf.u("bf", (unsigned long)(gp[5] / nn / 240));
      pf.u("bp", (unsigned long)(gp[6] / nn / 240));
      pf.u("bakecall", (unsigned long)(gp[7] / nn / 240));
      pf.u("fgeo", (unsigned long)(gp[8] / nn / 240));
      pf.u("fcol", (unsigned long)(gp[9] / nn / 240));
      pf.u("blk", (unsigned long)(rp[0] / nn / 240));
      pf.u("bgb", (unsigned long)(rp[1] / nn / 240));
      pf.u("row", (unsigned long)(rp[2] / nn / 240));
      pf.u("surf", (unsigned long)(rp[3] / nn / 240));
      pf.u("hud", (unsigned long)(rp[15] / nn / 240));
      pf.u("tot", (unsigned long)(rp[14] / nn / 240));
      pf.u("fprep", (unsigned long)(rp[16] / nn / 240));
      pf.u("frow", (unsigned long)(rp[17] / nn / 240));
      pf.u("ftail", (unsigned long)(rp[18] / nn / 240));
      pf.u("rows", (unsigned long)(bk[0] / nn));
      pf.u("gh", (unsigned long)(bk[1] / nn));
      pf.u("gl", (unsigned long)(bk[2] / nn));
      pf.u("w", (unsigned long)(bk[3] / nn));
      pf.emit();
      s_prof_build = 0;
      s_prof_hudrb = 0;
      s_loop_upd_cc = 0;
      s_loop_pub_cc = 0;
    }
    Serial.setTxTimeoutMs(0);
    last_loops = s_loops;
    s_max_cc = 0;
    s_lat_max = 0;
    s_blk0_gap_max = 0;
    s_loop_cc = 0;
    s_loop_max = 0;
    s_loop_n = 0;
    s_poll_cc = 0;
    s_poll_max = 0;
    s_poll_n = 0;
    s_period_sum = 0;
    s_period_n = 0;
    last_ms = ms;
    last_frame = f;
    last_cc = cc;
    last_px = px;
    last_over = s_over;
    last_miss = mi;
    last_bad = bf;
  }

  if (save_stress && (int32_t)(millis() - save_stress_due) >= 0) {
    save_stress_due = millis() + 500;
    game_save_now();
  }

  // 不能在这里 delay(1)：一次要睡掉十几毫秒，主循环就跟不上屏幕的 59.7Hz，
  // publish() 一帧只能跑一次，鱼的位置更新和显示对不上，看着就是抖/闪。
  // 改成只让出 CPU 不睡。
  yield();
}
