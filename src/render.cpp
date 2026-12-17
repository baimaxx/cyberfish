// 行缓冲渲染器：DMA 每要一块数据，就现场把这一块的每一行算出来。
// 没有 framebuffer 可以回退，所以这里必须满足：
//   1. 全程整数，ISR 里出现一条浮点指令就是 Coprocessor exception
//   2. 代码和数据都在内部 RAM（IRAM / DRAM），flash 被占用时（比如写 NVS）也不会卡
//   3. 每行先铺水体背景，再按分桶里的顺序叠图元
#include "render.h"
#include "glyphs.h"

#include <Arduino.h>

#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

#define RUN_MARGIN 48
#define RUN_LEN (SCR_W + 2 * RUN_MARGIN)
#define MAX_RUNS 80
#define RAY_BANDS 3

// ---------------- 内部 RAM 数据 ----------------
// 半弦长表：HALF(r, dy) = sqrt(r^2-dy^2)。半径做到 60，再加 3px 光晕刚好不越界，
// 够一条 400px 长的鱼用（鱼身最粗处是体长的 0.15 倍）。表开大了内部 RAM 就不够分给 HUD 缓存。
#define HALF_R 64
#define HALF(r, dy) s_half[((r) << 6) | (dy)]
static uint8_t s_half[HALF_R * HALF_R];
static Snapshot s_snap[2];
static const Snapshot *volatile s_cur = &s_snap[0];
static volatile uint8_t s_active = 0;
static volatile uint8_t s_ready = 0;
static volatile uint32_t s_frame = 0;
static volatile uint32_t s_bin_ovf = 0;
static uint16_t s_fspan_peak = 0;

static uint8_t s_lvl[RUN_LEN];
static uint8_t s_run_lv[MAX_RUNS];
static int16_t s_run_x0[MAX_RUNS];
static int16_t s_run_x1[MAX_RUNS];
static int s_nruns;
static int s_yref;
static int s_shift;
static uint16_t s_tab[NLEVEL * 2];
static uint16_t s_stab[NLEVEL * 2];
// 本块的光柱+水体参考行（奇偶各一条）。每行只按偏移整行拷贝，
// 省掉逐行 60 次 fill_span 的固定开销——那是 ISR 里最贵的一项。
static uint16_t s_bg[2][SCR_W] __attribute__((aligned(4)));
// 沙底的光斑参考行：只有含沙的块才建，沙面每行只拷贝自己那一段
static uint16_t s_sbg[2][SCR_W] __attribute__((aligned(4)));

static Glyph *s_glyphs;
static uint32_t *s_gbits;
static volatile uint32_t s_dbg_mask = 0xFFFFFFFFu;  // 调试：按图元类型关掉某一层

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
static volatile uint32_t s_fish_skip_rows = 0;   // 鱼因为包围盒超过 FISH_ROWS 被跳过的次数
static volatile uint32_t s_fish_skip_pool = 0;   // 鱼因为段池放不下被跳过的次数
static volatile uint32_t s_bake_drop = 0;        // 一行里段数超过 FISH_SPANS_MAX 被丢掉的段数
static volatile uint32_t s_bake_peak = 0;        // 一行里最多出现过多少段
static volatile uint32_t s_fish_hole = 0;        // 鱼身上下都有段、中间却空掉的行数
// 记下头几条空行的现场：哪条鱼、第几行、这条鱼一共多少行、包围盒从哪行起，外加脊线首尾
#define HOLE_LOG 12
static volatile int s_hole_n = 0;
static struct {
  uint8_t idx;
  uint16_t row, rows, y0;
  int16_t sx0, sy0, sx9, sy9;
  uint8_t sr0, sr9;
} s_hole_log[HOLE_LOG];

// 心形点阵：只读的 static 会被编译器放进 flash，写 NVS 时 flash cache 被关，ISR 读它就会卡住；
// volatile 保证它留在 DRAM（改 map 里 .rodata._ZL5HEART 消失为准）
static volatile uint8_t HEART[6] = {0x36, 0x7F, 0x7F, 0x3E, 0x1C, 0x08};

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

static inline void IRAM_ATTR fill_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  uint16_t *p = row + x0;
  int n = x1 - x0 + 1;
  if (x0 & 1) {
    *p++ = c;
    n--;
  }
  const uint32_t cc = ((uint32_t)c << 16) | c;
  uint32_t *q = (uint32_t *)p;
  const int w = n >> 1;
  for (int i = 0; i < w; i++) q[i] = cc;
  if (n & 1) p[n - 1] = c;
}

