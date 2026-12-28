// main.c — Lampas 扁方块无线手势遥控器（nRF52840 Pro Micro + LSM6DSVTR, SlimeVR Stacked SPI）
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/pm/device.h>
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
#include <zephyr/drivers/uart.h>
#endif
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>
#include <hal/nrf_gpio.h>
#include <nrfx.h>
#include <string.h>

#include "ble_remote_proto.h"
#include "lsm6dsv_spi.h"
#include "cube_gesture.h"

LOG_MODULE_REGISTER(lampas_cube, LOG_LEVEL_INF);

// 复用 SlimeVR 官方 boards/nordic/promicro_uf2/board.c 的 PRE_KERNEL_1 上电逻辑：
// 必须在 SPI3 驱动初始化之前拉高 P0.17 (VCC, D0H1) 并拉低 P0.20 (GND, H0D1)，
// 否则 SPI 引脚会向未上电的 LSM6DSVTR 倒灌电流导致芯片锁死。
static int board_slimevr_stackedspi_pre_init(void)
{
    nrf_gpio_cfg(NRF_GPIO_PIN_MAP(0, 17), NRF_GPIO_PIN_DIR_OUTPUT,
                 NRF_GPIO_PIN_INPUT_DISCONNECT, NRF_GPIO_PIN_NOPULL,
                 NRF_GPIO_PIN_D0H1, NRF_GPIO_PIN_NOSENSE);
    nrf_gpio_pin_set(NRF_GPIO_PIN_MAP(0, 17));

    nrf_gpio_cfg(NRF_GPIO_PIN_MAP(0, 20), NRF_GPIO_PIN_DIR_OUTPUT,
                 NRF_GPIO_PIN_INPUT_DISCONNECT, NRF_GPIO_PIN_NOPULL,
                 NRF_GPIO_PIN_H0D1, NRF_GPIO_PIN_NOSENSE);
    nrf_gpio_pin_clear(NRF_GPIO_PIN_MAP(0, 20));

    // P0.13 (ProMicro EXT_VCC 控制脚)：按 SlimeVR 官方设为下拉断开
    nrf_gpio_cfg(NRF_GPIO_PIN_MAP(0, 13), NRF_GPIO_PIN_DIR_INPUT,
                 NRF_GPIO_PIN_INPUT_DISCONNECT, NRF_GPIO_PIN_PULLDOWN,
                 NRF_GPIO_PIN_S0S1, NRF_GPIO_PIN_NOSENSE);
    return 0;
}
SYS_INIT(board_slimevr_stackedspi_pre_init, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#define ZEPHYR_USER_NODE DT_PATH(zephyr_user)

static const struct gpio_dt_spec s_imu_int = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, imu_int_gpios);
static const struct gpio_dt_spec s_imu_cs  = GPIO_DT_SPEC_GET(DT_NODELABEL(spi3), cs_gpios);
static const struct gpio_dt_spec s_led     = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, status_led_gpios);
static const struct gpio_dt_spec s_btn     = GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, pair_btn_gpios);

static lsm6dsv_dev_t s_imu = {
    .bus = SPI_DT_SPEC_GET(DT_NODELABEL(lsm6dsv_spi),
                           SPI_OP_MODE_MASTER | SPI_WORD_SET(8) | SPI_TRANSFER_MSB |
                           SPI_MODE_CPOL | SPI_MODE_CPHA,
                           0),
};

static struct gpio_callback s_int_cb;
static struct gpio_callback s_btn_cb;
static K_SEM_DEFINE(s_wake_sem, 0, 1);
static volatile bool s_btn_wake_capture = false; // 进睡/休眠期间由 btn_isr 锁存按键边沿，防止短按被吞
static volatile bool s_btn_wake_edge = false;
static volatile int64_t s_btn_wake_ms = 0;

static uint32_t s_dev_id = 0;
static uint16_t s_seq = 0;
static int64_t  s_mon_until_ms = 0; // 串口 "mon" 诊断输出截止时刻
static bool     s_adv_active = false;
static int64_t  s_adv_stop_at_ms = 0;
static K_MUTEX_DEFINE(s_adv_lock);

