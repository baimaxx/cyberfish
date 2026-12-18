#include "display.h"
#include "board.h"
#include "exio.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <driver/spi_master.h>
#include <esp_intr_alloc.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_rgb.h>
#include <soc/interrupts.h>

// 预编译的 IDF 没开 CONFIG_LCD_RGB_ISR_IRAM_SAFE，有三处后果，用链接期 --wrap 补齐：
// 1. 驱动对象（esp_rgb_panel_t，352 字节）用 MALLOC_CAP_DEFAULT 分配，会落进 PSRAM；
//    写/擦 flash 期间 cache 挂起，ISR 读它直接崩。小对象默认分配改走内部 RAM。
// 2. LCD 和 GDMA 中断分配时没带 ESP_INTR_FLAG_IRAM，flash 操作期间会被屏蔽，
//    DMA 断供就是条纹。给这两个中断补上 IRAM 标志。
// 3. 驱动 ISR 每帧调 gdma_link_get_head_addr，IDF 把它放在 flash 里；
//    它实际只返回 link 句柄 +8 处存的头地址，换成 IRAM 里的同语义实现。
extern "C" void *__real_heap_caps_calloc(size_t n, size_t size, uint32_t caps);
extern "C" void *__wrap_heap_caps_calloc(size_t n, size_t size, uint32_t caps) {
  if (caps == MALLOC_CAP_DEFAULT && n * size <= 4096) {
    void *p = __real_heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p) return p;
  }
  return __real_heap_caps_calloc(n, size, caps);
}

extern "C" void gdma_default_tx_isr(void *args);
extern "C" esp_err_t __real_esp_intr_alloc_intrstatus(int source, int flags, uint32_t intrstatusreg,
                                                      uint32_t intrstatusmask, intr_handler_t handler,
                                                      void *arg, intr_handle_t *ret_handle);
extern "C" esp_err_t __wrap_esp_intr_alloc_intrstatus(int source, int flags, uint32_t intrstatusreg,
                                                      uint32_t intrstatusmask, intr_handler_t handler,
                                                      void *arg, intr_handle_t *ret_handle) {
  if (source == ETS_LCD_CAM_INTR_SOURCE || (void *)handler == (void *)&gdma_default_tx_isr)
    flags |= ESP_INTR_FLAG_IRAM;
  return __real_esp_intr_alloc_intrstatus(source, flags, intrstatusreg, intrstatusmask, handler, arg,
                                          ret_handle);
}

extern "C" uint32_t IRAM_ATTR __wrap_gdma_link_get_head_addr(void *link) {
  return link ? *(const uint32_t *)((const char *)link + 8) : 0;
}

esp_lcd_panel_handle_t panel_handle = nullptr;

static spi_device_handle_t s_spi = nullptr;

// 每个 bounce buffer 的行数见 display.h 的 BOUNCE_LINES（32 行，必须能整除 640）。

// ST7701 面板时序（Waveshare 2.8B 示例参数）：行 480+8+10+50=548，场 640+2+18+8=668。
// 以前用的 10/70/60 与 10/20/20（行 620、场 690）消隐更长，同样 PCLK 下刷新率更低。
#define LCD_HSYNC_PW 8
#define LCD_HSYNC_BP 10
#define LCD_HSYNC_FP 50
#define LCD_VSYNC_PW 2
#define LCD_VSYNC_BP 18
#define LCD_VSYNC_FP 8
#define LCD_H_TOTAL (LCD_H_RES + LCD_HSYNC_PW + LCD_HSYNC_BP + LCD_HSYNC_FP)
#define LCD_V_TOTAL (LCD_V_RES + LCD_VSYNC_PW + LCD_VSYNC_BP + LCD_VSYNC_FP)

static uint32_t s_req_pclk = 0;
static volatile uint32_t s_vsync_cnt = 0;

// ---------------- ST7701 初始化（3 线 SPI：1bit cmd + 8bit addr） ----------------
static void st_write(bool is_data, uint8_t v) {
  spi_transaction_t t = {};
  t.cmd = is_data ? 1 : 0;
  t.addr = v;
  t.length = 0;
  t.rxlength = 0;
  spi_device_transmit(s_spi, &t);
}
static inline void cmd(uint8_t c) { st_write(false, c); }
static inline void dat(uint8_t d) { st_write(true, d); }

