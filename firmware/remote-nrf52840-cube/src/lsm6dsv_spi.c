// lsm6dsv_spi.c — LSM6DSVTR SPI 寄存器驱动（遵循 ST DS14006 数据手册）
#include "lsm6dsv_spi.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(lsm6dsv, LOG_LEVEL_INF);

// LSM6DSVTR 关键寄存器地址
#define REG_WHO_AM_I          0x0Fu
#define REG_CTRL1             0x10u
#define REG_CTRL2             0x11u
#define REG_CTRL3             0x12u
#define REG_CTRL6             0x15u
#define REG_CTRL8             0x17u
#define REG_OUTX_L_G          0x22u
#define REG_WAKE_UP_SRC       0x45u
#define REG_TAP_SRC           0x46u
#define REG_FUNCTIONS_ENABLE  0x50u
#define REG_TAP_CFG0          0x56u
#define REG_TAP_CFG1          0x57u
#define REG_TAP_CFG2          0x58u
#define REG_TAP_THS_6D        0x59u
#define REG_TAP_DUR           0x5Au
#define REG_WAKE_UP_THS       0x5Bu
#define REG_WAKE_UP_DUR       0x5Cu
#define REG_MD1_CFG           0x5Eu

#define LSM6DSV_WHO_AM_I_VAL  0x70u

// 灵敏度换算系数（FS_XL = ±4g -> 0.122 mg/LSB，直拍顶面 1~3g 不饱和削顶；FS_G = ±1000dps -> 35 mdps/LSB）
#define ACCEL_SENS_4G         0.000122f
#define GYRO_SENS_1000DPS     0.035f

static int reg_write(lsm6dsv_dev_t *dev, uint8_t reg, uint8_t val)
{
    uint8_t tx[2] = { (uint8_t)(reg & 0x7Fu), val };
    const struct spi_buf buf = { .buf = tx, .len = sizeof(tx) };
    const struct spi_buf_set tx_set = { .buffers = &buf, .count = 1 };
    return spi_write_dt(&dev->bus, &tx_set);
}

static int reg_read(lsm6dsv_dev_t *dev, uint8_t reg, uint8_t *dst, size_t len)
{
    if (len == 0 || len > 16) return -EINVAL;
    // nRF52840 EasyDMA SPIM 使用单块连续 RAM 缓冲区最可靠
    uint8_t tx[17] = {0};
    uint8_t rx[17] = {0};
    tx[0] = (uint8_t)(reg | 0x80u);

    const struct spi_buf tx_buf = { .buf = tx, .len = 1 + len };
    const struct spi_buf rx_buf = { .buf = rx, .len = 1 + len };
    const struct spi_buf_set tx_set = { .buffers = &tx_buf, .count = 1 };
    const struct spi_buf_set rx_set = { .buffers = &rx_buf, .count = 1 };

    int rc = spi_transceive_dt(&dev->bus, &tx_set, &rx_set);
    if (rc == 0) {
        for (size_t i = 0; i < len; i++) {
            dst[i] = rx[1 + i];
        }
    }
    return rc;
}

int lsm6dsv_init(lsm6dsv_dev_t *dev)
{
    if (!spi_is_ready_dt(&dev->bus)) {
        LOG_ERR("SPI bus not ready");
        return -ENODEV;
    }

    uint8_t who = 0;
    // 先做一次 dummy 读确保 LSM6DSV 从 I2C/I3C 自动锁定到 SPI 模式
    (void)reg_read(dev, REG_WHO_AM_I, &who, 1);
    k_msleep(2);
    int rc = reg_read(dev, REG_WHO_AM_I, &who, 1);
    if (rc != 0) {
        LOG_ERR("WHO_AM_I read failed: %d", rc);
        return rc;
    }
    if (who != LSM6DSV_WHO_AM_I_VAL) {
        LOG_ERR("Unexpected WHO_AM_I: 0x%02X (expected 0x70)", who);
        return (who == 0x00u) ? -2 : ((who == 0xFFu) ? -3 : -4);
    }
    LOG_INF("LSM6DSVTR detected (WHO_AM_I=0x%02X)", who);

    // 软复位
    rc = reg_write(dev, REG_CTRL3, 0x01u);
    if (rc != 0) return rc;
    k_msleep(20);

    // BDU=1 (bit6) + IF_INC=1 (bit2)
    rc = reg_write(dev, REG_CTRL3, 0x44u);
    if (rc != 0) return rc;

    // 量程：Gyro ±1000 dps (CTRL6=0x03)，Accel ±4g (CTRL8=0x01，直拍顶面不削顶，Tap 步进 125mg/格)
    rc = reg_write(dev, REG_CTRL6, 0x03u);
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_CTRL8, 0x01u);
    if (rc != 0) return rc;

    // 仅启用 Wake-up 中断（关闭硬件 Tap，活跃态切 120Hz 省电且彻底免疫敲桌误触）
    rc = reg_write(dev, REG_TAP_CFG0, 0x01u);       // LIR=1 (bit0)，不开启 Tap 轴
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_WAKE_UP_THS, 0x03u);    // SINGLE_DOUBLE_TAP=0, WK_THS=3 (~187.5mg @ ±4g，防敲桌误醒)
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_WAKE_UP_DUR, 0x00u);
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_FUNCTIONS_ENABLE, 0x80u); // INTERRUPTS_ENABLE=1
    if (rc != 0) return rc;

    return lsm6dsv_set_active(dev);
}