// 静止 15 秒后进入低功耗监听模式；活跃态 100Hz 无阻塞采样确保旋转线性跟手、掀边零漏检
#define IDLE_SLEEP_MS            15000
#define SAMPLE_PERIOD_MS         10
#define BTN_DEBOUNCE_MS          25      // P0.06 机械触点软件消抖
#define ADV_INTERVAL_20MS        0x0020  // 32 * 0.625ms = 20ms
#define ADV_BURST_ROT_MS         150
#define ADV_BURST_IMPORTANT_MS   260     // 翻面开关/掀边/按键等单次关键事件加长广播，抵御调光后 Wi-Fi 突发干扰
#define ADV_BURST_PAIR_MS        1000    // 配对广播加长至 1000ms（与 CH592F 旋钮对齐，穿透配网页 Wi-Fi 突发）
#define IMPORTANT_GUARD_MS       130     // 关键离散事件（翻面/掀边/按键）至少独占广播 130ms，不被旋转覆盖

static void adv_stop_work_fn(struct k_work *work)
{
    ARG_UNUSED(work);
    k_mutex_lock(&s_adv_lock, K_FOREVER);
    if (s_adv_active && k_uptime_get() >= s_adv_stop_at_ms) {
        bt_le_adv_stop();
        s_adv_active = false;
    }
    k_mutex_unlock(&s_adv_lock);
}
static K_WORK_DELAYABLE_DEFINE(s_adv_stop_work, adv_stop_work_fn);

static void led_off_work_fn(struct k_work *work)
{
    ARG_UNUSED(work);
    if (gpio_is_ready_dt(&s_led)) {
        gpio_pin_set_dt(&s_led, 0);
    }
}
static K_WORK_DELAYABLE_DEFINE(s_led_off_work, led_off_work_fn);

static void imu_int_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    ARG_UNUSED(dev);
    ARG_UNUSED(cb);
    ARG_UNUSED(pins);
    k_sem_give(&s_wake_sem);
}

static void btn_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    ARG_UNUSED(dev);
    ARG_UNUSED(cb);
    ARG_UNUSED(pins);
    if (s_btn_wake_capture && !s_btn_wake_edge) {
        s_btn_wake_edge = true;
        s_btn_wake_ms = k_uptime_get();
    }
    k_sem_give(&s_wake_sem);
}

static void led_pulse(int ms)
{
    if (!gpio_is_ready_dt(&s_led)) return;
    gpio_pin_set_dt(&s_led, 1);
    k_work_reschedule(&s_led_off_work, K_MSEC(ms));
}

// 非阻塞发送 BLE 无连接广播：不阻塞 100Hz 陀螺仪采样，彻底消除连续旋转时的角度漏采与不均
static int send_remote_cmd(uint8_t cmd, int8_t arg)
{
    uint8_t mfg[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_frame_t f = {
        .dev_id = s_dev_id,
        .seq    = ++s_seq,
        .cmd    = cmd,
        .arg    = arg,
    };
    ble_remote_encode(&f, mfg);

    const struct bt_data ad[] = {
        BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg, sizeof(mfg)),
    };
    k_mutex_lock(&s_adv_lock, K_FOREVER);
    int rc;
    if (s_adv_active) {
        rc = bt_le_adv_update_data(ad, ARRAY_SIZE(ad), NULL, 0);
    } else {
        // Legacy ADV_NONCONN_IND，显式 20ms 间隔（0x0020 * 0.625ms = 20ms）
        const struct bt_le_adv_param param =
            BT_LE_ADV_PARAM_INIT(0, ADV_INTERVAL_20MS, ADV_INTERVAL_20MS, NULL);
        rc = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), NULL, 0);
        if (rc == 0) s_adv_active = true;
    }
    if (rc == 0) {
        int burst_ms = (cmd == BLE_REMOTE_CMD_PAIR)
                           ? ADV_BURST_PAIR_MS
                           : ((cmd == BLE_REMOTE_EVT_FLAT_ROT || cmd == BLE_REMOTE_EVT_TILT_ROT)
                                  ? ADV_BURST_ROT_MS
                                  : ADV_BURST_IMPORTANT_MS);
        s_adv_stop_at_ms = k_uptime_get() + burst_ms;
        k_work_reschedule(&s_adv_stop_work, K_MSEC(burst_ms));
    }
    k_mutex_unlock(&s_adv_lock);
    if (rc != 0) {
        LOG_ERR("ble adv tx failed: %d", rc);
        return rc;
    }

    LOG_INF("TX id=%08X seq=%u cmd=0x%02X arg=%d", s_dev_id, s_seq, cmd, (int)arg);
    led_pulse(cmd == BLE_REMOTE_CMD_PAIR ? 120 : 25);
    return 0;
}