static inline void IRAM_ATTR put_px(uint16_t *row, int x, uint16_t c) {
  if (x >= 0 && x < SCR_W) row[x] = c;
}

// 加亮：光晕 / 涟漪 / 浮游粒子
static inline void IRAM_ATTR add_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  const int gr = (c >> 11) & 31, gg = (c >> 5) & 63, gb = c & 31;
  for (int x = x0; x <= x1; x++) {
    const uint16_t p = row[x];
    int r = (p >> 11) + gr;
    int g = ((p >> 5) & 63) + gg;
    int b = (p & 31) + gb;
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;
    row[x] = (uint16_t)((r << 11) | (g << 5) | b);
  }
}

// 把参考行的一段拷进目标行，两端按奇偶补齐到 32 位边界
static inline void IRAM_ATTR copy_part(uint16_t *row, const uint16_t *ref, int x0, int x1) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  if (x0 & 1) {
    row[x0] = ref[x0];
    x0++;
  }
  if (x1 & 1) {
    row[x1] = ref[x1];
    x1--;
  }
  if (x0 > x1) return;
  uint32_t *d = (uint32_t *)(row + x0);
  const uint32_t *p = (const uint32_t *)(ref + x0);
  const int w = (x1 - x0 + 1) >> 1;
  for (int i = 0; i < w; i++) d[i] = p[i];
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

// ---------------- 圆盘链（鱼身 / 植物 / 石头） ----------------
// 轮廓 = 沿脊线的一串圆盘的并集。半径随脊线变化，所以能直接当鱼身用。
// 一行里圆盘链的三个并集：轮廓、背部高光、光晕
static inline void chain_bounds(int y, const int16_t *sx, const int16_t *sy, const uint8_t *sr,
                                int n, int glow, int *bx0, int *bx1, int *hx0, int *hx1, int *gx0,
                                int *gx1) {
  int b0 = 32767, b1 = -32768, h0 = 32767, h1 = -32768, g0 = 32767, g1 = -32768;
  for (int i = 0; i < n; i++) {
    const int cy = sy[i];
    const int r = sr[i];
    int dy = y - cy;
    if (dy < 0) dy = -dy;
    if (dy <= r) {
      const int h = HALF(r, dy);
      const int x = sx[i];
      if (x - h < b0) b0 = x - h;
      if (x + h > b1) b1 = x + h;
      if (glow) {
        const int rg = r + glow;
        if (dy <= rg) {
          const int hg = HALF(rg, dy);
          if (x - hg < g0) g0 = x - hg;
          if (x + hg > g1) g1 = x + hg;
        }
      }
    }
  }
  // 背部高光：圆心上移、半径约 0.3r。相邻脊盘间距是体长的 0.093 倍，比这个椭圆的高度大，
  // 只按脊盘取点的话一行里往往只有一个椭圆在，union 出来是一串圆点而不是一条带。
  // 所以沿脊线插值取 4 倍的点，让相邻椭圆上下接得上。
  for (int i = 0; i < n - 1; i++) {
    for (int s = 0; s < 4; s++) {
      const int t = s * 64;
      const int cx = sx[i] + (((sx[i + 1] - sx[i]) * t) >> 8);
      const int cy = sy[i] + (((sy[i + 1] - sy[i]) * t) >> 8);
      const int cr = sr[i] + (((sr[i + 1] - sr[i]) * t) >> 8);
      const int rh = (cr * 5) >> 4;
      if (rh <= 0) continue;
      int dyh = y - (cy - ((cr * 3) >> 2));
      if (dyh < 0) dyh = -dyh;
      if (dyh > rh) continue;
      const int hh = HALF(rh, dyh);
      if (cx - hh < h0) h0 = cx - hh;
      if (cx + hh > h1) h1 = cx + hh;
    }
  }
  // 高光不能盖到描边上：压回这一行鱼身的范围里
  if (h0 < b0) h0 = b0;
  if (h1 > b1) h1 = b1;
  *bx0 = b0;
  *bx1 = b1;
  *hx0 = h0;
  *hx1 = h1;
  *gx0 = g0;
  *gx1 = g1;
}

