// 行缓冲渲染器：DMA 每要一块数据，就现场把这一块的每一行算出来。
// 没有 framebuffer 可以回退，所以这里必须满足：
//   1. 全程整数，ISR 里出现一条浮点指令就是 Coprocessor exception
//   2. 代码和数据都在内部 RAM（IRAM / DRAM），flash 被占用时（比如写 NVS）也不会卡
//   3. 每行先铺水体背景，再按分桶里的顺序叠图元
#include "render.h"
#include "display.h"
#include "glyphs.h"

#include <Arduino.h>

#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include <xtensa/core-macros.h>

extern "C" void fast_copy_iram(void *dst, const void *src, int nbytes);
extern "C" void fast_fill_iram(uint16_t *dst, uint16_t color, int px);

// ISR 只读表必须住 DRAM：写 NVS 时 flash cache 被关，ISR 读 .rodata 会卡死。
// 用 section 属性把 const 表钉在 DRAM，不再靠“去掉 const 让它变成 .data”这种隐式约定。
#define ISR_DRAM_TABLE __attribute__((section(".dram1.data")))

#define RAY_BANDS 3

// ---------------- 内部 RAM 数据 ----------------
// 半弦长表：HALF(r, dy) = sqrt(r^2-dy^2)。半径做到 60，鱼身半径封顶就是 60；
// 体长上限的鱼最粗处半径也只有十几像素。表开大了内部 RAM 就不够分给 HUD 缓存。
#define HALF_R 64
#define HALF(r, dy) s_half[((r) << 6) | (dy)]
static uint8_t s_half[HALF_R * HALF_R];
static Snapshot s_snap[2];
static const Snapshot *volatile s_cur = &s_snap[0];
static volatile uint8_t s_active = 0;
static volatile uint8_t s_ready = 0;
static volatile uint32_t s_frame = 0;
static volatile uint32_t s_bin_ovf = 0;
static uint16_t s_fpool_peak = 0;

// 鱼/水草烘焙用的暂存（4*FISH_ROWS + 4*PLANT_ROWS 个 int16）放 PSRAM：
// 只有主循环用，放内部 RAM 会挤掉 LCD 驱动的 bounce buffer
static int16_t *s_bake_buf = nullptr;

static int s_yref;
static int s_shift;
static uint16_t s_tab[NLEVEL * 2] __attribute__((aligned(4)));
// 本块的光柱+水体参考行（奇偶各一条）。每行只按偏移整行拷贝，
// 省掉逐行 60 次 fill_span 的固定开销——那是 ISR 里最贵的一项。
static uint16_t s_bg[2][SCR_W] __attribute__((aligned(16)));
// 沙底的光斑参考行：只有含沙的块才建，沙面每行只拷贝自己那一段
static uint16_t s_sbg[2][SCR_W] __attribute__((aligned(16)));

static Glyph *s_glyphs;
static uint32_t *s_gbits;

// 性能埋点：0=build_block 1=build_block_bg 2=copy_bg 3=surface 14=render_rows 总计 15=HUD 缓存拷贝
// （逐图元计时已去掉：每个图元每次调用都加一轮读写，底部块每帧上千次调用，自己就要 100us 以上）
static uint32_t s_prof[20];
void render_prof(uint32_t *out, bool reset) {
  for (int i = 0; i < 20; i++) {
    out[i] = s_prof[i];
    if (reset) s_prof[i] = 0;
  }
}

// 字形查找表：每帧 game_build 要查几十次字形，线性扫 172 个 flash 字符串
// 一次就是几百次 flash 读，正好撞在 ISR 上，所以启动时建哈希表。
#define GHASH_N 512
static int16_t s_ghash[GHASH_N];

static inline uint32_t ghash(const char *s, int len) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < len; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
  return h & (GHASH_N - 1);
}

// 沙底地形（静态）。每行最多几段：两座沙丘加纹波把一行切成最多 4 段沙、7 段表面亮线
#define SAND_RUNS 8
static uint8_t s_sand_n[SAND_ROWS];
static int16_t s_sand_x0[SAND_ROWS][SAND_RUNS], s_sand_x1[SAND_ROWS][SAND_RUNS];
static uint8_t s_sand_hi_n[SAND_ROWS];
static int16_t s_sand_hi_x0[SAND_ROWS][SAND_RUNS], s_sand_hi_x1[SAND_ROWS][SAND_RUNS];
// 这一行往下整行都是沙：背景参考行直接铺沙色，sand_row 不再拷第二遍
static int s_sand_full_y = SCR_H;

// 上下 HUD 条带：主循环渲染进内部 RAM，ISR 只 memcpy。
// HUD 只有底色/进度条/文字，不碰光柱游程等 ISR 私有状态，所以两边不会互相踩。
static uint16_t *s_hud_top;
static uint16_t *s_hud_bot;
static volatile bool s_hud_ok = false;
static volatile bool s_hud_writing = false;  // 主循环正在重画 HUD 缓存
static volatile uint32_t s_hud_race = 0;     // ISR 在重画期间拷过 HUD 缓存的次数
static volatile uint32_t s_hud_empty = 0;    // 重画时发现 HUD 所在块的图元表是空的次数
static volatile uint32_t s_hud_rebuild_max = 0;  // 一次重画最长花了多久（微秒）
static uint32_t s_fish_skip_rows = 0;   // 鱼因为包围盒超过 FISH_ROWS 被跳过的次数
static uint32_t s_fish_skip_pool = 0;   // 鱼因为像素池放不下被跳过的次数
static uint32_t s_bake_peak = 0;        // 一条鱼一行里最多有多少个不透明色块
static uint32_t s_fish_hole = 0;        // 鱼身上下都有段、中间却空掉的行数
// 预算降级：一个 bounce 回调内按已花周期分级跳装饰，顺序 P_SPARK → P_RIPPLE → 外层光晕
// → P_PART/P_BUBBLE；鱼身、水草、沙底、食物和 UI 永远不跳。只记实际跳过次数。
static uint32_t s_deg[4] = {0, 0, 0, 0};
// 记下头几条空行的现场：哪条鱼、第几行、这条鱼一共多少行、包围盒从哪行起，外加脊线首尾
#define HOLE_LOG 12
static int s_hole_n = 0;
static struct {
  uint8_t idx;
  uint16_t row, rows, y0;
  int16_t sx0, sy0, sx9, sy9;
  uint8_t sr0, sr9;
} s_hole_log[HOLE_LOG];

// ---------------- 基础绘制 ----------------
static inline uint16_t IRAM_ATTR add565(uint16_t a, uint16_t b, int t) {
  int r = ((a >> 11) & 31) + ((((b >> 11) & 31) * t) >> 8);
  int g = ((a >> 5) & 63) + ((((b >> 5) & 63) * t) >> 8);
  int bl = (a & 31) + (((b & 31) * t) >> 8);
  if (r > 31) r = 31;
  if (g > 63) g = 63;
  if (bl > 31) bl = 31;
  return (uint16_t)((r << 11) | (g << 5) | bl);
}

// 段已经裁好屏幕边界，这里不用再判越界。小段用 32 位整字写并 4 路展开，
// 宽段由 fill_span 交给 PIE 向量填充。
// 32 位整字写：编译器会把「只改低半字」的读写改写成 16 位写，而 16 位写会被插 memw 屏障，
// 所以这里直接用一条 s32i 指令钉死
static inline void IRAM_ATTR store32(uint32_t *p, uint32_t v) {
  asm volatile("s32i %1, %0, 0" ::"r"(p), "r"(v) : "memory");
}

// 16 位写会被编译器插 memw 屏障（PSRAM 缓存勘误补丁），奇偶端点一律读改写整个 32 位字
static inline void IRAM_ATTR fill_pre(uint16_t *row, int x0, int w, uint16_t c) {
  uint16_t *p = row + x0;
  if (x0 & 1) {
    uint32_t *pw = (uint32_t *)(p - 1);
    *pw = (*pw & 0x0000FFFFu) | ((uint32_t)c << 16);
    p++;
    w--;
  }
  const int k = w >> 1;
  const uint32_t cc = ((uint32_t)c << 16) | c;
  uint32_t *q = (uint32_t *)p;
  for (int i = 0; i < k; i++) q[i] = cc;
  if (w & 1) store32(q + k, (q[k] & 0xFFFF0000u) | c);
}

static inline void IRAM_ATTR fill_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  fill_pre(row, x0, x1 - x0 + 1, c);
}

// ISR 里轻量读周期计数：直接 rsr，一个指令；xthal_get_ccount() 在这套工具链上是 callx8 调用，太贵
static inline uint32_t IRAM_ATTR rdcc() {
  uint32_t v;
  asm volatile("rsr %0, 234" : "=a"(v));
  return v;
}

static inline void IRAM_ATTR put_px(uint16_t *row, int x, uint16_t c) {
  if (x < 0 || x >= SCR_W) return;
  uint32_t *pw = (uint32_t *)(row + (x & ~1));
  if (x & 1) *pw = (*pw & 0x0000FFFFu) | ((uint32_t)c << 16);
  else *pw = (*pw & 0xFFFF0000u) | c;
}

// 坐标已经烘在屏内的版本，省掉边界判断
static inline void IRAM_ATTR put_px_in(uint16_t *row, int x, uint16_t c) {
  uint32_t *pw = (uint32_t *)(row + (x & ~1));
  if (x & 1) *pw = (*pw & 0x0000FFFFu) | ((uint32_t)c << 16);
  else *pw = (*pw & 0xFFFF0000u) | c;
}