static int board_hw_init(void)
{
    // P0.17 (VCC) 和 P0.20 (GND) 已在 PRE_KERNEL_1 按 SlimeVR board.c 上电，这里仅初始化 LED/INT/SW0
    if (gpio_is_ready_dt(&s_led)) {
        gpio_pin_configure_dt(&s_led, GPIO_OUTPUT_INACTIVE);
    }

    // 等待 LSM6DSVTR 上电稳定
    k_msleep(50);

    // 2. 配置 IMU INT1 (P0.02) 上升沿中断
    if (!gpio_is_ready_dt(&s_imu_int)) {
        LOG_ERR("IMU INT GPIO not ready");
        return -ENODEV;
    }
    int rc = gpio_pin_configure_dt(&s_imu_int, GPIO_INPUT);
    if (rc != 0) return rc;
    rc = gpio_pin_interrupt_configure_dt(&s_imu_int, GPIO_INT_EDGE_TO_ACTIVE);
    if (rc != 0) return rc;
    gpio_init_callback(&s_int_cb, imu_int_isr, BIT(s_imu_int.pin));
    rc = gpio_add_callback(s_imu_int.port, &s_int_cb);
    if (rc != 0) return rc;

    // 3. 可选配对按键 (P0.06)
    if (gpio_is_ready_dt(&s_btn)) {
        int brc = gpio_pin_configure_dt(&s_btn, GPIO_INPUT);
        if (brc == 0) brc = gpio_pin_interrupt_configure_dt(&s_btn, GPIO_INT_EDGE_TO_ACTIVE);
        if (brc == 0) {
            gpio_init_callback(&s_btn_cb, btn_isr, BIT(s_btn.pin));
            brc = gpio_add_callback(s_btn.port, &s_btn_cb);
        }
        if (brc != 0) {
            LOG_WRN("SW0 button init failed (%d)", brc);
        }
    }
    return 0;
}

// 进入超低功耗休眠：LSM6DSV 切 30Hz LP1 + (INT1_WU | INT1_6D)，挂起 SPIM3（触发 Errata 195 关断）并锁高 CS。
// 返回 0 表示已就绪可睡；非 0 表示 SPI 切换失败，调用方严禁进入 K_FOREVER 死睡。
static int enter_imu_sleep(void)
{
    s_btn_wake_edge = false;
    s_btn_wake_capture = true;

    int rc = lsm6dsv_set_sleep(&s_imu);
    if (rc != 0) {
        s_btn_wake_capture = false;
        LOG_ERR("lsm6dsv_set_sleep failed (%d), aborting sleep", rc);
        return rc;
    }
    int pm_rc = pm_device_action_run(s_imu.bus.bus, PM_DEVICE_ACTION_SUSPEND);
    if (pm_rc != 0 && pm_rc != -EALREADY) {
        LOG_WRN("SPIM3 suspend failed (%d)", pm_rc);
    }
    // spim_suspend 会将 CS 切回高阻断开，显式输出非激活态（高电平）防 LSM6DSV CS 浮空漏电或误入 I2C
    if (gpio_is_ready_dt(&s_imu_cs)) {
        (void)gpio_pin_configure_dt(&s_imu_cs, GPIO_OUTPUT_INACTIVE);
    }
    k_sem_reset(&s_wake_sem);
    // 竞态兜底：若切休眠 200ms 窗内发生按键边沿、INT1 已拉高锁存或按键仍被按下，立即触发唤醒
    if (s_btn_wake_edge
        || (gpio_is_ready_dt(&s_imu_int) && gpio_pin_get_dt(&s_imu_int) > 0)
        || (gpio_is_ready_dt(&s_btn) && gpio_pin_get_dt(&s_btn) > 0)) {
        k_sem_give(&s_wake_sem);
    }
    return 0;
}

