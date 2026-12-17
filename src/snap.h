// 主循环 → ISR 的帧快照。
// 全部是整数：ISR 里不能碰浮点（ESP-IDF 不保存 ISR 的 FPU 上下文）。
// 双缓冲：主循环写非当前那份，写完把下标交给 ISR，ISR 在帧首切换。
#pragma once
#include <stdint.h>

#define SCR_W 480
#define SCR_H 640
#define BB_LINES 16
#define NBLOCKS (SCR_H / BB_LINES)

#define MAX_FISH 12
// 同时存活的鱼上限。存盘槽位有 12 个，但鱼全挤在同一块 16 行里时单块 ISR 会超 DMA 窗口，
// 画面就会撕成横条，所以孵化到这里就停。
#define MAX_ALIVE 8
#define SPINE_N 10
// 鱼身每行的几何在主循环里就算好，ISR 只按表填色：单块里挤进几条鱼时不再超 DMA 窗口。
// FISH_ROWS 要盖住体长上限 200px 的鱼竖着游时的包围盒（体长 + 尾鳍约 260 行）。
#define FISH_ROWS 320
#define FISH_SPANS_MAX 64
// 一帧里所有鱼共用的段池。实测最坏情况（8 条 150px 的鱼全都近竖直）约 7750 段，
// 9216 留约 16% 余量。池子再开大内部 RAM 就分不出 HUD 缓存。
#define FISH_SPAN_POOL 9216
// 调色板下标：0..SPINE_N-1 是各节颜色，后面是描边/高光/光晕/眼/鳍
enum {
  FP_DISC = 0,
  FP_RIM = SPINE_N,
  FP_HI,
  FP_GLOW,
  FP_EYE,
  FP_PUPIL,
  FP_FIN,
  FP_PAL = FP_FIN + 3
};
#define MAX_BUBBLE 36
#define MAX_FOOD 20
#define MAX_PLANT 10
#define PLANT_SEG 12
#define MAX_PART 48
#define MAX_RIPPLE 3
#define RIPPLE_RMAX 110                    // 涟漪半径上限：0.6s 长到 106
#define RIPPLE_ROWS (2 * (RIPPLE_RMAX + 2) + 1)
#define MAX_SPARK 24
#define MAX_TEXT 20
#define MAX_BAR 12
#define MAX_RAYS 5
#define NLEVEL 12
#define BIN_CAP 60
#define SURF_N (SCR_W / 2)
// 水面波纹最多覆盖的行数（晃动时波幅约 ±16px）和每行的色段数。
// 按实际波形穷举相位：最多 34 行、单行最多 27 段；留点余量取 38 / 32。
#define SURF_ROWS 38
#define SURF_RUNS 32

// 屏幕布局
#define TOP_HUD_H 54
#define BOT_HUD_Y 596
#define TANK_Y0 TOP_HUD_H
#define TANK_Y1 BOT_HUD_Y
#define SAND_Y0 524
#define SAND_ROWS (BOT_HUD_Y - SAND_Y0)
// HUD 条带里 ISR 直接拷缓存的两段：顶部三块（y 0..47）和底部两块（y 608..639）。
// 图元不能跨在它们的边界上，否则一半走缓存一半实时，会被劈成两半。
#define HUD_CACHE_Y1 (3 * BB_LINES)   // 顶部缓存的下一行（48）
#define HUD_CACHE_Y2 (38 * BB_LINES)  // 底部缓存的起始行（608）

// 分桶里的图元类型，插入顺序就是画家算法顺序
enum {
  P_RIPPLE = 0,
  P_SAND,
  P_PLANT,
  P_PART,
  P_BUBBLE,
  P_FISH,
  P_FOOD,
  P_SPARK,
  P_BAR,
  P_TEXT
};

struct FishSnap {
  int16_t sx[SPINE_N], sy[SPINE_N];  // 脊线点（头→尾），屏幕坐标
  uint8_t sr[SPINE_N];               // 各点半径
  uint8_t rim, glow, nfin, ghost;
  int16_t y0, y1;                    // 包围盒
  int16_t fin[3][3][2];              // 3 个鳍，每个三角形 3 个顶点
  int32_t fin_dx[3][3];              // 每条边的 dx/dy（16.16）
  int16_t ex, ey;
  uint8_t er;
  uint16_t rows;                     // 烘出来的行数；0 = 这一帧不画（段池放不下）
  uint16_t pal[FP_PAL];
  uint16_t row_off[FISH_ROWS + 1];   // 第 r 行的段在段池里的起点
};

// 一段已经裁好屏幕边界的同色像素，打包进 32 位：x0(9 位) | w(9 位) << 9 | c(8 位) << 18。
// 屏幕宽 480，x0 和 w 各 9 位就够；c 的最高位 = 加亮（光晕），其余是调色板下标。
// 池子要开两份（双缓冲），压进 4 字节能省一半内存。
typedef uint32_t FishSpan;
#define SPAN_X0(v) ((int)((v) & 0x1FF))
#define SPAN_W(v) ((int)(((v) >> 9) & 0x1FF))
#define SPAN_C(v) ((int)(((v) >> 18) & 0xFF))
static inline FishSpan span_make(int x0, int w, int c) {
  return (uint32_t)x0 | ((uint32_t)w << 9) | ((uint32_t)c << 18);
}