// 加亮：光晕 / 涟漪 / 浮游粒子。段已裁好屏内时用 add_span_raw，省掉边界判断。
// 16 位写会被编译器的 PSRAM 缓存勘误补丁插上 memw 屏障，逐像素写很慢；
// 起点对齐到偶数后按 32 位一次算两个像素，像素值与原逐像素写法完全一致。
static inline __attribute__((always_inline)) void IRAM_ATTR add_span_raw(uint16_t *row, int x0,
                                                                         int x1, uint16_t c) {
  const uint32_t gr = (c >> 11) & 31, gg = c & 0x07E0, gb = c & 0x001F;
  uint16_t *p = row + x0;
  int n = x1 - x0 + 1;
  if (x0 & 1) {  // 起点奇数：高半字读改写，避免 16 位写触发 memw
    uint32_t *pw = (uint32_t *)(p - 1);
    const uint32_t w = *pw;
    uint32_t r = ((w >> 27) & 31) + gr, g = ((w >> 16) & 0x07E0) + gg,
             b = ((w >> 16) & 0x001F) + gb;
    if (r > 31) r = 31;
    if (g > 0x07E0) g = 0x07E0;
    if (b > 31) b = 31;
    *pw = (w & 0xFFFFu) | (((r << 11) | g | b) << 16);
    p++;
    n--;
  }
  const int k = n >> 1;
  uint32_t *q = (uint32_t *)p;
  for (int i = 0; i < k; i++) {
    const uint32_t w = q[i];
    uint32_t r0 = ((w >> 11) & 31) + gr;
    uint32_t g0 = (w & 0x07E0) + gg;
    uint32_t b0 = (w & 0x001F) + gb;
    uint32_t r1 = ((w >> 27) & 31) + gr;
    uint32_t g1 = ((w >> 16) & 0x07E0) + gg;
    uint32_t b1 = ((w >> 16) & 0x001F) + gb;
    if (r0 > 31) r0 = 31;
    if (g0 > 0x07E0) g0 = 0x07E0;
    if (b0 > 31) b0 = 31;
    if (r1 > 31) r1 = 31;
    if (g1 > 0x07E0) g1 = 0x07E0;
    if (b1 > 31) b1 = 31;
    q[i] = ((r0 << 11) | g0 | b0) | (((r1 << 11) | g1 | b1) << 16);
  }
  if (n & 1) {  // 尾巴奇数像素：低半字读改写
    uint32_t *pw = q + k;
    const uint32_t w = *pw;
    uint32_t r = ((w >> 11) & 31) + gr, g = (w & 0x07E0) + gg, b = (w & 0x001F) + gb;
    if (r > 31) r = 31;
    if (g > 0x07E0) g = 0x07E0;
    if (b > 31) b = 31;
    store32(pw, (w & 0xFFFF0000u) | ((r << 11) | g | b));
  }
}

static inline void IRAM_ATTR add_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  add_span_raw(row, x0, x1, c);
}

// 光晕两层都用按位或叠亮：32 位整字一次处理两个像素，没有逐通道加法和饱和判断，
// 也不会把亮背景顶到溢出；坐标已裁到屏内。
static inline __attribute__((always_inline)) void IRAM_ATTR or_span_raw(uint16_t *row, int x0, int x1,
                                                                         uint16_t c) {
  uint16_t *p = row + x0;
  int n = x1 - x0 + 1;
  if (x0 & 1) {
    uint32_t *pw = (uint32_t *)(p - 1);
    store32(pw, *pw | ((uint32_t)c << 16));
    p++;
    n--;
  }
  const uint32_t cc = ((uint32_t)c << 16) | c;
  const int k = n >> 1;
  uint32_t *q = (uint32_t *)p;
  for (int i = 0; i < k; i++) q[i] |= cc;
  if (n & 1) {
    uint32_t *pw = q + k;
    store32(pw, *pw | c);
  }
}

static void __attribute__((noinline)) IRAM_ATTR or_sides(uint16_t *row, int xl, int wl, int xr, int wr,
                                                         uint16_t c) {
  if (wl) or_span_raw(row, xl, xl + wl - 1, c);
  if (wr) or_span_raw(row, xr, xr + wr - 1, c);
}

// 把参考行的一段拷进目标行：长段直接走向量拷贝，短段按 32 位补齐后整字拷贝
static inline void IRAM_ATTR copy_part(uint16_t *row, const uint16_t *ref, int x0, int x1) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  const int n = x1 - x0 + 1;
  if (n >= 16) {
    fast_copy_iram(row + x0, ref + x0, n * 2);
    return;
  }
  if (x0 & 1) {
    uint32_t *pw = (uint32_t *)(row + x0 - 1);
    *pw = (*pw & 0x0000FFFFu) | ((uint32_t)ref[x0] << 16);
    x0++;
  }
  const int n2 = x1 - x0 + 1;
  if (n2 <= 0) return;
  uint32_t *d = (uint32_t *)(row + x0);
  const uint32_t *p = (const uint32_t *)(ref + x0);
  const int w = n2 >> 1;
  for (int i = 0; i < w; i++) d[i] = p[i];
  if (n2 & 1) {
    uint32_t *pw = d + w;
    store32(pw, (*pw & 0xFFFF0000u) | ref[x0 + 2 * w]);
  }
}

int render_isqrt(int v) {
  int res = 0, bit = 1 << 30;
  while (bit > v) bit >>= 2;
  while (bit) {
    if (v >= res + bit) {
      v -= res + bit;
      res = (res >> 1) + bit;
    } else {
      res >>= 1;
    }
    bit >>= 2;
  }
  return res;
}

// ---------------- 鱼身：主循环烘像素行，ISR 只回放 ----------------
// 逐行算圆盘链的并集是 ISR 里最贵的一项（八条鱼一帧一千多微秒），而鱼的形状一帧只变一次。
// 主循环把每行按原来的绘制顺序（鳍 → 描边 → 色带 → 高光 → 眼）直接画进一行暂存像素，
// 再把画到的连续区间（色块）连同像素写进快照的像素池；ISR 只做加亮光晕 + 整段拷贝。
// 以前存的是调色板段表，ISR 一行要解五六个段、每段查色再小段填，段解码的开销远大于拷贝像素。
#define BMASK_W ((SCR_W + 31) / 32)
static uint16_t s_brow[SCR_W] __attribute__((aligned(16)));
static uint32_t s_bmask[BMASK_W];
static int s_brow_x0, s_brow_x1;  // 这一行画到的横向范围，扫色块时只看这一段

static inline void row_mark(int x0, int x1) {
  const int w0 = x0 >> 5, w1 = x1 >> 5;
  const uint32_t m0 = 0xFFFFFFFFu << (x0 & 31);
  const uint32_t m1 = 0xFFFFFFFFu >> (31 - (x1 & 31));
  if (w0 == w1) {
    s_bmask[w0] |= m0 & m1;
    return;
  }
  s_bmask[w0] |= m0;
  for (int w = w0 + 1; w < w1; w++) s_bmask[w] = 0xFFFFFFFFu;
  s_bmask[w1] |= m1;
}

static inline void row_emit(int x0, int x1, uint16_t c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  fill_pre(s_brow, x0, x1 - x0 + 1, c);
  row_mark(x0, x1);
  if (x0 < s_brow_x0) s_brow_x0 = x0;
  if (x1 > s_brow_x1) s_brow_x1 = x1;
}

static void paint_tri(int y, const int16_t (*v)[2], const int32_t *dx, uint16_t c) {
  int x0 = 32767, x1 = -32768;
  for (int e = 0; e < 3; e++) {
    const int ax = v[e][0], ay = v[e][1];
    const int by = v[e == 2 ? 0 : e + 1][1];
    if ((ay <= y && by > y) || (by <= y && ay > y)) {
      const int x = ax + (int)(((int32_t)(y - ay) * dx[e]) >> 16);
      if (x < x0) x0 = x;
      if (x > x1) x1 = x;
    }
  }
  if (x0 <= x1) row_emit(x0, x1, c);
}

