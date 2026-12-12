#pragma once

// I2C 总线只有一条，主循环（触摸/IMU）和蜂鸣器任务（跑在另一个核）都要用，必须互斥。
void i2c_init();
void i2c_lock();
void i2c_unlock();
