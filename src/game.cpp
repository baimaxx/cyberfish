// 鱼群仿真 + 玩法。全部是浮点，主循环里跑；每帧把结果压成 snap.h 里的整数快照交给 ISR。
#include "game.h"
#include "buzzer.h"
#include "display.h"
#include "glyphs.h"
#include "render.h"

#include <Arduino.h>
#include <Preferences.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xtensa/core-macros.h>

// 临时性能埋点：0=update_fish 1=update_world 2=update_stats 3=存档落盘 4=game_update 总计
// 5=game_build 里的 build_fish 6=build_plant 7=bake 调用本身 8=鱼几何 9=鱼配色
static uint32_t s_gprof[10];
void game_prof(uint32_t *out, bool reset) {
  for (int i = 0; i < 10; i++) {
    out[i] = s_gprof[i];
    if (reset) s_gprof[i] = 0;
  }
}
// 诊断：每帧实际烘焙量 0=鱼总行数 1=幽灵鱼数 2=带光晕鱼数 3=总段数
static uint32_t s_bk_stat[4];
void game_bake_stat(uint32_t *out, bool reset) {
  for (int i = 0; i < 4; i++) {
    out[i] = s_bk_stat[i];
    if (reset) s_bk_stat[i] = 0;
  }
}

// ---------------- 调色 ----------------
static inline constexpr uint16_t rgb565(int r, int g, int b) {
  return (uint16_t)((((r < 0 ? 0 : (r > 255 ? 255 : r)) & 0xF8) << 8) |
                    (((g < 0 ? 0 : (g > 255 ? 255 : g)) & 0xFC) << 3) |
                    ((b < 0 ? 0 : (b > 255 ? 255 : b)) >> 3));
}

static inline uint16_t lerp565(uint16_t a, uint16_t b, int t) {  // t: 0..256
  const int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31;
  const int br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
  return (uint16_t)((((ar + (((br - ar) * t) >> 8)) & 31) << 11) |
                    (((ag + (((bg - ag) * t) >> 8)) & 63) << 5) |
                    ((ab + (((bb - ab) * t) >> 8)) & 31));
}

static inline uint16_t dim565(uint16_t c, int k) {  // k: 0..256
  return (uint16_t)(((((c >> 11) & 31) * k >> 8) << 11) | ((((c >> 5) & 63) * k >> 8) << 5) |
                    (((c & 31) * k >> 8)));
}

static uint16_t hsv565(float h, float s, float v) {
  h = fmodf(h, 360.0f);
  if (h < 0) h += 360.0f;
  const float c = v * s;
  const float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
  const float m = v - c;
  float r, g, b;
  if (h < 60) { r = c; g = x; b = 0; }
  else if (h < 120) { r = x; g = c; b = 0; }
  else if (h < 180) { r = 0; g = c; b = x; }
  else if (h < 240) { r = 0; g = x; b = c; }
  else if (h < 300) { r = x; g = 0; b = c; }
  else { r = c; g = 0; b = x; }
  return rgb565((int)((r + m) * 255.0f), (int)((g + m) * 255.0f), (int)((b + m) * 255.0f));
}

static inline float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline float rnd(float a, float b) {
  return a + (b - a) * (float)(esp_random() & 0xFFFFFF) / 16777216.0f;
}

static const uint16_t COL_WHITE = rgb565(255, 255, 255);
static const uint16_t COL_LABEL = rgb565(190, 205, 230);
static const uint16_t COL_DIM = rgb565(110, 128, 160);
static const uint16_t COL_GOLD = rgb565(255, 208, 96);
static const uint16_t COL_MSG = rgb565(232, 246, 255);
static const uint16_t COL_BARBACK = rgb565(22, 30, 46);
static const uint16_t COL_HUNGER = rgb565(255, 138, 72);
static const uint16_t COL_WATER = rgb565(72, 200, 255);
static const uint16_t COL_BTN = rgb565(18, 28, 44);
static const uint16_t COL_BTN_HI = rgb565(44, 96, 138);
static const uint16_t COL_PANEL = rgb565(10, 16, 28);
static const uint16_t COL_HEART = rgb565(255, 96, 140);
static const uint16_t COL_SPARK = rgb565(255, 240, 180);
static const uint16_t COL_GLOW = rgb565(130, 225, 255);  // 鱼身内层亮光：偏青白的亮色
static const uint16_t COL_GLOW_OUT = rgb565(44, 104, 144);  // 外层淡光：偏低饱和的青蓝，和外层拉开层次
static const uint16_t MURK = rgb565(96, 88, 44);

struct Pal {
  uint16_t wtop, wbot, ray, surf, air, sand, hud;
};

static const Pal PAL_DAY = {rgb565(14, 96, 138),  rgb565(2, 12, 38),  rgb565(95, 190, 225),
                            rgb565(190, 240, 255), rgb565(8, 12, 22),  rgb565(48, 44, 66),
                            rgb565(6, 10, 18)};
static const Pal PAL_NIGHT = {rgb565(5, 26, 68),   rgb565(1, 4, 18),   rgb565(40, 88, 170),
                              rgb565(130, 190, 255), rgb565(2, 2, 8),   rgb565(16, 16, 30),
                              rgb565(2, 3, 10)};
static const Pal PAL_NEON = {rgb565(44, 16, 98),   rgb565(8, 2, 28),   rgb565(190, 60, 170),
                             rgb565(255, 190, 255), rgb565(5, 2, 12),   rgb565(32, 14, 48),
                             rgb565(6, 2, 14)};

static Pal pal_blend(const Pal &a, const Pal &b, int t) {
  Pal p;
  p.wtop = lerp565(a.wtop, b.wtop, t);
  p.wbot = lerp565(a.wbot, b.wbot, t);
  p.ray = lerp565(a.ray, b.ray, t);
  p.surf = lerp565(a.surf, b.surf, t);
  p.air = lerp565(a.air, b.air, t);
  p.sand = lerp565(a.sand, b.sand, t);
  p.hud = lerp565(a.hud, b.hud, t);
  return p;
}

// 调色板过渡用浮点状态。整数插值做不到「每帧挪一点点」：1ms 的帧间隔下指数平滑的系数
// 会截断成 0 或 1，而色差最多 63，t=1 时 (63*1)>>8 还是 0，调色板就整个冻住，
// 灯光切换看起来只有右上角的文字在变。
#define PAL_N 7  // 顺序同 Pal：wtop wbot ray surf air sand hud
static float s_palf[PAL_N][3];

static void pal_unpack(uint16_t c, float *o) {
  o[0] = (float)((c >> 11) & 31);
  o[1] = (float)((c >> 5) & 63);
  o[2] = (float)(c & 31);
}