int render_bake_fish(Snapshot *s, FishSnap *o) {
  const int rows = o->y1 - o->y0 + 1;
  o->rows = 0;
  if (rows < 1 || rows > FISH_ROWS) {
    s_fish_skip_rows++;  // 包围盒比 FISH_ROWS 还高：这条鱼这一帧整个不画
    return 0;
  }

  // 逐行边界按圆盘展开：每个圆盘只碰自己覆盖的那 2r+1 行，最后逐行拼。
  // 原来每条鱼每一行都扫一遍 10 个脊盘 + 36 个高光插值点（每条鱼一百多行），
  // 8 条鱼一帧 10ms 以上，主循环全堵在 game_build 里。
  const int y0 = o->y0;
  int16_t *rb0 = s_bake_buf;
  int16_t *rb1 = rb0 + FISH_ROWS;
  int16_t *rh0 = rb1 + FISH_ROWS;
  int16_t *rh1 = rh0 + FISH_ROWS;
  int fy0[3], fy1[3];  // 每个鳍的纵向范围：行不在范围里的直接跳过三角形扫描
  for (int k = 0; k < o->nfin; k++) {
    int lo = o->fin[k][0][1], hi = lo;
    for (int v = 1; v < 3; v++) {
      const int yy = o->fin[k][v][1];
      if (yy < lo) lo = yy;
      if (yy > hi) hi = yy;
    }
    fy0[k] = lo;
    fy1[k] = hi;
  }
  const uint32_t z0 = xthal_get_ccount();
  for (int r = 0; r < rows; r++) {
    rb0[r] = 32767; rb1[r] = -32768;
    rh0[r] = 32767; rh1[r] = -32768;
  }

  // 轮廓：dy <= r 的行才有
  for (int i = 0; i < SPINE_N; i++) {
    const int cy = o->sy[i], rad = o->sr[i], x = o->sx[i];
    int r0 = cy - rad - y0, r1 = cy + rad - y0;
    if (r0 < 0) r0 = 0;
    if (r1 >= rows) r1 = rows - 1;
    for (int rr = r0; rr <= r1; rr++) {
      int dy = rr + y0 - cy;
      if (dy < 0) dy = -dy;
      const int h = HALF(rad, dy);
      if (x - h < rb0[rr]) rb0[rr] = x - h;
      if (x + h > rb1[rr]) rb1[rr] = x + h;
    }
  }
  // 背部高光：圆心上移、半径约 0.3r。相邻脊盘间距是体长的 0.093 倍，比这个椭圆的高度大，
  // 只按脊盘取点的话一行里往往只有一个椭圆在，union 出来是一串圆点而不是一条带。
  // 所以沿脊线插值取 4 倍的点，让相邻椭圆上下接得上。插值出的圆心/半径先算好，再按行展开。
  if (!o->ghost) {
    for (int i = 0; i < SPINE_N - 1; i++) {
      for (int q = 0; q < 4; q++) {
        const int t = q * 64;
        const int cx = o->sx[i] + (((o->sx[i + 1] - o->sx[i]) * t) >> 8);
        const int cy = o->sy[i] + (((o->sy[i + 1] - o->sy[i]) * t) >> 8);
        const int cr = o->sr[i] + (((o->sr[i + 1] - o->sr[i]) * t) >> 8);
        const int rh = (cr * 5) >> 4;
        if (rh <= 0) continue;
        const int yc = cy - ((cr * 3) >> 2);
        int r0 = yc - rh - y0, r1 = yc + rh - y0;
        if (r0 < 0) r0 = 0;
        if (r1 >= rows) r1 = rows - 1;
        for (int rr = r0; rr <= r1; rr++) {
          int dyh = rr + y0 - yc;
          if (dyh < 0) dyh = -dyh;
          const int hh = HALF(rh, dyh);
          if (cx - hh < rh0[rr]) rh0[rr] = cx - hh;
          if (cx + hh > rh1[rr]) rh1[rr] = cx + hh;
        }
      }
    }
  }

  s_prof[16] += xthal_get_ccount() - z0;  // 临时埋点：包围盒/高光数组展开
  const uint32_t z1 = xthal_get_ccount();
  int total = s->fpool_n;  // 一帧里所有鱼共用像素池，接着上一条鱼往后写
  bool ovf = false;
  for (int r = 0; r < rows && !ovf; r++) {
    const int y = y0 + r;
    // 一行先在暂存里按画家顺序画好（后画的盖住先画的），再切成连续色块存进池子
    for (int w = 0; w < BMASK_W; w++) s_bmask[w] = 0;
    s_brow_x0 = SCR_W;
    s_brow_x1 = -1;

    for (int k = 0; k < o->nfin; k++)
      if (y >= fy0[k] && y <= fy1[k]) paint_tri(y, o->fin[k], o->fin_dx[k], o->pal[FP_FIN + k]);

    const int bx0 = rb0[r], bx1 = rb1[r];
    int gx0 = 0, gwl = 0, gx1 = 0, gwr = 0;
    if (bx0 <= bx1) {
      // 内层亮光紧贴鱼身左右各至多 2px；外层淡光宽度在 o->glow 里，ISR 往外接着画
      if (o->glow) {
        int cb0 = bx0 < 0 ? 0 : bx0;
        int cb1 = bx1 > SCR_W - 1 ? SCR_W - 1 : bx1;
        if (cb0 <= cb1) {
          gx0 = cb0 >= 2 ? cb0 - 2 : 0;
          gwl = cb0 - gx0;
          gx1 = cb1 + 1;
          gwr = cb1 <= SCR_W - 3 ? 2 : (SCR_W - 1 - cb1);
        }
      }
      // 先把整条轮廓铺成描边色，再逐节填内部：相邻圆盘互相盖住对方的描边，
      // 只剩最外一圈是描边。逐节各画各的描边会把鱼画成一串圆环。
      // 幽灵态不能隔行留空：扫描线钉在屏幕行上，鱼一动就是满身横纹，看着就是闪。
      row_emit(bx0, bx1, o->pal[FP_RIM]);
      // 头→尾铺，每节只补还没被前面几节盖住的那一段。
      // 相邻圆盘重叠八成以上，整条铺一遍就是四倍的无效写入；裁掉之后画面完全一样。
      int cov_l = 0, cov_r = -1;  // 已铺过的并集，空区间
      for (int i = 0; i < SPINE_N; i++) {
        const int cy = o->sy[i];
        const int r2 = o->sr[i] - o->rim;
        int dy = y - cy;
        if (dy < 0) dy = -dy;
        if (r2 <= 0 || dy > r2) continue;
        const int h2 = HALF(r2, dy);
        const int x = o->sx[i];
        const int a = x - h2, b = x + h2;
        const uint16_t ci = o->pal[FP_DISC + i];
        if (cov_r < cov_l) {
          row_emit(a, b, ci);
          cov_l = a;
          cov_r = b;
          continue;
        }
        if (a < cov_l) row_emit(a, b < cov_l - 1 ? b : cov_l - 1, ci);
        if (b > cov_r) row_emit(a > cov_r + 1 ? a : cov_r + 1, b, ci);
        if (a < cov_l) cov_l = a;
        if (b > cov_r) cov_r = b;
      }
      // 高光不能盖到描边上：压回这一行鱼身的范围里
      int hx0 = rh0[r], hx1 = rh1[r];
      if (hx0 < bx0) hx0 = bx0;
      if (hx1 > bx1) hx1 = bx1;
      if (hx0 <= hx1 && !o->ghost) row_emit(hx0, hx1, o->pal[FP_HI]);
    }

    int dy = y - o->ey;
    if (dy < 0) dy = -dy;
    if (dy <= o->er) {
      const int h = HALF(o->er, dy);
      row_emit(o->ex - h, o->ex + h, o->pal[FP_EYE]);
      const int r2 = o->er - 2;
      if (r2 > 0 && dy <= r2) {
        const int h2 = HALF(r2, dy);
        row_emit(o->ex - h2 + 1, o->ex + h2 - 1, o->pal[FP_PUPIL]);
      }
    }

    // 扫出连续色块：多数行是一个色块，鳍和身体在个别角度分开时会有两三块
    int rx0[16], rw[16];
    int nr = 0;
    if (s_brow_x0 <= s_brow_x1) {
      int x = s_brow_x0;
      while (x <= s_brow_x1) {
        while (x <= s_brow_x1 && !(s_bmask[x >> 5] & (1u << (x & 31)))) x++;
        const int a = x;
        while (x <= s_brow_x1 && (s_bmask[x >> 5] & (1u << (x & 31)))) x++;
        if (a < x && nr < 16) {
          rx0[nr] = a;
          rw[nr] = x - a;
          nr++;
        }
      }
    }
    int need = 1;  // 行头
    for (int k = 0; k < nr; k++) need += 1 + ((rw[k] + 1) >> 1);
    if (total + need > FISH_POOL_WORDS) {
      ovf = true;  // 像素池放不下：这条鱼这一帧整个不画，下一帧池子空了再画
      break;
    }
    o->row_off[r] = (uint16_t)total;
    if ((uint32_t)nr > s_bake_peak) s_bake_peak = (uint32_t)nr;
    uint32_t *dst = &s->fpool[total];
    dst[0] = pack_frow(gx0, gwl, gx1, gwr, nr);
    int dw = 1;
    for (int k = 0; k < nr; k++) {
      const int a = rx0[k], w = rw[k];
      dst[dw++] = pack_fblk(a, w, k == nr - 1 ? 1 : 0);
      for (int t = 0; t < w; t += 2) {
        uint32_t v = s_brow[a + t];
        if (t + 1 < w) v |= (uint32_t)s_brow[a + t + 1] << 16;
        dst[dw++] = v;
      }
    }
    total += need;
  }
  if (ovf) {
    s_fish_skip_pool++;
    return 0;
  }
  o->row_off[rows] = (uint16_t)total;
  s->fpool_n = (uint16_t)total;
  o->rows = (uint16_t)rows;
  s_prof[17] += xthal_get_ccount() - z1;  // 临时埋点：逐行烘像素
  const uint32_t z2 = xthal_get_ccount();
  // 上下都有鱼身、中间某几行一条像素都没有：那就是鱼身上缺了一条横带
  int first = -1, last = -1;
  for (int r = 0; r < rows; r++)
    if (FROW_NR(s->fpool[o->row_off[r]]) > 0) {
      if (first < 0) first = r;
      last = r;
    }
  for (int r = first + 1; r < last; r++)
    if (FROW_NR(s->fpool[o->row_off[r]]) == 0) {
      s_fish_hole++;
      if (s_hole_n < HOLE_LOG) {
        s_hole_log[s_hole_n].idx = (uint8_t)(o - s->fish);
        s_hole_log[s_hole_n].row = (uint16_t)r;
        s_hole_log[s_hole_n].rows = (uint16_t)rows;
        s_hole_log[s_hole_n].y0 = (uint16_t)o->y0;
        s_hole_log[s_hole_n].sx0 = o->sx[0];
        s_hole_log[s_hole_n].sy0 = o->sy[0];
        s_hole_log[s_hole_n].sx9 = o->sx[SPINE_N - 1];
        s_hole_log[s_hole_n].sy9 = o->sy[SPINE_N - 1];
        s_hole_log[s_hole_n].sr0 = o->sr[0];
        s_hole_log[s_hole_n].sr9 = o->sr[SPINE_N - 1];
        s_hole_n++;
      }
    }
  if (total > s_fpool_peak) s_fpool_peak = total;
  s_prof[18] += xthal_get_ccount() - z2;  // 临时埋点：空行检查
  return 1;
}

// 把一段紧凑像素（每字两个像素，低半字在前）整段拷进行里。x0 奇偶决定目的地址是否 4 字节对齐：
// 偶数直接整字拷；奇数先把第一个像素写进前一个字的高半字，后面按「上一字高半 + 下一字低半」
// 拼整字写。行尾孤立像素用 32 位读改写（store32 钉死 s32i，别让编译器变成 16 位写触发 memw）。
static inline __attribute__((always_inline)) void IRAM_ATTR copy_pix_run(uint16_t *dstp,
                                                                         const uint32_t *src, int w) {
  if (!((uintptr_t)dstp & 2)) {  // x0 偶数：目的 4 字节对齐
    uint32_t *d = (uint32_t *)dstp;
    const int np = w >> 1;
    for (int i = 0; i < np; i++) d[i] = src[i];
    if (w & 1) {
      uint32_t *pw = d + np;
      store32(pw, (*pw & 0xFFFF0000u) | (src[np] & 0xFFFFu));
    }
    return;
  }
  // x0 奇数：第一个像素进前一个字的高半字，低半字是前一个像素，保留
  uint32_t *d = (uint32_t *)(dstp - 1);
  uint32_t cur = *d;
  store32(d, (cur & 0x0000FFFFu) | ((src[0] & 0xFFFFu) << 16));
  d++;
  const int np = (w - 1) >> 1;
  uint32_t prev = src[0] >> 16;
  for (int i = 0; i < np; i++) {
    const uint32_t nxt = src[i + 1];
    d[i] = prev | ((nxt & 0xFFFFu) << 16);
    prev = nxt >> 16;
  }
  if (!(w & 1)) {  // w 偶数：还剩最后一个像素（源里在高半字），写进 d[np] 的低半字
    uint32_t *pw = d + np;
    cur = *pw;
    store32(pw, (cur & 0xFFFF0000u) | (src[np] >> 16));
  }
}