int lsm6dsv_set_active(lsm6dsv_dev_t *dev)
{
    // 先屏蔽 INT1 切换 ODR，等待滤波器稳定并清空切换瞬态锁存
    int rc = reg_write(dev, REG_MD1_CFG, 0x00u);
    if (rc != 0) return rc;
    // Accel 120 Hz High-Perf (0x06，功耗较 1920Hz 大降) + Gyro 60 Hz High-Perf (0x05)
    rc = reg_write(dev, REG_CTRL1, 0x06u);
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_CTRL2, 0x05u);
    if (rc != 0) return rc;
    k_msleep(25);
    uint8_t dummy = 0;
    (void)reg_read(dev, REG_TAP_SRC, &dummy, 1);
    (void)reg_read(dev, REG_WAKE_UP_SRC, &dummy, 1);
    return reg_write(dev, REG_MD1_CFG, 0x20u);      // 仅 INT1_WU (bit5)
}

int lsm6dsv_set_sleep(lsm6dsv_dev_t *dev)
{
    // 先屏蔽 INT1，切到 30 Hz Low-Power 1 并等待 200ms (~6 采样周期) 让唤醒高通滤波器完全稳定，
    // 清空瞬态锁存后再仅使能 INT1_WU，彻底根除 15 秒循环假唤醒
    int rc = reg_write(dev, REG_MD1_CFG, 0x00u);
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_CTRL2, 0x00u);
    if (rc != 0) return rc;
    rc = reg_write(dev, REG_CTRL1, 0x44u);
    if (rc != 0) return rc;
    k_msleep(200);
    uint8_t dummy = 0;
    (void)reg_read(dev, REG_TAP_SRC, &dummy, 1);
    (void)reg_read(dev, REG_WAKE_UP_SRC, &dummy, 1);
    return reg_write(dev, REG_MD1_CFG, 0x20u);      // 休眠仅开 INT1_WU（30Hz 下硬件 Tap 无效）
}

int lsm6dsv_read_ag(lsm6dsv_dev_t *dev, lsm6dsv_data_t *out)
{
    uint8_t raw[12];
    int rc = reg_read(dev, REG_OUTX_L_G, raw, sizeof(raw));
    if (rc != 0) return rc;

    int16_t gx = (int16_t)((uint16_t)raw[0]  | ((uint16_t)raw[1]  << 8));
    int16_t gy = (int16_t)((uint16_t)raw[2]  | ((uint16_t)raw[3]  << 8));
    int16_t gz = (int16_t)((uint16_t)raw[4]  | ((uint16_t)raw[5]  << 8));
    int16_t ax = (int16_t)((uint16_t)raw[6]  | ((uint16_t)raw[7]  << 8));
    int16_t ay = (int16_t)((uint16_t)raw[8]  | ((uint16_t)raw[9]  << 8));
    int16_t az = (int16_t)((uint16_t)raw[10] | ((uint16_t)raw[11] << 8));

    out->gx = (float)gx * GYRO_SENS_1000DPS;
    out->gy = (float)gy * GYRO_SENS_1000DPS;
    out->gz = (float)gz * GYRO_SENS_1000DPS;
    out->ax = (float)ax * ACCEL_SENS_4G;
    out->ay = (float)ay * ACCEL_SENS_4G;
    out->az = (float)az * ACCEL_SENS_4G;
    return 0;
}

int lsm6dsv_read_events(lsm6dsv_dev_t *dev, bool *single_tap, bool *wake_up, uint8_t *raw_tap)
{
    uint8_t src[2] = {0};
    int rc = reg_read(dev, REG_WAKE_UP_SRC, src, sizeof(src));
    if (rc != 0) return rc;
    if (wake_up)    *wake_up    = (src[0] & 0x08u) != 0;   // WU_IA
    if (single_tap) *single_tap = (src[1] & 0x20u) != 0;   // SINGLE_TAP
    if (raw_tap)    *raw_tap    = src[1];
    return 0;
}
