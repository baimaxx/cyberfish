#pragma once
#include <stdint.h>
#include "snap.h"

void render_init();
void render_alloc_bake();

// 主循环：每帧（ISR 帧计数变了之后）调用一次。
// 返回 nullptr：上一次 commit 还没被帧首切走，现在写缓冲会踩到正在等显示的 ready 块，本次跳过。
Snapshot *render_begin();
void render_commit();

// ISR
void render_frame_start();
// budget_cc > 0 时按本次回调剩余预算分级跳过装饰（0 = 不降级，调试用）
void render_rows(uint16_t *dst, int y0, int rows, uint32_t budget_cc);

// 主循环：把上下 HUD 条带重画进缓存（ISR 之后只 memcpy 这两段）。
// 传进来的必须是刚提交的那块快照，别传 s_cur。
void render_hud_rebuild(const Snapshot *s);
void render_alloc_hud();  // 分配 HUD 缓存（必须在 display_init 之后：先让 LCD 的 bounce buffer 拿到内存）

uint32_t render_frame_count();
int render_active_snapshot();      // 当前显示的是哪块快照（0/1），诊断用

// ISR 当前正在填的像素位置（HUD 重画挑 ISR 不在 HUD 行的窗口用）
extern volatile int32_t g_lcd_px;
uint32_t render_bin_overflow();
void render_bin_overflow_inc();   // 分桶满了：主循环调用，ISR 侧只累加计数
uint32_t render_fpool_peak();     // 像素池峰值占用（字），读完清零
uint32_t render_hud_race();      // ISR 在 HUD 重画期间拷过 HUD 缓存的次数
uint32_t render_hud_empty();     // HUD 重画时发现所在块的图元表是空的次数
uint32_t render_hud_rebuild_max();  // 一次 HUD 重画最长花了多久（微秒）
uint32_t render_fish_skip_rows();  // 鱼因为包围盒超过 FISH_ROWS 被跳过的次数
uint32_t render_fish_skip_pool();  // 鱼因为像素池放不下被跳过的次数
uint32_t render_bake_peak();       // 一条鱼一行里最多有多少个不透明色块
uint32_t render_fish_hole();       // 鱼身上下都有段、中间却空掉的行数
// 预算降级跳过的行/图元次数：[0]=P_SPARK [1]=P_RIPPLE [2]=外层光晕 [3]=P_PART/P_BUBBLE
void render_deg_counts(uint32_t *out);
void render_hole_print();         // 打印头几条空行的现场
void render_span_print(const Snapshot *s);  // 打印第一条鱼的半径/调色板/中间那行的色块
const Snapshot *render_cur_snapshot();   // 调试用：ISR 当前正在显示的那块快照

// 临时性能埋点：out[20] 各项耗时（周期数），reset=true 读完清零
void render_prof(uint32_t *out, bool reset);
// 调试：自检向量拷贝/填充工具
void render_selftest();

// 主循环：把一条鱼的几何和颜色烘成逐行的像素色块，写进快照的像素池。放不下返回 0。
int render_bake_fish(Snapshot *s, FishSnap *o);

// 主循环：把一株水草每行的轮廓/高光并集算好存进快照
int render_bake_plant(PlantSnap *o, const int16_t *sx, const int16_t *sy, const uint8_t *sr);

// 整数平方根：主循环烘涟漪的半弦长用
int render_isqrt(int v);
void render_dbg_print();

// 沙底地形（水草要长在沙面上）
float render_sand_top(int x);

// 文本：把 UTF-8 串解析成字形下标，缓存在调用方
int render_glyph_find(const char *utf8, int len);   // -1 = 没有这个字
int render_glyph_adv(int idx);
int render_text_width(const char *utf8, int scale);