// 常规行里光晕 = 外层淡光(gw px) + 内层亮光(2 px) 两段紧挨着，左右各一段连续像素。
// 按起点奇偶和 gw（2/3/4/5）直接整字 OR 上去，省掉逐段找边界、循环和重复调用。
static void __attribute__((noinline)) IRAM_ATTR or_glow_fast(uint16_t *row, int xl, int xr, int gw,
                                                              uint16_t co, uint16_t ci) {
  const uint32_t co2 = (uint32_t)co | ((uint32_t)co << 16);
  const uint32_t ci2 = (uint32_t)ci | ((uint32_t)ci << 16);
  const uint32_t hco = (uint32_t)co << 16, hci = (uint32_t)ci << 16;
  const uint32_t co_ci = (uint32_t)co | hci, ci_co = (uint32_t)ci | hco;
  uint32_t *q = (uint32_t *)(row + (xl & ~1));
  if (gw == 2) {
    if (xl & 1) { q[0] |= hco; q[1] |= co_ci; q[2] |= hci; }
    else { q[0] |= co2; q[1] |= ci2; }
  } else if (gw == 3) {
    if (xl & 1) { q[0] |= hco; q[1] |= co2; q[2] |= ci2; }
    else { q[0] |= co2; q[1] |= co_ci; q[2] |= ci; }
  } else if (gw == 4) {
    if (xl & 1) { q[0] |= hco; q[1] |= co2; q[2] |= co_ci; q[3] |= ci; }
    else { q[0] |= co2; q[1] |= co2; q[2] |= ci2; }
  } else {
    if (xl & 1) { q[0] |= hco; q[1] |= co2; q[2] |= co2; q[3] |= ci2; }
    else { q[0] |= co2; q[1] |= co2; q[2] |= co_ci; q[3] |= ci; }
  }
  q = (uint32_t *)(row + (xr & ~1));
  if (gw == 2) {
    if (xr & 1) { q[0] |= hci; q[1] |= ci_co; q[2] |= co; }
    else { q[0] |= ci2; q[1] |= co2; }
  } else if (gw == 3) {
    if (xr & 1) { q[0] |= hci; q[1] |= ci_co; q[2] |= co2; }
    else { q[0] |= ci2; q[1] |= co2; q[2] |= co; }
  } else if (gw == 4) {
    if (xr & 1) { q[0] |= hci; q[1] |= ci_co; q[2] |= co2; q[3] |= co; }
    else { q[0] |= ci2; q[1] |= co2; q[2] |= co2; }
  } else {
    if (xr & 1) { q[0] |= hci; q[1] |= ci_co; q[2] |= co2; q[3] |= co2; }
    else { q[0] |= ci2; q[1] |= co2; q[2] |= co2; q[3] |= co; }
  }
}

// ---------------- 各类图元的某一行 ----------------
static void __attribute__((noinline)) IRAM_ATTR fish_row(uint16_t *row, int y, const FishSnap *f,
                                                         const uint32_t *pool, bool skip_glow) {
  const int r = y - f->y0;
  if ((unsigned)r >= (unsigned)f->rows) return;
  const uint32_t *p = pool + f->row_off[r];
  const uint32_t h = *p++;
  const int nr = FROW_NR(h);
  const int xg = FROW_XG(h);
  const int wl = FROW_WL(h);
  const int xs = FROW_XS(h);
  const int wr = FROW_WR(h);
  if (wl | wr) {
    // 外层淡光画在内层外面，预算降级时先跳过；内层亮光始终画
    const int gw = f->glow;
    if (!skip_glow && gw && wl == 2 && wr == 2 && xg >= gw && xs + 2 + gw <= SCR_W) {
      or_glow_fast(row, xg - gw, xs, gw, f->pal[FP_GLOW_OUT], f->pal[FP_GLOW]);
    } else {
      if (gw) {
        int oxl = xg - gw;
        if (oxl < 0) oxl = 0;
        const int wxl = xg - oxl;
        const int oxr = xs + wr;
        int exr = oxr + gw;
        if (exr > SCR_W) exr = SCR_W;
        const int wxr = exr - oxr;
        if (wxl | wxr) {
          if (skip_glow) s_deg[2]++;
          else or_sides(row, oxl, wxl, oxr, wxr, f->pal[FP_GLOW_OUT]);
        }
      }
      or_sides(row, xg, wl, xs, wr, f->pal[FP_GLOW]);
    }
  }
  for (int k = 0; k < nr; k++) {
    const uint32_t rh = *p++;
    const int x0 = FBLK_X0(rh);
    const int w = FBLK_W(rh);
    copy_pix_run(row + x0, p, w);
    p += (w + 1) >> 1;
  }
}

// 水草：竖向一串圆盘，行内取并集当一片叶子，霓虹描边 + 背部亮线。
// 并集在主循环里算好存成表，ISR 只填色。
int render_bake_plant(PlantSnap *o, const int16_t *sx, const int16_t *sy, const uint8_t *sr) {
  const int rows = o->y1 - o->y0 + 1;
  o->rows = 0;
  if (rows < 1 || rows > PLANT_ROWS) return 0;

  // 逐行边界按圆盘展开：每个圆盘只碰自己覆盖的行，比每行扫 12 个圆盘少一个数量级
  int16_t *pb0 = s_bake_buf + 4 * FISH_ROWS;
  int16_t *pb1 = pb0 + PLANT_ROWS;
  int16_t *ph0 = pb1 + PLANT_ROWS;
  int16_t *ph1 = ph0 + PLANT_ROWS;
  const int y0 = o->y0;
  for (int r = 0; r < rows; r++) {
    pb0[r] = 32767; pb1[r] = -32768;
    ph0[r] = 32767; ph1[r] = -32768;
  }
  for (int i = 0; i < PLANT_SEG; i++) {
    const int cy = sy[i];
    const int rad = sr[i];
    const int x = sx[i];
    int r0 = cy - rad - y0, r1 = cy + rad - y0;
    if (r0 < 0) r0 = 0;
    if (r1 >= rows) r1 = rows - 1;
    for (int rr = r0; rr <= r1; rr++) {
      int dy = rr + y0 - cy;
      if (dy < 0) dy = -dy;
      const int h = HALF(rad, dy);
      if (x - h < pb0[rr]) pb0[rr] = x - h;
      if (x + h > pb1[rr]) pb1[rr] = x + h;
    }
    const int rh = (rad * 5) >> 4;
    if (rh > 0) {
      const int yc = cy - ((rad * 3) >> 2);
      // 原规则只在这个圆盘的 dy<=rad 行里算高光，上下裁回圆盘范围
      int h0 = yc - rh, h1 = yc + rh;
      if (h0 < cy - rad) h0 = cy - rad;
      if (h1 > cy + rad) h1 = cy + rad;
      int q0 = h0 - y0, q1 = h1 - y0;
      if (q0 < 0) q0 = 0;
      if (q1 >= rows) q1 = rows - 1;
      for (int rr = q0; rr <= q1; rr++) {
        int dyh = rr + y0 - yc;
        if (dyh < 0) dyh = -dyh;
        const int hh = HALF(rh, dyh);
        if (x - hh < ph0[rr]) ph0[rr] = x - hh;
        if (x + hh > ph1[rr]) ph1[rr] = x + hh;
      }
    }
  }
  for (int r = 0; r < rows; r++) {
    uint32_t v = 0;
    const int rx0 = pb0[r], rx1 = pb1[r];
    int bx0 = rx0, bx1 = rx1;
    if (bx0 <= bx1) {
      if (bx0 < 0) bx0 = 0;
      if (bx1 > SCR_W - 1) bx1 = SCR_W - 1;
    }
    if (bx0 <= bx1) {
      const int bw = bx1 - bx0 + 1;
      int rel = 0, hw = 0;
      if (ph0[r] <= ph1[r]) {
        int h0 = ph0[r], h1 = ph1[r];
        if (h0 < bx0) h0 = bx0;
        if (h1 > bx1) h1 = bx1;
        if (h0 <= h1) {
          rel = h0 - bx0;
          hw = h1 - h0 + 1;
        }
      }
      int lw = 0, rw = 0;
      if (o->glow) {
        lw = bx0 >= 2 ? 2 : bx0;
        rw = bx1 <= SCR_W - 3 ? 2 : (SCR_W - 1 - bx1);
      }
      const int rl = rx0 >= 0 && rx0 < SCR_W ? 1 : 0;
      const int rr = rx1 >= 0 && rx1 < SCR_W ? 1 : 0;
      v = pack_prow(bx0, bw, rel, hw, lw, rw, rl, rr);
    }
    o->row[r] = v;
  }
  o->rows = (uint8_t)rows;
  return 1;
}

// 单独成函数（不内联进 render_rows）：行处理逻辑在独立函数里指针能留在寄存器，
// 内联进巨大的 draw_line 时编译器会反复用乘法重算 PlantSnap 基址、大量溢出。
static void __attribute__((noinline)) IRAM_ATTR plant_row(uint16_t *row, int y, const PlantSnap *p,
                                                          bool skip_glow) {
  const int r = y - p->y0;
  if ((unsigned)r >= (unsigned)p->rows) return;
  const uint32_t v = p->row[r];
  const int bw = PROW_BW(v);
  if (!bw) return;
  const int bx0 = PROW_BX0(v);
  const int lw = PROW_LW(v);
  const int rw = PROW_RW(v);
  if (lw | rw) {
    const int gw = p->glow;
    if (!skip_glow && gw && lw == 2 && rw == 2 && bx0 >= gw + 2 && bx0 + bw + 2 + gw <= SCR_W) {
      or_glow_fast(row, bx0 - 2 - gw, bx0 + bw, gw, p->cglow_out, p->cglow);
    } else {
      if (gw) {  // 外层淡光紧接在内层外面，预算降级时先跳过；内层亮光始终画
        const int l_in = bx0 - lw;
        int oxl = l_in - gw;
        if (oxl < 0) oxl = 0;
        const int wxl = l_in - oxl;
        const int oxr = bx0 + bw + rw;
        int exr = oxr + gw;
        if (exr > SCR_W) exr = SCR_W;
        const int wxr = exr - oxr;
        if (wxl | wxr) {
          if (skip_glow) s_deg[2]++;
          else or_sides(row, oxl, wxl, oxr, wxr, p->cglow_out);
        }
      }
      or_sides(row, bx0 - lw, lw, bx0 + bw, rw, p->cglow);
    }
  }
  fill_pre(row, bx0, bw, p->cbody);
  // 描边只占两端各一个像素，直接盖，不用再铺一遍；被屏幕边缘裁掉的那端不描
  if (PROW_RL(v)) put_px_in(row, bx0, p->crim);
  if (PROW_RR(v)) put_px_in(row, bx0 + bw - 1, p->crim);
  const int hw = PROW_HW(v);
  if (hw) fill_pre(row, bx0 + PROW_HX0(v), hw, p->chi);
}