static uint16_t pal_pack(const float *v) {
  int r = (int)(v[0] + 0.5f), g = (int)(v[1] + 0.5f), b = (int)(v[2] + 0.5f);
  if (r > 31) r = 31;
  if (g > 63) g = 63;
  if (b > 31) b = 31;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static void pal_snap(Pal *p, const Pal &src) {
  const uint16_t v[PAL_N] = {src.wtop, src.wbot, src.ray, src.surf, src.air, src.sand, src.hud};
  for (int i = 0; i < PAL_N; i++) pal_unpack(v[i], s_palf[i]);
  *p = src;
}

static void pal_ease(Pal *p, const Pal &target, float k) {
  const uint16_t v[PAL_N] = {target.wtop, target.wbot, target.ray,
                             target.surf, target.air, target.sand, target.hud};
  uint16_t o[PAL_N];
  for (int i = 0; i < PAL_N; i++) {
    float t[3];
    pal_unpack(v[i], t);
    for (int j = 0; j < 3; j++) s_palf[i][j] += (t[j] - s_palf[i][j]) * k;
    o[i] = pal_pack(s_palf[i]);
  }
  p->wtop = o[0];
  p->wbot = o[1];
  p->ray = o[2];
  p->surf = o[3];
  p->air = o[4];
  p->sand = o[5];
  p->hud = o[6];
}

// ---------------- 状态 ----------------
#define WATER_FULL 56.0f
#define WATER_EMPTY 596.0f

struct Fish {
  uint8_t alive, ghost, kind;
  float x, y, vx, vy, heading, phase, len, growth;
  float scale;  // 个体体型系数：每条鱼长大后的个头不一样
  float tx, ty, t_next;
  float hunger, happy, age, ghost_t, flash, scare;
  float depth;
  int food;
  int8_t side, side_naive;  // 背侧取哪个垂线（±1）；side_naive 只给诊断用
  uint8_t state, target;    // FishState / FishTarget
  uint8_t defend;           // 领地防御中（冲向闯入者）
  float state_t;            // 进入当前状态多久
  float show_t;             // 表演剩余时间（>0 = 表演态）
  float rest_t;             // 休憩/深睡剩余时间（>0 = 深睡态）
  float home_x, home_y;     // 性格点坐标
  float show_x, show_y;     // 表演锚点（开始表演时鱼的位置）
  float show_fx_t;          // 下次冒爱心的倒计时
  float show_wait;          // 距下次表演的倒计时
  float coin_t;             // 距下次吐金币的倒计时
};

enum FishHome : uint8_t { HOME_RANDOM = 0, HOME_PLANT, HOME_SAND, HOME_CENTER };
enum FishState : uint8_t { FSTATE_IDLE = 0, FSTATE_SLEEP, FSTATE_SCARED, FSTATE_SHOW };
enum FishTarget : uint8_t {
  FTARGET_NONE = 0,
  FTARGET_FOOD,
  FTARGET_FINGER,
  FTARGET_HOME,
  FTARGET_RANDOM,
  FTARGET_SCHOOL,     // 跟着同类鱼群
  FTARGET_TERRITORY   // 绕领地巡圈 / 驱赶闯入者
};

// 行为参数：速度、性格点和群体/领地倾向都从这张表读
struct FishBehav {
  float cruise;     // 巡游速度倍率
  float chase;      // 追食/追手指速度倍率
  float rest_bias;  // 空闲时去性格点的概率 0..1
  uint8_t home;     // 性格点类型 FishHome
  float school;     // 群游倾向（同种鱼聚群）
  float territory;  // 领地意识（>=0.5 绕性格点巡圈并驱赶闯入者）
  float show;       // 表演倾向
  float sleep;      // 休憩/深睡倾向
};

// 鱼的品种。颜色照着真鱼配：体色头→尾渐变，band 是条纹/斑块色，band_mask 的第 k 位
// 表示第 k 节脊盘用 band 色（0 = 没有条纹）。鳍按 尾鳍/背鳍/腹鳍 排。
struct FishKind {
  const char *name;
  uint16_t body0, body1, band, rim, hi;
  uint16_t fin[3];
  FishBehav bh;
};
static const FishKind FISH_KINDS[] = {
    // 小丑鱼：橙身三道白环；贴水草
    {"小丑鱼", rgb565(255, 118, 26), rgb565(240, 92, 16), rgb565(250, 250, 244),
     rgb565(60, 26, 10), rgb565(255, 190, 130),
     {rgb565(250, 110, 20), rgb565(255, 130, 40), rgb565(245, 105, 25)},
     {0.95f, 1.00f, 0.80f, HOME_PLANT, 0.20f, 0.15f, 0.50f, 1.0f}},
    // 黄金吊：通体明黄
    {"黄金吊", rgb565(252, 214, 32), rgb565(236, 186, 18), 0,
     rgb565(150, 110, 8), rgb565(255, 246, 170),
     {rgb565(248, 205, 28), rgb565(250, 210, 34), rgb565(240, 195, 24)},
     {1.05f, 1.05f, 0.30f, HOME_CENTER, 0.30f, 0.20f, 0.45f, 0.9f}},
    // 蓝吊：宝蓝身、黑纹、黄尾
    {"蓝吊", rgb565(28, 84, 214), rgb565(18, 58, 176), rgb565(14, 16, 30),
     rgb565(10, 20, 60), rgb565(110, 170, 255),
     {rgb565(250, 212, 44), rgb565(24, 70, 196), rgb565(24, 70, 196)},
     {1.05f, 1.05f, 0.30f, HOME_CENTER, 0.40f, 0.20f, 0.40f, 0.9f}},
    // 锦鲤：白底红斑；喜在底层游
    {"锦鲤", rgb565(244, 242, 236), rgb565(236, 232, 224), rgb565(222, 58, 34),
     rgb565(120, 120, 120), rgb565(255, 255, 255),
     {rgb565(226, 70, 44), rgb565(244, 240, 234), rgb565(244, 240, 234)},
     {0.95f, 1.00f, 0.35f, HOME_SAND, 0.15f, 0.25f, 0.35f, 1.2f}},
    // 霓虹灯鱼：前半身霓虹蓝、后半身红；群游
    {"霓虹灯鱼", rgb565(64, 206, 255), rgb565(214, 44, 44), 0,
     rgb565(12, 40, 70), rgb565(190, 246, 255),
     {rgb565(224, 52, 52), rgb565(72, 196, 248), rgb565(206, 214, 224)},
     {1.15f, 1.10f, 0.20f, HOME_CENTER, 0.90f, 0.05f, 0.30f, 0.8f}},
    // 孔雀鱼：灰橄榄身、橙红大尾
    {"孔雀鱼", rgb565(168, 176, 168), rgb565(132, 148, 170), rgb565(60, 70, 84),
     rgb565(70, 78, 88), rgb565(226, 232, 236),
     {rgb565(255, 86, 52), rgb565(255, 150, 64), rgb565(214, 220, 228)},
     {1.00f, 1.00f, 0.45f, HOME_PLANT, 0.35f, 0.10f, 0.50f, 1.0f}},
    // 斗鱼：深红身、蓝紫鳍；圈地盘
    {"斗鱼", rgb565(206, 24, 48), rgb565(160, 12, 66), 0,
     rgb565(70, 6, 20), rgb565(255, 128, 150),
     {rgb565(62, 64, 224), rgb565(196, 30, 70), rgb565(86, 44, 206)},
     {0.85f, 0.95f, 0.30f, HOME_CENTER, 0.10f, 0.90f, 0.70f, 0.9f}},
    // 神仙鱼：银身黑横纹
    {"神仙鱼", rgb565(226, 230, 236), rgb565(204, 210, 220), rgb565(22, 24, 30),
     rgb565(90, 96, 106), rgb565(255, 255, 255),
     {rgb565(190, 196, 206), rgb565(40, 44, 54), rgb565(206, 212, 220)},
     {0.90f, 0.95f, 0.40f, HOME_PLANT, 0.25f, 0.35f, 0.45f, 1.1f}},
};
#define FISH_KIND_N ((int)(sizeof(FISH_KINDS) / sizeof(FISH_KINDS[0])))
// ---- 数值平衡表：喂食 / 成长 / 饥饿 / 心情 / 金币 / 作息 ----
// 饥饿与水质
static const float HUNGER_DECAY = 0.008f;         // 吃饱到饿约 3.5 小时
static const float WATER_DECAY = 0.003f;          // 满水到空约 9 小时
// 心情
static const float HAPPY_HI = 75.0f;              // 高心情阈值
static const float HAPPY_LO = 30.0f;              // 低心情阈值
static const float HAPPY_DECAY = 0.02f;           // 每秒自然回落
static const float HAPPY_SHOW_WAIT_MIN = 16.0f;   // 两次表演间隔（秒，再按品种 show 倾向缩放）
static const float HAPPY_SHOW_WAIT_MAX = 34.0f;
static const float HAPPY_SHOW_TIME = 3.2f;        // 单次表演基础时长
static const float HAPPY_COIN_WAIT_MIN = 16.0f;   // 高心情吐金币周期（秒）
static const float HAPPY_COIN_WAIT_MAX = 28.0f;
static const float HAPPY_GROW_MUL = 1.25f;        // 高心情成长倍率
static const float HAPPY_LO_SPEED = 0.55f;        // 低心情巡游速度倍率
// 喂食：短按 1 颗；按住原地每 0.25 秒 1 颗；滑动每 24px 落 1 颗
static const float FEED_HOLD_SECS = 0.25f;
static const float FEED_STEP_PX = 24.0f;
static const float FOOD_HUNGER = 30.0f;           // 每颗鱼食：饥饿 +
static const float FOOD_HAPPY = 12.0f;            // 每颗鱼食：心情 +
static const float FOOD_GROWTH = 0.10f;           // 每颗鱼食：成长 +（原 3 颗/点按 ×0.05=0.15）
static const int FOOD_COIN = 1;                   // 每颗鱼食：金币 +
// 金币：每 12 秒每条健康鱼 +1；高心情另按 HAPPY_COIN_WAIT 吐金币
static const float COIN_TICK_SECS = 12.0f;
static const float COIN_HUNGER_MIN = 35.0f;
static const float COIN_WATER_MIN = 35.0f;
// 音符时长（毫秒）
static const int WATER_NOTE_MS = 140;
static const int EAT_NOTE_MS = 110;
static const int FISH_NOTE_MS = 220;              // 点鱼音符更清晰
// 休憩 / 警报
static const float REST_IDLE_SECS = 180.0f;       // 无人打扰这么久后进入休憩（深睡）
static const float REST_HUNGER_MUL = 0.15f;       // 休憩时饥饿衰减倍率
static const float REST_HOLD_SECS = 86400.0f;     // 休憩保持到被触摸/喂食唤醒
static const int REST_DIM = 205;                  // 休憩时发色压暗倍率（0..256）
static const float ALERT_CHECK_SECS = 1.0f;
static const float ALERT_WATER_LEVEL = 30.0f;
static const float ALERT_HUNGRY_LEVEL = 25.0f;
enum AlertState : uint8_t { ALERT_OK = 0, ALERT_HUNGRY, ALERT_WATER, ALERT_GHOST };
// 旋律彩蛋 / 五声合奏
static const int MELODY_COIN = 25;            // 首次发现一条旋律奖励
static const int ENSEMBLE_COIN = 100;         // 五条鱼音高凑齐一组奖励
static const float MELODY_HOLD_SECS = 1.6f;   // 彩蛋曲播放期间不让吃食单音打断
static const float MELODY_GAP_SECS = 10.0f;   // 两音间隔太久不算同一段音序
// 金币开销 / 图鉴收集
static const int WATER_COST = 10;             // 换水
static const int REVIVE_COST = 15;            // 复活幽灵鱼
static const int HATCH_COST = 50;             // 随机孵化
static const int CODEX_BUY_COST = 80;         // 解锁后指定鱼种
static const int HATCH_DUP_COIN = 20;         // 重复孵化折成金币
static const int CODEX_ALL_COIN = 200;        // 8 种集齐彩蛋奖励
static const int CODEX_KINDS = 8;             // 图鉴鱼种数（与 FISH_KIND_N 一致）
static const uint32_t CODEX_ALL_MASK = (1u << CODEX_KINDS) - 1u;
static const int CODEX_ALL_BIT = 8;           // codex_mask bit8 = 集齐彩蛋已触发
// 各品种的条纹位置（脊盘下标 0..9）
static const uint16_t FISH_BAND_MASK[FISH_KIND_N] = {
    0x124,  // 小丑鱼：2、5、8 三道白环
    0x000,  // 黄金吊：无
    0x0F8,  // 蓝吊：2–6 一道黑纹
    0x198,  // 锦鲤：1、2 和 6、7 两块红斑
    0x000,  // 霓虹灯鱼：无
    0x048,  // 孔雀鱼：3、6 两道暗纹
    0x000,  // 斗鱼：无
    0x128,  // 神仙鱼：2、4、7 三道黑纹
};

struct Plant {
  float x, h, ph, hue;
  uint8_t kind;  // 0 海草 1 石头 2 珊瑚
};

struct Bubble {
  uint8_t alive;
  float x, y, vy, ph;
  uint8_t r;
};

struct Food {
  uint8_t alive;
  float x, y, vy, ph, rest;
};

struct Part {
  float x, y, vx, vy, ph;
};

struct Ripple {
  uint8_t alive;
  float x, y, r, life;
};

struct Spark {
  uint8_t alive, kind, sz;
  float x, y, vy, life;
  uint16_t c;
};

static Fish s_fish[MAX_FISH];
static Plant s_plant[MAX_PLANT];
static Bubble s_bub[MAX_BUBBLE];
static Food s_food[MAX_FOOD];
static Part s_part[MAX_PART];
static Ripple s_rip[MAX_RIPPLE];
static Spark s_spk[MAX_SPARK];

static float s_time = 0, s_boot = 0;
// 三角函数用的时间角，每圈折回 2π：s_time 无限增长时 sinf 会走慢速大参数规约路径，
// 跑上几分钟后每帧几十次 sinf 越来越慢；折回后角度和原来只差 2π 的整数倍。
static float s_ang = 0;
static float s_water_y = WATER_EMPTY;
static float s_wave = 1.0f;
static float s_ray_gain = 0;
static float s_murk = 0;
static float s_water = 100;
static float s_tod = 0.2f;
static int s_coins = 30;
static int s_light = 0;  // 0 自动 1 白天 2 夜晚 3 霓虹
static Pal s_pal = PAL_DAY;
static bool s_live = false;
static bool s_hud = false;
static bool s_finger = false;
static int s_finger_x = 0, s_finger_y = 0;
static float s_finger_t = 0;
static bool s_feed_gesture = false;  // 本次触摸从水面开始，才允许按住/滑动撒食
static float s_feed_x = 0, s_feed_y = 0;
static float s_feed_next_t = 0;      // 按住原地时下一颗的 s_time
static int s_note_seg = -1;          // 滑奏当前所在 x 音段（0..9）
static float s_coin_t = 0, s_alert_t = 1.0f, s_save_t = 0;
static float s_idle_t = 0;       // 距上次触摸/晃动的秒数，用于进入休憩态
static uint8_t s_alert_state = ALERT_OK;
static uint32_t s_alert_cnt = 0;  // 诊断：警报（状态切换）累计响过几次
static float s_emit_t[3] = {0.2f, 0.5f, 0.9f};
static float s_btn_flash[4];
static float s_night_prev = 0;
static char s_msg[48];
static float s_msg_t = 0;
static uint32_t s_fish_band_missing = 0;  // 有鱼的绘制格没进某个 16 行块的分桶表
static uint32_t s_happy_coin = 0;         // 诊断：高心情吐出的金币累计
static uint32_t s_side_flip = 0;          // 诊断：背侧朝向按老规则这一帧翻了的次数
static uint32_t s_hud_straddle = 0;       // 诊断：跨在 HUD 缓存边界上的图元数
static uint32_t s_melody_mask = 0;        // 已发现旋律位图：bit0..3 旋律，bit31 五声合奏
static uint32_t s_fish_in_hud = 0;        // 鱼身伸进了 ISR 直接拷 HUD 缓存的那几行
static int s_stage = 0;

static const char *BTN_LABEL[4] = {"换水", "灯光", "孵化", "设置"};
static const int BTN_COST[4] = {WATER_COST, 0, HATCH_COST, 0};
static const char *LIGHT_LABEL[4] = {"自动", "白天", "夜晚", "霓虹"};

// 定点正弦表（Q7，一圈 64 格）：水面波形每帧要算 480 次，查表比 sinf 便宜一个数量级
static int8_t s_sin64[64];
static uint32_t s_rowcol_sig = 0;

static inline int isin64(int a) { return s_sin64[a & 63]; }

static const float EMIT_X[3] = {58.0f, 300.0f, 438.0f};

// 脊线各点半径占体长的比例：头小、腹部最粗、尾柄收细。
// 相邻两节的圆心距离不只是脊盘间距（0.84/9 ≈ 0.0933 倍体长），还要叠上摆尾造成的
// 横向错位：第 8、9 节在满速时最远约 0.1077 倍体长（横向差最大约 0.0538 倍）。
// 半径和必须大于这个最远距离，再留出取整余量，否则鱼快游摆尾时一行会从两节之间
// 漏过去，鱼身上就缺一条横带。尾段 0.058 + 0.052 = 0.110，全朝向都接得上。
static const float RADIUS[SPINE_N] = {0.070f, 0.110f, 0.140f, 0.150f, 0.142f,
                                      0.122f, 0.098f, 0.074f, 0.058f, 0.052f};

static const float RAY_X[MAX_RAYS] = {70, 175, 265, 355, 430};
static const float RAY_W[MAX_RAYS] = {26, 18, 34, 22, 16};
static const float RAY_LV[MAX_RAYS] = {10, 7, 11, 8, 6};
static const float RAY_SLANT = 0.18f;
static const float RAY_GROW = 0.10f;

static Preferences s_prefs;

// 覆盖面板：设置（亮度/声音/图鉴入口）和图鉴（8 种鱼卡片）。面板整行不透明盖住底层，
// 顶栏和底栏按钮仍露在外面。点面板外面或再按一次「设置」收起。
enum UiPanel : uint8_t { PANEL_NONE = 0, PANEL_SETTINGS, PANEL_CODEX };
#define SET_Y0 360        // 设置面板顶边（三行，每行 76）
#define SET_ROW2 436      // 第二行（声音）顶边
#define SET_ROW3 512      // 第三行（图鉴入口）顶边
#define SET_TXT_DY 10     // 每行文字从行顶下移这么多：字放大 2 倍后高 52，行高 76，正好居中
#define SET_SL_X0 120     // 亮度滑块左右端
#define SET_SL_X1 396
#define SET_SL_H 28
#define SET_SW_W 180      // 声音开关宽
#define SET_SW_H 40
#define CODEX_Y0 48       // 图鉴面板顶边（顶栏缓存条带以下）
#define CODEX_TITLE_Y 54
#define CODEX_CARD_X0 10
#define CODEX_CARD_Y0 110
#define CODEX_CARD_W 224
#define CODEX_CARD_H 114
#define CODEX_CARD_DX 232
#define CODEX_CARD_DY 120
#define CARD_Y0 220       // 首次发现鱼种名字卡的覆盖行区间
#define CARD_Y1 400
#define BRIGHT_MIN 10
#define BRIGHT_MAX 100
static uint8_t s_bright = 80;
static bool s_mute = true;  // 默认静音，和出厂时一致
static uint8_t s_panel = PANEL_NONE;
static bool s_drag = false;  // 正在拖亮度滑块
static uint32_t s_codex_mask = 0;  // 已发现鱼种 bit0..7，bit8 = 集齐彩蛋已触发
static float s_card_t = 0;         // 首次发现名字卡剩余显示时间
static uint8_t s_card_kind = 0;
static int codex_count_bits() {
  int n = 0;
  for (int k = 0; k < CODEX_KINDS; k++)
    if (s_codex_mask & (1u << k)) n++;
  return n;
}
struct UiSave {
  uint8_t bright, mute;
};
// 亮度和静音不能单独写 NVS：NVS 一次写 4~5ms，超过帧末那 2.7ms 空档，
// 屏幕中断被推迟就是一道横线。所以这两项跟存档一起走裸 flash（分块写，每块等帧末空档）。
// Save.light 这个 int32 原来只存灯光档位（0..3），现在把这两项也塞进去，存档布局不变。
static int32_t ui_pack() { return (int32_t)s_light | ((int32_t)s_bright << 8) | ((int32_t)(s_mute ? 1 : 0) << 16); }
static bool ui_unpack(int32_t v) {
  const int l = v & 0xFF, b = (v >> 8) & 0xFF;
  if (l < 0 || l > 3 || b < BRIGHT_MIN || b > BRIGHT_MAX) return false;  // 老存档：只有灯光档位
  s_light = l;
  s_bright = (uint8_t)b;
  s_mute = ((v >> 16) & 1) != 0;
  return true;
}
static void save_ui() { game_save_request(); }
static void load_ui() {
  UiSave u;
  if (s_prefs.getBytes("ui", &u, sizeof(u)) != (int)sizeof(u)) return;
  if (u.bright >= BRIGHT_MIN && u.bright <= BRIGHT_MAX) s_bright = u.bright;
  s_mute = u.mute != 0;
}
static void bright_from_x(int x) {
  int v = BRIGHT_MIN + (x - SET_SL_X0) * (BRIGHT_MAX - BRIGHT_MIN) / (SET_SL_X1 - SET_SL_X0);
  if (v < BRIGHT_MIN) v = BRIGHT_MIN;
  if (v > BRIGHT_MAX) v = BRIGHT_MAX;
  v = (v + 2) / 5 * 5;  // 取整到 5%
  if ((uint8_t)v != s_bright) {
    s_bright = (uint8_t)v;
    display_set_backlight(s_bright);
  }
}

// ---------------- 文本缓存 ----------------
struct Cached {
  char key[48];
  int w;
  TextSnap t;
};
static Cached s_txt[MAX_TEXT];

// 个体体型系数：成长值喂着喂着就都收敛到 1，不加这一项长大后每条鱼一样大。
// 存在 FishSave 的 pad 字节里；老存档那一位是 0，按槽位补出个体差异，存一次就写实了。
#define FISH_SCALE_MIN 0.55f
#define FISH_SCALE_SPAN 0.60f
static float fish_scale_of(uint8_t pad, int i) {
  if (pad) return FISH_SCALE_MIN + (pad / 255.0f) * FISH_SCALE_SPAN;
  return FISH_SCALE_MIN + FISH_SCALE_SPAN * (0.12f + 0.88f * (float)((i * 37) % 8) / 7.0f);
}
static uint8_t fish_scale_pad(float s) {
  return (uint8_t)(clampf((s - FISH_SCALE_MIN) / FISH_SCALE_SPAN, 0.02f, 1.0f) * 255.0f + 0.5f);
}
// 体长上限：喂到这么大就不再长了。缸宽 480，75px 已经是缸里的大鱼。
#define FISH_LEN_MAX 75.0f
static inline float fish_len(float growth, float scale) { return (12.0f + growth * 29.0f) * scale; }
static inline float fish_growth_max(float scale) { return (FISH_LEN_MAX / scale - 12.0f) / 29.0f; }

static void say(const char *m, float secs) {
  strncpy(s_msg, m, sizeof(s_msg) - 1);
  s_msg[sizeof(s_msg) - 1] = 0;
  s_msg_t = secs;
}

// ---------------- 存档 ----------------
// FishSave 字段布局固定，老存档迁移要用；hue1/hue2 是旧版的随机色相，现在按品种配色，
// 留着占位；kind 存品种号；pad 存体型系数。
struct FishSave {
  float hue1, hue2, growth, hunger, happy, depth;
  uint8_t alive, ghost, kind, pad;
};
#define SAVE_MAGIC 0x43594653u
#define SAVE_VER 4
struct SaveHdr {
  uint32_t magic;
  uint16_t ver;
  uint16_t bytes;  // 整条记录长度（含头）
  uint32_t seq;
  uint32_t crc;  // payload 的 CRC32
};
struct SaveData {
  int32_t coins, light;  // light 打包了灯光/亮度/静音，见 ui_pack()
  float water, tod;
  FishSave f[MAX_FISH];
  uint32_t melody_mask;  // 已发现旋律位图
  uint32_t codex_mask;   // 已发现鱼种位图（bit8 = 集齐彩蛋）
};
// 旧版前缀布局一致，读出时缺的字段补 0。
struct SaveDataV3 {
  int32_t coins, light;
  float water, tod;
  FishSave f[MAX_FISH];
  uint32_t melody_mask;
};
struct SaveDataV2 {
  int32_t coins, light;
  float water, tod;
  FishSave f[MAX_FISH];
};
struct SaveRec {
  SaveHdr hdr;
  SaveData d;
};
static_assert(sizeof(FishSave) == 28, "FishSave 布局变了，老存档迁移会错位");
static_assert(sizeof(SaveDataV2) + sizeof(SaveHdr) == 368, "v2 存档布局变了，老存档兼容会错位");
static_assert(sizeof(SaveDataV3) + sizeof(SaveHdr) == 372, "v3 存档布局变了，老存档兼容会错位");
static_assert(sizeof(SaveRec) <= 512, "记录必须放进 512 字节槽位");

// 存档写在裸 flash 上（未占用的 spiffs 分区开头 64KB：16 个 4KB 扇区 × 每扇区 8 个 512B 槽位）。
// 槽位按顺序循环写；走到扇区边界遇到非空槽才擦掉这个扇区（只擦 4KB，里面全是更老的记录）。
// 写/擦 flash 期间 cache 挂起，但屏幕中断是 IRAM 安全的（见 display.cpp），画面照常供数。
#define SV_ADDR 0x610000u
#define SV_REGION 0x10000u
#define SV_SLOT 512u
#define SV_SECTOR 4096u
#define SV_SLOTS (SV_REGION / SV_SLOT)
#define SV_SLOTS_PER_SECTOR (SV_SECTOR / SV_SLOT)
static uint8_t *s_sv_buf = nullptr;  // 记录暂存放在 PSRAM，不占内部 RAM
static uint32_t s_sv_next = 0;       // 下一次写哪个槽位
static uint32_t s_sv_seq = 0;        // 已落盘的最大序号

// 事件驱动保存：改状态的操作调 game_save_request()，去抖 2 秒后落盘，
// 连续操作合并成一次写；另有 10 分钟保底。
#define SAVE_DEBOUNCE_MS 2000u
static bool s_save_dirty = false;
static uint32_t s_save_due_ms = 0;

void game_save_request() {
  s_save_dirty = true;
  s_save_due_ms = millis() + SAVE_DEBOUNCE_MS;
}

static uint32_t sv_crc32(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    c ^= p[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
  }
  return ~c;
}

static bool sv_slot_blank(uint32_t slot) {
  uint32_t w[4];
  if (esp_flash_read(esp_flash_default_chip, w, SV_ADDR + slot * SV_SLOT, sizeof(w)) != ESP_OK)
    return false;
  return (w[0] & w[1] & w[2] & w[3]) == 0xFFFFFFFFu;
}

static bool sv_write_record(const char *why) {
  const uint32_t t0 = millis();
  uint32_t slot = s_sv_next;
  bool erased = false;
  // 槽位非空：扇区起点就擦掉整扇区（旧的写一半残片也只是这一扇区里最老的记录），否则往后跳
  while (!sv_slot_blank(slot)) {
    if ((slot % SV_SLOTS_PER_SECTOR) == 0) {
      if (esp_flash_erase_region(esp_flash_default_chip, SV_ADDR + slot * SV_SLOT, SV_SECTOR) != ESP_OK) {
        Serial.printf("[save] erase fail slot=%lu\n", (unsigned long)slot);
        return false;
      }
      erased = true;
      break;
    }
    slot = (slot + 1) % SV_SLOTS;
  }
  SaveRec *r = (SaveRec *)s_sv_buf;
  memset(r, 0, sizeof(*r));
  r->hdr.magic = SAVE_MAGIC;
  r->hdr.ver = SAVE_VER;
  r->hdr.bytes = (uint16_t)sizeof(SaveRec);
  r->hdr.seq = s_sv_seq + 1;
  r->d.coins = s_coins;
  r->d.light = ui_pack();
  r->d.water = s_water;
  r->d.tod = s_tod;
  for (int i = 0; i < MAX_FISH; i++) {
    const Fish *f = &s_fish[i];
    r->d.f[i].growth = f->growth;
    r->d.f[i].hunger = f->hunger;
    r->d.f[i].happy = f->happy;
    r->d.f[i].depth = f->depth;
    r->d.f[i].alive = f->alive;
    r->d.f[i].ghost = f->ghost;
    r->d.f[i].kind = f->kind;
    r->d.f[i].pad = fish_scale_pad(f->scale);
  }
  r->d.melody_mask = s_melody_mask;
  r->d.codex_mask = s_codex_mask;
  r->hdr.crc = sv_crc32(&r->d, sizeof(r->d));
  // flash 写期间 cache 挂起，数据源得在内部 RAM：抄到栈上再写
  uint8_t tmp[sizeof(SaveRec)];
  memcpy(tmp, s_sv_buf, sizeof(tmp));
  const uint32_t t1 = millis();
  const esp_err_t err = esp_flash_write(esp_flash_default_chip, tmp, SV_ADDR + slot * SV_SLOT, sizeof(tmp));
  const uint32_t t2 = millis();
  if (err != ESP_OK) {
    Serial.printf("[save] write fail err=%d slot=%lu\n", (int)err, (unsigned long)slot);
    return false;
  }
  s_sv_seq = r->hdr.seq;
  s_sv_next = (slot + 1) % SV_SLOTS;
  Serial.printf("[save] %s slot=%lu seq=%lu bytes=%u erased=%d cost=%lums erase_ms=%lu write_ms=%lu\n", why,
                (unsigned long)slot, (unsigned long)s_sv_seq, (unsigned)sizeof(SaveRec), (int)erased,
                (unsigned long)(t2 - t0), (unsigned long)(erased ? t1 - t0 : 0),
                (unsigned long)(t2 - t1));
  return true;
}

// 调试用：立刻存一次（不等去抖）
void game_save_now() {
  s_save_dirty = false;
  sv_write_record("manual");
}

// 调试用：擦掉裸存档区，让下次开机回到 NVS 老存档重新迁移
void game_save_erase() {
  s_save_dirty = false;
  const uint32_t t0 = millis();
  esp_flash_erase_region(esp_flash_default_chip, SV_ADDR, SV_REGION);
  s_sv_next = 0;
  s_sv_seq = 0;
  Serial.printf("[save] erased cost=%lums\n", (unsigned long)(millis() - t0));
}

static bool load_game() {
  static uint8_t buf[sizeof(SaveRec)];
  SaveRec best;
  bool found = false;
  bool best_legacy = false;
  uint32_t best_slot = 0;
  struct SaveV1 {
    uint32_t magic;
    uint32_t seq;
    int32_t coins, light;
    float water, tod;
    FishSave f[MAX_FISH];
  };
  static SaveV1 best_v1;
  bool found_v1 = false;
  uint32_t best_v1_slot = 0;
  for (uint32_t i = 0; i < SV_SLOTS; i++) {
    if (esp_flash_read(esp_flash_default_chip, buf, SV_ADDR + i * SV_SLOT, sizeof(buf)) != ESP_OK) continue;
    uint32_t word0, word4;
    memcpy(&word0, buf, 4);
    memcpy(&word4, buf + 4, 4);
    if (word0 != SAVE_MAGIC) continue;
    uint16_t ver, bytes;
    memcpy(&ver, buf + 4, 2);
    memcpy(&bytes, buf + 6, 2);
    if (ver == SAVE_VER && bytes == sizeof(SaveRec)) {  // 当前 v4：CRC 不对说明上次写一半断电，丢掉
      SaveRec r;
      memcpy(&r, buf, sizeof(r));
      if (r.hdr.bytes != sizeof(SaveRec) || sv_crc32(&r.d, sizeof(r.d)) != r.hdr.crc) continue;
      if (!found || r.hdr.seq > best.hdr.seq) {
        best = r;
        best_slot = i;
        found = true;
        best_legacy = false;
      }
    } else if (ver == 3 && bytes == sizeof(SaveHdr) + sizeof(SaveDataV3)) {  // 旧 v3：没有图鉴位图
      SaveRec r;
      memset(&r, 0, sizeof(r));
      memcpy(&r, buf, sizeof(SaveHdr) + sizeof(SaveDataV3));
      if (sv_crc32(&r.d, sizeof(SaveDataV3)) != r.hdr.crc) continue;
      if (!found || r.hdr.seq > best.hdr.seq) {
        best = r;
        best_slot = i;
        found = true;
        best_legacy = true;
      }
    } else if (ver == 2 && bytes == sizeof(SaveHdr) + sizeof(SaveDataV2)) {  // 旧 v2：没有旋律/图鉴位图
      SaveRec r;
      memset(&r, 0, sizeof(r));
      memcpy(&r, buf, sizeof(SaveHdr) + sizeof(SaveDataV2));
      if (sv_crc32(&r.d, sizeof(SaveDataV2)) != r.hdr.crc) continue;
      if (!found || r.hdr.seq > best.hdr.seq) {
        best = r;
        best_slot = i;
        found = true;
        best_legacy = true;
      }
    } else if (word4 != 0xFFFFFFFFu && word4 <= 1000000u) {  // 老 v1 布局：magic 后紧跟 seq
      SaveV1 v1;
      memcpy(&v1, buf, sizeof(v1));
      if (!found_v1 || v1.seq > best_v1.seq) {
        best_v1 = v1;
        best_v1_slot = i;
        found_v1 = true;
      }
    }
  }
  SaveData d;
  d.melody_mask = 0;
  d.codex_mask = 0;
  uint32_t src_slot = 0, src_seq = 0;
  const char *src = "";
  bool migrated = false;
  bool legacy_codex = false;
  if (found) {
    d = best.d;
    src_slot = best_slot;
    src_seq = best.hdr.seq;
    src = "raw";
    legacy_codex = best_legacy;
    s_sv_next = (best_slot + 1) % SV_SLOTS;
    s_sv_seq = best.hdr.seq;
  } else if (found_v1) {
    d.coins = best_v1.coins;
    d.light = best_v1.light;
    d.water = best_v1.water;
    d.tod = best_v1.tod;
    memcpy(d.f, best_v1.f, sizeof(d.f));
    src_slot = best_v1_slot;
    src_seq = best_v1.seq;
    src = "v1-migrate";
    migrated = true;
    legacy_codex = true;
  } else {  // 裸区没有存档：试更早的 NVS 存档（sv 键），迁过来
    struct SaveNvs {
      uint32_t magic;
      int32_t coins, light;
      float water, tod;
      FishSave f[MAX_FISH];
    };
    SaveNvs old;
    if (s_prefs.getBytes("sv", &old, sizeof(old)) != (int)sizeof(old)) return false;
    if (old.magic != SAVE_MAGIC) return false;
    d.coins = old.coins;
    d.light = old.light;
    d.water = old.water;
    d.tod = old.tod;
    memcpy(d.f, old.f, sizeof(d.f));
    src = "nvs-migrate";
    migrated = true;
    legacy_codex = true;
  }
  if (migrated) {
    s_sv_next = 0;
    s_sv_seq = 0;
  }
  s_coins = d.coins < 0 ? 0 : d.coins;
  if (!ui_unpack(d.light)) {  // 老存档只有灯光档位：亮度和静音回 NVS 里读
    s_light = d.light < 0 || d.light > 3 ? 0 : d.light;
    load_ui();
  }
  s_water = clampf(d.water, 0, 100);
  s_tod = d.tod - (int)d.tod;
  s_melody_mask = d.melody_mask;
  s_codex_mask = d.codex_mask;
  int n_alive = 0;
  for (int i = 0; i < MAX_FISH; i++)
    if (d.f[i].alive) n_alive++;
  Serial.printf("[load] %s slot=%lu seq=%lu coins=%ld alive=%d\n", src, (unsigned long)src_slot,
                (unsigned long)src_seq, (long)d.coins, n_alive);
  for (int i = 0; i < MAX_FISH; i++) {
    const FishSave *svf = &d.f[i];
    Fish *f = &s_fish[i];
    f->alive = svf->alive;
    f->ghost = svf->ghost;
    f->kind = svf->kind < FISH_KIND_N ? svf->kind : 0;
    f->scale = fish_scale_of(svf->pad, i);
    f->growth = clampf(svf->growth, 0, fish_growth_max(f->scale));
    f->hunger = clampf(svf->hunger, 0, 100);
    f->happy = clampf(svf->happy, 0, 100);
    f->depth = clampf(svf->depth, 0.2f, 1.0f);
  }
  // 存盘槽位有 12 个，但同时存活的鱼只养得到 MAX_ALIVE 条（再多会超 DMA 窗口）。
  // 老存档里可能存着更多，多的直接标成不在了。
  int alive = 0;
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    if (alive++ >= MAX_ALIVE) s_fish[i].alive = 0;
  }
  if (legacy_codex) {  // 老存档没有图鉴位图：把当前活着的鱼种补记进去
    for (int i = 0; i < MAX_FISH; i++)
      if (s_fish[i].alive) s_codex_mask |= 1u << s_fish[i].kind;
  }
  Serial.printf("[codex] load mask=%lu n=%d seed=%d\n", (unsigned long)s_codex_mask, codex_count_bits(),
                (int)legacy_codex);
  if (migrated || legacy_codex) sv_write_record("migrate");  // 迁完立刻存成 v4
  return true;
}