static void st7701_panel_init() {
  exio_write(EXIO_LCD_CS, false);  // CS 低有效
  delay(10);

  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x13);
  cmd(0xEF); dat(0x08);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x10);
  cmd(0xC0); dat(0x4F); dat(0x00);
  cmd(0xC1); dat(0x10); dat(0x02);
  cmd(0xC2); dat(0x07); dat(0x02);
  cmd(0xCC); dat(0x10);
  cmd(0xB0); dat(0x00); dat(0x10); dat(0x17); dat(0x0D); dat(0x11); dat(0x06);
             dat(0x05); dat(0x08); dat(0x07); dat(0x1F); dat(0x04); dat(0x11);
             dat(0x0E); dat(0x29); dat(0x30); dat(0x1F);
  cmd(0xB1); dat(0x00); dat(0x0D); dat(0x14); dat(0x0E); dat(0x11); dat(0x06);
             dat(0x04); dat(0x08); dat(0x08); dat(0x20); dat(0x05); dat(0x13);
             dat(0x13); dat(0x26); dat(0x30); dat(0x1F);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x11);
  cmd(0xB0); dat(0x65);
  cmd(0xB1); dat(0x71);
  cmd(0xB2); dat(0x82);
  cmd(0xB3); dat(0x80);
  cmd(0xB5); dat(0x42);
  cmd(0xB7); dat(0x85);
  cmd(0xB8); dat(0x20);
  cmd(0xC0); dat(0x09);
  cmd(0xC1); dat(0x78);
  cmd(0xC2); dat(0x78);
  cmd(0xD0); dat(0x88);
  cmd(0xEE); dat(0x42);

  cmd(0xE0); dat(0x00); dat(0x00); dat(0x02);
  cmd(0xE1); dat(0x04); dat(0xA0); dat(0x06); dat(0xA0); dat(0x05); dat(0xA0);
             dat(0x07); dat(0xA0); dat(0x00); dat(0x44); dat(0x44);
  cmd(0xE2); dat(0x00); dat(0x00); dat(0x00); dat(0x00); dat(0x00); dat(0x00);
             dat(0x00); dat(0x00); dat(0x00); dat(0x00); dat(0x00); dat(0x00);
  cmd(0xE3); dat(0x00); dat(0x00); dat(0x22); dat(0x22);
  cmd(0xE4); dat(0x44); dat(0x44);
  cmd(0xE5); dat(0x0C); dat(0x90); dat(0xA0); dat(0xA0); dat(0x0E); dat(0x92);
             dat(0xA0); dat(0xA0); dat(0x08); dat(0x8C); dat(0xA0); dat(0xA0);
             dat(0x0A); dat(0x8E); dat(0xA0); dat(0xA0);
  cmd(0xE6); dat(0x00); dat(0x00); dat(0x22); dat(0x22);
  cmd(0xE7); dat(0x44); dat(0x44);
  cmd(0xE8); dat(0x0D); dat(0x91); dat(0xA0); dat(0xA0); dat(0x0F); dat(0x93);
             dat(0xA0); dat(0xA0); dat(0x09); dat(0x8D); dat(0xA0); dat(0xA0);
             dat(0x0B); dat(0x8F); dat(0xA0); dat(0xA0);
  cmd(0xEB); dat(0x00); dat(0x00); dat(0xE4); dat(0xE4); dat(0x44); dat(0x00); dat(0x40);
  cmd(0xED); dat(0xFF); dat(0xF5); dat(0x47); dat(0x6F); dat(0x0B); dat(0xA1);
             dat(0xAB); dat(0xFF); dat(0xFF); dat(0xBA); dat(0x1A); dat(0xB0);
             dat(0xF6); dat(0x74); dat(0x5F); dat(0xFF);
  cmd(0xEF); dat(0x08); dat(0x08); dat(0x08); dat(0x40); dat(0x3F); dat(0x64);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x00);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x13);
  cmd(0xE6); dat(0x16); dat(0x7C);
  cmd(0xE8); dat(0x00); dat(0x0E);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x00);
  cmd(0x11); dat(0x00);
  delay(200);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x13);
  cmd(0xE8); dat(0x00); dat(0x0C);
  delay(150);
  cmd(0xE8); dat(0x00); dat(0x00);
  cmd(0xFF); dat(0x77); dat(0x01); dat(0x00); dat(0x00); dat(0x00);
  cmd(0x29); dat(0x00);
  cmd(0x35); dat(0x00);
  cmd(0x11); dat(0x00);  // sleep out
  delay(200);
  cmd(0x29); dat(0x00);  // display on
  cmd(0x29); dat(0x00);
  delay(100);

  exio_write(EXIO_LCD_CS, true);
}

// ---------------- RGB 面板：no_fb 模式 ----------------

static bool IRAM_ATTR on_bounce_empty(esp_lcd_panel_handle_t, void *bounce_buf, int pos_px, int len_bytes,
                                      void *) {
  return render_bounce(bounce_buf, pos_px, len_bytes);
}

static bool IRAM_ATTR on_vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  s_vsync_cnt++;
  return false;
}