static void __attribute__((noinline)) IRAM_ATTR bubble_row(uint16_t *row, int y, const BubbleSnap *b) {
  int dy = y - b->y;
  if (dy < 0) dy = -dy;
  if (dy > b->r) return;
  const int h = HALF(b->r, dy);
  if (h <= 0) return;
  if (h < 2) {
    fill_span(row, b->x - h, b->x + h, b->c);
    return;
  }
  put_px(row, b->x - h, b->c);
  put_px(row, b->x + h, b->c);
  const int hy = b->y - ((b->r * 2) / 3);
  if (y == hy || y == hy + 1) {
    const int hx = b->x - ((b->r * 2) / 3);
    fill_span(row, hx - 1, hx + 1, b->c);
  }
}

static void __attribute__((noinline)) IRAM_ATTR food_row(uint16_t *row, int y, const FoodSnap *f) {
  int dy = y - f->y;
  if (dy < 0) dy = -dy;
  if (dy > f->r) return;
  const int h = HALF(f->r, dy);
  fill_span(row, f->x - h, f->x + h, f->c);
}

static void __attribute__((noinline)) IRAM_ATTR part_row(uint16_t *row, int y, const PartSnap *p) {
  if (y < p->y || y > p->y + p->sz) return;
  add_span(row, p->x, p->x + p->sz, p->c);
}

// 半弦长已经在主循环里算好了：涟漪每行两次开方，一帧四个涟漪就是上千次。
static void __attribute__((noinline)) IRAM_ATTR ripple_row(uint16_t *row, int y, const RippleSnap *r) {
  const int d = y - r->y0;
  if (d < 0 || d >= r->rows) return;
  const int ho = r->ho[d];
  const int hi = r->hi[d];
  if (hi > 0) {
    add_span(row, r->x - ho, r->x - hi - 1, r->c);
    add_span(row, r->x + hi + 1, r->x + ho, r->c);
  } else {
    add_span(row, r->x - ho, r->x + ho, r->c);
  }
}

// 爱心 6 行点阵（7 列，最高位在左）里的连续亮段 [起, 止]；每行最多两段，0xFF 结束。
static const uint8_t HEART_RUNS[6][2][2] ISR_DRAM_TABLE = {
    {{1, 2}, {4, 5}},  // 0x36
    {{0, 6}, {0xFF, 0}},
    {{0, 6}, {0xFF, 0}},
    {{1, 5}, {0xFF, 0}},
    {{2, 4}, {0xFF, 0}},
    {{3, 3}, {0xFF, 0}},
};
static void __attribute__((noinline)) IRAM_ATTR spark_row(uint16_t *row, int y, const SparkSnap *sp) {
  const int dy = y - sp->y;
  if (sp->kind == 1) {  // 心
    const int sc = sp->sz ? sp->sz : 1;
    if ((unsigned)dy >= (unsigned)(6 * sc)) return;  // 纵向同样按 sc 放大，不然大号心是扁的
    const int ri = sc == 1 ? dy : (sc == 2 ? (dy >> 1) : dy / sc);
    const uint8_t *runs = &HEART_RUNS[ri][0][0];
    for (int k = 0; k < 2; k++) {
      const int a = runs[k * 2];
      if (a == 0xFF) break;
      fill_span(row, sp->x + a * sc, sp->x + (runs[k * 2 + 1] + 1) * sc - 1, sp->c);
    }
    return;
  }
  const int r = sp->sz ? sp->sz : 2;  // 十字闪光
  if (dy == 0) fill_span(row, sp->x - r, sp->x + r, sp->c);
  else if (dy >= -r && dy <= r) put_px(row, sp->x, sp->c);
}

static void IRAM_ATTR bar_row(uint16_t *row, int y, const BarSnap *b) {
  if (y < b->y || y >= b->y + b->h) return;
  fill_span(row, b->x - 1, b->x + b->w, b->cback);
  const int fw = (b->w * b->pct) / 100;
  if (fw > 0 && b->cfill != b->cback) fill_span(row, b->x, b->x + fw - 1, b->cfill);
}

static void IRAM_ATTR text_row(uint16_t *row, int y, const TextSnap *t) {
  const int sc = t->scale ? t->scale : 1;
  const int dy = y - t->y;
  if (dy < 0) return;  // 不能直接除：-1/sc 在 C 里截断成 0，会跑到字格外面重画第 0 行
  const int r = sc == 1 ? dy : dy / sc;
  if (r >= GLYPH_CELL_H) return;
  int x = t->x;
  for (int i = 0; i < t->n; i++) {
    const Glyph *g = &s_glyphs[t->g[i]];
    const int gr = r - g->yoff;
    if (gr >= 0 && gr < g->h) {
      const uint32_t bits = s_gbits[g->off + gr];
      const int w = g->w;
      int b = 0;
      while (b < w) {
        if (!(bits & (0x80000000u >> b))) {
          b++;
          continue;
        }
        int b2 = b;
        while (b2 + 1 < w && (bits & (0x80000000u >> (b2 + 1)))) b2++;
        fill_span(row, x + b * sc, x + (b2 + 1) * sc - 1, t->col);
        b = b2 + 1;
      }
    }
    x += g->adv * sc;
  }
}

// 水面：水面以上是空气，水面本身是一条亮线。色段已经在主循环里算好存表。
static void IRAM_ATTR surface_row(uint16_t *row, int y, const Snapshot *s) {
  const int r = y - (int)s->surf_min;
  if (r < 0 || r >= SURF_ROWS) return;
  const int n = s->surf_n[r];
  for (int i = 0; i < n; i++)
    fill_span(row, s->surf_x0[r][i] * 2, s->surf_x1[r][i] * 2 + 1,
              s->surf_air[r][i] ? s->aircol : s->surfcol);
}
static void __attribute__((noinline)) IRAM_ATTR sand_row(uint16_t *row, int y, const Snapshot *s) {
  const int idx = y - SAND_Y0;
  if (idx < 0 || idx >= SAND_ROWS) return;
  if (y < s_sand_full_y) {  // 整行沙的块，背景参考行已经铺成沙色
    const uint16_t *ref = s_sbg[y & 1];
    const int n = s_sand_n[idx];
    for (int k = 0; k < n; k++) copy_part(row, ref, s_sand_x0[idx][k], s_sand_x1[idx][k]);
  }
  const int hn = s_sand_hi_n[idx];
  for (int k = 0; k < hn; k++) fill_span(row, s_sand_hi_x0[idx][k], s_sand_hi_x1[idx][k], s->surfcol);
}

// ---------------- 每块预计算 ----------------
// 光柱亮度剖面以 2px 列（k 列）为单位：每根光柱 3 档、左右对称，最多 5*3*2=30 个区间。
// 以前把端点排序再扫游程，排序本身就比铺色贵得多；改成按亮度级分桶、从低到高直接往
// 参考行上覆盖，高亮度自然盖过低亮度，结果与旧游程方案逐像素一致（fuzz 验证过）。
#define MAX_IV (MAX_RAYS * RAY_BANDS * 2)
static int16_t s_iv_k0[MAX_IV], s_iv_k1[MAX_IV];
static int8_t s_iv_next[MAX_IV];
static int8_t s_iv_head[NLEVEL];  // 每级一个单链表头，-1 结尾

static inline void IRAM_ATTR add_iv(int *n, int a0, int a1, int l) {
  if (a0 < 0) a0 = 0;
  if (a1 > SCR_W - 1) a1 = SCR_W - 1;
  if (a0 > a1) return;
  const int k0 = (a0 + 1) >> 1;
  const int k1 = (a1 + 2) >> 1;
  if (k0 >= k1) return;
  const int i = *n;
  s_iv_k0[i] = (int16_t)k0;
  s_iv_k1[i] = (int16_t)k1;
  s_iv_next[i] = s_iv_head[l];
  s_iv_head[l] = (int8_t)i;
  *n = i + 1;
}

// 用本块的光柱剖面把两条参考行铺好：先整行铺 0 级底色，再按亮度级从低到高覆盖区间。
static void IRAM_ATTR fill_bg_rows(const Snapshot *s, uint16_t base, int gain, int sh, uint16_t *row0,
                                   uint16_t *row1) {
  // 32 位成对写：16 位写会被 PSRAM 勘误补丁在每条后面插 memw，24 条就要浪费一大截
  uint32_t *tab32 = (uint32_t *)s_tab;
  for (int i = 0; i < NLEVEL; i++) {
    const uint32_t a = add565(base, s->raycol, (i * 2 * gain) >> sh);
    const uint32_t b = add565(base, s->raycol, ((i * 2 + 1) * gain) >> sh);
    tab32[i] = a | (b << 16);
  }
  fast_fill_iram(row0, s_tab[0], SCR_W);
  fast_fill_iram(row1, s_tab[1], SCR_W);
  if (!gain) return;  // HUD 条带 gain=0，各档同色，不用盖
  for (int l = 1; l < NLEVEL; l++) {
    const uint32_t t0 = s_tab[l * 2], t1 = s_tab[l * 2 + 1];
    const uint32_t c0 = (t0 << 16) | t0, c1 = (t1 << 16) | t1;
    for (int i = s_iv_head[l]; i >= 0; i = s_iv_next[i]) {
      uint32_t *p0 = (uint32_t *)(row0 + 2 * s_iv_k0[i]);
      uint32_t *p1 = (uint32_t *)(row1 + 2 * s_iv_k0[i]);
      const int n = s_iv_k1[i] - s_iv_k0[i];
      for (int k = 0; k < n; k++) {
        p0[k] = c0;
        p1[k] = c1;
      }
    }
  }
}

