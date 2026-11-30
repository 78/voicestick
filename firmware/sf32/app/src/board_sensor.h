#pragma once

#include <stdbool.h>
#include <stdint.h>

enum board_revision { BOARD_PENDING, BOARD_A0, BOARD_A1 };
enum board_revision board_revision(void);
void board_probe(void);
bool board_imu_ready(void);
bool board_imu_start(unsigned hz, bool gyro);
bool board_imu_sample(int16_t axes[6]);
void board_imu_stop(void);
