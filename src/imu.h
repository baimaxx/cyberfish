#pragma once
#include <stdint.h>

bool imu_init();
bool imu_read(float *ax, float *ay, float *az);  // 单位 g