// 光柱：每 16 行算一次亮度剖面，同一块里的 16 行共用，只按行加水平偏移。
// 奇数行用高一档的亮度，两档交替相当于纵向抖动，光柱边缘不会出台阶。
static void IRAM_ATTR build_block(const Snapshot *s, int y) {
  // 回调可能从 16 行块的中间切开（DMA 追上来了）。参考量一律按块首行算：
  // 用回调给的 y 取水色，同一块就会随切法一帧亮一帧暗地闪。
  const int blk = y >> 4;
  const int y0 = blk << 4;
  for (int i = 0; i < NLEVEL; i++) s_iv_head[i] = -1;
  int n = 0;
  for (int i = 0; i < MAX_RAYS; i++) {
    const int peak = s->ray_lv[i];
    if (!peak) continue;
    const int cx = s->ray_cx[i] + ((y0 * s->ray_slant) >> 8);
    int hw = s->ray_hw[i] + ((y0 * s->ray_grow) >> 8);
    if (hw < 6) hw = 6;
    for (int b = 0; b < RAY_BANDS; b++) {
      const int d0 = (hw * b) / RAY_BANDS;
      const int d1 = (hw * (b + 1)) / RAY_BANDS;
      const int l = (peak * (RAY_BANDS - b)) / (RAY_BANDS + 1);
      if (l <= 0) continue;
      add_iv(&n, cx - d1 + 1, cx - d0, l);
      add_iv(&n, cx + d0, cx + d1 - 1, l);
    }
  }
  s_yref = y0;

  // 沙底的光斑参考行：底色是沙、光柱指数也用 >>6。跨 SAND_Y0 的块里沙丘原语靠它取色
  if (y0 < s_sand_full_y && y0 + BIN_LINES > SAND_Y0)
    fill_bg_rows(s, s->sandcol, s->gain_blk[blk], 6, s_sbg[0], s_sbg[1]);
}

// 背景分三类：HUD 条带（纯色，不加光柱）、水体（行渐变+光柱）、整行沙（沙色+光柱）。
// 三处分界（TOP_HUD_H、BOT_HUD_Y、s_sand_full_y）都不在 16 行块上，同一块里会跨类别，
// 所以按行取类别、类别变了就按该行重建参考行。
enum { BG_HUD = 0, BG_WATER = 1, BG_SAND = 2 };

static inline int IRAM_ATTR bg_mode(int y) {
  if (y < TOP_HUD_H || y >= BOT_HUD_Y) return BG_HUD;
  return y >= s_sand_full_y ? BG_SAND : BG_WATER;
}

// 两条参考行：偶数行一档亮度、奇数行高一档，纵向抖动掉光柱边缘的台阶
static void IRAM_ATTR build_block_bg(const Snapshot *s, int blk, int mode, int y) {
  const uint16_t base = mode == BG_SAND ? s->sandcol : s->rowcol[y];
  const int gain = mode == BG_HUD ? 0 : s->gain_blk[blk];
  const int sh = mode == BG_SAND ? 6 : 5;
  fill_bg_rows(s, base, gain, sh, s_bg[0], s_bg[1]);
}

// 把参考行按本行偏移拷进目标行（偏移取偶，块内只有 0 或 2）。整行 960 字节，
// 以前 32 位手写循环约 3us/行，是 ISR 里最大的一项固定开销，改用 128 位向量拷贝。
static inline void IRAM_ATTR copy_bg(uint16_t *row, const uint16_t *ref, int sh) {
  if (sh < 0) sh = 0;
  if (sh == 0) {
    fast_copy_iram(row, ref, SCR_W * 2);
    return;
  }
  const uint32_t cc = ((uint32_t)ref[0] << 16) | ref[0];
  uint32_t *q = (uint32_t *)row;
  const int k = (sh + 1) >> 1;
  for (int i = 0; i < k; i++) q[i] = cc;
  fast_copy_iram(row + sh, ref, (SCR_W - sh) * 2);
}

static void IRAM_ATTR draw_line(uint16_t *row, int y, const Snapshot *s, uint8_t tier) {
  // 设置面板整行不透明：这几行的底图和被盖住的底层图元都不用画，省下的时间留给面板自己的条/字
  const bool covered = y >= (int)s->cover_y0 && y < (int)s->cover_y1;
  if (!covered) {
    s_shift = (((y - s_yref) * s->ray_slant) >> 8) & ~1;

    bool do_surf = false;
    if (y < (int)s->surf_min) {
      // 整行都在水面以上：直接铺空气色，省掉光柱和水体的铺底
      fill_span(row, 0, SCR_W - 1, s->aircol);
    } else {
      const uint32_t t_cb = rdcc();
      copy_bg(row, s_bg[y & 1], s_shift);
      s_prof[2] += rdcc() - t_cb;
      do_surf = y < (int)s->surf_max;
    }
    if (do_surf) {
      const uint32_t t_sf = rdcc();
      surface_row(row, y, s);
      s_prof[3] += rdcc() - t_sf;
    }
  } else {
    fill_span(row, 0, SCR_W - 1, s->cover_col);
  }

  const int n = s->bin_n[y >> 4];
  const uint16_t *bin = s->bin[y >> 4];
  const int bit = 1 << ((y >> 2) & 3);
  for (int i = 0; i < n; i++) {
    const uint16_t e = bin[i];
    if (!(BIN_MASK(e) & bit)) continue;  // 这个 4 行组里没有它，跳过
    const int idx = BIN_IDX(e);
    const int type = BIN_TYPE(e);
    if (covered && type < P_BAR) continue;  // 被面板整行盖住
    if (tier) {  // 预算降级：从低到高依次跳过装饰，核心图元不动
      if (tier >= 1 && type == P_SPARK) {
        s_deg[0]++;
        continue;
      }
      if (tier >= 2 && type == P_RIPPLE) {
        s_deg[1]++;
        continue;
      }
      if (tier >= 4 && (type == P_PART || type == P_BUBBLE)) {
        s_deg[3]++;
        continue;
      }
    }
    switch (type) {
      case P_RIPPLE: ripple_row(row, y, &s->ripple[idx]); break;
      case P_SAND: sand_row(row, y, s); break;
      case P_PLANT: plant_row(row, y, &s->plant[idx], tier >= 3); break;
      case P_PART: {
        const PartSnap *p = &s->part[idx];
        if (y >= p->y && y <= p->y + p->sz) part_row(row, y, p);
        break;
      }
      case P_BUBBLE: {
        const BubbleSnap *b = &s->bubble[idx];
        int dy = y - b->y;
        if (dy < 0) dy = -dy;
        if (dy <= b->r) bubble_row(row, y, b);
        break;
      }
      case P_FISH: fish_row(row, y, &s->fish[idx], s->fpool, tier >= 3); break;
      case P_FOOD: {
        const FoodSnap *f = &s->food[idx];
        int dy = y - f->y;
        if (dy < 0) dy = -dy;
        if (dy <= f->r) food_row(row, y, f);
        break;
      }
      case P_SPARK: spark_row(row, y, &s->spark[idx]); break;
      case P_BAR: bar_row(row, y, &s->bar[idx]); break;
      case P_TEXT: text_row(row, y, &s->text[idx]); break;
      default: break;
    }
  }
}

// 不用 memcpy：libc 的实现不一定在 IRAM，写 NVS 关掉 flash cache 时会卡住 ISR
static inline void IRAM_ATTR copy_words(uint16_t *d, const uint16_t *s, size_t px) {
  fast_copy_iram(d, s, (int)(px * 2));
}

// PIE 向量单元是协处理器 3（COP_AI）。FreeRTOS 规则是中断里不许用协处理器
// （硬件看 CPENABLE 的 bit3，为 0 就报 Coprocessor exception，IDF 直接 panic）。
// ISR 里动手把 bit3 置上、退出时还原，就能用 q0-q7：
// 本固件只有 LCD ISR 用向量单元，主循环里的向量路径都带中断保护或限速条件，
// 不会出现两个上下文同时持有 q 寄存器。
static inline uint32_t IRAM_ATTR cp_ai_enter() {
  uint32_t old;
  asm volatile("rsr %0, 224" : "=r"(old));
  asm volatile("wsr %0, 224; rsync" ::"r"(old | 8u) : "memory");
  return old;
}
static inline void IRAM_ATTR cp_ai_leave(uint32_t old) {
  asm volatile("wsr %0, 224; rsync" ::"r"(old) : "memory");
}

// ---------------- 对外接口 ----------------
void IRAM_ATTR render_rows(uint16_t *dst, int y0, int rows, uint32_t budget_cc) {
  const uint32_t t_all = rdcc();
  const Snapshot *s = s_cur;
  const uint32_t cpen = cp_ai_enter();
  // 预算降级：把本回调 70% 的预算按行均摊，只看「画行」已花时间（建块耗时先扣掉），
  // 剩下的 30% 留给建块和单行 overshoot。画行耗时超过当前进度允许值时，按超出量逐级
  // 跳装饰（P_SPARK → P_RIPPLE → 外层光晕 → P_PART/P_BUBBLE）。正常块远低于进度线。
  const uint32_t deg_row_budget = budget_cc ? (budget_cc * 70u / 100u) / (uint32_t)rows : 0;
  const uint32_t deg_step1 = budget_cc * 3u / 100u;
  const uint32_t deg_step2 = budget_cc * 4u / 100u;
  const uint32_t deg_step3 = budget_cc * 5u / 100u;
  const uint32_t deg_step4 = budget_cc * 6u / 100u;
  if (s_hud_ok) {  // HUD 条带已经在主循环画好，整段拷过去
    if (y0 + rows <= HUD_CACHE_Y1) {
      if (s_hud_writing) s_hud_race++;
      copy_words(dst, s_hud_top + (size_t)y0 * SCR_W, (size_t)rows * SCR_W);
      const uint32_t dt = rdcc() - t_all;
      s_prof[15] += dt;
      s_prof[14] += dt;
      cp_ai_leave(cpen);
      return;
    }
    if (y0 >= HUD_CACHE_Y2) {
      if (s_hud_writing) s_hud_race++;
      copy_words(dst, s_hud_bot + (size_t)(y0 - HUD_CACHE_Y2) * SCR_W, (size_t)rows * SCR_W);
      const uint32_t dt = rdcc() - t_all;
      s_prof[15] += dt;
      s_prof[14] += dt;
      cp_ai_leave(cpen);
      return;
    }
  }
  int cur_blk = -1, cur_bg = -1;
  uint32_t build_cc = 0;
  for (int r = 0; r < rows; r++) {
    const int y = y0 + r;
    if (s_hud_ok && (y < HUD_CACHE_Y1 || y >= HUD_CACHE_Y2)) {  // 跨进 HUD 条带的那几行
      if (s_hud_writing) s_hud_race++;
      const uint16_t *src = y < HUD_CACHE_Y1 ? s_hud_top + (size_t)y * SCR_W
                                             : s_hud_bot + (size_t)(y - HUD_CACHE_Y2) * SCR_W;
      const uint32_t t_c = rdcc();
      copy_words(dst + (size_t)r * SCR_W, src, SCR_W);
      s_prof[15] += rdcc() - t_c;
      continue;
    }
    const int blk = y >> 4;
    if (blk != cur_blk) {  // 回调给的行数不一定是整块，跨块要重建光柱剖面
      const uint32_t t_b = rdcc();
      build_block(s, y);
      const uint32_t d_b = rdcc() - t_b;
      s_prof[0] += d_b;
      build_cc += d_b;
      cur_blk = blk;
      cur_bg = -1;
    }
    const int m = bg_mode(y);
    if (m != cur_bg) {  // 同一块里跨了 HUD / 水体 / 沙底的分界
      const uint32_t t_bg = rdcc();
      build_block_bg(s, blk, m, y);
      const uint32_t d_bg = rdcc() - t_bg;
      s_prof[1] += d_bg;
      build_cc += d_bg;
      cur_bg = m;
    }
    uint8_t tier = 0;
    if (budget_cc) {
      const uint32_t work = (rdcc() - t_all) - build_cc;
      const uint32_t allow = deg_row_budget * (uint32_t)r;
      if (work > allow) {
        const uint32_t over = work - allow;
        if (over > deg_step4) tier = 4;
        else if (over > deg_step3) tier = 3;
        else if (over > deg_step2) tier = 2;
        else if (over > deg_step1) tier = 1;
      }
    }
    draw_line(dst + (size_t)r * SCR_W, y, s, tier);
  }
  s_prof[14] += rdcc() - t_all;
  cp_ai_leave(cpen);
}

