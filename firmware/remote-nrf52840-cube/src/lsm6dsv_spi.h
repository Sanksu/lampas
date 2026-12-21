// lsm6dsv_spi.h — 精简 LSM6DSVTR Zephyr SPI 驱动（支持 6 轴读取 + 运动唤醒中断 INT1_WU）
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/spi.h>

typedef struct {
    struct spi_dt_spec bus;
} lsm6dsv_dev_t;

typedef struct {
    float ax, ay, az;   // g
    float gx, gy, gz;   // dps
} lsm6dsv_data_t;

// 复位并校验 WHO_AM_I (0x70)，配置 ±4g / ±1000dps 与运动 Wake-up 中断到 INT1（硬件 Tap 已关闭）
int lsm6dsv_init(lsm6dsv_dev_t *dev);

// 切换至活跃模式（120 Hz Accel + 120 Hz Gyro，用于手势追踪）
int lsm6dsv_set_active(lsm6dsv_dev_t *dev);

// 切换至超低功耗监听模式（30 Hz 低功耗 Accel + Gyro 关断，仅靠 Wake-up 唤醒）
int lsm6dsv_set_sleep(lsm6dsv_dev_t *dev);

// 一次性突发读取 6 轴加速度 (g) 与角速度 (dps)
int lsm6dsv_read_ag(lsm6dsv_dev_t *dev, lsm6dsv_data_t *out);

// 读取并清除锁存的唤醒/事件标志（硬件 Tap 已关闭；single_tap / raw_tap 仅保留接口兼容，可为 NULL）
int lsm6dsv_read_events(lsm6dsv_dev_t *dev, bool *single_tap, bool *wake_up, uint8_t *raw_tap);