// ---------------- 鱼身：主循环烘段表，ISR 只回放 ----------------
// 逐行算圆盘链的并集是 ISR 里最贵的一项（八条鱼一帧一千多微秒），而鱼的形状一帧只变一次。
// 所以几何全在主循环里算好存成段表，ISR 只按表填色。
// 段的顺序必须和从前的逐行绘制一致（鳍 → 光晕 → 描边 → 色带 → 高光 → 眼），画面才不变。
struct BakeBuf {
  int n;
  int16_t x0[FISH_SPANS_MAX];
  uint16_t w[FISH_SPANS_MAX];
  uint8_t c[FISH_SPANS_MAX];
};

static inline void bake_emit(BakeBuf *b, int x0, int x1, int c) {
  if (x0 < 0) x0 = 0;
  if (x1 > SCR_W - 1) x1 = SCR_W - 1;
  if (x0 > x1) return;
  // 同一色又和上一段接得上就并进去：脊线插值之后同一节的几个采样点会各出一段，
  // 不并的话段池会被这些碎片吃掉一大半。必须两头都够得着才并——只看起点的话，
  // 上一段在右边、这一段整个在左边就会被悄悄吞掉，鱼身掉一块色，鱼脊一弯就闪。
  if (b->n > 0 && b->c[b->n - 1] == c) {
    const int ps = b->x0[b->n - 1], pe = ps + b->w[b->n - 1] - 1;
    if (x0 <= pe + 1 && x1 >= ps - 1) {
      const int ns = x0 < ps ? x0 : ps;
      const int ne = x1 > pe ? x1 : pe;
      b->x0[b->n - 1] = (int16_t)ns;
      b->w[b->n - 1] = (uint16_t)(ne - ns + 1);
      return;
    }
  }
  if (b->n >= FISH_SPANS_MAX) {
    s_bake_drop++;  // 这一行的段数超了：丢掉的段在鱼身上就是一个洞
    return;
  }
  b->x0[b->n] = (int16_t)x0;
  b->w[b->n] = (uint16_t)(x1 - x0 + 1);
  b->c[b->n] = (uint8_t)c;
  b->n++;
}

static void bake_tri(BakeBuf *b, int y, const int16_t (*v)[2], const int32_t *dx, int c) {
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
  if (x0 <= x1) bake_emit(b, x0, x1, c);
}