// HUD 条带只画底色 + 进度条 + 文字，全部是只读输入，不碰光柱游程等 ISR 私有状态，
// 所以主循环可以随时重画，和 ISR 互不干扰。
static void hud_row(uint16_t *row, int y, const Snapshot *s) {
  fill_span(row, 0, SCR_W - 1, s->rowcol[y]);
  const uint16_t *bin = s->bin[y >> 4];
  const int n = s->bin_n[y >> 4];
  const int bit = 1 << ((y >> 2) & 3);
  for (int i = 0; i < n; i++) {
    const uint16_t e = bin[i];
    if (!(BIN_MASK(e) & bit)) continue;
    const int idx = BIN_IDX(e);
    const int type = BIN_TYPE(e);
    if (type == P_BAR) bar_row(row, y, &s->bar[idx]);
    else if (type == P_TEXT) text_row(row, y, &s->text[idx]);
  }
}

// 传进来的必须是主循环刚提交的那块快照：它已经填完，而且下一次 publish 之前没人会写它。
// 读 s_cur 就可能读到主循环正在填的快照——图元表还是空的，进度条和文字就都画不出来。
void render_hud_rebuild(const Snapshot *s) {
  if (!s_hud_top || !s_hud_bot) return;
  // 一帧 20 拍（每拍 BOUNCE_LINES 行）：第 0 拍和第 1 拍拷顶部缓存（0..47），
  // 第 19 拍（608..639）拷底部缓存。重画必须夹在第 1 拍之后、最后一拍之前完成：
  // 按实测重画耗时往后留出足够的拍数，留的拍数封个顶防止窗口被压没。
  int need = (int)((s_hud_rebuild_max + 300) / display_block_us()) + 1;
  if (need > 18) need = 18;
  const int32_t lo_px = 2 * BOUNCE_LINES * SCR_W;
  const int32_t hi_px = (20 - need) * BOUNCE_LINES * SCR_W;
  // 不在窗口里就这次不画。不能在这里 delay(1) 等：delay(1) 实际要睡 10~30ms，
  // 主循环一卡就是三十多毫秒，这一帧鱼就不更新了，看着就是一顿。窗口占了帧的大部分，
  // 每秒重画八次，撞不上的那几次跳过就是了。
  if (g_lcd_px < lo_px || g_lcd_px >= hi_px) return;
  const uint32_t t0 = micros();
  s_hud_writing = true;
  for (int y = 0; y < HUD_CACHE_Y1; y++) {
    if (s->bin_n[y >> 4] == 0) s_hud_empty++;
    hud_row(s_hud_top + (size_t)y * SCR_W, y, s);
  }
  for (int y = HUD_CACHE_Y2; y < SCR_H; y++)
    hud_row(s_hud_bot + (size_t)(y - HUD_CACHE_Y2) * SCR_W, y, s);
  s_hud_writing = false;
  s_hud_ok = true;
  const uint32_t dt = micros() - t0;
  if (dt > s_hud_rebuild_max) s_hud_rebuild_max = dt;
}

void IRAM_ATTR render_frame_start() {
  s_active = s_ready;
  s_cur = &s_snap[s_active];
  s_frame++;
}

Snapshot *render_begin() {
  // 上一次 commit 还没被帧首（render_frame_start）切走时 active != ready，
  // 这时 1 - active 正是 ready：写它会被 ISR 在下一帧读走。返回 nullptr 让主循环等下一次帧首
  return s_active == s_ready ? &s_snap[1 - s_active] : nullptr;
}

void render_commit() { s_ready = 1 - s_active; }

uint32_t render_frame_count() { return s_frame; }
int IRAM_ATTR render_active_snapshot() { return s_active; }
const Snapshot *render_cur_snapshot() { return s_cur; }
uint32_t render_bin_overflow() { return s_bin_ovf; }
void render_bin_overflow_inc() { s_bin_ovf++; }
// ISR 在主循环重画 HUD 缓存期间拷过 HUD 的次数：非 0 说明那一帧可能有一行没画进度条
uint32_t render_hud_race() { return s_hud_race; }
uint32_t render_hud_empty() { return s_hud_empty; }
uint32_t render_hud_rebuild_max() { return s_hud_rebuild_max; }
uint32_t render_fish_skip_rows() { return s_fish_skip_rows; }
uint32_t render_fish_skip_pool() { return s_fish_skip_pool; }
uint32_t render_bake_peak() { return s_bake_peak; }
uint32_t render_fish_hole() { return s_fish_hole; }
void render_deg_counts(uint32_t *out) {
  for (int i = 0; i < 4; i++) out[i] = s_deg[i];
}
void render_span_print(const Snapshot *s) {
  if (!s->nfish) {
    Serial.println("[span] 没有鱼");
    return;
  }
  const FishSnap *f = &s->fish[0];
  Serial.printf("[span] fish0 y0=%d rows=%d rim=%d glow=%d nfin=%d ghost=%d\n", f->y0, f->rows, f->rim,
                f->glow, f->nfin, f->ghost);
  Serial.print("  sr:");
  for (int k = 0; k < SPINE_N; k++) Serial.printf(" %d", f->sr[k]);
  Serial.print("\n  sy:");
  for (int k = 0; k < SPINE_N; k++) Serial.printf(" %d", f->sy[k]);
  Serial.print("\n  pal:");
  for (int k = 0; k < FP_PAL; k++) Serial.printf(" %04x", f->pal[k]);
  if (!f->rows) {
    Serial.println("\n  这一帧没画（像素池放不下）");
    return;
  }
  const int mid = f->rows / 2;
  const uint32_t *p = &s->fpool[f->row_off[mid]];
  const uint32_t h = *p++;
  Serial.printf("\n  中间那行 y=%d 光晕(%d+%d,%d+%d) 色块数=%d:", f->y0 + mid, FROW_XG(h), FROW_WL(h),
                FROW_XS(h), FROW_WR(h), FROW_NR(h));
  for (int k = 0; k < FROW_NR(h); k++) {
    const uint32_t rh = *p++;
    const int w = FBLK_W(rh);
    Serial.printf(" [%d+%d %04x", FBLK_X0(rh), w, (unsigned)(p[0] & 0xFFFFu));
    if (w > 1) Serial.printf(" %04x", (unsigned)(p[0] >> 16));
    Serial.print("]");
    p += (w + 1) >> 1;
  }
  Serial.println();
}
void render_hole_print() {
  Serial.printf("[hole] n=%d\n", s_hole_n);
  for (int i = 0; i < s_hole_n; i++) {
    const auto &h = s_hole_log[i];
    Serial.printf("  fish%d row=%u/%u y=%u  脊首(%d,%d)r%u 脊尾(%d,%d)r%u\n", h.idx, h.row, h.rows,
                  (unsigned)(h.y0 + h.row), h.sx0, h.sy0, h.sr0, h.sx9, h.sy9, h.sr9);
  }
}
// 像素池峰值占用（字），读完清零：用来判断 FISH_POOL_WORDS 够不够
uint32_t render_fpool_peak() {
  const uint32_t v = s_fpool_peak;
  s_fpool_peak = 0;
  return v;
}
void render_dbg_print() {
  Serial.printf("[rdbg] active=%d ready=%d frame=%lu cur=%p snap0=%p snap1=%p\n", s_active, s_ready,
                (unsigned long)s_frame, s_cur, &s_snap[0], &s_snap[1]);
  for (int i = 0; i < 2; i++) {
    const Snapshot *s = &s_snap[i];
    Serial.printf("  snap%d rowcol[300]=%04x rowcol[600]=%04x nfish=%d nplant=%d surf=%u..%u bin_n[20]=%d\n",
                  i, s->rowcol[300], s->rowcol[600], s->nfish, s->nplant, s->surf_min, s->surf_max,
                  s->bin_n[20]);
  }
  const Snapshot *c = s_cur;
  Serial.printf("  cur   rowcol[300]=%04x rowcol[600]=%04x nfish=%d nplant=%d surf=%u..%u bin_n[20]=%d\n",
                c->rowcol[300], c->rowcol[600], c->nfish, c->nplant, c->surf_min, c->surf_max,
                c->bin_n[20]);
}

static float sand_top(float x) {
  float y = (float)SAND_Y0 + 32.0f;
  const float d1 = (x - 130.0f) / 85.0f;
  const float d2 = (x - 372.0f) / 110.0f;
  y -= 26.0f * expf(-d1 * d1);
  y -= 18.0f * expf(-d2 * d2);
  y += 4.0f * sinf(x * 0.045f) + 2.5f * sinf(x * 0.11f + 1.3f);
  return y;
}

