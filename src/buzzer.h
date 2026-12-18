#pragma once

// 蜂鸣器挂在 TCA9554 上，翻转一次要走一次 I2C（约 100us），
// 所以音调放在独立任务里跑，不占主循环。
void buzzer_init();
void buzzer_sfx(int id);

// 抢占式单音：打断正在响的音效立刻弹这个音。用来把鱼缸当乐器弹——
// 连点时后来的音顶掉前面的，手感才跟得上。
void buzzer_note(int hz, int ms);

// 静音开关：打开后所有音效直接丢弃，蜂鸣器不再出声
void buzzer_set_mute(bool m);
bool buzzer_muted();

// 正在出声：主循环别直接抢 I2C，否则每次翻转的耗时会忽长忽短
bool buzzer_busy();

// 出声时向蜂鸣器任务借总线：请求后等 buzzer_bus_hold() 变 true 才能轮询，用完调 release。
// 任务只会在两个音之间让出，所以不会把半个周期拉长。
void buzzer_bus_request();
bool buzzer_bus_hold();
void buzzer_bus_release();

enum {
  SFX_ALERT = 0,
  SFX_BTN,
  SFX_SHAKE,
  SFX_DIE,
  SFX_REVIVE,
  SFX_BOOT,
  SFX_MARIO,  // 开机注水：超级玛丽开场
  SFX_LEVEL,
  SFX_ODE,  // 欢乐颂开头，孵化新鱼时放
  SFX_TWINKLE,   // 吃食旋律彩蛋：小星星
  SFX_TIGER,     // 吃食旋律彩蛋：两只老虎
  SFX_ARP_UP,    // 吃食旋律彩蛋：五声上行
  SFX_ARP_DOWN,  // 吃食旋律彩蛋：五声下行
  SFX_ENSEMBLE,  // 五条鱼音高凑齐一组：五声合奏
  SFX_KIND0,     // 图鉴首次发现：各品种专属小旋律
  SFX_KIND1,
  SFX_KIND2,
  SFX_KIND3,
  SFX_KIND4,
  SFX_KIND5,
  SFX_KIND6,
  SFX_KIND7,
  SFX_CODEX,     // 图鉴 8 种集齐彩蛋
  SFX_COUNT
};