// 性格点：按品种从水草里挑一株或选一片区域，带点随机偏移，免得同种鱼挤在一个点上
static void fish_init_home(Fish *f) {
  const uint8_t home = FISH_KINDS[f->kind].bh.home;
  float x, y;
  if (home == HOME_PLANT) {
    int cand[MAX_PLANT], n = 0;
    for (int i = 0; i < MAX_PLANT; i++)
      if (s_plant[i].kind == 0) cand[n++] = i;
    const Plant *p = &s_plant[cand[esp_random() % n]];
    x = p->x + rnd(-14.0f, 14.0f);
    y = render_sand_top((int)clampf(p->x, 0, SCR_W - 1)) - p->h * rnd(0.45f, 0.85f);
  } else if (home == HOME_SAND) {
    x = rnd(60.0f, 420.0f);
    y = render_sand_top((int)x) - rnd(22.0f, 36.0f);
  } else if (home == HOME_CENTER) {
    x = rnd(150.0f, 330.0f);
    y = rnd(190.0f, 330.0f);
  } else {
    x = rnd(50.0f, 430.0f);
    y = rnd(90.0f, 490.0f);
  }
  f->home_x = clampf(x, 50.0f, 430.0f);
  f->home_y = clampf(y, 90.0f, 495.0f);
}

// 状态切换统一入口：只在真正换状态时清零 state_t，后续玩法在切换点挂音效/特效
static void fish_set_state(Fish *f, uint8_t st) {
  if (f->state == st) return;
  f->state = st;
  f->state_t = 0;
}

// 低心情：躲到最近的水草边，慢慢挪
static void fish_hide_target(Fish *f) {
  int best = 0;
  float best_d2 = 1e30f;
  for (int i = 0; i < MAX_PLANT; i++) {
    if (s_plant[i].kind != 0) continue;
    const float dx = s_plant[i].x - f->x;
    if (dx * dx < best_d2) {
      best_d2 = dx * dx;
      best = i;
    }
  }
  const Plant *p = &s_plant[best];
  const float side = f->x < p->x ? -1.0f : 1.0f;
  const float st = render_sand_top((int)clampf(p->x, 0, SCR_W - 1));
  f->tx = clampf(p->x + side * rnd(16.0f, 28.0f), 50.0f, 430.0f);
  f->ty = clampf(st - rnd(28.0f, 52.0f), 90.0f, 495.0f);
  f->target = FTARGET_HOME;
  f->t_next = s_time + rnd(5, 10);
}

// 开始一次表演：锚定当前位置，时长和后续间隔受品种 show 倾向影响
static void fish_begin_show(Fish *f) {
  const FishBehav *b = &FISH_KINDS[f->kind].bh;
  f->show_x = clampf(f->x, 85.0f, 395.0f);
  f->show_y = clampf(f->y, 130.0f, 450.0f);
  f->show_t = HAPPY_SHOW_TIME * (0.8f + 0.4f * b->show);
  f->show_fx_t = 0.15f;
  f->show_wait = rnd(HAPPY_SHOW_WAIT_MIN, HAPPY_SHOW_WAIT_MAX) * (1.3f - b->show);
}

// 空闲目标：低心情躲水草边；群游品种跟鱼群；贴沙底品种沿沙面；其余按品种概率去性格点或随机
static void fish_pick_idle_target(Fish *f) {
  if (f->happy <= HAPPY_LO) {
    fish_hide_target(f);
    return;
  }
  const FishBehav *b = &FISH_KINDS[f->kind].bh;
  if (b->school >= 0.5f) {  // 群游：目标取同类鱼群中心附近
    float cx = 0, cy = 0;
    int n = 0;
    for (int j = 0; j < MAX_FISH; j++) {
      const Fish *o = &s_fish[j];
      if (o == f || !o->alive || o->ghost || o->kind != f->kind) continue;
      cx += o->x;
      cy += o->y;
      n++;
    }
    if (n > 0) {
      cx /= (float)n;
      cy /= (float)n;
      f->tx = clampf(cx + rnd(-20.0f, 20.0f), 50.0f, 430.0f);
      f->ty = clampf(cy + rnd(-16.0f, 16.0f), 90.0f, 495.0f);
      f->target = FTARGET_SCHOOL;
      f->t_next = s_time + rnd(1.5f, 3.0f);
      return;
    }
  }
  if (b->home == HOME_SAND) {  // 贴沙底：一直在沙面上方来回
    f->tx = rnd(60.0f, 420.0f);
    f->ty = clampf(render_sand_top((int)f->tx) - rnd(22.0f, 36.0f), 90.0f, 495.0f);
    f->target = FTARGET_HOME;
    f->t_next = s_time + rnd(5.0f, 10.0f);
    return;
  }
  if (rnd(0.0f, 1.0f) < b->rest_bias) {
    f->tx = clampf(f->home_x + rnd(-12.0f, 12.0f), 50.0f, 430.0f);
    f->ty = clampf(f->home_y + rnd(-10.0f, 10.0f), 90.0f, 495.0f);
    f->target = FTARGET_HOME;
    f->t_next = s_time + rnd(4, 9);
  } else {
    f->tx = rnd(50, 430);
    f->ty = rnd(90, 490);
    f->target = FTARGET_RANDOM;
    f->t_next = s_time + rnd(3, 8);
  }
}

// ---------------- 生成 ----------------
static void spawn_fish(int i, bool offscreen, int kind = -1) {
  Fish *f = &s_fish[i];
  memset(f, 0, sizeof(*f));
  f->alive = 1;
  f->kind = kind >= 0 ? (uint8_t)kind : (uint8_t)(esp_random() % FISH_KIND_N);
  f->growth = rnd(0.15f, 0.7f);
  f->scale = FISH_SCALE_MIN + rnd(0, 1) * FISH_SCALE_SPAN;
  f->len = fish_len(f->growth, f->scale);
  f->depth = rnd(0.25f, 1.0f);
  f->hunger = rnd(60, 100);
  f->happy = 60;
  f->phase = rnd(0, 6.28f);
  f->y = rnd(110, 460);
  f->tx = rnd(60, 420);
  f->ty = rnd(100, 480);
  f->t_next = s_time + rnd(1, 4);
  f->food = -1;
  fish_init_home(f);
  f->show_wait = rnd(HAPPY_SHOW_WAIT_MIN * 0.4f, HAPPY_SHOW_WAIT_MAX * 0.6f);
  f->coin_t = rnd(HAPPY_COIN_WAIT_MIN, HAPPY_COIN_WAIT_MAX);
  if (offscreen) {
    const bool left = esp_random() & 1;
    f->x = left ? -80.0f : SCR_W + 80.0f;
    f->heading = left ? 0.0f : 3.14159f;
  } else {
    f->x = rnd(90, 390);
    f->heading = rnd(-0.4f, 0.4f);
  }
}

static void bubble_add(float x, float y, int r) {
  for (int i = 0; i < MAX_BUBBLE; i++) {
    Bubble *b = &s_bub[i];
    if (b->alive) continue;
    b->alive = 1;
    b->x = x;
    b->y = y;
    b->vy = -(46.0f + r * 14.0f);
    b->ph = rnd(0, 6.28f);
    b->r = (uint8_t)r;
    return;
  }
}

static void food_add(float x, float y) {
  for (int i = 0; i < MAX_FOOD; i++) {
    Food *f = &s_food[i];
    if (f->alive) continue;
    f->alive = 1;
    f->x = x;
    f->y = y;
    f->vy = 30.0f + rnd(0, 10);
    f->ph = rnd(0, 6.28f);
    f->rest = 0;
    return;
  }
}

static void ripple_add(float x, float y) {
  for (int i = 0; i < MAX_RIPPLE; i++) {
    Ripple *r = &s_rip[i];
    if (r->alive) continue;
    r->alive = 1;
    r->x = x;
    r->y = y;
    r->r = 4;
    r->life = 1.0f;
    return;
  }
}

static void spark_add(float x, float y, int kind, int sz, uint16_t c, float life, float vy) {
  for (int i = 0; i < MAX_SPARK; i++) {
    Spark *s = &s_spk[i];
    if (s->alive) continue;
    s->alive = 1;
    s->kind = (uint8_t)kind;
    s->sz = (uint8_t)sz;
    s->x = x;
    s->y = y;
    s->vy = vy;
    s->life = life;
    s->c = c;
    return;
  }
}

static int alive_count() {
  int n = 0;
  for (int i = 0; i < MAX_FISH; i++)
    if (s_fish[i].alive) n++;
  return n;
}

// ---------------- 初始化 ----------------
void game_wipe_save() {
  s_prefs.clear();
  esp_flash_erase_region(esp_flash_default_chip, SV_ADDR, SV_REGION);  // 裸存档也得擦，不然重启又读回来
  esp_restart();
}