int render_bake_fish(Snapshot *s, FishSnap *o) {
  const int rows = o->y1 - o->y0 + 1;
  o->rows = 0;
  if (rows < 1 || rows > FISH_ROWS) {
    s_fish_skip_rows++;  // 包围盒比 FISH_ROWS 还高：这条鱼这一帧整个不画
    return 0;
  }

  static BakeBuf bb;
  int total = s->fspan_n;  // 一帧里所有鱼共用段池，接着上一条鱼往后写
  for (int r = 0; r < rows; r++) {
    const int y = o->y0 + r;
    bb.n = 0;

    for (int k = 0; k < o->nfin; k++) bake_tri(&bb, y, o->fin[k], o->fin_dx[k], FP_FIN + k);

    int gx0, bx0, hx0, gx1, bx1, hx1;
    chain_bounds(y, o->sx, o->sy, o->sr, SPINE_N, o->glow, &bx0, &bx1, &hx0, &hx1, &gx0, &gx1);
    if (bx0 <= bx1) {
      if (o->glow && gx0 <= gx1) {
        bake_emit(&bb, gx0, bx0 - 1, FP_GLOW | 0x80);
        bake_emit(&bb, bx1 + 1, gx1, FP_GLOW | 0x80);
      }
      // 先把整条轮廓铺成描边色，再逐节填内部：相邻圆盘互相盖住对方的描边，
      // 只剩最外一圈是描边。逐节各画各的描边会把鱼画成一串圆环。
      bake_emit(&bb, bx0, bx1, FP_RIM);
      // 头→尾铺，每节只补还没被前面几节盖住的那一段。
      // 相邻圆盘重叠八成以上，整条铺一遍就是四倍的无效写入；裁掉之后画面完全一样。
      // 幽灵态不能隔行留空：扫描线钉在屏幕行上，鱼一动就是满身横纹，43Hz 下看着就是闪。
      int cov_l = 0, cov_r = -1;  // 已铺过的并集，空区间
      for (int i = 0; i < SPINE_N; i++) {
        const int cy = o->sy[i];
        const int r = o->sr[i];
        int dy = y - cy;
        if (dy < 0) dy = -dy;
        const int r2 = r - o->rim;
        if (r2 <= 0 || dy > r2) continue;
        const int h2 = HALF(r2, dy);
        const int x = o->sx[i];
        const int a = x - h2, b = x + h2;
        const int ci = FP_DISC + i;
        if (cov_r < cov_l) {
          bake_emit(&bb, a, b, ci);
          cov_l = a;
          cov_r = b;
          continue;
        }
        if (a < cov_l) bake_emit(&bb, a, b < cov_l - 1 ? b : cov_l - 1, ci);
        if (b > cov_r) bake_emit(&bb, a > cov_r + 1 ? a : cov_r + 1, b, ci);
        if (a < cov_l) cov_l = a;
        if (b > cov_r) cov_r = b;
      }
      if (hx0 <= hx1 && !o->ghost) bake_emit(&bb, hx0, hx1, FP_HI);
    }

    int dy = y - o->ey;
    if (dy < 0) dy = -dy;
    if (dy <= o->er) {
      const int h = HALF(o->er, dy);
      bake_emit(&bb, o->ex - h, o->ex + h, FP_EYE);
      const int r2 = o->er - 2;
      if (r2 > 0 && dy <= r2) {
        const int h2 = HALF(r2, dy);
        bake_emit(&bb, o->ex - h2 + 1, o->ex + h2 - 1, FP_PUPIL);
      }
    }

    o->row_off[r] = (uint16_t)total;
    if ((uint32_t)bb.n > s_bake_peak) s_bake_peak = (uint32_t)bb.n;
    if (total + bb.n > FISH_SPAN_POOL) {
      s_bin_ovf++;
      s_fish_skip_pool++;  // 段池放不下：这条鱼这一帧整个不画，下一帧池子空了再画
      return 0;
    }
    FishSpan *dst = &s->fspan[total];
    for (int i = 0; i < bb.n; i++) dst[i] = span_make(bb.x0[i], bb.w[i], bb.c[i]);
    total += bb.n;
  }
  o->row_off[rows] = (uint16_t)total;
  s->fspan_n = (uint16_t)total;
  o->rows = (uint16_t)rows;
  // 上下都有鱼身、中间某几行一段都没有：那就是鱼身上缺了一条横带
  int first = -1, last = -1;
  for (int r = 0; r < rows; r++)
    if (o->row_off[r + 1] > o->row_off[r]) {
      if (first < 0) first = r;
      last = r;
    }
  for (int r = first + 1; r < last; r++)
    if (o->row_off[r + 1] == o->row_off[r]) {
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
  if (total > s_fspan_peak) s_fspan_peak = total;
  return 1;
}

// 段已经裁好屏幕边界，这里不用再判越界
static inline void IRAM_ATTR fill_pre(uint16_t *row, int x0, int w, uint16_t c) {
  uint16_t *p = row + x0;
  if (x0 & 1) {
    *p++ = c;
    w--;
  }
  const uint32_t cc = ((uint32_t)c << 16) | c;
  uint32_t *q = (uint32_t *)p;
  const int k = w >> 1;
  for (int i = 0; i < k; i++) q[i] = cc;
  if (w & 1) p[w - 1] = c;
}

// ---------------- 各类图元的某一行 ----------------
static void IRAM_ATTR fish_row(uint16_t *row, int y, const FishSnap *f, const FishSpan *pool) {
  const int r = y - f->y0;
  if (r < 0 || r >= f->rows) return;
  const FishSpan *sp = pool + f->row_off[r];
  const int n = f->row_off[r + 1] - f->row_off[r];
  const uint16_t *pal = f->pal;
  for (int i = 0; i < n; i++) {
    const uint32_t v = sp[i];
    const int x0 = SPAN_X0(v);
    const int w = SPAN_W(v);
    const int ci = SPAN_C(v);
    const uint16_t c = pal[ci & 0x7F];
    if (ci & 0x80) add_span(row, x0, x0 + w - 1, c);
    else fill_pre(row, x0, w, c);
  }
}

// 水草：竖向一串圆盘，行内取并集当一片叶子，霓虹描边 + 背部亮线。
// 并集在主循环里算好存成表，ISR 只填色。
int render_bake_plant(Snapshot *s, PlantSnap *o) {
  const int rows = o->y1 - o->y0 + 1;
  o->rows = 0;
  if (rows < 1 || rows > PLANT_ROWS) return 0;

  int lo = 32767, hi = -32768;
  for (int i = 0; i < PLANT_SEG; i++) {
    if (o->sx[i] - o->sr[i] < lo) lo = o->sx[i] - o->sr[i];
    if (o->sx[i] + o->sr[i] > hi) hi = o->sx[i] + o->sr[i];
  }
  lo -= o->glow + 1;
  hi += o->glow + 1;
  if (hi - lo > 255) return 0;
  o->xbase = (int16_t)lo;

  for (int r = 0; r < rows; r++) {
    const int y = o->y0 + r;
    int b0 = 32767, b1 = -32768, h0 = 32767, h1 = -32768;
    for (int i = 0; i < PLANT_SEG; i++) {
      const int cy = o->sy[i];
      const int rad = o->sr[i];
      int dy = y - cy;
      if (dy < 0) dy = -dy;
      if (dy > rad) continue;
      const int x = o->sx[i];
      const int h = HALF(rad, dy);
      if (x - h < b0) b0 = x - h;
      if (x + h > b1) b1 = x + h;
      const int rh = (rad * 5) >> 4;
      int dyh = (y - cy) + ((rad * 3) >> 2);
      if (dyh < 0) dyh = -dyh;
      if (rh > 0 && dyh <= rh) {
        const int hh = HALF(rh, dyh);
        if (x - hh < h0) h0 = x - hh;
        if (x + hh > h1) h1 = x + hh;
      }
    }
    if (b0 > b1) {
      o->bx0[r] = 255;
      o->bx1[r] = 0;
    } else {
      o->bx0[r] = (uint8_t)(b0 - lo);
      o->bx1[r] = (uint8_t)(b1 - lo);
    }
    if (h0 > h1) {
      o->hx0[r] = 255;
      o->hx1[r] = 0;
    } else {
      o->hx0[r] = (uint8_t)(h0 - lo);
      o->hx1[r] = (uint8_t)(h1 - lo);
    }
  }
  o->rows = (uint8_t)rows;
  return 1;
}

static void IRAM_ATTR plant_row(uint16_t *row, int y, const PlantSnap *p) {
  const int r = y - p->y0;
  if (r < 0 || r >= p->rows) return;
  const int bx0 = p->xbase + p->bx0[r], bx1 = p->xbase + p->bx1[r];
  if (bx0 > bx1) return;
  if (p->glow) {
    add_span(row, bx0 - p->glow, bx0 - 1, p->cglow);
    add_span(row, bx1 + 1, bx1 + p->glow, p->cglow);
  }
  // 描边只占两端各一个像素：整条铺一遍再盖一遍内部要多一次 fill_span，
  // 而水草是沙底区域最贵的图元，这里能省一次就省一次。
  fill_span(row, bx0, bx1, p->cbody);
  put_px(row, bx0, p->crim);
  put_px(row, bx1, p->crim);
  int hx0 = p->xbase + p->hx0[r], hx1 = p->xbase + p->hx1[r];
  if (hx0 <= hx1) {
    if (hx0 < bx0) hx0 = bx0;
    if (hx1 > bx1) hx1 = bx1;
    fill_span(row, hx0, hx1, p->chi);
  }
}

static void IRAM_ATTR bubble_row(uint16_t *row, int y, const BubbleSnap *b) {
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

static void IRAM_ATTR food_row(uint16_t *row, int y, const FoodSnap *f) {
  int dy = y - f->y;
  if (dy < 0) dy = -dy;
  if (dy > f->r) return;
  const int h = HALF(f->r, dy);
  fill_span(row, f->x - h, f->x + h, f->c);
}

static void IRAM_ATTR part_row(uint16_t *row, int y, const PartSnap *p) {
  if (y < p->y || y > p->y + p->sz) return;
  add_span(row, p->x, p->x + p->sz, p->c);
}

// 半弦长已经在主循环里算好了：涟漪每行两次开方，一帧四个涟漪就是上千次。
static void IRAM_ATTR ripple_row(uint16_t *row, int y, const RippleSnap *r) {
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

static void IRAM_ATTR spark_row(uint16_t *row, int y, const SparkSnap *sp) {
  const int dy = y - sp->y;
  if (sp->kind == 1) {  // 心
    const int sc = sp->sz ? sp->sz : 1;
    if (dy < 0 || dy >= 6 * sc) return;  // 纵向同样按 sc 放大，不然大号心是扁的
    const uint8_t bits = HEART[dy / sc];
    int b = 0;
    while (b < 7) {
      if (!(bits & (0x40 >> b))) {
        b++;
        continue;
      }
      int b2 = b;
      while (b2 + 1 < 7 && (bits & (0x40 >> (b2 + 1)))) b2++;
      fill_span(row, sp->x + b * sc, sp->x + (b2 + 1) * sc - 1, sp->c);
      b = b2 + 1;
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
  if (fw > 0) fill_span(row, b->x, b->x + fw - 1, b->cfill);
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
static void IRAM_ATTR sand_row(uint16_t *row, int y, const Snapshot *s) {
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
// 光柱：每 16 行算一次亮度剖面和游程，同一块里的 16 行共用，只按行加水平偏移。
// 奇数行用高一档的亮度，两档交替相当于纵向抖动，光柱边缘不会出台阶。
static void IRAM_ATTR build_block(const Snapshot *s, int y) {
  // 回调可能从 16 行块的中间切开（DMA 追上来了）。参考量一律按块首行算：
  // 用回调给的 y 取水色，同一块就会随切法一帧亮一帧暗地闪。
  const int blk = y >> 4;
  const int y0 = blk << 4;
  uint8_t *lv = s_lvl;
  uint32_t *lv32 = (uint32_t *)lv;
  for (int i = 0; i < RUN_LEN / 4; i++) lv32[i] = 0;

  for (int i = 0; i < MAX_RAYS; i++) {
    const int peak = s->ray_lv[i];
    if (!peak) continue;
    const int cx = s->ray_cx[i] + ((y0 * s->ray_slant) >> 8) + RUN_MARGIN;
    int hw = s->ray_hw[i] + ((y0 * s->ray_grow) >> 8);
    if (hw < 6) hw = 6;
    for (int b = 0; b < RAY_BANDS; b++) {
      const int d0 = (hw * b) / RAY_BANDS;
      const int d1 = (hw * (b + 1)) / RAY_BANDS;
      const int l = (peak * (RAY_BANDS - b)) / (RAY_BANDS + 1);
      if (l <= 0) continue;
      int a0 = cx - d1 + 1, a1 = cx - d0;
      if (a0 < 0) a0 = 0;
      if (a1 > RUN_LEN - 1) a1 = RUN_LEN - 1;
      for (int x = a0; x <= a1; x++)
        if (l > lv[x]) lv[x] = (uint8_t)l;
      int b0 = cx + d0, b1 = cx + d1 - 1;
      if (b0 < 0) b0 = 0;
      if (b1 > RUN_LEN - 1) b1 = RUN_LEN - 1;
      for (int x = b0; x <= b1; x++)
        if (l > lv[x]) lv[x] = (uint8_t)l;
    }
  }

  // 游程按 2px 对齐：一半的扫描量，而且之后的整行拷贝永远落在 32 位边界上
  int n = 0, x = 0;
  while (x < RUN_LEN && n < MAX_RUNS) {
    const uint8_t v = lv[x];
    int x2 = x;
    while (x2 + 2 < RUN_LEN && lv[x2 + 2] == v) x2 += 2;
    s_run_lv[n] = v;
    s_run_x0[n] = (int16_t)(x - RUN_MARGIN);
    s_run_x1[n] = (int16_t)(x2 + 1 - RUN_MARGIN);
    n++;
    x = x2 + 2;
  }
  s_nruns = n;
  s_yref = y0;

  // 沙底的光斑参考行：底色是沙、光柱指数也用 >>6。只有跨 SAND_Y0、还没到整行沙的块需要
  if (y0 < s_sand_full_y && y0 + BB_LINES > SAND_Y0) {
    const int gain = s->gain_blk[blk];
    for (int i = 0; i < NLEVEL * 2; i++)
      s_stab[i] = add565(s->sandcol, s->raycol, (i * gain) >> 6);
    for (int i = 0; i < n; i++) {
      fill_span(s_sbg[0], s_run_x0[i], s_run_x1[i], s_stab[s_run_lv[i] * 2]);
      fill_span(s_sbg[1], s_run_x0[i], s_run_x1[i], s_stab[s_run_lv[i] * 2 + 1]);
    }
  }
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
  for (int i = 0; i < NLEVEL * 2; i++) s_tab[i] = add565(base, s->raycol, (i * gain) >> sh);
  for (int i = 0; i < s_nruns; i++) {
    fill_span(s_bg[0], s_run_x0[i], s_run_x1[i], s_tab[s_run_lv[i] * 2]);
    fill_span(s_bg[1], s_run_x0[i], s_run_x1[i], s_tab[s_run_lv[i] * 2 + 1]);
  }
}

// 把参考行按本行偏移拷进目标行。偏移被取整到偶数，所以永远是 32 位整字拷贝。
// 每行都要拷一遍，是 ISR 里最稳定的一项固定开销，所以手工展开 4 路。
static inline void IRAM_ATTR copy_bg(uint16_t *row, const uint16_t *ref, int sh) {
  if (sh < 0) sh = 0;
  const uint32_t *p = (const uint32_t *)ref;
  if (sh == 0) {
    uint32_t *d = (uint32_t *)row;
    for (int i = 0; i < SCR_W / 2; i += 4) {
      d[i] = p[i];
      d[i + 1] = p[i + 1];
      d[i + 2] = p[i + 2];
      d[i + 3] = p[i + 3];
    }
    return;
  }
  for (int x = 0; x < sh; x++) row[x] = ref[0];
  uint32_t *d = (uint32_t *)(row + sh);
  const int w = (SCR_W - sh) / 2;
  int i = 0;
  for (; i + 4 <= w; i += 4) {
    d[i] = p[i];
    d[i + 1] = p[i + 1];
    d[i + 2] = p[i + 2];
    d[i + 3] = p[i + 3];
  }
  for (; i < w; i++) d[i] = p[i];
}

static void IRAM_ATTR draw_line(uint16_t *row, int y, const Snapshot *s) {
  s_shift = (((y - s_yref) * s->ray_slant) >> 8) & ~1;

  if (y < (int)s->surf_min) {
    // 整行都在水面以上：直接铺空气色，省掉光柱和水体的铺底
    fill_span(row, 0, SCR_W - 1, s->aircol);
  } else {
    copy_bg(row, s_bg[y & 1], s_shift);
    if (y < (int)s->surf_max) surface_row(row, y, s);
  }

  const int n = s->bin_n[y >> 4];
  const uint16_t *bin = s->bin[y >> 4];
  for (int i = 0; i < n; i++) {
    const uint16_t e = bin[i];
    const int idx = e & 0xFF;
    const int type = e >> 8;
    if (!(s_dbg_mask & (1u << type))) continue;
    switch (type) {
      case P_RIPPLE: ripple_row(row, y, &s->ripple[idx]); break;
      case P_SAND: sand_row(row, y, s); break;
      case P_PLANT: plant_row(row, y, &s->plant[idx]); break;
      case P_PART: part_row(row, y, &s->part[idx]); break;
      case P_BUBBLE: bubble_row(row, y, &s->bubble[idx]); break;
      case P_FISH: fish_row(row, y, &s->fish[idx], s->fspan); break;
      case P_FOOD: food_row(row, y, &s->food[idx]); break;
      case P_SPARK: spark_row(row, y, &s->spark[idx]); break;
      case P_BAR: bar_row(row, y, &s->bar[idx]); break;
      case P_TEXT: text_row(row, y, &s->text[idx]); break;
      default: break;
    }
  }
}

// 不用 memcpy：libc 的实现不一定在 IRAM，写 NVS 关掉 flash cache 时会卡住 ISR
static inline void IRAM_ATTR copy_words(uint16_t *d, const uint16_t *s, size_t px) {
  uint32_t *d32 = (uint32_t *)d;
  const uint32_t *s32 = (const uint32_t *)s;
  for (size_t i = 0; i < px / 2; i++) d32[i] = s32[i];
}

// ---------------- 对外接口 ----------------
void IRAM_ATTR render_rows(uint16_t *dst, int y0, int rows) {
  const Snapshot *s = s_cur;
  if (s_hud_ok) {  // HUD 条带已经在主循环画好，整段拷过去
    if (y0 + rows <= HUD_CACHE_Y1) {
      if (s_hud_writing) s_hud_race++;
      copy_words(dst, s_hud_top + (size_t)y0 * SCR_W, (size_t)rows * SCR_W);
      return;
    }
    if (y0 >= HUD_CACHE_Y2) {
      if (s_hud_writing) s_hud_race++;
      copy_words(dst, s_hud_bot + (size_t)(y0 - HUD_CACHE_Y2) * SCR_W, (size_t)rows * SCR_W);
      return;
    }
  }
  int cur_blk = -1, cur_bg = -1;
  for (int r = 0; r < rows; r++) {
    const int y = y0 + r;
    const int blk = y >> 4;
    if (blk != cur_blk) {  // 回调给的行数不一定是整块，跨块要重建游程
      build_block(s, y);
      cur_blk = blk;
      cur_bg = -1;
    }
    const int m = bg_mode(y);
    if (m != cur_bg) {  // 同一块里跨了 HUD / 水体 / 沙底的分界
      build_block_bg(s, blk, m, y);
      cur_bg = m;
    }
    draw_line(dst + (size_t)r * SCR_W, y, s);
  }
}

// HUD 条带只画底色 + 进度条 + 文字，全部是只读输入，不碰光柱游程等 ISR 私有状态，
// 所以主循环可以随时重画，和 ISR 互不干扰。
static void hud_row(uint16_t *row, int y, const Snapshot *s) {
  fill_span(row, 0, SCR_W - 1, s->rowcol[y]);
  const uint16_t *bin = s->bin[y >> 4];
  const int n = s->bin_n[y >> 4];
  for (int i = 0; i < n; i++) {
    const uint16_t e = bin[i];
    const int idx = e & 0xFF;
    if ((e >> 8) == P_BAR) bar_row(row, y, &s->bar[idx]);
    else if ((e >> 8) == P_TEXT) text_row(row, y, &s->text[idx]);
  }
}

// 传进来的必须是主循环刚提交的那块快照：它已经填完，而且下一次 publish 之前没人会写它。
// 读 s_cur 就可能读到主循环正在填的快照——图元表还是空的，进度条和文字就都画不出来。
void render_hud_rebuild(const Snapshot *s) {
  if (!s_hud_top || !s_hud_bot) return;
  // 顶部三块和底部两块是 ISR 直接拷缓存的，重画要避开它们：等 ISR 扫过第 2 块再开始。
  // 光看「还没扫到第 38 块」不够：ISR 扫到第 37 块时开始重画，重画要 3~4ms，
  // 而 ISR 半毫秒就走到第 38 块了，缓存正好被 ISR 读走。得按实测的重画耗时往后留出几块。
  // 留的块数封个顶：s_hud_rebuild_max 是个只涨不降的峰值，万一它涨得离谱，
  // 不封顶的话窗口会被压没，HUD 就再也不重画了。
  int need = (int)(s_hud_rebuild_max / 537) + 2;  // 一块 537us，多留两块当余量
  if (need > 20) need = 20;
  const int32_t lo_px = 3 * BB_LINES * SCR_W;
  const int32_t hi_px = (38 - need) * BB_LINES * SCR_W;
  // 不在窗口里就这次不画。不能在这里 delay(1) 等：delay(1) 实际要睡 10~30ms，
  // 主循环一卡就是三十多毫秒，这一帧鱼就不更新了，看着就是一顿。窗口占了帧的七成，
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
uint32_t render_bake_drop() { return s_bake_drop; }
uint32_t render_bake_peak() { return s_bake_peak; }
uint32_t render_fish_hole() { return s_fish_hole; }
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
  const int mid = f->rows / 2;
  const int n = f->row_off[mid + 1] - f->row_off[mid];
  Serial.printf("\n  中间那行 y=%d 段数=%d:", f->y0 + mid, n);
  for (int i = 0; i < n; i++) {
    const uint32_t v = s->fspan[f->row_off[mid] + i];
    Serial.printf(" [%d+%d c%d]", SPAN_X0(v), SPAN_W(v), SPAN_C(v));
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
// 段池峰值占用，读完清零：用来判断 FISH_SPAN_POOL 够不够
uint32_t render_fspan_peak() {
  const uint32_t v = s_fspan_peak;
  s_fspan_peak = 0;
  return v;
}
uint32_t render_dbg_mask() { return s_dbg_mask; }
void render_set_dbg_mask(uint32_t m) { s_dbg_mask = m; }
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

  memset(&s_snap, 0, sizeof(s_snap));
  for (int i = 0; i < SCR_H; i++) {
    s_snap[0].rowcol[i] = 0x0841;
    s_snap[1].rowcol[i] = 0x0841;
  }
  s_active = 0;
  s_ready = 0;
  s_cur = &s_snap[0];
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