static void exit_imu_sleep(void)
{
    int pm_rc = pm_device_action_run(s_imu.bus.bus, PM_DEVICE_ACTION_RESUME);
    if (pm_rc != 0 && pm_rc != -EALREADY) {
        LOG_ERR("SPIM3 resume failed (%d)", pm_rc);
    }
    int rc = lsm6dsv_set_active(&s_imu);
    if (rc != 0) {
        LOG_ERR("lsm6dsv_set_active failed (%d)", rc);
    }
    s_btn_wake_capture = false;
}

// USB 串口命令轮询：发送 "dfu" 直接重启进入 Adafruit UF2 Bootloader（仅调试构建启用）
static void poll_usb_commands(void)
{
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
    static char line[32];
    static size_t pos = 0;

    if (!device_is_ready(uart)) return;
    unsigned char ch;
    while (uart_poll_in(uart, &ch) == 0) {
        if (ch == '\r' || ch == '\n') {
            line[pos] = '\0';
            if (pos > 0) {
                if (strcmp(line, "dfu") == 0 || strcmp(line, "DFU") == 0) {
                    printk("Entering UF2 DFU bootloader...\r\n");
                    k_msleep(50);
                    NRF_POWER->GPREGRET = 0x57u; // Adafruit nRF52 UF2 Bootloader 魔数
                    NVIC_SystemReset();
                } else if (strcmp(line, "info") == 0) {
                    printk("LampasCube dev_id=0x%08X seq=%u\r\n", s_dev_id, s_seq);
                } else if (strcmp(line, "mon") == 0) {
                    s_mon_until_ms = k_uptime_get() + 10000;
                    k_sem_give(&s_wake_sem); // 强制从休眠唤醒进入 120Hz 活跃态
                    printk("MON start 10s (120Hz active)\r\n");
                }
                pos = 0;
            }
        } else if (pos + 1 < sizeof(line)) {
            line[pos++] = (char)ch;
        }
    }
#endif
}