void game_init() {
  for (int i = 0; i < 64; i++) s_sin64[i] = (int8_t)(sinf((float)i * 6.2831853f / 64.0f) * 127.0f);

  s_prefs.begin("cyberfish", false);
  s_sv_buf = (uint8_t *)heap_caps_malloc(SV_SLOT, MALLOC_CAP_SPIRAM);
  const bool has = load_game();

  static const Plant PLANTS[MAX_PLANT] = {
      {34, 118, 0.0f, 150, 0},  {78, 84, 1.3f, 165, 0},   {128, 96, 2.1f, 320, 2},
      {196, 66, 0.7f, 140, 0},  {250, 100, 2.9f, 160, 0}, {300, 58, 1.9f, 200, 2},
      {356, 112, 0.4f, 150, 0}, {420, 80, 2.4f, 170, 0},  {452, 40, 1.1f, 0, 1},
      {12, 46, 0.2f, 0, 1},
  };
  memcpy(s_plant, PLANTS, sizeof(PLANTS));

  for (int i = 0; i < MAX_PART; i++) {
    s_part[i].x = rnd(10, 470);
    s_part[i].y = rnd(70, 510);
    s_part[i].vx = rnd(-7, 7);
    s_part[i].vy = rnd(-5, 5);
    s_part[i].ph = rnd(0, 6.28f);
  }

  if (!has) {
    for (int i = 0; i < 5; i++) spawn_fish(i, true);
    s_codex_mask = 0;
    for (int i = 0; i < 5; i++) s_codex_mask |= 1u << s_fish[i].kind;
    sv_write_record("init");
  } else {
    for (int i = 0; i < MAX_FISH; i++) {
      if (!s_fish[i].alive) continue;
      s_fish[i].len = fish_len(s_fish[i].growth, s_fish[i].scale);
      s_fish[i].x = rnd(90, 390);
      s_fish[i].y = rnd(110, 460);
      s_fish[i].tx = rnd(60, 420);
      s_fish[i].ty = rnd(100, 480);
      s_fish[i].t_next = s_time + rnd(1, 4);
      s_fish[i].heading = rnd(-0.4f, 0.4f);
      s_fish[i].phase = rnd(0, 6.28f);
      s_fish[i].food = -1;
      fish_init_home(&s_fish[i]);
      s_fish[i].show_wait = rnd(HAPPY_SHOW_WAIT_MIN * 0.4f, HAPPY_SHOW_WAIT_MAX * 0.6f);
      s_fish[i].coin_t = rnd(HAPPY_COIN_WAIT_MIN, HAPPY_COIN_WAIT_MAX);
    }
    if (alive_count() == 0) spawn_fish(0, true);
  }
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    Serial.printf("[fish] %d %s len=%.0f growth=%.2f scale=%.2f depth=%.2f\n", i,
                  FISH_KINDS[s_fish[i].kind].name, s_fish[i].len, s_fish[i].growth, s_fish[i].scale,
                  s_fish[i].depth);
  }
  s_light = 2;  // 开机固定从夜间开始；中途点「灯光」照样能切，下次开机回到夜间
  pal_snap(&s_pal, PAL_NIGHT);
  s_msg[0] = 0;
}

// 背光由 main.cpp 在画面稳定后渐亮，这里只管静音和给出亮度目标值
void game_apply_mute() { buzzer_set_mute(s_mute); }

uint8_t game_brightness() { return s_bright; }

void game_toggle_mute() {
  s_mute = !s_mute;
  buzzer_set_mute(s_mute);
  save_ui();
}

// ---------------- 玩法 ----------------
static float nightness() {
  if (s_light == 1) return 0.0f;
  if (s_light == 2) return 1.0f;
  if (s_light == 3) return 0.0f;
  const float t = s_tod;
  if (t < 0.55f) return 0.0f;
  if (t < 0.66f) return (t - 0.55f) / 0.11f;
  if (t < 0.92f) return 1.0f;
  return 1.0f - (t - 0.92f) / 0.08f;
}

// 调试用：读/改一天里的时刻（0..1）。黄昏从 0.55 开始，渐变 26 秒
float game_tod() { return s_tod; }
float game_night() { return nightness(); }
void game_set_tod(float t) { s_tod = t - (int)t; }

// 调试用：把活着的鱼的品种全部重新随机
void game_debug_roll_kind() {
  for (int i = 0; i < MAX_FISH; i++)
    if (s_fish[i].alive) {
      s_fish[i].kind = esp_random() % FISH_KIND_N;
      fish_init_home(&s_fish[i]);
    }
}

void game_debug_set_kind(int which, int kind) {
  if (which < 0 || which >= MAX_FISH || kind < 0 || kind >= FISH_KIND_N) return;
  Fish *f = &s_fish[which];
  if (!f->alive) return;
  f->kind = (uint8_t)kind;
  fish_init_home(f);
  f->target = FTARGET_NONE;
  f->t_next = s_time;
}

// 调试用：把指定槽位的鱼设成指定体长（不用真喂），用来测多大的鱼会超 DMA 窗口。
// which < 0 表示活着的全设。
void game_debug_set_len(int which, float len) {
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive || (which >= 0 && i != which)) continue;
    s_fish[i].growth = (len / s_fish[i].scale - 12.0f) / 29.0f;
    if (s_fish[i].growth < 0) s_fish[i].growth = 0;
    s_fish[i].len = fish_len(s_fish[i].growth, s_fish[i].scale);
  }
}

// 调试用：把指定槽位的鱼设成指定心情（0..100），which < 0 表示活着的全设
void game_debug_set_happy(int which, float happy) {
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive || (which >= 0 && i != which)) continue;
    s_fish[i].happy = clampf(happy, 0.0f, 100.0f);
  }
}

void game_debug_set_hunger(int which, float hunger) {
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive || (which >= 0 && i != which)) continue;
    s_fish[i].hunger = clampf(hunger, 0.0f, 100.0f);
  }
}

// ---------------- 鱼缸当乐器 ----------------
// 五声音阶（C D E G A）十个音，从低到高。最高 880Hz：再高半周期就短到 I2C 翻转的延迟
// 吃不消，听起来会发刺。
static const uint16_t PENTA[10] = {262, 294, 330, 392, 440, 523, 587, 659, 784, 880};
// 每条鱼有自己的音：体型越小越高（返回五声音阶下标 0..9 和频率）。喂食、点它都唱这个音。
static int fish_note_idx(const Fish *f) {
  int idx = 9 - (int)((f->len - 9.0f) * 9.0f / (FISH_LEN_MAX - 9.0f));
  if (idx < 0) idx = 0;
  if (idx > 9) idx = 9;
  return idx;
}
static int fish_note(const Fish *f) { return PENTA[fish_note_idx(f)]; }

// ---------------- 旋律彩蛋 / 五声合奏 ----------------
// 吃食时按鱼的音高记一串音；连续 N 个音的音程（相对首音的五声级数）匹配短句就放 RTTTL 彩蛋。
// 用相对音程而不是绝对音高，鱼群大小不同也能在同一首旋律上对齐。
#define MELODY_HIST 8
struct MelodyDef {
  const char *name;
  uint8_t n;
  uint8_t sfx;
  int8_t rel[MELODY_HIST];
};
static const MelodyDef MELODIES[] = {
    {"小星星", 7, SFX_TWINKLE, {0, 0, 3, 3, 4, 4, 3}},
    {"两只老虎", 4, SFX_TIGER, {0, 1, 2, 0}},
    {"五声上行", 5, SFX_ARP_UP, {0, 2, 3, 4, 5}},
    {"五声下行", 5, SFX_ARP_DOWN, {0, -1, -2, -3, -5}},
};
#define MELODY_N ((int)(sizeof(MELODIES) / sizeof(MELODIES[0])))
#define MELODY_ENSEMBLE_BIT 31u

static uint8_t s_mel_hist[MELODY_HIST];
static uint8_t s_mel_hn = 0;
static float s_mel_last_t = -100.0f;
static float s_tune_until = 0;  // 彩蛋曲播放期间压住吃食单音

static const uint16_t CONFETTI_COL[] = {COL_GOLD, COL_HEART, rgb565(120, 255, 220), rgb565(255, 170, 80),
                                        rgb565(160, 140, 255), rgb565(120, 220, 255)};
static void confetti_burst(float cx, float cy, int n) {
  const int nc = (int)(sizeof(CONFETTI_COL) / sizeof(CONFETTI_COL[0]));
  for (int i = 0; i < n; i++) {
    spark_add(clampf(cx + rnd(-90.0f, 90.0f), 16.0f, SCR_W - 16.0f),
              clampf(cy + rnd(-30.0f, 40.0f), 70.0f, 470.0f), 0, (esp_random() & 1) ? 3 : 2,
              CONFETTI_COL[esp_random() % nc], rnd(0.8f, 1.5f), rnd(18.0f, 42.0f));
  }
}

static void melody_trigger(int idx) {
  const MelodyDef &m = MELODIES[idx];
  const uint32_t bit = 1u << idx;
  const bool first = !(s_melody_mask & bit);
  if (first) {
    s_melody_mask |= bit;
    s_coins += MELODY_COIN;
    game_save_request();
  }
  buzzer_sfx(m.sfx);
  s_tune_until = s_time + MELODY_HOLD_SECS;
  char msg[48];
  snprintf(msg, sizeof(msg), first ? "发现旋律 %s" : "%s 再来一遍", m.name);
  say(msg, 3.0f);
  confetti_burst(240.0f, 190.0f, 12);
  s_mel_hn = 0;
  Serial.printf("[melody] %s first=%d coins=%d mask=%lu\n", m.name, (int)first, s_coins,
                (unsigned long)s_melody_mask);
}

// 返回 true 表示这次吃食音触发了旋律彩蛋（调用方就别再弹吃食单音了）
static bool melody_on_note(int note) {
  if (s_time < s_tune_until) return false;  // 彩蛋曲还在放，不叠加触发也不记音
  if (s_mel_hn == 0 || s_time - s_mel_last_t > MELODY_GAP_SECS) s_mel_hn = 0;
  s_mel_last_t = s_time;
  if (s_mel_hn == MELODY_HIST) {
    for (int i = 1; i < MELODY_HIST; i++) s_mel_hist[i - 1] = s_mel_hist[i];
    s_mel_hn--;
  }
  s_mel_hist[s_mel_hn++] = (uint8_t)note;
  for (int m = 0; m < MELODY_N; m++) {
    const MelodyDef &md = MELODIES[m];
    if (s_mel_hn < md.n) continue;
    const uint8_t *w = &s_mel_hist[s_mel_hn - md.n];
    const int base = w[0];
    bool ok = true;
    for (int i = 0; i < md.n; i++) {
      const int want = base + md.rel[i];
      if (want < 0 || want > 9 || w[i] != want) {
        ok = false;
        break;
      }
    }
    if (ok) {
      melody_trigger(m);
      return true;
    }
  }
  return false;
}

// 五条活鱼（非幽灵）音高各不相同且正好是连续五个五声级 → 五声合奏，首次触发给奖励并存档
static void melody_check_ensemble() {
  if (s_melody_mask & (1u << MELODY_ENSEMBLE_BIT)) return;
  int alive = 0, distinct = 0, lo = 99, hi = -1;
  uint16_t seen = 0;
  for (int i = 0; i < MAX_FISH; i++) {
    const Fish *f = &s_fish[i];
    if (!f->alive || f->ghost) continue;
    alive++;
    const int n = fish_note_idx(f);
    if (!(seen & (1u << n))) {
      seen |= (uint16_t)(1u << n);
      distinct++;
      if (n < lo) lo = n;
      if (n > hi) hi = n;
    }
  }
  if (alive != MAX_ALIVE || distinct != MAX_ALIVE || hi - lo != MAX_ALIVE - 1) return;
  s_melody_mask |= (1u << MELODY_ENSEMBLE_BIT);
  s_coins += ENSEMBLE_COIN;
  s_tune_until = s_time + MELODY_HOLD_SECS;
  buzzer_sfx(SFX_ENSEMBLE);
  say("恭喜 五声合奏", 3.5f);
  confetti_burst(240.0f, 190.0f, 18);
  game_save_request();
  Serial.printf("[melody] 五声合奏 first=1 coins=%d mask=%lu\n", s_coins, (unsigned long)s_melody_mask);
}

static void eat(int i, int k) {
  Fish *f = &s_fish[i];
  const float fx = s_food[k].x, fy = s_food[k].y;
  s_food[k].alive = 0;
  if (f->ghost) {
    f->ghost = 0;
    f->ghost_t = 0;
    f->hunger = 60;
    say("复活", 2.5f);
    buzzer_sfx(SFX_REVIVE);
  } else {
    f->hunger = fminf(100.0f, f->hunger + FOOD_HUNGER);
    f->happy = fminf(100.0f, f->happy + FOOD_HAPPY);
    const float gain = FOOD_GROWTH * (f->happy >= HAPPY_HI ? HAPPY_GROW_MUL : 1.0f);
    const float g = fminf(fish_growth_max(f->scale), f->growth + gain);
    if ((int)(g * 5) != (int)(f->growth * 5)) {
      say("成长", 2.0f);
      buzzer_sfx(SFX_LEVEL);
    }
    f->growth = g;
    f->len = fish_len(g, f->scale);
    f->flash = 1.0f;
    s_coins += FOOD_COIN;
    const bool tune = melody_on_note(fish_note_idx(f));
    if (!tune && s_time >= s_tune_until) buzzer_note(fish_note(f), EAT_NOTE_MS);
  }
  for (int s = 0; s < 3; s++)
    spark_add(fx + rnd(-8, 8), fy + rnd(-8, 8), 0, 2, COL_SPARK, 0.35f, -20.0f);
  game_save_request();
}

// ---------------- 孵化与图鉴 ----------------
// 孵化槽位：有空位用空位；满员时先顶替幽灵鱼，再顶替体长最小的一条（不碰长得最好的鱼）。
static int hatch_slot() {
  if (alive_count() < MAX_ALIVE) {
    for (int i = 0; i < MAX_FISH; i++)
      if (!s_fish[i].alive) return i;
  }
  int ghost_slot = -1, small_slot = -1;
  for (int i = 0; i < MAX_FISH; i++) {
    const Fish *f = &s_fish[i];
    if (!f->alive) continue;
    if (f->ghost) {
      if (ghost_slot < 0) ghost_slot = i;
      continue;
    }
    if (small_slot < 0 || f->len < s_fish[small_slot].len) small_slot = i;
  }
  if (ghost_slot >= 0) return ghost_slot;
  return small_slot >= 0 ? small_slot : 0;
}

static void codex_check_all() {
  if ((s_codex_mask & CODEX_ALL_MASK) != CODEX_ALL_MASK) return;
  if (s_codex_mask & (1u << CODEX_ALL_BIT)) return;
  s_codex_mask |= 1u << CODEX_ALL_BIT;
  s_coins += CODEX_ALL_COIN;
  char msg[48];
  snprintf(msg, sizeof(msg), "图鉴集齐 +%d金币", CODEX_ALL_COIN);
  say(msg, 4.0f);
  confetti_burst(240.0f, 190.0f, 20);
  buzzer_sfx(SFX_CODEX);
  Serial.printf("[codex] all first=1 coins=%d mask=%lu\n", s_coins, (unsigned long)s_codex_mask);
}

static void codex_discover(int kind) {
  s_codex_mask |= 1u << kind;
  s_card_kind = (uint8_t)kind;
  s_card_t = 3.0f;
  s_panel = PANEL_NONE;
  s_drag = false;
  say("新发现", 3.0f);
  buzzer_sfx(SFX_KIND0 + kind);
  Serial.printf("[codex] new kind=%d mask=%lu\n", kind, (unsigned long)s_codex_mask);
  codex_check_all();
  game_save_request();
}

// 孵化一条指定品种：已解锁算重复孵化，折成金币不占鱼缸；未解锁就入图鉴并弹名字卡。
static void hatch_species(int kind) {
  if (kind < 0 || kind >= CODEX_KINDS) return;
  if (s_coins < HATCH_COST) {
    say("金币不足", 2.0f);
    buzzer_sfx(SFX_ALERT);
    return;
  }
  s_coins -= HATCH_COST;
  if (s_codex_mask & (1u << kind)) {
    s_coins += HATCH_DUP_COIN;
    char msg[48];
    snprintf(msg, sizeof(msg), "重复 +%d金币", HATCH_DUP_COIN);
    say(msg, 2.5f);
    buzzer_sfx(SFX_LEVEL);
    Serial.printf("[codex] dup kind=%d coins=%d mask=%lu\n", kind, s_coins,
                  (unsigned long)s_codex_mask);
    game_save_request();
    return;
  }
  const int slot = hatch_slot();
  spawn_fish(slot, false, kind);
  spark_add(s_fish[slot].x - 4, s_fish[slot].y - 10, 1, 2, COL_HEART, 1.4f, -26.0f);
  Serial.printf("[codex] hatch kind=%d slot=%d coins=%d\n", kind, slot, s_coins);
  codex_discover(kind);
}

// 图鉴里点已解锁品种：花更高价直接孵化指定鱼种（满员同样顶替幽灵/最小鱼）
static bool codex_buy(int kind) {
  if (kind < 0 || kind >= CODEX_KINDS || !(s_codex_mask & (1u << kind))) return false;
  if (s_coins < CODEX_BUY_COST) {
    say("金币不足", 2.0f);
    buzzer_sfx(SFX_ALERT);
    return false;
  }
  s_coins -= CODEX_BUY_COST;
  const int slot = hatch_slot();
  spawn_fish(slot, false, kind);
  spark_add(s_fish[slot].x - 4, s_fish[slot].y - 10, 1, 2, COL_HEART, 1.4f, -26.0f);
  say("新鱼诞生", 2.5f);
  buzzer_sfx(SFX_ODE);
  Serial.printf("[codex] buy kind=%d slot=%d coins=%d\n", kind, slot, s_coins);
  game_save_request();
  return true;
}

static int codex_card_at(int x, int y) {
  for (int k = 0; k < CODEX_KINDS; k++) {
    const int cx = CODEX_CARD_X0 + (k & 1) * CODEX_CARD_DX;
    const int cy = CODEX_CARD_Y0 + (k >> 1) * CODEX_CARD_DY;
    if (x >= cx && x < cx + CODEX_CARD_W && y >= cy && y < cy + CODEX_CARD_H) return k;
  }
  return -1;
}

