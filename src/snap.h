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
// 同时存活的鱼上限。存盘槽位有 12 个，但鱼全挤在同一片区域时单块 ISR 会顶穿 DMA 窗口，
// 画面就会撕成横条，所以孵化到这里就停。
#define MAX_ALIVE 5
#define SPINE_N 10
// 鱼身每行的几何在主循环里就算好，ISR 只按表填色：单块里挤进几条鱼时不再超 DMA 窗口。
// FISH_ROWS 要盖住体长上限 75px 的鱼竖着游时的包围盒（实测最坏约 100 行）。
#define FISH_ROWS 160
// 一帧里所有鱼共用的 32 位像素池（每个快照一份）。主循环直接把鱼身各行画成最终像素，
// 每行存：行头（光晕段 + 色块数）+ 若干不透明色块（段头 x0|w，后跟紧凑的 16 位像素对）。
// 5 条 75px 的鱼挤在底部时实测峰值约 5100 字，5632 留约 10% 余量（池子占两份快照，
// 再大 LCD 的 bounce buffer 就分不到内部 RAM 了，实测 6144 会让显示初始化失败）。
#define FISH_POOL_WORDS 5632
// 行头字：xg(0..8) | wl(9..12) | xs(13..21) | wr(22..25) | n_runs(26..29)
// 光晕左右两段（加亮，坐标已裁到屏内），wl/wr 为 0 表示没有；n_runs 是不透明色块数。
#define FROW_XG(h) ((int)((h) & 0x1FF))
#define FROW_WL(h) ((int)(((h) >> 9) & 15))
#define FROW_XS(h) ((int)(((h) >> 13) & 0x1FF))
#define FROW_WR(h) ((int)(((h) >> 22) & 15))
#define FROW_NR(h) ((int)(((h) >> 26) & 15))
// 色块头：x0(0..8) | w(9..17) | last(18)；后面紧跟 ceil(w/2) 个字的像素
#define FBLK_X0(h) ((int)((h) & 0x1FF))
#define FBLK_W(h) ((int)(((h) >> 9) & 0x1FF))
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
#define BIN_CAP 96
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
  uint16_t rows;                     // 烘出来的行数；0 = 这一帧不画（像素池放不下）
  uint16_t pal[FP_PAL];
  uint16_t row_off[FISH_ROWS + 1];   // 第 r 行的行头在像素池里的字下标
};

// 水草每行的轮廓/高光并集同样在主循环里算好：沙底十株水草挤在一块时这是最贵的一项。
// 最高的水草 118px，加上两端圆盘和光晕不到 160 行。
#define PLANT_ROWS 160

// 水草每行在主循环里裁好屏内坐标，拼成一个 32 位字，ISR 一次读出来直接填：
//   bx0(0..8) | bw(9..14) | hx0_rel(15..18) | hw(19..24) | lw(25..26) | rw(27..28)
//   | rl(29) | rr(30)
// bw = 0 这行没有；hw = 0 没高光，hx0_rel 是高光起点相对 bx0 的偏移；lw/rw 是左右光晕宽度；
// rl/rr = 原始左右端点在屏内、要描边（被屏幕边缘裁掉的那端不描边）。
// 实测上限：普通水草 bw 17 / hw 5 / rel 9，石头 bw 59 / hw 51 / rel 7，都装得下。
#define PROW_BX0(v) ((int)((v) & 0x1FF))
#define PROW_BW(v) ((int)(((v) >> 9) & 63))
#define PROW_HX0(v) ((int)(((v) >> 15) & 15))
#define PROW_HW(v) ((int)(((v) >> 19) & 63))
#define PROW_LW(v) ((int)(((v) >> 25) & 3))
#define PROW_RW(v) ((int)(((v) >> 27) & 3))
#define PROW_RL(v) ((int)(((v) >> 29) & 1))
#define PROW_RR(v) ((int)(((v) >> 30) & 1))

struct PlantSnap {
  uint32_t row[PLANT_ROWS];
  uint16_t crim, cbody, chi, cglow;
  int16_t y0, y1;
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
  // 设置面板整行不透明的行区间 [cover_y0, cover_y1)：ISR 这几行跳过底图和被盖住的图元，
  // 先铺满 cover_col，再画面板自己的条/字。0/0 = 没有覆盖。
  uint16_t cover_y0, cover_y1, cover_col;

  // ---- 图元 ----
  uint8_t nfish, nbubble, nfood, nplant, npart, nripple, nspark, ntext, nbar;
  FishSnap fish[MAX_ALIVE];
  uint16_t fpool_n;                    // 像素池已用字数，每帧从 0 开始
  uint32_t fpool[FISH_POOL_WORDS];
  PlantSnap plant[MAX_PLANT];
  BubbleSnap bubble[MAX_BUBBLE];
  FoodSnap food[MAX_FOOD];
  PartSnap part[MAX_PART];
  RippleSnap ripple[MAX_RIPPLE];
  SparkSnap spark[MAX_SPARK];
  TextSnap text[MAX_TEXT];
  BarSnap bar[MAX_BAR];

  // ---- 分桶：每个 16 行块一张图元表，避免每行扫全部图元 ----
  // 条目 = idx(0..7) | type(8..11) | 4 位行组掩码(12..15)：块内 16 行分成 4 组、每组 4 行，
  // 掩码位 1 = 图元在这 4 行里有内容。ISR 先看掩码，不相干的行直接跳过，不调用图元函数。
  uint8_t bin_n[NBLOCKS];
  uint16_t bin[NBLOCKS][BIN_CAP];
};
#define BIN_IDX(e) ((int)((e) & 0xFF))
#define BIN_TYPE(e) ((int)(((e) >> 8) & 15))
#define BIN_MASK(e) ((int)((e) >> 12))