// 水草每行的轮廓/高光并集同样在主循环里算好：沙底十株水草挤在一块时这是最贵的一项。
// 最高的水草 118px，加上两端圆盘和光晕不到 160 行。
#define PLANT_ROWS 160

// 一行水草的上下界打包成一个 32 位字，ISR 一次读出来再拆，省得四个数组各算一遍地址
struct PlantRow {
  uint8_t bx0, bx1;  // 轮廓并集；bx0 > bx1 = 这行没有
  uint8_t hx0, hx1;  // 高光并集；hx0 > hx1 = 这行没有
};

struct PlantSnap {
  int16_t sx[PLANT_SEG], sy[PLANT_SEG];
  uint8_t sr[PLANT_SEG];
  PlantRow row[PLANT_ROWS];
  uint16_t crim, cbody, chi, cglow;
  int16_t y0, y1;
  int16_t xbase;                          // row[] 里的偏移都相对它
  uint8_t glow, rows;
};

struct BubbleSnap {
  int16_t x, y;
  uint8_t r;
  uint16_t c;
};

struct FoodSnap {
  int16_t x, y;
  uint8_t r;
  uint16_t c;
};

struct PartSnap {
  int16_t x, y;
  uint16_t c;
  uint8_t sz;
};

struct RippleSnap {
  int16_t x, y;
  int16_t r;
  uint8_t w;
  uint16_t c;
  int16_t y0;                 // 段表首行（= y - 外圆半径）
  uint8_t rows;               // = 2 * 外圆半径 + 1
  uint8_t ho[RIPPLE_ROWS];    // 外圆半弦长
  uint8_t hi[RIPPLE_ROWS];    // 内圆半弦长；0 = 这行没有内圆，画整段
};

struct SparkSnap {
  int16_t x, y;
  uint8_t kind;
  uint16_t c;
  uint8_t sz;
};

struct TextSnap {
  int16_t x, y;
  uint16_t col;
  uint8_t scale;
  uint8_t n;
  uint8_t g[20];  // 字形下标
};

struct BarSnap {
  int16_t x, y, w, h;
  uint16_t cfill, cback;
  uint8_t pct;
};

struct Snapshot {
  // ---- 背景 ----
  uint16_t rowcol[SCR_H];    // 每行水色（不含光柱）
  uint16_t surf[SURF_N];     // 水面高度（每 2px 一个）
  uint16_t surf_min;         // 水面最高点：整行低于它的都是空气，直接铺 aircol
  uint16_t surf_max;         // 水面最低点 +2，超过这行不用画水面
  uint16_t surfcol, aircol;
  // 水面每行的色段：ISR 原来每行要扫 240 个采样点，现在主循环算好存表
  uint8_t surf_n[SURF_ROWS];
  uint8_t surf_x0[SURF_ROWS][SURF_RUNS];  // 采样点下标，实际像素 = 下标 * 2
  uint8_t surf_x1[SURF_ROWS][SURF_RUNS];
  uint8_t surf_air[SURF_ROWS][SURF_RUNS];  // 1 = 空气，0 = 水面亮线
  uint16_t sandcol;
  int16_t ray_cx[MAX_RAYS];  // 光柱中心（水面处）
  int16_t ray_hw[MAX_RAYS];  // 水面处半宽
  uint8_t ray_lv[MAX_RAYS];  // 峰值亮度级，0 = 没有
  int16_t ray_slant;         // 每行水平偏移（8.8 定点）
  int16_t ray_grow;          // 每行半宽增长（8.8 定点）
  uint8_t gain_blk[NBLOCKS]; // 每块光柱增益 0..255
  uint16_t raycol;
  uint8_t scan;              // 扫描线压暗（0=关）

  // ---- 图元 ----
  uint8_t nfish, nbubble, nfood, nplant, npart, nripple, nspark, ntext, nbar;
  FishSnap fish[MAX_ALIVE];
  uint16_t fspan_n;                    // 段池已用段数，每帧从 0 开始
  FishSpan fspan[FISH_SPAN_POOL];
  PlantSnap plant[MAX_PLANT];
  BubbleSnap bubble[MAX_BUBBLE];
  FoodSnap food[MAX_FOOD];
  PartSnap part[MAX_PART];
  RippleSnap ripple[MAX_RIPPLE];
  SparkSnap spark[MAX_SPARK];
  TextSnap text[MAX_TEXT];
  BarSnap bar[MAX_BAR];

  // ---- 分桶：每个 16 行块一张图元表，避免每行扫全部图元 ----
  uint8_t bin_n[NBLOCKS];
  uint16_t bin[NBLOCKS][BIN_CAP];
};