static void do_button(int id) {
  s_btn_flash[id] = 0.28f;
  buzzer_sfx(SFX_BTN);
  if (id == 3) {  // 设置：展开/收起覆盖面板（设置/图鉴都从这里收）
    s_drag = false;
    s_card_t = 0;
    s_panel = s_panel == PANEL_NONE ? PANEL_SETTINGS : PANEL_NONE;
    return;
  }
  if (id == 1) {
    s_light = (s_light + 1) % 4;
    game_save_request();
    return;
  }
  if (id == 2) {
    hatch_species(esp_random() % FISH_KIND_N);
    return;
  }
  if (s_coins < BTN_COST[id]) {
    say("金币不足", 2.0f);
    buzzer_sfx(SFX_ALERT);
    return;
  }
  s_coins -= BTN_COST[id];
  s_water = 100;
  s_wave = 3.0f;
  say("水已换好", 2.5f);
  buzzer_sfx(SFX_WATER);
  for (int k = 0; k < 12; k++) bubble_add(rnd(30, 450), rnd(300, 520), 1 + esp_random() % 3);
  game_save_request();
}

// 任何触摸/晃动都算有人打扰：立刻醒来并重新计休憩倒计时
static void wake_fish() {
  s_idle_t = 0;
  for (int i = 0; i < MAX_FISH; i++) s_fish[i].rest_t = 0;
}

// 撒一颗鱼食（短按 1 颗；按住/滑动每次再落 1 颗）
static void feed_drop(int x, int y) {
  food_add((float)x + rnd(-3, 3), (float)y + rnd(-2, 2));
}

void game_touch_down(int x, int y) {
  // 外部输入（触摸芯片 / 串口调试）在这里统一夹到屏幕内，后面按坐标分区的下标才安全
  if (x < 0) x = 0;
  if (x >= SCR_W) x = SCR_W - 1;
  if (y < 0) y = 0;
  if (y >= SCR_H) y = SCR_H - 1;
  wake_fish();
  s_feed_gesture = false;
  s_note_seg = -1;
  if (y >= BOT_HUD_Y) {
    do_button(x / 120);
    return;
  }
  if (s_panel == PANEL_SETTINGS) {
    if (y < SET_Y0) {  // 点面板外面：收起
      s_panel = PANEL_NONE;
      s_drag = false;
    } else if (y < SET_ROW2) {  // 亮度滑块
      s_drag = true;
      bright_from_x(x);
    } else if (y < SET_ROW3) {  // 声音开关
      s_mute = !s_mute;
      buzzer_set_mute(s_mute);
      save_ui();
      if (!s_mute) buzzer_sfx(SFX_BTN);
    } else {  // 图鉴入口
      s_panel = PANEL_CODEX;
      s_drag = false;
    }
    return;
  }
  if (s_panel == PANEL_CODEX) {
    const int kind = codex_card_at(x, y);
    if (kind < 0) {  // 点卡片外面收起图鉴
      s_panel = PANEL_NONE;
    } else if (!(s_codex_mask & (1u << kind))) {
      say("未发现", 1.6f);
    } else if (codex_buy(kind)) {
      s_panel = PANEL_NONE;
    }
    return;
  }
  if (s_card_t > 0) {  // 名字卡期间点一下直接收起
    s_card_t = 0;
    return;
  }
  if (y < TOP_HUD_H || !s_live) return;
  s_finger = true;
  s_finger_t = 0;
  s_finger_x = x;
  s_finger_y = y;
  s_note_seg = x * 10 / SCR_W;
  ripple_add(x, y);

  int hit = -1;
  float best = 30.0f * 30.0f;
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    const float dx = s_fish[i].x - x, dy = s_fish[i].y - y;
    const float d2 = dx * dx + dy * dy;
    if (d2 < best) {
      best = d2;
      hit = i;
    }
  }
  if (hit >= 0) {
    Fish *f = &s_fish[hit];
    if (f->ghost) {
      if (s_coins >= REVIVE_COST) {
        s_coins -= REVIVE_COST;
        f->ghost = 0;
        f->ghost_t = 0;
        f->hunger = 55;
        f->flash = 1.0f;
        say("复活", 2.5f);
        buzzer_sfx(SFX_REVIVE);
        game_save_request();
      } else {
        say("金币不足", 2.0f);
        buzzer_sfx(SFX_ALERT);
      }
    } else {
      f->happy = fminf(100.0f, f->happy + 20.0f);
      f->flash = 1.0f;
      buzzer_note(fish_note(f), FISH_NOTE_MS);
      game_save_request();
    }
    spark_add(f->x - 4, f->y - 14, 1, 2, COL_HEART, 1.3f, -28.0f);
    return;
  }

  // 点水面：短按撒 1 颗并按 x 弹音；按住/滑动在 move 里继续连线撒食和滑奏
  s_feed_gesture = true;
  buzzer_note(PENTA[s_note_seg], WATER_NOTE_MS);
  feed_drop(x, y);
  s_feed_x = (float)x;
  s_feed_y = (float)y;
  s_feed_next_t = s_time + FEED_HOLD_SECS;
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    const float dx = s_fish[i].x - x, dy = s_fish[i].y - y;
    if (dx * dx + dy * dy < 130.0f * 130.0f) s_fish[i].scare = 0.4f;
  }
}

void game_touch_move(int x, int y) {
  if (x < 0) x = 0;
  if (x >= SCR_W) x = SCR_W - 1;
  if (y < 0) y = 0;
  if (y >= SCR_H) y = SCR_H - 1;
  wake_fish();
  if (s_drag) {
    bright_from_x(x);
    return;
  }
  if (s_panel != PANEL_NONE || s_card_t > 0) {
    s_finger = false;
    s_feed_gesture = false;
    return;
  }
  if (y >= BOT_HUD_Y || y < TOP_HUD_H || !s_live) {
    s_finger = false;
    s_feed_gesture = false;
    return;
  }
  s_finger = true;
  s_finger_x = x;
  s_finger_y = y;
  // 手指横滑过 x 分段：弹出下一个五声音阶音 + 水纹/气泡
  const int seg = x * 10 / SCR_W;
  if (seg != s_note_seg) {
    s_note_seg = seg;
    buzzer_note(PENTA[seg], WATER_NOTE_MS);
    ripple_add(x, y);
    for (int k = 0; k < 2; k++) bubble_add(x + rnd(-6, 6), y + rnd(-4, 8), 1 + (esp_random() & 1));
  }
  // 按住/滑动连线撒食：滑动按 24px 间距，按住原地按 0.25s 间隔
  if (s_feed_gesture) {
    const float dx = (float)x - s_feed_x, dy = (float)y - s_feed_y;
    if (dx * dx + dy * dy >= FEED_STEP_PX * FEED_STEP_PX || s_time >= s_feed_next_t) {
      feed_drop(x, y);
      s_feed_x = (float)x;
      s_feed_y = (float)y;
      s_feed_next_t = s_time + FEED_HOLD_SECS;
    }
  }
  if ((esp_random() & 7) == 0) bubble_add(x + rnd(-6, 6), y + rnd(-4, 8), 1 + (esp_random() & 1));
}

void game_touch_up() {
  if (s_drag) {
    s_drag = false;
    save_ui();
  }
  s_finger = false;
  s_feed_gesture = false;
  s_note_seg = -1;
}

void game_shake(float strength) {
  if (!s_live) return;
  wake_fish();
  s_wave = 4.5f;
  buzzer_sfx(SFX_SHAKE);
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    s_fish[i].vx += rnd(-220, 220) * strength;
    s_fish[i].vy += rnd(-140, 140) * strength;
    s_fish[i].scare = 0.5f;
  }
  for (int k = 0; k < 10; k++) bubble_add(rnd(30, 450), rnd(300, 520), 1 + esp_random() % 3);
  s_water -= 1.5f;
  game_save_request();
}

int game_fish_alive() { return alive_count(); }
int game_coins() { return s_coins; }
int game_food_count() {
  int n = 0;
  for (int i = 0; i < MAX_FOOD; i++)
    if (s_food[i].alive) n++;
  return n;
}
uint32_t game_happy_coin() { return s_happy_coin; }
uint32_t game_alert_count() { return s_alert_cnt; }
int game_melody_count() {
  int n = 0;
  for (int i = 0; i < MELODY_N; i++)
    if (s_melody_mask & (1u << i)) n++;
  return n;
}
int game_ensemble_found() { return (s_melody_mask & (1u << MELODY_ENSEMBLE_BIT)) ? 1 : 0; }
int game_codex_count() { return codex_count_bits(); }
int game_codex_all() { return (s_codex_mask & (1u << CODEX_ALL_BIT)) ? 1 : 0; }
void game_debug_codex(const char *buf) {
  if (buf[0] == 'c' || buf[0] == 'C') {
    s_codex_mask = 0;
    s_card_t = 0;
    game_save_request();
    Serial.println("[codex] cleared mask=0");
    return;
  }
  if (buf[0] == 'b' || buf[0] == 'B') {
    const int kind = atoi(buf + 1);
    if (kind >= 0 && kind < CODEX_KINDS) codex_buy(kind);
    return;
  }
  if (buf[0] == 's' || buf[0] == 'S') {
    s_codex_mask = (uint32_t)strtoul(buf + 1, nullptr, 0);
    s_card_t = 0;
    game_save_request();
    Serial.printf("[codex] set mask=%lu\n", (unsigned long)s_codex_mask);
    return;
  }
  if (buf[0] >= '0' && buf[0] <= '7') {
    hatch_species(buf[0] - '0');
    return;
  }
  Serial.printf("[codex] mask=%lu n=%d all=%d card=%.1f\n", (unsigned long)s_codex_mask,
                codex_count_bits(), game_codex_all(), s_card_t);
}
void game_debug_melody_seq(const char *buf) {
  if (buf[0] == 'c' || buf[0] == 'C') {
    s_melody_mask = 0;
    s_mel_hn = 0;
    game_save_request();
    Serial.println("[melody] cleared");
    return;
  }
  s_mel_hn = 0;
  s_tune_until = 0;
  s_mel_last_t = s_time;
  const char *p = buf;
  while (*p) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    char *e = nullptr;
    const long v = strtol(p, &e, 10);
    if (e == p) break;
    p = e;
    if (v >= 0 && v <= 9) melody_on_note((int)v);
  }
}

// ---------------- 仿真 ----------------
static void update_fish(float dt, float night) {
  for (int i = 0; i < MAX_FISH; i++) {
    Fish *f = &s_fish[i];
    if (!f->alive) continue;
    f->age += dt;
    if (f->flash > 0) f->flash -= dt * 3.0f;
    if (f->scare > 0) f->scare -= dt;
    if (f->show_t > 0) f->show_t -= dt;
    if (f->rest_t > 0) f->rest_t -= dt;
    if (!f->ghost && s_idle_t >= REST_IDLE_SECS && f->rest_t <= 0) f->rest_t = REST_HOLD_SECS;

    float hd = HUNGER_DECAY * (s_water < 20 ? 2.0f : 1.0f);
    if (f->rest_t > 0 && !f->ghost) hd *= REST_HUNGER_MUL;
    f->hunger -= dt * hd;
    if (f->hunger < 0) f->hunger = 0;
    f->happy -= dt * HAPPY_DECAY;
    if (f->happy < 0) f->happy = 0;
    if (f->hunger <= 0.0f && !f->ghost) {
      f->ghost_t += dt;
      if (f->ghost_t > 18.0f) {
        f->ghost = 1;
        buzzer_sfx(SFX_DIE);
        game_save_request();
      }
    } else if (f->ghost_t > 0) {
      f->ghost_t -= dt * 2.0f;
    }

    // 高心情：到点表演、到点吐 1 金币（幽灵/深睡/受惊时不触发）
    if (!f->ghost && f->rest_t <= 0 && f->happy >= HAPPY_HI) {
      if (f->show_t <= 0 && f->scare <= 0) {
        f->show_wait -= dt;
        if (f->show_wait <= 0) fish_begin_show(f);
      }
      f->coin_t -= dt;
      if (f->coin_t <= 0) {
        f->coin_t = rnd(HAPPY_COIN_WAIT_MIN, HAPPY_COIN_WAIT_MAX);
        s_coins++;
        s_happy_coin++;
        spark_add(f->x - 5, f->y - 12, 0, 3, COL_GOLD, 0.9f, -36.0f);
      }
    }

    // 状态优先级：受惊 > 表演 > 深睡 > 空闲（幽灵不表演不深睡）
    uint8_t st = FSTATE_IDLE;
    if (f->scare > 0) st = FSTATE_SCARED;
    else if (!f->ghost && f->show_t > 0) st = FSTATE_SHOW;
    else if (!f->ghost && f->rest_t > 0) st = FSTATE_SLEEP;
    fish_set_state(f, st);
    f->state_t += dt;

    f->food = -1;
    if (!f->ghost) {
      float best = 240.0f * 240.0f;
      for (int k = 0; k < MAX_FOOD; k++) {
        if (!s_food[k].alive) continue;
        const float dx = s_food[k].x - f->x, dy = s_food[k].y - f->y;
        const float d2 = dx * dx + dy * dy;
        if (d2 < best) {
          best = d2;
          f->food = k;
        }
      }
    } else {
      for (int k = 0; k < MAX_FOOD; k++) {  // 幽灵鱼：食物漂到嘴边才吃
        if (!s_food[k].alive) continue;
        const float dx = s_food[k].x - f->x, dy = s_food[k].y - f->y;
        if (dx * dx + dy * dy < 40.0f * 40.0f) {
          eat(i, k);
          break;
        }
      }
    }

    // 目标优先级：食物 > 手指 > 休憩/表演 > 领地 > 群游/性格点 > 随机
    const FishBehav *b = &FISH_KINDS[f->kind].bh;
    f->defend = 0;
    if (f->food >= 0) {
      f->tx = s_food[f->food].x;
      f->ty = s_food[f->food].y;
      f->target = FTARGET_FOOD;
    } else if (s_finger && s_finger_t > 0.6f && !f->ghost) {
      f->tx = (float)s_finger_x;
      f->ty = (float)s_finger_y + 26.0f;
      f->target = FTARGET_FINGER;
    } else if (f->state == FSTATE_SLEEP) {
      // 深睡：在性格点附近慢慢换位置（第 7 项在状态切换处挂休憩表现）
      if (f->target != FTARGET_HOME || s_time > f->t_next ||
          (fabsf(f->tx - f->x) < 24.0f && fabsf(f->ty - f->y) < 24.0f)) {
        f->tx = clampf(f->home_x + rnd(-30.0f, 30.0f), 50.0f, 430.0f);
        f->ty = clampf(f->home_y + rnd(-22.0f, 22.0f), 90.0f, 495.0f);
        f->target = FTARGET_HOME;
        f->t_next = s_time + rnd(5, 10);
      }
    } else if (f->state == FSTATE_SHOW) {
      // 表演：围着开始位置转圈并上下小跳
      const float ang = s_ang * 2.2f + (float)i * 1.3f;
      const float hop = fabsf(sinf(s_ang * 4.0f + (float)i)) * 14.0f;
      f->tx = clampf(f->show_x + cosf(ang) * 38.0f, 50.0f, 430.0f);
      f->ty = clampf(f->show_y + sinf(ang) * 24.0f - hop, 90.0f, 495.0f);
      f->target = FTARGET_HOME;
    } else if (!f->ghost && b->territory >= 0.5f && f->state == FSTATE_IDLE && f->happy > HAPPY_LO) {
      // 圈地盘：绕性格点巡圈，有别的鱼游进领地就贴上去驱赶
      int intr = -1;
      float best = 95.0f * 95.0f;
      for (int j = 0; j < MAX_FISH; j++) {
        const Fish *o = &s_fish[j];
        if (o == f || !o->alive || o->ghost || o->kind == f->kind) continue;
        const float hx = o->x - f->home_x, hy = o->y - f->home_y;
        const float d2 = hx * hx + hy * hy;
        if (d2 < best) {
          best = d2;
          intr = j;
        }
      }
      if (intr >= 0) {
        f->tx = s_fish[intr].x;
        f->ty = s_fish[intr].y;
        f->defend = 1;
      } else {
        const float ang = s_ang * 1.3f + (float)i * 1.7f;
        f->tx = clampf(f->home_x + cosf(ang) * 44.0f, 50.0f, 430.0f);
        f->ty = clampf(f->home_y + sinf(ang) * 24.0f, 90.0f, 495.0f);
      }
      f->target = FTARGET_TERRITORY;
    } else if (s_time > f->t_next || f->target == FTARGET_FOOD || f->target == FTARGET_FINGER ||
               (f->target != FTARGET_SCHOOL && f->target != FTARGET_HOME && fabsf(f->tx - f->x) < 34.0f &&
                fabsf(f->ty - f->y) < 34.0f)) {
      fish_pick_idle_target(f);
    }
    // 夜间沉底：空闲时往沙底上方压，速度另由 night 系数放慢
    if (night > 0.01f && !f->ghost && f->food < 0 && f->state == FSTATE_IDLE &&
        f->target != FTARGET_FINGER) {
      const float low_y =
          clampf(render_sand_top((int)clampf(f->tx, 0, SCR_W - 1)) - 46.0f, 90.0f, 492.0f);
      if (f->ty < low_y) f->ty += (low_y - f->ty) * night;
    }
    if (f->state == FSTATE_SHOW) {
      f->show_fx_t -= dt;
      if (f->show_fx_t <= 0) {
        f->show_fx_t = rnd(0.5f, 0.75f);
        spark_add(f->x - 4, f->y - 14, 1, 2, COL_HEART, 1.2f, -30.0f);
      }
    }

    const float dx = f->tx - f->x, dy = f->ty - f->y;
    const float d = sqrtf(dx * dx + dy * dy) + 0.001f;
    float sp;
    if (f->ghost) sp = 16.0f;
    else if (f->food >= 0) sp = 150.0f * b->chase;
    else if (f->target == FTARGET_FINGER) sp = (38.0f + 30.0f * f->depth) * b->cruise * b->chase;
    else if (f->target == FTARGET_TERRITORY && f->defend) sp = (38.0f + 30.0f * f->depth) * b->cruise * 1.55f;
    else sp = (38.0f + 30.0f * f->depth) * b->cruise;
    if (f->state == FSTATE_SLEEP) sp *= 0.45f;
    if (f->state == FSTATE_SHOW) sp *= 1.25f;
    if (f->happy <= HAPPY_LO && f->food < 0) sp *= HAPPY_LO_SPEED;
    if (f->scare > 0) sp = 300.0f;
    sp *= 1.0f - 0.45f * night;
    float ax = dx / d * sp, ay = dy / d * sp;

    for (int j = 0; j < MAX_FISH; j++) {
      if (j == i || !s_fish[j].alive) continue;
      const float ddx = f->x - s_fish[j].x, ddy = f->y - s_fish[j].y;
      const float dd = ddx * ddx + ddy * ddy;
      if (dd < 3600.0f && dd > 1.0f) {
        const float dn = sqrtf(dd);
        const float k = (60.0f - dn) / 60.0f * 90.0f;
        ax += ddx / dn * k;
        ay += ddy / dn * k;
      }
    }
    // 群游：同种鱼互相吸引，叠加到期望速度上，不覆盖追食/追手指/深睡
    if (b->school > 0.01f && !f->ghost && f->food < 0 && f->target != FTARGET_FINGER &&
        f->state != FSTATE_SLEEP) {
      float sx = 0, sy = 0;
      int sn = 0;
      for (int j = 0; j < MAX_FISH; j++) {
        const Fish *o = &s_fish[j];
        if (o == f || !o->alive || o->ghost || o->kind != f->kind) continue;
        const float ddx = o->x - f->x, ddy = o->y - f->y;
        if (ddx * ddx + ddy * ddy < 190.0f * 190.0f) {
          sx += o->x;
          sy += o->y;
          sn++;
        }
      }
      if (sn) {
        sx = sx / (float)sn - f->x;
        sy = sy / (float)sn - f->y;
        const float td = sqrtf(sx * sx + sy * sy) + 0.001f;
        if (td > 24.0f) {
          const float k = b->school * 60.0f * fminf(1.0f, td / 80.0f);
          ax += sx / td * k;
          ay += sy / td * k;
        }
      }
    }
    if (f->x < 34) ax += (34 - f->x) * 4.0f;
    if (f->x > SCR_W - 34) ax -= (f->x - (SCR_W - 34)) * 4.0f;
    if (f->y < 84) ay += (84 - f->y) * 4.0f;
    if (f->y > 500) ay -= (f->y - 500) * 4.0f;

    const float k = 1.0f - expf(-dt * (f->scare > 0 ? 8.0f : 2.6f));
    f->vx += (ax - f->vx) * k;
    f->vy += (ay - f->vy) * k;
    f->x += f->vx * dt;
    f->y += f->vy * dt;

    const float v = sqrtf(f->vx * f->vx + f->vy * f->vy);
    if (v > 8.0f) {
      float dh = atan2f(f->vy, f->vx) - f->heading;
      while (dh > 3.14159f) dh -= 6.28318f;
      while (dh < -3.14159f) dh += 6.28318f;
      f->heading += dh * (1.0f - expf(-dt * 7.0f));
    }
    f->phase += dt * (3.2f + v * 0.055f);
    if (f->phase >= 6.2831853f) f->phase -= 6.2831853f;

    if (f->food >= 0 && s_food[f->food].alive) {
      const float hx = f->x + cosf(f->heading) * f->len * 0.42f;
      const float hy = f->y + sinf(f->heading) * f->len * 0.42f;
      const float ddx = hx - s_food[f->food].x, ddy = hy - s_food[f->food].y;
      if (ddx * ddx + ddy * ddy < 256.0f) eat(i, f->food);
    }

    if (!f->ghost && (esp_random() & 1023) == 0)
      bubble_add(f->x + cosf(f->heading) * f->len * 0.45f, f->y - 4, 1);
  }
}