int main(void)
{
    int rc = board_hw_init();
    if (rc != 0) {
        LOG_ERR("Hardware init failed (%d)", rc);
        return rc;
    }

    s_dev_id = NRF_FICR->DEVICEID[0];
    if (s_dev_id == 0) s_dev_id = 0x43554245u; // "CUBE"

    rc = bt_enable(NULL);
    if (rc != 0) {
        LOG_ERR("bt_enable failed (%d)", rc);
        return rc;
    }

    rc = lsm6dsv_init(&s_imu);
    while (rc != 0) {
        printk("LSM6DSVTR init failed rc=%d\r\n", rc);
        // 慢速清晰闪灯（300ms 亮 / 300ms 灭，每组间隔 2s）：2次=0x00, 3次=0xFF, 4次=其他ID, 1次=SPI错
        int blinks = (rc == -2) ? 2 : ((rc == -3) ? 3 : ((rc == -4) ? 4 : 1));
        for (int b = 0; b < blinks; b++) {
            led_pulse(300);
            k_msleep(600);   // 300ms 亮 + 300ms 灭，避免闪灯码粘连成长亮
        }
        k_msleep(2000);
        rc = lsm6dsv_init(&s_imu);
    }

    LOG_INF("Lampas Cube ready (dev_id=0x%08X)", s_dev_id);
    led_pulse(60);

    cube_gesture_t gest;
    cube_gesture_init(&gest);
    bool sleeping = false;

    // SW0 (P0.06) 按键状态机：带 25ms 消抖；短按切单/双路、双击切预设、长按 5s 配对
    bool btn_raw_last = false;
    bool btn_debounced = false;
    int64_t btn_change_ms = 0;
    bool btn_prev = false;
    bool btn_long_fired = false;
    int64_t btn_down_ms = 0;
    int     btn_clicks = 0;
    int64_t btn_last_rel_ms = 0;
    int     imu_read_errs = 0;

    // 旋转步数聚合（65ms 窗口）：既保持 100Hz 无阻塞精确积分，又避免快拧时覆盖尚未被台灯扫到的前帧
    uint8_t rot_pend_cmd = 0;
    int     rot_pend_arg = 0;
    int64_t rot_last_tx_ms = 0;
    int64_t important_guard_until_ms = 0;

    while (1) {
        poll_usb_commands();

        if (sleeping) {
            // 纯事件驱动休眠：靠 LSM6DSV 硬件 INT1_WU (运动) + INT1_6D (60° 慢翻换面) 与 SW0 按键唤醒，
            // 期间 SPIM3 完全挂起、CPU 零轮询唤醒（仅调试开启 USB 时保留 500ms 串口命令检查，不唤醒 SPI）。
#if IS_ENABLED(CONFIG_USB_DEVICE_STACK)
            int wrc = k_sem_take(&s_wake_sem, K_MSEC(500));
            poll_usb_commands();
            if (wrc != 0 && k_uptime_get() >= s_mon_until_ms) {
                continue;
            }
#else
            k_sem_take(&s_wake_sem, K_FOREVER);
#endif
            exit_imu_sleep();
            sleeping = false;
            gest.last_activity_ms = k_uptime_get();
            // 补偿休眠唤醒 40ms 建立期间完成的短按（或仍在按住的长按），避免首按被吞
            if (s_btn_wake_edge) {
                int64_t wake_ms = s_btn_wake_ms;
                s_btn_wake_edge = false;
                bool still_held = gpio_is_ready_dt(&s_btn) && (gpio_pin_get_dt(&s_btn) > 0);
                if (still_held) {
                    btn_raw_last = true;
                    btn_debounced = true;
                    btn_prev = true;
                    btn_down_ms = wake_ms;
                    btn_long_fired = false;
                } else {
                    btn_clicks++;
                    btn_last_rel_ms = k_uptime_get();
                    if (btn_clicks >= 2) {
                        btn_clicks = 0;
                        rot_pend_arg = 0;
                        send_remote_cmd(BLE_REMOTE_EVT_BTN_DBLCLICK, 0);
                        important_guard_until_ms = btn_last_rel_ms + IMPORTANT_GUARD_MS;
                    }
                }
            }
            LOG_INF("Woke from IMU sleep");
        }

        int64_t now = k_uptime_get();

        // 处理 SW0 (P0.06) 按键（25ms 软件消抖）：短按 1 下切单/双路 / 双击下一预设 / 长按 5s 配对
        if (gpio_is_ready_dt(&s_btn)) {
            bool raw = (gpio_pin_get_dt(&s_btn) > 0);
            if (raw != btn_raw_last) {
                btn_raw_last = raw;
                btn_change_ms = now;
            }
            if (raw != btn_debounced && (now - btn_change_ms) >= BTN_DEBOUNCE_MS) {
                btn_debounced = raw;
            }
            bool pressed = btn_debounced;
            if (pressed || btn_clicks > 0) {
                gest.last_activity_ms = now; // 按键连击/长按配对期间禁止超时休眠
            }
            if (pressed && !btn_prev) {
                btn_down_ms = now;
                btn_long_fired = false;
            } else if (pressed && btn_prev && !btn_long_fired) {
                if ((now - btn_down_ms) >= 5000) {
                    btn_long_fired = true;
                    btn_clicks = 0;
                    rot_pend_arg = 0;
                    send_remote_cmd(BLE_REMOTE_CMD_PAIR, 0);
                    important_guard_until_ms = now + IMPORTANT_GUARD_MS;
                }
            } else if (!pressed && btn_prev) {
                if (!btn_long_fired && (now - btn_down_ms) >= 30 && (now - btn_down_ms) < 800) {
                    btn_clicks++;
                    btn_last_rel_ms = now;
                    if (btn_clicks >= 2) {
                        btn_clicks = 0;
                        rot_pend_arg = 0;
                        send_remote_cmd(BLE_REMOTE_EVT_BTN_DBLCLICK, 0);
                        important_guard_until_ms = now + IMPORTANT_GUARD_MS;
                    }
                }
            } else if (!pressed && btn_clicks == 1 && (now - btn_last_rel_ms) >= 320) {
                btn_clicks = 0;
                rot_pend_arg = 0;
                send_remote_cmd(BLE_REMOTE_EVT_BTN_CLICK, 0);
                important_guard_until_ms = now + IMPORTANT_GUARD_MS;
            }
            btn_prev = pressed;
        }

        lsm6dsv_data_t d;
        if (lsm6dsv_read_ag(&s_imu, &d) == 0) {
            imu_read_errs = 0;
            cube_sample_t s = {
                .ax = d.ax, .ay = d.ay, .az = d.az,
                .gx = d.gx, .gy = d.gy, .gz = d.gz,
                .single_tap = false,
                .now_ms = k_uptime_get(),
            };
            cube_action_t act;
            if (cube_gesture_update(&gest, &s, &act)) {
                if (act.cmd == BLE_REMOTE_EVT_FLAT_ROT || act.cmd == BLE_REMOTE_EVT_TILT_ROT) {
                    if (rot_pend_cmd != 0 && rot_pend_cmd != act.cmd) {
                        rot_pend_arg = 0; // 模式切换时丢弃旧模式尾步，不背靠背抢占广播槽
                    }
                    rot_pend_cmd = act.cmd;
                    rot_pend_arg += act.arg;
                    if (rot_pend_arg > 20)  rot_pend_arg = 20;
                    if (rot_pend_arg < -20) rot_pend_arg = -20;
                } else {
                    rot_pend_arg = 0; // 关键事件优先直接发送，避免前包被微秒级覆盖
                    send_remote_cmd(act.cmd, act.arg);
                    important_guard_until_ms = s.now_ms + IMPORTANT_GUARD_MS;
                }
            }
            if (s.az < -0.35f) {
                // 已倒扣朝向背面时立即丢弃未发出的旋转尾包，避免调光后立刻翻面关灯被尾包干扰
                rot_pend_arg = 0;
            }
            if (rot_pend_arg != 0
                && s.now_ms >= important_guard_until_ms
                && (s.now_ms - rot_last_tx_ms) >= 65) {
                send_remote_cmd(rot_pend_cmd, (int8_t)rot_pend_arg);
                rot_pend_arg = 0;
                rot_last_tx_ms = s.now_ms;
            }
            if (s.now_ms < s_mon_until_ms) {
                static int mon_cnt = 0;
                if (++mon_cnt >= 10) { // 每 100ms 输出姿态/角速度与掀边状态
                    printk("az=%d lpf=%d flk=%u face=%d g=[%d,%d,%d]\r\n",
                           (int)(d.az * 1000.0f), (int)(gest.az_lpf * 1000.0f),
                           (unsigned)gest.flick_state, (int)gest.stable_face,
                           (int)d.gx, (int)d.gy, (int)d.gz);
                    mon_cnt = 0;
                }
            }
            if (s.now_ms >= s_mon_until_ms && cube_gesture_idle_ms(&gest, s.now_ms) >= IDLE_SLEEP_MS) {
                LOG_INF("Idle %dms -> IMU low-power sleep", IDLE_SLEEP_MS);
                if (enter_imu_sleep() == 0) {
                    sleeping = true;
                    continue;
                }
                // 进睡失败：退避 2s 再试，避免死睡或 10ms 频率刷错误日志
                gest.last_activity_ms = s.now_ms - IDLE_SLEEP_MS + 2000;
            }
        } else if ((++imu_read_errs % 100) == 1) {
            LOG_WRN("lsm6dsv_read_ag failed (%d consecutive)", imu_read_errs);
        }

        k_msleep(SAMPLE_PERIOD_MS);
    }
    return 0;
}
