#pragma once
#include <stdint.h>
#include "snap.h"

void game_init();
void game_update(float dt);
void game_build(Snapshot *s, bool skip_hud);  // 主循环每帧填一次快照；HUD 没变时跳过 HUD 图元
void game_wipe_save();        // 清空存档并重启，回到出厂状态
void game_apply_mute();       // 把存下来的静音设置应用到蜂鸣器
uint8_t game_brightness();    // 存下来的屏幕亮度（百分比）
void game_toggle_screen();    // 关屏/亮屏（BOOT 键）
bool game_screen_on();
float game_tod();             // 一天里的时刻 0..1（调试用）
float game_night();           // 夜色程度 0..1（调试用）
void game_set_tod(float t);   // 跳到指定时刻（调试用）
void game_toggle_mute();      // 串口调试用：切换静音
void game_save_request();     // 事件触发保存：去抖 2 秒后落盘（连续操作合并成一次写）
void game_save_now();         // 串口调试用：立刻存一次
// 临时性能埋点：out[10] 主循环各段耗时（周期数），reset=true 读完清零
void game_prof(uint32_t *out, bool reset);
void game_bake_stat(uint32_t *out, bool reset);
void game_save_erase();       // 串口调试用：擦掉裸存档区
void game_debug_roll_kind();               // 串口调试用：把活着的鱼的品种全部重新随机
void game_debug_set_kind(int which, int kind);  // 串口调试用：把指定槽位的鱼设成指定品种
void game_debug_set_len(int which, float len);  // 串口调试用：把指定槽位的鱼设成指定体长
void game_debug_set_happy(int which, float happy);  // 串口调试用：把指定槽位的鱼设成指定心情
void game_debug_set_hunger(int which, float hunger);  // 串口调试用：把指定槽位的鱼设成指定饥饿

void game_touch_down(int x, int y);
void game_touch_move(int x, int y);
void game_touch_up();
void game_shake(float strength);

int game_fish_alive();
int game_coins();
int game_food_count();              // 诊断：当前场上的鱼食颗数
uint32_t game_happy_coin();         // 诊断：高心情吐出的金币累计
uint32_t game_alert_count();        // 诊断：警报（状态切换）累计响过几次
int game_melody_count();            // 诊断：已发现旋律条数
int game_ensemble_found();          // 诊断：五声合奏是否已触发过
int game_codex_count();             // 诊断：图鉴已发现鱼种数
int game_codex_all();               // 诊断：图鉴 8 种集齐彩蛋是否已触发
void game_debug_melody_seq(const char *buf);  // 串口调试用：模拟吃食音序（"0 1 2 0"）或 "c" 清空已发现
void game_debug_codex(const char *buf);  // 串口调试用：图鉴状态 / "c" 清空 / 数字强制孵化 / "b<k>" 指定购买
uint32_t game_hud_sig();  // HUD 内容变了就换一个值，主循环据此重画 HUD 条带
uint32_t game_fish_band_missing();  // 诊断：有鱼的绘制格没进某个 16 行块的分桶表
void game_fish_states();           // 调试：打印每条鱼的品种/体长/幽灵态/饥饿度
uint32_t game_fish_in_hud();        // 诊断：鱼身伸进了 ISR 直接拷 HUD 缓存的那几行
uint32_t game_side_flip();          // 诊断：背侧朝向按老规则这一帧翻了的次数
uint32_t game_hud_straddle();       // 诊断：跨在 HUD 缓存边界上的图元数