static void update_world(float dt) {
  for (int i = 0; i < 3; i++) {
    s_emit_t[i] -= dt;
    if (s_emit_t[i] <= 0) {
      s_emit_t[i] = rnd(0.25f, 0.8f);
      bubble_add(EMIT_X[i] + rnd(-6, 6), render_sand_top((int)EMIT_X[i]) - 6, 1 + esp_random() % 3);
    }
  }
  for (int i = 0; i < MAX_BUBBLE; i++) {
    Bubble *b = &s_bub[i];
    if (!b->alive) continue;
    b->ph += dt * 5.0f;
    b->y += b->vy * dt;
    b->x += sinf(b->ph) * 0.5f;
    if (b->y < s_water_y + 6.0f) b->alive = 0;
  }
  for (int i = 0; i < MAX_FOOD; i++) {
    Food *f = &s_food[i];
    if (!f->alive) continue;
    const float floor = render_sand_top((int)clampf(f->x, 0, SCR_W - 1)) - 5.0f;
    if (f->y < floor) {
      f->ph += dt * 3.0f;
      f->y += f->vy * dt;
      f->x += sinf(f->ph) * 0.35f;
    } else {
      f->rest += dt;
      if (f->rest > 20.0f) {
        f->alive = 0;
        s_water -= 3.0f;
      }
    }
  }
  for (int i = 0; i < MAX_PART; i++) {
    Part *p = &s_part[i];
    p->x += p->vx * dt;
    p->y += p->vy * dt;
    if (p->x < 8) p->x = 472;
    if (p->x > 472) p->x = 8;
    if (p->y < 70) p->y = 510;
    if (p->y > 510) p->y = 70;
  }
  for (int i = 0; i < MAX_RIPPLE; i++) {
    Ripple *r = &s_rip[i];
    if (!r->alive) continue;
    r->r += 170.0f * dt;
    r->life -= dt / 0.6f;
    if (r->life <= 0) r->alive = 0;
  }
  for (int i = 0; i < MAX_SPARK; i++) {
    Spark *s = &s_spk[i];
    if (!s->alive) continue;
    s->y += s->vy * dt;
    s->life -= dt;
    if (s->life <= 0) s->alive = 0;
  }
}

// 警报只在状态切换时响一次：进入饿/水脏/幽灵才提示并响铃，持续期间保持安静；
// 状态恢复正常后再次出现才算新一轮切换
static void update_alerts() {
  bool ghost = false;
  int hungry = 0;
  for (int i = 0; i < MAX_FISH; i++) {
    const Fish *f = &s_fish[i];
    if (!f->alive) continue;
    if (f->ghost) ghost = true;
    else if (f->hunger < ALERT_HUNGRY_LEVEL) hungry++;
  }
  uint8_t st = ALERT_OK;
  if (ghost) st = ALERT_GHOST;
  else if (s_water < ALERT_WATER_LEVEL) st = ALERT_WATER;
  else if (hungry) st = ALERT_HUNGRY;
  if (st == s_alert_state) return;
  s_alert_state = st;
  if (st == ALERT_GHOST) {
    s_alert_cnt++;
    say("变成幽灵", 3.0f);  // 变幽灵那一刻已经播过 SFX_DIE，这里不再叠警报音
  } else if (st == ALERT_WATER) {
    s_alert_cnt++;
    say("水该换了", 3.0f);
    buzzer_sfx(SFX_ALERT);
  } else if (st == ALERT_HUNGRY) {
    s_alert_cnt++;
    say("鱼饿了", 3.0f);
    buzzer_sfx(SFX_ALERT);
  }
}

static void update_stats(float dt) {
  if (s_finger || s_drag) s_idle_t = 0;
  else s_idle_t += dt;
  s_water -= dt * WATER_DECAY;
  if (s_water < 0) s_water = 0;
  const float m = (100.0f - s_water) / 100.0f;
  s_murk = m * m;

  s_coin_t += dt;
  if (s_coin_t > COIN_TICK_SECS) {
    s_coin_t = 0;
    for (int i = 0; i < MAX_FISH; i++) {
      const Fish *f = &s_fish[i];
      if (f->alive && !f->ghost && f->hunger > COIN_HUNGER_MIN && s_water > COIN_WATER_MIN) s_coins++;
    }
  }

  s_alert_t -= dt;
  if (s_alert_t <= 0) {
    s_alert_t = ALERT_CHECK_SECS;
    update_alerts();
    melody_check_ensemble();
  }

  s_save_t += dt;
  if (s_save_t > 600.0f) {  // 保底：没有事件触发也 10 分钟落一次盘
    s_save_t = 0;
    game_save_request();
  }
}

void game_update(float dt) {
  const uint32_t pt0 = xthal_get_ccount();
  s_time += dt;
  s_boot += dt;
  s_ang += dt;
  if (s_ang >= 6.2831853f) s_ang -= 6.2831853f;

  // ---- 开机：黑屏 → 标题 → 注水 → 鱼游进来 ----
  if (s_stage == 0 && s_boot > 0.5f) {
    s_stage = 1;
    say("系统启动", 1.2f);
    buzzer_sfx(SFX_BOOT);
  } else if (s_stage == 1 && s_boot > 1.3f) {
    s_stage = 2;
    say("正在注水", 2.2f);
    buzzer_sfx(SFX_WATER);
  } else if (s_stage == 2 && s_boot > 3.5f) {
    s_stage = 3;
    s_live = true;
    say("点击水面投喂", 4.0f);
  } else if (s_stage == 3 && s_boot > 4.2f) {
    s_stage = 4;
    s_hud = true;
  } else if (s_stage == 4 && s_boot > 9.0f) {
    s_stage = 5;
    say("摇晃设备", 3.5f);
  }

  if (s_boot < 1.3f) {
    s_water_y = WATER_EMPTY;
  } else if (s_boot < 3.5f) {
    const float u = (s_boot - 1.3f) / 2.2f;
    s_water_y = WATER_EMPTY + (WATER_FULL - WATER_EMPTY) * (1.0f - (1.0f - u) * (1.0f - u));
    s_wave = 2.2f;
    s_ray_gain = u * 0.25f;
  } else {
    s_water_y = WATER_FULL;
    s_ray_gain = fminf(1.0f, s_ray_gain + dt * 0.8f);
  }
  s_wave += (1.0f - s_wave) * (1.0f - expf(-dt * 1.4f));

  s_tod += dt / 240.0f;
  if (s_tod >= 1.0f) s_tod -= 1.0f;
  const float night = nightness();
  if (s_light == 0 && s_live) {
    if (night > 0.9f && s_night_prev <= 0.9f) say("晚安", 3.0f);
    if (night < 0.1f && s_night_prev >= 0.1f) say("早安", 3.0f);
  }
  s_night_prev = night;

  const Pal target = s_light == 3 ? PAL_NEON : pal_blend(PAL_DAY, PAL_NIGHT, (int)(night * 256));
  pal_ease(&s_pal, target, 1.0f - expf(-dt * 2.2f));

  if (s_finger) s_finger_t += dt;
  if (s_msg_t > 0) s_msg_t -= dt;
  if (s_card_t > 0) s_card_t -= dt;
  for (int i = 0; i < 4; i++)
    if (s_btn_flash[i] > 0) s_btn_flash[i] -= dt;

  if (s_live) {
    const uint32_t a = xthal_get_ccount();
    update_fish(dt, night);
    const uint32_t b = xthal_get_ccount();
    update_world(dt);
    const uint32_t c = xthal_get_ccount();
    update_stats(dt);
    const uint32_t d = xthal_get_ccount();
    s_gprof[0] += b - a;
    s_gprof[1] += c - b;
    s_gprof[2] += d - c;
  }
  const uint32_t e = xthal_get_ccount();
  if (s_save_dirty && (int32_t)(millis() - s_save_due_ms) >= 0) {
    s_save_dirty = false;
    sv_write_record("auto");
  }
  s_gprof[3] += xthal_get_ccount() - e;
  s_gprof[4] += xthal_get_ccount() - pt0;
}

// ---------------- 压快照 ----------------
static void bin_add(Snapshot *s, int y0, int y1, int type, int idx) {
  if (y1 < y0) return;
  // ISR 直接拷 HUD 缓存的是 y 0..47 和 y 608..639，其余走实时路径。跨在这两条线上的图元
  // 会被劈成两半：缓存那半 8Hz、实时那半跟屏幕同步，点一下内容一变就闪。
  if ((y0 < HUD_CACHE_Y1 && y1 >= HUD_CACHE_Y1) || (y0 < HUD_CACHE_Y2 && y1 >= HUD_CACHE_Y2))
    s_hud_straddle++;
  int b0 = y0 / BIN_LINES, b1 = y1 / BIN_LINES;
  if (b0 < 0) b0 = 0;
  if (b1 > NBLOCKS - 1) b1 = NBLOCKS - 1;
  for (int b = b0; b <= b1; b++) {
    int a = y0 - b * BIN_LINES, c = y1 - b * BIN_LINES;
    if (a < 0) a = 0;
    if (c > BIN_LINES - 1) c = BIN_LINES - 1;
    int mask = 0;
    for (int g = a >> 2; g <= (c >> 2); g++) mask |= 1 << g;
    if (s->bin_n[b] < BIN_CAP)
      s->bin[b][s->bin_n[b]++] = pack_bin(type, idx, mask);
    else render_bin_overflow_inc();
  }
}

static void text_put(Snapshot *s, int x, int y, uint16_t col, int scale, const char *utf8,
                     bool center) {
  const int slot = s->ntext;
  if (slot >= MAX_TEXT) return;
  Cached *c = &s_txt[slot];
  if (strncmp(c->key, utf8, sizeof(c->key) - 1) != 0) {
    strncpy(c->key, utf8, sizeof(c->key) - 1);
    c->key[sizeof(c->key) - 1] = 0;
    int n = 0, w = 0;
    for (const char *p = utf8; *p && n < 20;) {
      int len = 1;
      if ((*p & 0x80) == 0) len = 1;
      else if ((*p & 0xE0) == 0xC0) len = 2;
      else if ((*p & 0xF0) == 0xE0) len = 3;
      else len = 4;
      int g = render_glyph_find(p, len);
      if (g < 0) g = 0;
      c->t.g[n++] = (uint8_t)g;
      w += render_glyph_adv(g) * scale;
      p += len;
    }
    c->t.n = (uint8_t)n;
    c->w = w;
  }
  c->t.x = (int16_t)(center ? x - c->w / 2 : x);
  c->t.y = (int16_t)y;
  c->t.col = col;
  c->t.scale = (uint8_t)scale;
  s->text[slot] = c->t;
  bin_add(s, y, y + GLYPH_CELL_H * scale, P_TEXT, slot);
  s->ntext++;
}

static void bar_put(Snapshot *s, int x, int y, int w, int h, int pct, uint16_t fill, uint16_t back) {
  if (s->nbar >= MAX_BAR) return;
  BarSnap *b = &s->bar[s->nbar];
  b->x = (int16_t)x;
  b->y = (int16_t)y;
  b->w = (int16_t)w;
  b->h = (int16_t)h;
  b->cfill = fill;
  b->cback = back;
  b->pct = (uint8_t)(pct < 0 ? 0 : (pct > 100 ? 100 : pct));
  bin_add(s, y - 1, y + h, P_BAR, s->nbar);
  s->nbar++;
}

static void build_plant(Snapshot *s, int i, float wave) {
  const Plant *p = &s_plant[i];
  PlantSnap *o = &s->plant[s->nplant];
  const float base = render_sand_top((int)clampf(p->x, 0, SCR_W - 1));
  int16_t sx[PLANT_SEG], sy[PLANT_SEG];
  uint8_t sr[PLANT_SEG];
  int y0 = 32767, y1 = -32768;
  for (int k = 0; k < PLANT_SEG; k++) {
    const float u = (float)k * (1.0f / (float)(PLANT_SEG - 1));
    float x, y, r;
    if (p->kind == 1) {  // 石头：横向一串圆盘
      x = p->x - 24.0f + 48.0f * u;
      y = base + 6.0f - 10.0f * sinf(u * 3.14159f);
      r = 5.0f + 9.0f * sinf(u * 3.14159f);
    } else {
      const float sway = sinf(s_ang * 0.9f + p->ph + u * 1.8f) * p->h * 0.11f * u * u * wave;
      x = p->x + sway;
      y = base + 4.0f - u * p->h;
      // 半径按节距取，保证相邻圆盘始终重叠——不重叠就会画成一串散点
      const float sp = p->h / (float)(PLANT_SEG - 1);
      r = sp * (p->kind == 2 ? 0.92f - 0.16f * u : 0.78f - 0.12f * u);
    }
    sx[k] = (int16_t)(x + 0.5f);
    sy[k] = (int16_t)(y + 0.5f);
    sr[k] = (uint8_t)(r < 1 ? 1 : r);
    if (sy[k] - sr[k] - 3 < y0) y0 = sy[k] - sr[k] - 3;
    if (sy[k] + sr[k] + 3 > y1) y1 = sy[k] + sr[k] + 3;
  }
  if (p->kind == 1) {
    o->cbody = rgb565(52, 56, 74);
    o->crim = rgb565(84, 92, 116);
    o->chi = rgb565(112, 122, 152);
    o->glow = 0;
    o->cglow = 0;
    o->cglow_out = 0;
  } else {
    o->cbody = hsv565(p->hue, 0.72f, 0.72f);
    o->crim = hsv565(p->hue, 0.5f, 1.0f);
    o->chi = hsv565(p->hue, 0.3f, 1.0f);
    o->glow = p->kind == 2 ? 4 : 3;  // 珊瑚大一圈，海草 3px
    o->cglow = lerp565(o->cbody, COL_WHITE, 130);
    o->cglow_out = dim565(lerp565(o->cbody, COL_WHITE, 60), 170);
  }
  if (y0 < (int)s_water_y + 6) y0 = (int)s_water_y + 6;  // 注水时只画泡在水里的部分
  if (y0 > y1) return;
  o->y0 = (int16_t)y0;
  o->y1 = (int16_t)y1;
  if (!render_bake_plant(o, sx, sy, sr)) return;
  bin_add(s, y0, y1, P_PLANT, s->nplant);
  s->nplant++;
}