float render_sand_top(int x) { return sand_top((float)x); }

void render_init() {
  memset(s_ghash, 0xFF, sizeof(s_ghash));
  for (int i = 0; i < GLYPH_COUNT; i++) {
    const char *k = GLYPH_KEYS[i];
    int len = 0;
    while (k[len]) len++;
    uint32_t h = ghash(k, len);
    while (s_ghash[h] >= 0) h = (h + 1) & (GHASH_N - 1);
    s_ghash[h] = (int16_t)i;
  }

  for (int r = 0; r < HALF_R; r++)
    for (int d = 0; d < HALF_R; d++)
      HALF(r, d) = (d <= r) ? (uint8_t)(sqrtf((float)(r * r - d * d)) + 0.5f) : 0;

  // 字形点阵拷进内部 RAM，ISR 画字时不去碰 flash
  s_glyphs = (Glyph *)heap_caps_malloc(sizeof(Glyph) * GLYPH_COUNT, MALLOC_CAP_INTERNAL);
  s_gbits = (uint32_t *)heap_caps_malloc(sizeof(uint32_t) * GBITS_LEN, MALLOC_CAP_INTERNAL);
  if (s_glyphs && s_gbits) {
    memcpy(s_glyphs, GLYPHS, sizeof(Glyph) * GLYPH_COUNT);
    memcpy(s_gbits, GBITS, sizeof(uint32_t) * GBITS_LEN);
  } else {
    Serial.println("[render] 字形表没拿到内部 RAM：写 NVS 时画面会卡一下");
    s_glyphs = (Glyph *)GLYPHS;
    s_gbits = (uint32_t *)GBITS;
  }

  // 沙底地形：每行预先算好覆盖区间和表面亮线
  static uint16_t top[SCR_W];
  for (int x = 0; x < SCR_W; x++) top[x] = (uint16_t)(sand_top((float)x) + 0.5f);
  for (int i = 0; i < SAND_ROWS; i++) {
    const int y = SAND_Y0 + i;
    int n = 0, x = 0;
    while (x < SCR_W) {
      if (top[x] > y) {
        x++;
        continue;
      }
      int x2 = x;
      while (x2 + 1 < SCR_W && top[x2 + 1] <= y) x2++;
      if (n < SAND_RUNS) {
        s_sand_x0[i][n] = (int16_t)x;
        s_sand_x1[i][n] = (int16_t)x2;
        n++;
      }
      x = x2 + 1;
    }
    s_sand_n[i] = (uint8_t)n;

    int hn = 0;
    x = 0;
    while (x < SCR_W) {
      const int d = y - (int)top[x];
      if (d < 0 || d > 1) {
        x++;
        continue;
      }
      int x2 = x;
      while (x2 + 1 < SCR_W) {
        const int d2 = y - (int)top[x2 + 1];
        if (d2 < 0 || d2 > 1) break;
        x2++;
      }
      if (hn < SAND_RUNS) {
        s_sand_hi_x0[i][hn] = (int16_t)x;
        s_sand_hi_x1[i][hn] = (int16_t)x2;
        hn++;
      }
      x = x2 + 1;
    }
    s_sand_hi_n[i] = (uint8_t)hn;
  }

  s_sand_full_y = SCR_H;
  for (int i = 0; i < SAND_ROWS; i++) {
    if (s_sand_n[i] == 1 && s_sand_x0[i][0] == 0 && s_sand_x1[i][0] == SCR_W - 1) {
      s_sand_full_y = SAND_Y0 + i;
      break;
    }
  }

  memset(&s_snap, 0, sizeof(s_snap));
  for (int i = 0; i < SCR_H; i++) {
    s_snap[0].rowcol[i] = 0x0841;
    s_snap[1].rowcol[i] = 0x0841;
  }
  s_active = 0;
  s_ready = 0;
  s_cur = &s_snap[0];
}

// HUD 缓存必须在 display_init 之后分配：LCD 驱动要两块各 30KB 的连续内部 RAM 做 bounce
// buffer，先分走它、再拿剩下的，否则内部 RAM 紧张时显示初始化会直接失败。
void render_alloc_hud() {
  // 只缓存 ISR 真正会整段拷贝的两条：顶部 3 块（0..HUD_CACHE_Y1）和底部 2 块（HUD_CACHE_Y2..639）。
  // 其余 HUD 行（48..53、596..607）走逐行现画，背景按行取 HUD 纯色，不需要额外缓存。
  s_hud_top = (uint16_t *)heap_caps_malloc((size_t)HUD_CACHE_Y1 * SCR_W * 2, MALLOC_CAP_INTERNAL);
  s_hud_bot = (uint16_t *)heap_caps_malloc((size_t)(SCR_H - HUD_CACHE_Y2) * SCR_W * 2,
                                           MALLOC_CAP_INTERNAL);
  // 拿不到内部 RAM 就没有 HUD 缓存，整条 HUD 会退回逐行现画：水面一高就会漫进 HUD 条带。
  // 以前这里没检查，静默失败了一次（把渲染层的表调大之后内部 RAM 不够了）。
  if (!s_hud_top || !s_hud_bot) {
    Serial.printf("[render] HUD 缓存没拿到内部 RAM（top=%p bot=%p free=%u）：HUD 退回逐行现画\n",
                  (void *)s_hud_top, (void *)s_hud_bot,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  }
}

// 烘焙暂存（3.2KB）放 PSRAM：实测放内部 RAM 反而慢约 50%（内部 SRAM 要留给 LCD DMA
// 的 bounce buffer 和 ISR 热数据）。display_init 之后才分配，不和启动堆抢。
void render_alloc_bake() {
  s_bake_buf = (int16_t *)heap_caps_malloc(sizeof(int16_t) * (4 * FISH_ROWS + 4 * PLANT_ROWS),
                                           MALLOC_CAP_SPIRAM);
  if (!s_bake_buf) Serial.println("[render] 烘焙暂存没拿到 PSRAM");
}

// 文本工具（主循环用） ----------------
int render_glyph_find(const char *utf8, int len) {
  uint32_t h = ghash(utf8, len);
  while (s_ghash[h] >= 0) {
    const char *k = GLYPH_KEYS[s_ghash[h]];
    int j = 0;
    while (j < len && k[j] && k[j] == utf8[j]) j++;
    if (j == len && k[j] == 0) return s_ghash[h];
    h = (h + 1) & (GHASH_N - 1);
  }
  return -1;
}

int render_glyph_adv(int idx) { return idx >= 0 && idx < GLYPH_COUNT ? s_glyphs[idx].adv : 0; }

int render_text_width(const char *utf8, int scale) {
  int w = 0;
  for (const char *p = utf8; *p;) {
    int len = 1;
    if ((*p & 0x80) == 0) len = 1;
    else if ((*p & 0xE0) == 0xC0) len = 2;
    else if ((*p & 0xF0) == 0xE0) len = 3;
    else len = 4;
    const int g = render_glyph_find(p, len);
    w += render_glyph_adv(g) * scale;
    p += len;
  }
  return w;
}

// 调试：串口 'Z' 触发，验证 fast_copy_iram / fast_fill_iram 在任意对齐、任意长度下的正确性
void render_selftest() {
  uint8_t *src = (uint8_t *)heap_caps_aligned_alloc(16, 1200, MALLOC_CAP_INTERNAL);
  uint8_t *dst = (uint8_t *)heap_caps_aligned_alloc(16, 1200, MALLOC_CAP_INTERNAL);
  uint16_t *fbuf = (uint16_t *)heap_caps_aligned_alloc(16, 640, MALLOC_CAP_INTERNAL);
  if (!src || !dst || !fbuf) {
    Serial.println("[st] alloc failed");
    return;
  }
  uint32_t rng = 0x12345678u;
  for (int i = 0; i < 1200; i++) {
    rng = rng * 1664525u + 1013904223u;
    src[i] = (uint8_t)(rng >> 24);
  }
  static const int lens[] = {1,  2,  3,  4,  5,  7,  8,   15,  16,  17,  31,  32, 33,
                             47, 48, 63, 64, 65, 100, 255, 256, 300, 512, 956, 960, 1000};
  int ctests = 0, cfail = 0;
  for (int so = 0; so < 16; so++) {
    for (int dof = 0; dof < 16; dof++) {
      for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        const int n = lens[li];
        if (so + n + 32 > 1200 || dof + n + 32 > 1200) continue;
        for (int k = 0; k < dof + n + 32; k++) dst[k] = 0xA5;
        noInterrupts();
        fast_copy_iram(dst + dof, src + so, n);
        interrupts();
        ctests++;
        int bad = 0;
        for (int k = 0; k < n; k++)
          if (dst[dof + k] != src[so + k]) bad = 1;
        for (int k = 0; k < dof; k++)
          if (dst[k] != 0xA5) bad = 1;
        for (int k = dof + n; k < dof + n + 32; k++)
          if (dst[k] != 0xA5) bad = 1;
        if (bad) cfail++;
      }
    }
  }
  int ftests = 0, ffail = 0;
  static const int flens[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 100, 250};
  rng = 0x9E3779B9u;
  for (int off = 0; off < 8; off++) {
    for (unsigned li = 0; li < sizeof(flens) / sizeof(flens[0]); li++) {
      const int n = flens[li];
      rng = rng * 1664525u + 1013904223u;
      const uint16_t c = (uint16_t)(rng >> 16);
      for (int k = 0; k < 320; k++) fbuf[k] = 0x1234;
      noInterrupts();
      fast_fill_iram(fbuf + off, c, n);
      interrupts();
      ftests++;
      int bad = 0;
      for (int k = 0; k < off; k++)
        if (fbuf[k] != 0x1234) bad = 1;
      for (int k = 0; k < n; k++)
        if (fbuf[off + k] != c) bad = 1;
      for (int k = off + n; k < 320; k++)
        if (fbuf[k] != 0x1234) bad = 1;
      if (bad) ffail++;
    }
  }
  Serial.printf("[st] copy tests=%d fail=%d | fill tests=%d fail=%d\n", ctests, cfail, ftests, ffail);
  heap_caps_free(src);
  heap_caps_free(dst);
  heap_caps_free(fbuf);
}
