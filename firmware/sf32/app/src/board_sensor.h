#pragma once

#include <stdbool.h>
#include <stdint.h>

struct rt_i2c_bus_device;
enum board_revision { BOARD_PENDING, BOARD_A0, BOARD_A1 };
enum board_revision board_revision(void);
bool board_i2c2_ready(void);
struct rt_i2c_bus_device *board_i2c2_bus(void);
void board_i2c2_lock(void);
void board_i2c2_unlock(void);
void board_probe(void);
bool board_is_a3(void);
bool board_imu_on_vout1(void);
int32_t board_imu_retry_ticks(void);
void board_imu_retry_on_release(void);
void board_imu_init_pending(void);
bool board_imu_ready(void);
bool board_imu_int1_connected(void);
void board_imu_power_down(void);
bool board_imu_start(unsigned hz, bool gyro);
bool board_imu_sample(int16_t axes[6]);
void board_imu_stop(void);