static void build_fish(Snapshot *s, Fish *f) {
  FishSnap *o = &s->fish[s->nfish];
  const uint32_t g0 = xthal_get_ccount();
  const float L = f->len;
  const float dirx = cosf(f->heading), diry = sinf(f->heading);
  float nx = -diry, ny = dirx;
  // 诊断：老规则是「ny > 0 就翻面」。鱼竖着游时 ny 在 0 附近抖，这个判定会一帧一个样。
  if ((ny > 0) != (f->side_naive > 0)) s_side_flip++;
  f->side_naive = ny > 0 ? 1 : -1;
  // 背侧始终朝上：横着游时取朝上的那个垂线。但竖着游时两个垂线一个朝左一个朝右，
  // 没有「朝上」可言，照老规则每帧重新判一次的话，背鳍、高光、眼睛会整条鱼左右翻，
  // 看着就是闪。所以记住上一帧选了哪边，只有明显偏到另一边才换。
  int8_t sgn = f->side ? f->side : 1;
  if (ny * sgn > 0.25f) sgn = -sgn;
  f->side = sgn;
  const float ux = nx * sgn, uy = ny * sgn;
  const float v = sqrtf(f->vx * f->vx + f->vy * f->vy);
  const float swing = 0.55f + 0.45f * fminf(1.0f, v / 120.0f);
  int y0 = 32767, y1 = -32768;

  for (int k = 0; k < SPINE_N; k++) {
    const float u = (float)k * (1.0f / (float)(SPINE_N - 1));
    const float amp = L * (0.018f + 0.15f * u * u) * swing;
    const float off = amp * sinf(f->phase - u * 2.6f);
    const float along = L * (0.42f - 0.84f * u);
    o->sx[k] = (int16_t)(f->x + dirx * along + nx * off + 0.5f);
    o->sy[k] = (int16_t)(f->y + diry * along + ny * off + 0.5f);
    int r = (int)(L * RADIUS[k] + 0.5f);
    // 半弦长表只算到半径 63，外加 3px 光晕后下标不能超，所以半径封在 60
    if (r < 1) r = 1;
    if (r > 60) r = 60;
    o->sr[k] = (uint8_t)r;
    if (o->sy[k] - r - 4 < y0) y0 = o->sy[k] - r - 4;
    if (o->sy[k] + r + 4 > y1) y1 = o->sy[k] + r + 4;
  }

  // 尾鳍：沿脊线末端方向再摆一下
  float tdx = (float)(o->sx[9] - o->sx[8]), tdy = (float)(o->sy[9] - o->sy[8]);
  const float tl = sqrtf(tdx * tdx + tdy * tdy) + 0.001f;
  tdx /= tl;
  tdy /= tl;
  const float sw = 0.5f * sinf(f->phase - 3.2f);
  const float cs = cosf(sw), sn = sinf(sw);
  const float rx = tdx * cs - tdy * sn, ry = tdx * sn + tdy * cs;
  const float px = -ry, py = rx;
  o->fin[0][0][0] = o->sx[9];
  o->fin[0][0][1] = o->sy[9];
  o->fin[0][1][0] = (int16_t)(o->sx[9] + rx * L * 0.30f + px * L * 0.16f);
  o->fin[0][1][1] = (int16_t)(o->sy[9] + ry * L * 0.30f + py * L * 0.16f);
  o->fin[0][2][0] = (int16_t)(o->sx[9] + rx * L * 0.30f - px * L * 0.16f);
  o->fin[0][2][1] = (int16_t)(o->sy[9] + ry * L * 0.30f - py * L * 0.16f);

  // 背鳍
  o->fin[1][0][0] = (int16_t)(o->sx[2] + ux * o->sr[2] * 0.7f);
  o->fin[1][0][1] = (int16_t)(o->sy[2] + uy * o->sr[2] * 0.7f);
  o->fin[1][1][0] = (int16_t)(o->sx[4] + ux * (o->sr[4] + L * 0.15f));
  o->fin[1][1][1] = (int16_t)(o->sy[4] + uy * (o->sr[4] + L * 0.15f));
  o->fin[1][2][0] = (int16_t)(o->sx[6] + ux * o->sr[6] * 0.7f);
  o->fin[1][2][1] = (int16_t)(o->sy[6] + uy * o->sr[6] * 0.7f);

  // 腹鳍：扑动
  const float fl = 0.5f + 0.5f * sinf(f->phase * 1.4f);
  o->fin[2][0][0] = (int16_t)(o->sx[2] - ux * o->sr[2] * 0.6f);
  o->fin[2][0][1] = (int16_t)(o->sy[2] - uy * o->sr[2] * 0.6f);
  o->fin[2][1][0] = (int16_t)(o->sx[3] - ux * (o->sr[3] * 0.6f + L * 0.11f * (0.4f + fl)));
  o->fin[2][1][1] = (int16_t)(o->sy[3] - uy * (o->sr[3] * 0.6f + L * 0.11f * (0.4f + fl)));
  o->fin[2][2][0] = (int16_t)(o->sx[4] - ux * o->sr[4] * 0.6f);
  o->fin[2][2][1] = (int16_t)(o->sy[4] - uy * o->sr[4] * 0.6f);
  for (int k = 0; k < 3; k++) {
    for (int v2 = 0; v2 < 3; v2++) {
      if (o->fin[k][v2][1] < y0) y0 = o->fin[k][v2][1];
      if (o->fin[k][v2][1] > y1) y1 = o->fin[k][v2][1];
    }
    // 边的斜率预先算成 16.16 定点，ISR 里只做一次乘法
    for (int e = 0; e < 3; e++) {
      const int e2 = e == 2 ? 0 : e + 1;
      const int ddx = o->fin[k][e2][0] - o->fin[k][e][0];
      const int ddy = o->fin[k][e2][1] - o->fin[k][e][1];
      o->fin_dx[k][e] = ddy ? (int32_t)(((float)ddx / (float)ddy) * 65536.0f) : 0;
    }
  }

  const float er = L * 0.042f;
  o->ex = (int16_t)(o->sx[1] + ux * o->sr[1] * 0.30f + dirx * L * 0.02f);
  o->ey = (int16_t)(o->sy[1] + uy * o->sr[1] * 0.30f + diry * L * 0.02f);
  {
    // 9px 的小鱼只够画一个 1px 的眼点；再大就至少 2px，不然看不见
    const int emin = L < 20.0f ? 1 : 2;
    int e = (int)er;
    if (e < emin) e = emin;
    if (e > 63) e = 63;  // 半弦长表的下标上限
    o->er = (uint8_t)e;
  }
  // 描边跟着体长走：9px 的鱼半径才 1px，描边会把整个身体吃光，所以不描
  o->rim = L < 16.0f ? 0 : (L < 50.0f ? 1 : (L < 110.0f ? 2 : 3));
  o->glow = (uint8_t)(L < 24.0f ? 0 : (f->depth > 0.55f ? 5 : (f->depth > 0.35f ? 3 : 0)));
  o->nfin = 3;
  o->ghost = f->ghost;

  // ---- 颜色 ----
  const uint32_t g1 = xthal_get_ccount();
  s_gprof[8] += g1 - g0;
  const FishKind &kd = FISH_KINDS[f->kind];
  const uint16_t band_mask = FISH_BAND_MASK[f->kind];
  for (int k = 0; k < SPINE_N; k++) {
    uint16_t c = lerp565(kd.body0, kd.body1, (k * 256) / (SPINE_N - 1));
    if (band_mask & (1 << k)) c = kd.band;
    o->pal[FP_DISC + k] = c;
  }
  o->pal[FP_RIM] = lerp565(kd.rim, COL_WHITE, 88);  // 描边提亮，暗水里轮廓更清楚
  o->pal[FP_HI] = lerp565(kd.hi, COL_WHITE, 48);
  for (int k = 0; k < 3; k++) o->pal[FP_FIN + k] = kd.fin[k];
  o->pal[FP_GLOW] = COL_GLOW;
  o->pal[FP_GLOW_OUT] = COL_GLOW_OUT;
  o->pal[FP_EYE] = COL_WHITE;
  o->pal[FP_PUPIL] = rgb565(8, 12, 28);
  // 心情改发色：开心往白里提亮，低落整体压暗
  if (f->happy >= HAPPY_HI) {
    const int t = (int)((f->happy - HAPPY_HI) * 64.0f / (100.0f - HAPPY_HI));
    for (int k = 0; k < SPINE_N; k++) o->pal[FP_DISC + k] = lerp565(o->pal[FP_DISC + k], COL_WHITE, t);
    for (int k = 0; k < 3; k++) o->pal[FP_FIN + k] = lerp565(o->pal[FP_FIN + k], COL_WHITE, t);
    o->pal[FP_RIM] = lerp565(o->pal[FP_RIM], COL_WHITE, t);
    o->pal[FP_HI] = lerp565(o->pal[FP_HI], COL_WHITE, t);
    o->pal[FP_GLOW] = lerp565(o->pal[FP_GLOW], COL_WHITE, t);
    o->pal[FP_GLOW_OUT] = lerp565(o->pal[FP_GLOW_OUT], COL_WHITE, t);
  } else if (f->happy <= HAPPY_LO) {
    const int k = 150 + (int)(f->happy * 70.0f / HAPPY_LO);
    for (int k2 = 0; k2 < SPINE_N; k2++) o->pal[FP_DISC + k2] = dim565(o->pal[FP_DISC + k2], k);
    for (int k2 = 0; k2 < 3; k2++) o->pal[FP_FIN + k2] = dim565(o->pal[FP_FIN + k2], k);
    o->pal[FP_RIM] = dim565(o->pal[FP_RIM], k);
    o->pal[FP_HI] = dim565(o->pal[FP_HI], k);
    o->pal[FP_GLOW] = dim565(o->pal[FP_GLOW], k);
    o->pal[FP_GLOW_OUT] = dim565(o->pal[FP_GLOW_OUT], k);
  }
  if (f->state == FSTATE_SLEEP) {  // 休憩：整条鱼发色略暗
    for (int k = 0; k < SPINE_N; k++) o->pal[FP_DISC + k] = dim565(o->pal[FP_DISC + k], REST_DIM);
    for (int k = 0; k < 3; k++) o->pal[FP_FIN + k] = dim565(o->pal[FP_FIN + k], REST_DIM);
    o->pal[FP_RIM] = dim565(o->pal[FP_RIM], REST_DIM);
    o->pal[FP_HI] = dim565(o->pal[FP_HI], REST_DIM);
    o->pal[FP_GLOW] = dim565(o->pal[FP_GLOW], REST_DIM);
    o->pal[FP_GLOW_OUT] = dim565(o->pal[FP_GLOW_OUT], REST_DIM);
  }
  if (f->flash > 0) {
    const int t = (int)(fminf(1.0f, f->flash) * 150.0f);
    for (int k = 0; k < SPINE_N; k++) o->pal[FP_DISC + k] = lerp565(o->pal[FP_DISC + k], COL_WHITE, t);
  }
  const int tint = (int)((1.0f - f->depth) * 70.0f);
  if (tint > 0) {
    const int yy = (int)clampf(f->y, 0, SCR_H - 1);
    const uint16_t water = s->rowcol[yy];
    for (int k = 0; k < SPINE_N; k++) o->pal[FP_DISC + k] = lerp565(o->pal[FP_DISC + k], water, tint);
    o->pal[FP_RIM] = lerp565(o->pal[FP_RIM], water, tint);
    o->pal[FP_HI] = lerp565(o->pal[FP_HI], water, tint);
    for (int k = 0; k < 3; k++) o->pal[FP_FIN + k] = lerp565(o->pal[FP_FIN + k], water, tint);
    o->pal[FP_EYE] = lerp565(o->pal[FP_EYE], water, tint);
  }
  if (s_light == 3 && !f->ghost) {  // 霓虹灯模式：亮斑顺着鱼身闪动
    for (int k = 0; k < SPINE_N; k++) {
      const float tw = sinf(s_ang * 4.8f + f->phase * 1.3f + (float)k * 0.85f);
      if (tw > 0.65f) {
        const int t = (int)((tw - 0.65f) / 0.35f * 190.0f);
        o->pal[FP_DISC + k] = lerp565(o->pal[FP_DISC + k], COL_WHITE, t);
      }
    }
    const float fr = sinf(s_ang * 4.8f + f->phase * 1.3f);
    if (fr > 0.65f) o->pal[FP_RIM] = lerp565(o->pal[FP_RIM], COL_WHITE, (int)((fr - 0.65f) / 0.35f * 170.0f));
  }
  if (f->ghost) {
    const uint16_t gc = rgb565(120, 255, 255);
    // 鱼身要给一个明显比水亮的青色：原来的 rgb565(10,32,54) 和水色几乎一样，
    // 整条鱼看着像只有一圈描边的空壳。
    for (int k = 0; k < SPINE_N; k++) o->pal[FP_DISC + k] = rgb565(26, 92, 122);
    o->pal[FP_RIM] = gc;
    o->pal[FP_HI] = gc;
    for (int k = 0; k < 3; k++) o->pal[FP_FIN + k] = rgb565(34, 96, 118);
    o->pal[FP_GLOW] = rgb565(120, 230, 255);
    o->pal[FP_GLOW_OUT] = rgb565(48, 120, 160);
    o->pal[FP_EYE] = rgb565(190, 255, 255);
    o->pal[FP_PUPIL] = rgb565(40, 120, 160);
    const float ngt = nightness();
    if (ngt > 0.01f) {  // 夜里幽灵发光更明显：整体提亮、光晕加宽到最宽档
      const int tb = (int)(ngt * 110.0f);
      for (int k = 0; k < SPINE_N; k++)
        o->pal[FP_DISC + k] = lerp565(o->pal[FP_DISC + k], rgb565(70, 200, 230), tb);
      o->pal[FP_RIM] = lerp565(o->pal[FP_RIM], COL_WHITE, (int)(ngt * 80.0f));
      o->pal[FP_HI] = lerp565(o->pal[FP_HI], COL_WHITE, (int)(ngt * 80.0f));
      o->pal[FP_GLOW] = lerp565(o->pal[FP_GLOW], COL_WHITE, (int)(ngt * 100.0f));
      o->pal[FP_GLOW_OUT] = lerp565(o->pal[FP_GLOW_OUT], rgb565(110, 200, 240), (int)(ngt * 160.0f));
      if (o->glow < 5) o->glow = 5;
    }
  }

  if (y0 < (int)s_water_y + 4) y0 = (int)s_water_y + 4;
  if (y0 > y1) return;
  // 底部 HUD 条带从 608 行起是 ISR 直接拷缓存的，而缓存每秒只重画八次：
  // 鱼身伸进去的话这一截只有 8fps，和上面 43fps 的部分错开，看着就是被横着切掉一条。
  if (y1 >= HUD_CACHE_Y2) s_fish_in_hud++;
  o->y0 = (int16_t)y0;
  o->y1 = (int16_t)y1;
  const uint32_t g2 = xthal_get_ccount();
  s_gprof[9] += g2 - g1;
  const uint16_t pool_before = s->fpool_n;
  const int baked = render_bake_fish(s, o);
  s_gprof[7] += xthal_get_ccount() - g2;
  if (!baked) return;  // 像素池放不下：这条鱼这一帧不画
  s_bk_stat[0] += o->rows;
  s_bk_stat[1] += o->ghost;
  s_bk_stat[2] += o->glow ? 1 : 0;
  s_bk_stat[3] += (uint32_t)(s->fpool_n - pool_before);
  bin_add(s, y0, y1, P_FISH, s->nfish);
  // 诊断：分桶满了会把这格丢掉，鱼身上就缺一条横带。查一遍有没有漏掉的块。
  const uint16_t tag = (uint16_t)((P_FISH << 8) | s->nfish);
  for (int b = y0 / BIN_LINES; b <= y1 / BIN_LINES && b < NBLOCKS; b++) {
    bool found = false;
    for (int k = 0; k < s->bin_n[b]; k++)
      if ((s->bin[b][k] & BIN_PAYLOAD_MASK) == tag) { found = true; break; }
    if (!found) s_fish_band_missing++;
  }
  s->nfish++;
}