static bool rgb_panel_init(uint32_t pclk_hz) {
  esp_lcd_rgb_panel_config_t cfg = {};
  cfg.clk_src = LCD_CLK_SRC_PLL240M;
  cfg.timings.pclk_hz = pclk_hz;
  cfg.timings.h_res = LCD_H_RES;
  cfg.timings.v_res = LCD_V_RES;
  cfg.timings.hsync_pulse_width = LCD_HSYNC_PW;
  cfg.timings.hsync_back_porch = LCD_HSYNC_BP;
  cfg.timings.hsync_front_porch = LCD_HSYNC_FP;
  cfg.timings.vsync_pulse_width = LCD_VSYNC_PW;
  cfg.timings.vsync_back_porch = LCD_VSYNC_BP;
  cfg.timings.vsync_front_porch = LCD_VSYNC_FP;
  cfg.timings.flags.pclk_active_neg = 0;
  cfg.data_width = 16;
  cfg.bits_per_pixel = 16;
  cfg.num_fbs = 0;
  cfg.bounce_buffer_size_px = BOUNCE_LINES * LCD_H_RES;
  cfg.dma_burst_size = 64;
  cfg.hsync_gpio_num = PIN_LCD_HSYNC;
  cfg.vsync_gpio_num = PIN_LCD_VSYNC;
  cfg.de_gpio_num = PIN_LCD_DE;
  cfg.pclk_gpio_num = PIN_LCD_PCLK;
  cfg.disp_gpio_num = -1;
  for (int i = 0; i < 16; i++) cfg.data_gpio_nums[i] = LCD_DATA_PINS[i];
  cfg.flags.no_fb = true;  // 不分配 framebuffer，全靠 on_bounce_empty 现场生成

  if (esp_lcd_new_rgb_panel(&cfg, &panel_handle) != ESP_OK) return false;

  esp_lcd_rgb_panel_event_callbacks_t cbs = {};
  cbs.on_bounce_empty = on_bounce_empty;
  cbs.on_vsync = on_vsync;
  // 必须在 panel_init 之前注册：panel_init 会启动 DMA，没回调的话第一帧就是垃圾
  if (esp_lcd_rgb_panel_register_event_callbacks(panel_handle, &cbs, nullptr) != ESP_OK) return false;

  esp_lcd_panel_reset(panel_handle);
  esp_lcd_panel_init(panel_handle);
  return true;
}

bool display_init(uint32_t pclk_hz) {
  s_req_pclk = pclk_hz;

  exio_write(EXIO_LCD_RST, false);
  delay(10);
  exio_write(EXIO_LCD_RST, true);
  delay(50);

  spi_bus_config_t bus = {};
  bus.mosi_io_num = PIN_LCD_SPI_MOSI;
  bus.miso_io_num = -1;
  bus.sclk_io_num = PIN_LCD_SPI_SCLK;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = 64;
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;

  spi_device_interface_config_t dev = {};
  dev.command_bits = 1;
  dev.address_bits = 8;
  dev.mode = SPI_MODE0;
  dev.clock_speed_hz = 80 * 1000 * 1000;
  dev.spics_io_num = -1;
  dev.queue_size = 1;
  if (spi_bus_add_device(SPI2_HOST, &dev, &s_spi) != ESP_OK) return false;

  st7701_panel_init();
  if (!rgb_panel_init(pclk_hz)) return false;

  ledcAttach(PIN_LCD_BL, 20000, 10);
  ledcWrite(PIN_LCD_BL, 0);  // 面板刚开显示、还没有有效数据，先不亮，等画面稳定再渐亮
  return true;
}

void display_backlight_fade_in(uint8_t percent, int steps, int step_ms) {
  for (int i = 1; i <= steps; i++) {
    display_set_backlight((uint8_t)((int)percent * i / steps));
    delay(step_ms);
  }
}

void display_set_backlight(uint8_t percent) {
  if (percent > 100) percent = 100;
  uint32_t duty = percent * 1024 / 100;
  if (duty > 1023) duty = 1023;
  ledcWrite(PIN_LCD_BL, duty);
}

// LCD_CAM 只能整数分频：实际 PCLK = 240MHz / n
uint32_t display_actual_pclk() {
  if (!s_req_pclk) return 0;
  uint32_t n = (240000000u + s_req_pclk / 2) / s_req_pclk;
  if (n < 1) n = 1;
  return 240000000u / n;
}

// 理论刷新率 = PCLK / (h_total * v_total)
uint32_t display_refresh_hz() {
  uint32_t pclk = display_actual_pclk();
  return pclk / (LCD_H_TOTAL * LCD_V_TOTAL);
}

// 一个 32 行块被 DMA 读走的时间（us）：ISR 必须在这段时间内把下一块填好，否则撕屏
uint32_t display_block_us() {
  uint32_t pclk = display_actual_pclk();
  if (!pclk) return 0;
  return (uint32_t)((uint64_t)BOUNCE_LINES * LCD_H_TOTAL * 1000000u / pclk);
}

uint32_t display_vsync_count() { return s_vsync_cnt; }