void game_build(Snapshot *s, bool skip_hud) {
  const Pal &p = s_pal;

  // ---- 水色 ----
  // 渐变只跟调色板和浑浊度有关，而浑浊度是按秒级慢慢变的：
  // 没必要每帧重算 640 行，把 ISR 的活儿（读同一片内存）挤掉。
  // 表算一次存静态数组，每帧整块拷进当前快照——只在签名变化时写 s->rowcol 的话，
  // 另一块快照会永远停在旧颜色上，两块缓冲一帧新一帧旧地交替，就是闪屏。
  static uint16_t s_rowcol_tab[SCR_H];
  const uint32_t rsig = (uint32_t)p.hud |
                        (((uint32_t)p.wtop << 16) ^ ((uint32_t)p.wbot << 16) ^
                         ((uint32_t)(s_murk * 200.0f) * 2654435761u));
  if (rsig != s_rowcol_sig) {
    s_rowcol_sig = rsig;
    for (int y = 0; y < SCR_H; y++) {
      uint16_t c;
      if (y < TOP_HUD_H || y >= BOT_HUD_Y) {
        c = p.hud;
      } else {
        int t = ((y - TANK_Y0) * 256) / (SAND_Y0 - TANK_Y0);
        t = t < 0 ? 0 : (t > 256 ? 256 : t);
        c = lerp565(p.wtop, p.wbot, t);
        if (s_murk > 0.01f) c = lerp565(c, MURK, (int)(s_murk * 120.0f));
      }
      s_rowcol_tab[y] = c;
    }
  }
  memcpy(s->rowcol, s_rowcol_tab, sizeof(s->rowcol));

  // ---- 水面 ----
  // 240 个采样点每帧各调两次 sinf，是 game_build 里最贵的一项；
  // 换成定点查表（isin64 是 Q7，127 = 1.0），波形一样。
  int smax = 0, smin = SCR_H;
  const int ph1 = (int)(s_time * 17.32f);
  const int ph2 = (int)(s_time * 24.43f);
  const float amp = s_wave / 127.0f;
  for (int x = 0; x < SURF_N; x++) {
    const float w = (2.2f * isin64(x * 458 / 1000 + ph1) + 1.4f * isin64(x * 1750 / 1000 - ph2)) * amp;
    int v = (int)(s_water_y + w + 0.5f);
    if (v < 0) v = 0;
    if (v > SCR_H) v = SCR_H;
    s->surf[x] = (uint16_t)v;
    if (v > smax) smax = v;
    if (v < smin) smin = v;
  }
  s->surf_max = (uint16_t)(smax + 2);
  s->surf_min = (uint16_t)smin;
  // 每行的空气/水面亮线色段存表，ISR 不用再逐行扫 240 个采样点
  {
    int rows = (int)s->surf_max - (int)s->surf_min;
    if (rows > SURF_ROWS) rows = SURF_ROWS;
    for (int r = 0; r < rows; r++) {
      const int y = (int)s->surf_min + r;
      int n = 0, i = 0;
      while (i < SURF_N) {
        const int d = y - (int)s->surf[i];
        const int cls = d < 0 ? 0 : (d <= 1 ? 1 : 2);
        int i2 = i;
        while (i2 + 1 < SURF_N) {
          const int d2 = y - (int)s->surf[i2 + 1];
          if ((d2 < 0 ? 0 : (d2 <= 1 ? 1 : 2)) != cls) break;
          i2++;
        }
        if (cls != 2 && n < SURF_RUNS) {
          s->surf_x0[r][n] = (uint8_t)i;
          s->surf_x1[r][n] = (uint8_t)i2;
          s->surf_air[r][n] = (uint8_t)(cls == 0);
          n++;
        }
        i = i2 + 1;
      }
      s->surf_n[r] = (uint8_t)n;
    }
    for (int r = rows; r < SURF_ROWS; r++) s->surf_n[r] = 0;
  }
  s->surfcol = p.surf;
  s->aircol = p.air;
  s->sandcol = lerp565(p.sand, MURK, (int)(s_murk * 80.0f));

  // ---- 光柱 ----
  for (int i = 0; i < MAX_RAYS; i++) {
    s->ray_cx[i] = (int16_t)(RAY_X[i] + 24.0f * sinf(s_ang * 0.21f + i * 1.9f));
    s->ray_hw[i] = (int16_t)(RAY_W[i] * (0.85f + 0.15f * sinf(s_ang * 0.47f + i * 2.3f)));
    s->ray_lv[i] = (uint8_t)(RAY_LV[i] * s_ray_gain);
  }
  s->ray_slant = (int16_t)(RAY_SLANT * 256.0f);
  s->ray_grow = (int16_t)(RAY_GROW * 256.0f);
  s->raycol = p.ray;
  for (int b = 0; b < NBLOCKS; b++) {
    const int g = 255 - (b * 190) / NBLOCKS;
    s->gain_blk[b] = (uint8_t)(g * s_ray_gain);
  }
  s->scan = 0;

  memset(s->bin_n, 0, sizeof(s->bin_n));
  s->nfish = s->nbubble = s->nfood = s->nplant = s->npart = s->nripple = s->nspark = s->ntext = s->nbar = 0;
  s->fpool_n = 0;

  // ---- 涟漪 ----
  for (int i = 0; i < MAX_RIPPLE; i++) {
    const Ripple *r = &s_rip[i];
    if (!r->alive) continue;
    if (s->nripple >= MAX_RIPPLE) break;
    RippleSnap *o = &s->ripple[s->nripple];
    int rr = (int)r->r;
    if (rr > RIPPLE_RMAX) rr = RIPPLE_RMAX;
    if (rr < 1) rr = 1;
    const int ro = rr + 2;
    const int ri = rr - 2 > 0 ? rr - 2 : 0;
    o->x = (int16_t)r->x;
    o->y = (int16_t)r->y;
    o->r = (int16_t)rr;
    o->w = 2;
    o->c = dim565(p.ray, (int)(r->life * 200.0f));
    o->y0 = (int16_t)(o->y - ro);
    o->rows = (uint8_t)(2 * ro + 1);
    for (int d = 0; d <= 2 * ro; d++) {
      const int dy = d - ro;
      o->ho[d] = (uint8_t)render_isqrt(ro * ro - dy * dy);
      o->hi[d] = (uint8_t)(dy >= -ri && dy <= ri ? render_isqrt(ri * ri - dy * dy) : 0);
    }
    bin_add(s, o->y0, o->y0 + o->rows - 1, P_RIPPLE, s->nripple);
    s->nripple++;
  }

  // ---- 沙底：注水时只有被水淹到才画 ----
  int sand_y0 = SAND_Y0;
  if ((int)s_water_y > sand_y0) sand_y0 = (int)s_water_y;
  bin_add(s, sand_y0, BOT_HUD_Y - 1, P_SAND, 0);

  // ---- 水草 / 石头 ----
  {
    const uint32_t p0 = xthal_get_ccount();
    for (int i = 0; i < MAX_PLANT; i++) build_plant(s, i, s_wave);
    s_gprof[6] += xthal_get_ccount() - p0;
  }

  if (s_live) {
    // ---- 浮游粒子 ----
    for (int i = 0; i < MAX_PART; i++) {
      const Part *pt = &s_part[i];
      if (pt->y < s_water_y + 8) continue;
      if (s->npart >= MAX_PART) break;
      PartSnap *o = &s->part[s->npart];
      o->x = (int16_t)pt->x;
      o->y = (int16_t)pt->y;
      o->sz = 1;
      o->c = dim565(p.ray, (int)(70.0f + 50.0f * sinf(s_ang * 1.3f + pt->ph)));
      bin_add(s, o->y, o->y + 1, P_PART, s->npart);
      s->npart++;
    }

    // ---- 气泡 ----
    const uint16_t bcol = lerp565(p.surf, COL_WHITE, 60);
    for (int i = 0; i < MAX_BUBBLE; i++) {
      const Bubble *b = &s_bub[i];
      if (!b->alive || s->nbubble >= MAX_BUBBLE) continue;
      BubbleSnap *o = &s->bubble[s->nbubble];
      o->x = (int16_t)b->x;
      o->y = (int16_t)b->y;
      o->r = b->r;
      o->c = bcol;
      bin_add(s, o->y - b->r, o->y + b->r, P_BUBBLE, s->nbubble);
      s->nbubble++;
    }

    // ---- 鱼：远的先画 ----
    int order[MAX_FISH], n = 0;
    for (int i = 0; i < MAX_FISH; i++)
      if (s_fish[i].alive) order[n++] = i;
    for (int a = 1; a < n; a++) {
      const int key = order[a];
      int b = a - 1;
      while (b >= 0 && s_fish[order[b]].depth > s_fish[key].depth) {
        order[b + 1] = order[b];
        b--;
      }
      order[b + 1] = key;
    }
    {
      const uint32_t f0 = xthal_get_ccount();
      for (int a = 0; a < n; a++) build_fish(s, &s_fish[order[a]]);
      s_gprof[5] += xthal_get_ccount() - f0;
    }

    // ---- 饲料 ----
    for (int i = 0; i < MAX_FOOD; i++) {
      const Food *f = &s_food[i];
      if (!f->alive || s->nfood >= MAX_FOOD) continue;
      FoodSnap *o = &s->food[s->nfood];
      o->x = (int16_t)f->x;
      o->y = (int16_t)f->y;
      o->r = 3;
      o->c = rgb565(255, 176, 64);
      bin_add(s, o->y - 3, o->y + 3, P_FOOD, s->nfood);
      s->nfood++;
    }

    // ---- 闪光 / 爱心 ----
    for (int i = 0; i < MAX_SPARK; i++) {
      const Spark *sp = &s_spk[i];
      if (!sp->alive || s->nspark >= MAX_SPARK) continue;
      SparkSnap *o = &s->spark[s->nspark];
      o->x = (int16_t)sp->x;
      o->y = (int16_t)sp->y;
      o->kind = sp->kind;
      o->sz = sp->sz;
      const int yy = (int)clampf(sp->y, 0, SCR_H - 1);
      o->c = sp->kind == 1 ? lerp565(sp->c, s->rowcol[yy], (int)((1.0f - fminf(1.0f, sp->life)) * 220.0f))
                           : sp->c;
      const int ssz = sp->sz ? sp->sz : (sp->kind == 1 ? 1 : 2);
      if (sp->kind == 1) bin_add(s, o->y, o->y + 6 * ssz - 1, P_SPARK, s->nspark);
      else bin_add(s, o->y - ssz, o->y + ssz, P_SPARK, s->nspark);
      s->nspark++;
    }
  }

  // ---- 标题（只在注水阶段）----
  if (s_boot < 3.6f) {
    text_put(s, 240, 205, COL_MSG, 3, "赛博鱼缸", true);
    text_put(s, 240, 300, COL_DIM, 1, "CYBER AQUARIUM", true);
    text_put(s, 240, 340, COL_GOLD, 1, s_msg_t > 0 ? s_msg : "", true);
    for (int i = 0; i < 11; i++) text_put(s, 0, 0, 0, 1, "", false);
    return;
  }

  // ---- HUD ----
  // 覆盖面板整行不透明：打开时通知 ISR 跳过被盖区间的底图和底层图元，ISR 先铺满
  // cover_col 再画面板自己的条/字。面板/名字卡每帧都要生成，否则会一帧有一帧没地闪。
  s->cover_y0 = 0;
  s->cover_y1 = 0;
  if (s_panel == PANEL_SETTINGS) {
    s->cover_y0 = SET_Y0;
    s->cover_y1 = BOT_HUD_Y;
  } else if (s_panel == PANEL_CODEX) {
    s->cover_y0 = CODEX_Y0;
    s->cover_y1 = BOT_HUD_Y;
  } else if (s_card_t > 0) {
    s->cover_y0 = CARD_Y0;
    s->cover_y1 = CARD_Y1;
  }
  s->cover_col = COL_PANEL;
  if (skip_hud && s_panel == PANEL_NONE && s_card_t <= 0) return;
  if (!s_hud) {
    text_put(s, 240, 26, COL_GOLD, 1, s_msg_t > 0 ? s_msg : "", true);
    for (int i = 0; i < 13; i++) text_put(s, 0, 0, 0, 1, "", false);
    return;
  }

  int hunger = 0, cnt = 0;
  for (int i = 0; i < MAX_FISH; i++) {
    if (!s_fish[i].alive) continue;
    hunger += (int)s_fish[i].hunger;
    cnt++;
  }
  if (cnt) hunger /= cnt;

  bar_put(s, 62, 12, 100, 14, hunger, COL_HUNGER, COL_BARBACK);
  bar_put(s, 232, 12, 100, 14, (int)s_water, COL_WATER, COL_BARBACK);
  // 底栏同理：按钮原来在 y=602..633，跨在 608 这条线上（上面实时、下面缓存），
  // 点一下按钮高亮，上半截先亮下半截后亮。挪到 609..639，全落在缓存的两块里。
  for (int i = 0; i < 4; i++)
    bar_put(s, i * 120 + 6, 609, 108, 30, 100, s_btn_flash[i] > 0 ? COL_BTN_HI : COL_BTN, COL_BTN);

  char buf[32];
  text_put(s, 10, 2, COL_LABEL, 1, "饥饿", false);
  text_put(s, 176, 2, COL_LABEL, 1, "水质", false);
  text_put(s, 336, 2, COL_LABEL, 1, "金币", false);
  snprintf(buf, sizeof(buf), "%d", s_coins);
  text_put(s, 384, 2, COL_GOLD, 1, buf, false);
  for (int i = 0; i < 4; i++) text_put(s, i * 120 + 60, 612, COL_LABEL, 1, BTN_LABEL[i], true);

  if (s_panel == PANEL_SETTINGS) {  // 设置面板：亮度 / 声音 / 图鉴入口
    const int row_h = SET_ROW2 - SET_Y0;
    text_put(s, 16, SET_Y0 + SET_TXT_DY, COL_LABEL, 2, "亮度", false);
    bar_put(s, SET_SL_X0, SET_Y0 + (row_h - SET_SL_H) / 2, SET_SL_X1 - SET_SL_X0, SET_SL_H,
            (s_bright - BRIGHT_MIN) * 100 / (BRIGHT_MAX - BRIGHT_MIN), COL_BTN_HI, COL_BTN);
    snprintf(buf, sizeof(buf), "%d", s_bright);
    text_put(s, 440, SET_Y0 + SET_TXT_DY, COL_MSG, 2, buf, true);
    text_put(s, 16, SET_ROW2 + SET_TXT_DY, COL_LABEL, 2, "声音", false);
    bar_put(s, SET_SL_X0, SET_ROW2 + (row_h - SET_SW_H) / 2, SET_SW_W, SET_SW_H,
            s_mute ? 0 : 100, COL_BTN_HI, COL_BTN);
    text_put(s, SET_SL_X0 + SET_SW_W / 2, SET_ROW2 + SET_TXT_DY, COL_MSG, 2,
             s_mute ? "关" : "开", true);
    text_put(s, 16, SET_ROW3 + SET_TXT_DY, COL_LABEL, 2, "图鉴", false);
    bar_put(s, SET_SL_X0, SET_ROW3 + (row_h - SET_SW_H) / 2, SET_SW_W, SET_SW_H, 100, COL_BTN, COL_BTN);
    snprintf(buf, sizeof(buf), "%d/%d", codex_count_bits(), CODEX_KINDS);
    text_put(s, SET_SL_X0 + SET_SW_W / 2, SET_ROW3 + SET_TXT_DY, COL_MSG, 2, buf, true);
  }
  if (s_panel == PANEL_CODEX) {  // 图鉴：2 列 × 4 行鱼种卡片
    snprintf(buf, sizeof(buf), "图鉴 %d/%d", codex_count_bits(), CODEX_KINDS);
    text_put(s, 240, CODEX_TITLE_Y, COL_GOLD, 2, buf, true);
    for (int k = 0; k < CODEX_KINDS; k++) {
      const int cx = CODEX_CARD_X0 + (k & 1) * CODEX_CARD_DX;
      const int cy = CODEX_CARD_Y0 + (k >> 1) * CODEX_CARD_DY;
      const bool got = (s_codex_mask & (1u << k)) != 0;
      bar_put(s, cx, cy, CODEX_CARD_W, CODEX_CARD_H, 100, got ? COL_BTN : COL_BARBACK, COL_PANEL);
      if (got) {
        const uint16_t col = lerp565(FISH_KINDS[k].body0, COL_WHITE, 110);
        text_put(s, cx + CODEX_CARD_W / 2, cy + 31, col, 2, FISH_KINDS[k].name, true);
      } else {
        text_put(s, cx + CODEX_CARD_W / 2, cy + 31, COL_DIM, 2, "未发现", true);
      }
    }
  }
  if (s_panel == PANEL_NONE && s_card_t > 0) {  // 首次发现名字卡
    bar_put(s, 60, CARD_Y0 + 20, 360, CARD_Y1 - CARD_Y0 - 40, 100, COL_BTN, COL_PANEL);
    text_put(s, 240, CARD_Y0 + 30, COL_GOLD, 2, "新发现", true);
    const uint16_t col = lerp565(FISH_KINDS[s_card_kind].body0, COL_WHITE, 110);
    text_put(s, 240, CARD_Y0 + 96, col, 2, FISH_KINDS[s_card_kind].name, true);
  }
  // 顶部 HUD 只有前三块（y 0..47）是 ISR 直接拷缓存的，第 4 块走实时路径。
  // 字格高 26，第二行原来放在 y=26，跨到 52——正好骑在 48 这条线上，
  // 上面那截 8Hz、下面那截实时，字被劈成两半，点一下出条消息就闪。
  // 所以第二行压到 y=21，整个字格落在 21..47，全在缓存里。
  text_put(s, 240, 21, COL_MSG, 1, s_msg_t > 0 ? s_msg : "", true);
  snprintf(buf, sizeof(buf), "养鱼 %d 条", cnt);
  text_put(s, 10, 21, COL_DIM, 1, buf, false);
  text_put(s, 448, 21, COL_DIM, 1, LIGHT_LABEL[s_light], true);
  for (int i = 0; i < 2; i++) text_put(s, 0, 0, 0, 1, "", false);
}

// HUD 条带的重建签名：按钮高亮要立刻生效，其余内容按 1/8 秒节流就够。
// 位段互不重叠：低 4 位是 1/8 秒刻度（每刻度 +1，相邻刻度必不同）、bit4..7 按键闪烁、
// bit8 设置面板、bit16..23 亮度、bit24 静音。标志位从 0 变 1 时签名一定会变，缓存立刻重建。
uint32_t game_hud_sig() {
  uint32_t sig = (uint32_t)(s_time * 8.0f) & 0xFu;
  for (int i = 0; i < 4; i++)
    if (s_btn_flash[i] > 0) sig |= 1u << (4 + i);
  if (s_panel != PANEL_NONE) sig |= 1u << 8;
  if (s_card_t > 0) sig |= 1u << 9;
  sig |= (uint32_t)s_bright << 16 | (uint32_t)s_mute << 24;
  return sig;
}

uint32_t game_fish_band_missing() { return s_fish_band_missing; }
void game_fish_states() {
  for (int i = 0; i < MAX_FISH; i++) {
    const Fish &f = s_fish[i];
    if (!f.alive) continue;
    const float v = sqrtf(f.vx * f.vx + f.vy * f.vy);
    Serial.printf("[fishst] %d %s len=%.0f ghost=%d hunger=%.0f happy=%.0f age=%.0f state=%d target=%d "
                  "x=%.0f y=%.0f v=%.0f home=%d defend=%d\n",
                  i, FISH_KINDS[f.kind].name, f.len, (int)f.ghost, f.hunger, f.happy, f.age,
                  (int)f.state, (int)f.target, f.x, f.y, v, (int)FISH_KINDS[f.kind].bh.home,
                  (int)f.defend);
  }
}
uint32_t game_fish_in_hud() { return s_fish_in_hud; }
uint32_t game_side_flip() { return s_side_flip; }
uint32_t game_hud_straddle() { return s_hud_straddle; }
