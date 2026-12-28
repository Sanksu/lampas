// hal_ch592f.c — CH592F HAL 实现（WCH CH59x EVT SDK / TMOS / GAPRole Broadcaster / LowPower Sleep）
//
// 目标芯片：WCH CH592F（RISC-V RV32IMAC, BLE 5.4）
// 引脚映射：PB14=EC11_A, PB15=EC11_B, PB13=EC11_BUTTON（低有效、片内上拉），PA8=可选状态 LED
// 宿主机编译（未定义 CH59X_EVT_SDK）时退化为空桩，保证纯 C11 语法与测试零依赖。
#include "hal_ch592f.h"
#include <string.h>

#ifdef CH59X_EVT_SDK

#include "CONFIG.h"
#include "HAL.h"

// WCH BLE 协议栈必需的 4 字节对齐内存池（由 BLE/HAL/MCU.c 引用）
__attribute__((aligned(4))) uint32_t MEM_BUF[BLE_MEMHEAP_SIZE / 4];

#if defined(BLE_MAC) && (BLE_MAC == TRUE)
const uint8_t MacAddr[6] = { 0x84, 0xC2, 0xE4, 0x03, 0x02, 0x02 };
#endif

// ---- 引脚位掩码 ----
#define EC11_A_MASK     (1u << CH592_PIN_EC11_A)
#define EC11_B_MASK     (1u << CH592_PIN_EC11_B)
#define EC11_AB_MASK    (EC11_A_MASK | EC11_B_MASK)
#define EC11_KEY_MASK   (1u << CH592_PIN_EC11_KEY)
#define EC11_ALL_MASK   (EC11_AB_MASK | EC11_KEY_MASK)
#define LED_PIN_MASK    (1u << CH592_PIN_LED)

// ---- BLE 广播参数：20ms 间隔（32 * 0.625ms = 20ms，37/38/39 全信道 ADV_NONCONN_IND）----
#define KNOB_ADV_INTERVAL_UNITS     32u

// ---- TMOS 任务事件位 ----
#define KNOB_EVT_START_DEVICE       0x0001u
#define KNOB_EVT_STOP_ADV           0x0002u
#define KNOB_EVT_LED_OFF            0x0004u
#define KNOB_EVT_KEEP_AWAKE         0x0008u
#define KNOB_EVT_GPIO_WAKE          0x0010u   // GPIO 唤醒中断置位，阻断 TMOS 在进睡窗口误入 LowPower

// 活跃态每 2ms（3 * 625us = 1.875ms）保活一次：小于 WAKE_UP_RTC_MAX_TIME + SLEEP_RTC_MIN_TIME，
// 使 TMOS 在交互活跃期内不进入 LowPower_Sleep；空闲休眠时停止该事件即可立刻进入 ~1.5uA Sleep。
#define KNOB_KEEP_AWAKE_TICKS       MS1_TO_SYSTEM_TIME(2)

// ---- ISR 捕获的正交状态环缓冲（32 深度，2 的幂）----
#define AB_RING_SIZE                32u
#define AB_RING_MASK                (AB_RING_SIZE - 1u)

static volatile uint8_t  s_ab_ring[AB_RING_SIZE];
static volatile uint8_t  s_ab_head = 0;
static volatile uint8_t  s_ab_tail = 0;
static volatile uint8_t  s_gpio_woke = 0;

// ---- 按键软件消抖（无硬件滤波电容时防止 60MHz 高频轮询被机械微抖打断 5s 长按）----
#define BTN_DEBOUNCE_PRESS_MS       20
#define BTN_DEBOUNCE_RELEASE_MS     35

// ---- TMOS / BLE 状态 ----
static tmosTaskID s_knob_task_id = INVALID_TASK_ID;
static volatile bool s_gap_started = false;
static volatile gapRole_States_t s_gap_state = GAPROLE_INIT;
static bool s_adv_active = false;
static bool s_adv_pending_start = false;
static bool s_led_active = false;
static volatile bool s_awake = false;
static bool s_btn_debounced = false;
static bool s_btn_raw_last = false;
static int64_t s_btn_change_ms = 0;
static uint8_t s_adv_data[16] = {
    15u, GAP_ADTYPE_MANUFACTURER_SPECIFIC,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

// ---- 单调 64-bit RTC 周期累加器（处理 RTC_MAX_COUNT 回绕）----
static uint32_t s_rtc_last_cyc = 0;
static uint64_t s_rtc_total_cyc = 0;

static inline bool read_btn_raw(void)
{
    return (R32_PB_PIN & EC11_KEY_MASK) == 0u;
}

static void led_hw_set(bool on)
{
#if CH592_LED_ENABLE
  #if CH592_LED_ACTIVE_LOW
    if (on) GPIOA_ResetBits(LED_PIN_MASK);
    else    GPIOA_SetBits(LED_PIN_MASK);
  #else
    if (on) GPIOA_SetBits(LED_PIN_MASK);
    else    GPIOA_ResetBits(LED_PIN_MASK);
  #endif
#else
    (void)on;
#endif
}

// 按 PB15/PB14/PB13 当前物理电平动态将中断边沿设为“相反边沿”（高->下降沿，低->上升沿）。
// 调用方须已关闭全局中断；返回 true 表示电平稳定且已清除中断标志，false 表示仍在快速抖动。
static bool arm_ec11_wakeup_irqs_locked(void)
{
    for (int retry = 0; retry < 4; retry++) {
        uint32_t port = R32_PB_PIN;
        GPIOB_ITModeCfg(EC11_A_MASK,   (port & EC11_A_MASK)   ? GPIO_ITMode_FallEdge : GPIO_ITMode_RiseEdge);
        GPIOB_ITModeCfg(EC11_B_MASK,   (port & EC11_B_MASK)   ? GPIO_ITMode_FallEdge : GPIO_ITMode_RiseEdge);
        GPIOB_ITModeCfg(EC11_KEY_MASK, (port & EC11_KEY_MASK) ? GPIO_ITMode_FallEdge : GPIO_ITMode_RiseEdge);
        GPIOB_ClearITFlagBit(EC11_ALL_MASK);
        if (((R32_PB_PIN ^ port) & EC11_ALL_MASK) == 0u) return true;
    }
    return false;
}

static void arm_ec11_wakeup_irqs(void)
{
    uint32_t irq_status;
    SYS_DisableAllIrq(&irq_status);
    (void)arm_ec11_wakeup_irqs_locked();
    SYS_RecoverIrq(irq_status);
}

static void broadcaster_state_cb(gapRole_States_t newState)
{
    s_gap_state = newState;
    if (newState == GAPROLE_STARTED) {
        uint8_t own_addr[6];
        GAPRole_GetParameter(GAPROLE_BD_ADDR, own_addr);
        GAP_ConfigDeviceAddr(ADDRTYPE_STATIC, own_addr);
        s_gap_started = true;
    } else if (newState == GAPROLE_WAITING && s_adv_pending_start) {
        s_adv_pending_start = false;
        GAPRole_SetParameter(GAPROLE_ADVERT_DATA, sizeof(s_adv_data), s_adv_data);
        uint8_t en = TRUE;
        GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
        s_adv_active = true;
    }
#if defined(DEBUG)
    PRINT("GAP state=%d\n", (int)newState);
#endif
}

static gapRolesBroadcasterCBs_t s_broadcaster_cbs = {
    broadcaster_state_cb,
    NULL
};

static uint16_t knob_tmos_process_event(uint8_t task_id, uint16_t events)
{
    (void)task_id;

    if (events & SYS_EVENT_MSG) {
        uint8_t *msg = tmos_msg_receive(s_knob_task_id);
        if (msg != NULL) {
            tmos_msg_deallocate(msg);
        }
        return (uint16_t)(events ^ SYS_EVENT_MSG);
    }

    if (events & KNOB_EVT_START_DEVICE) {
        GAPRole_BroadcasterStartDevice(&s_broadcaster_cbs);
        return (uint16_t)(events ^ KNOB_EVT_START_DEVICE);
    }

    if (events & KNOB_EVT_STOP_ADV) {
        s_adv_pending_start = false;
        if (s_adv_active) {
            uint8_t en = FALSE;
            GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
            s_adv_active = false;
        }
        return (uint16_t)(events ^ KNOB_EVT_STOP_ADV);
    }

    if (events & KNOB_EVT_LED_OFF) {
        led_hw_set(false);
        s_led_active = false;
        return (uint16_t)(events ^ KNOB_EVT_LED_OFF);
    }

    if (events & KNOB_EVT_KEEP_AWAKE) {
        if (s_awake) {
            tmos_start_task(s_knob_task_id, KNOB_EVT_KEEP_AWAKE, KNOB_KEEP_AWAKE_TICKS);
        }
        return (uint16_t)(events ^ KNOB_EVT_KEEP_AWAKE);
    }

    if (events & KNOB_EVT_GPIO_WAKE) {
        return (uint16_t)(events ^ KNOB_EVT_GPIO_WAKE);
    }

    return 0;
}

// GPIOB 中断（驻留 RAM，不调用 Flash 代码）：捕获每一拍正交边沿并即时翻转相反沿极性
__INTERRUPT
__HIGH_CODE
void GPIOB_IRQHandler(void)
{
    uint16_t flags = R16_PB_INT_IF;
    if (flags & EC11_ALL_MASK) {
        uint32_t port = R32_PB_PIN;
        uint8_t ab = (uint8_t)(((port & EC11_A_MASK) ? 2u : 0u) |
                               ((port & EC11_B_MASK) ? 1u : 0u));

        uint8_t next = (uint8_t)((s_ab_head + 1u) & AB_RING_MASK);
        if (next != s_ab_tail) {
            s_ab_ring[s_ab_head] = ab;
            s_ab_head = next;
        }

        // 实时切换为当前电平的相反边沿（高电平->下降沿，低电平->上升沿），并复读防弹跳锁死
        for (int retry = 0; retry < 4; retry++) {
            if (port & EC11_A_MASK)   R32_PB_CLR |= EC11_A_MASK;
            else                      R32_PB_OUT |= EC11_A_MASK;

            if (port & EC11_B_MASK)   R32_PB_CLR |= EC11_B_MASK;
            else                      R32_PB_OUT |= EC11_B_MASK;

            if (port & EC11_KEY_MASK) R32_PB_CLR |= EC11_KEY_MASK;
            else                      R32_PB_OUT |= EC11_KEY_MASK;

            R16_PB_INT_IF = (uint16_t)(flags & EC11_ALL_MASK);
            uint32_t check = R32_PB_PIN;
            if (((check ^ port) & EC11_ALL_MASK) == 0u) break;
            port = check;
        }
        s_gpio_woke = 1u;
        if (!s_awake && s_knob_task_id != INVALID_TASK_ID) {
            // 仅在休眠切入/等待态置位 TMOS 事件阻断误睡；运行期无 Flash 擦写
            tmos_set_event(s_knob_task_id, KNOB_EVT_GPIO_WAKE);
        }
    }
}

void hal_ch592_init(void)
{
#if defined(DCDC_ENABLE) && (DCDC_ENABLE == TRUE)
    PWR_DCDCCfg(ENABLE);
#endif
    SetSysClock(CLK_SOURCE_PLL_60MHz);

    // 默认全部未使用引脚上拉输入，避免休眠浮空漏电；外部 32k 晶振 (PA10/PA11) 不得开上拉
#if defined(CLK_OSC32K) && (CLK_OSC32K == 0)
    GPIOA_ModeCfg(GPIO_Pin_All & ~(GPIO_Pin_10 | GPIO_Pin_11), GPIO_ModeIN_PU);
#else
    GPIOA_ModeCfg(GPIO_Pin_All, GPIO_ModeIN_PU);
#endif
    GPIOB_ModeCfg(GPIO_Pin_All, GPIO_ModeIN_PU);

#if defined(DEBUG) && (DEBUG == Debug_UART1)
    GPIOA_SetBits(GPIO_Pin_9);
    GPIOA_ModeCfg(GPIO_Pin_9, GPIO_ModeOut_PP_5mA);
    UART1_DefInit();
#endif

#if CH592_LED_ENABLE
    led_hw_set(false);
    GPIOA_ModeCfg(LED_PIN_MASK, GPIO_ModeOut_PP_5mA);
#endif

    // 初始化 WCH BLE 协议栈、RTC、TMOS 与 Broadcaster 角色
    CH59x_BLEInit();
    HAL_Init();
    GAPRole_BroadcasterInit();

    s_rtc_last_cyc = RTC_GetCycle32k();
    s_rtc_total_cyc = 0;

    s_knob_task_id = TMOS_ProcessEventRegister(knob_tmos_process_event);

    // 仅按需突发广播：上电默认关闭广播，事件类型为 Legacy ADV_NONCONN_IND
    uint8_t adv_en = FALSE;
    uint8_t adv_type = GAP_ADTYPE_ADV_NONCONN_IND;
    uint8_t adv_ch = GAP_ADVCHAN_ALL;
    GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(adv_en), &adv_en);
    GAPRole_SetParameter(GAPROLE_ADV_EVENT_TYPE, sizeof(adv_type), &adv_type);
    GAPRole_SetParameter(GAPROLE_ADV_CHANNEL_MAP, sizeof(adv_ch), &adv_ch);
    GAPRole_SetParameter(GAPROLE_ADVERT_DATA, sizeof(s_adv_data), s_adv_data);

    // 20ms 广播间隔（32 * 0.625ms）
    uint16_t adv_int = KNOB_ADV_INTERVAL_UNITS;
    GAP_SetParamValue(TGAP_DISC_ADV_INT_MIN, adv_int);
    GAP_SetParamValue(TGAP_DISC_ADV_INT_MAX, adv_int);

    // 启动 Broadcaster 并推进 TMOS 完成 GAP 初始化
    s_gap_started = false;
    tmos_set_event(s_knob_task_id, KNOB_EVT_START_DEVICE);
    for (uint32_t guard = 0; !s_gap_started && guard < 200000u; guard++) {
        TMOS_SystemProcess();
    }
#if defined(DEBUG)
    if (!s_gap_started) {
        PRINT("WARN: GAP broadcaster init timeout\n");
    }
#endif

    // 配置 EC11 三引脚：PB14=A, PB15=B, PB13=BUTTON
    // A/B 外部已有上拉电阻时用浮空输入防叠加漏电；
    // KEY 按键常态开路，始终启用片内上拉（空闲零漏电，避免 KY-040 等无 SW 上拉电阻的模块浮空误判按下）
#if CH592_EC11_USE_INT_PU
    GPIOB_ModeCfg(EC11_AB_MASK, GPIO_ModeIN_PU);
#else
    GPIOB_ModeCfg(EC11_AB_MASK, GPIO_ModeIN_Floating);
#endif
    GPIOB_ModeCfg(EC11_KEY_MASK, GPIO_ModeIN_PU);
    DelayMs(2);
    s_btn_raw_last = read_btn_raw();
    s_btn_debounced = s_btn_raw_last;
    s_btn_change_ms = hal_ch592_uptime_ms();
    arm_ec11_wakeup_irqs();
    PFIC_EnableIRQ(GPIO_B_IRQn);
    PWR_PeriphWakeUpCfg(ENABLE, RB_SLP_GPIO_WAKE, Long_Delay);

    // 启动阶段保持唤醒态，完成首轮初始化与上电双闪确认
    s_awake = true;
    tmos_start_task(s_knob_task_id, KNOB_EVT_KEEP_AWAKE, KNOB_KEEP_AWAKE_TICKS);

#if defined(DEBUG)
    PRINT("Lampas Knob CH592F ready (uid=0x%08lX, PB14=A PB15=B PB13=BTN_PU)\n",
          (unsigned long)hal_ch592_get_uid32());
#endif
#if CH592_LED_ENABLE
    led_hw_set(true);
    DelayMs(40);
    led_hw_set(false);
    DelayMs(80);
#endif
    hal_ch592_led_pulse(40u);
}

__HIGH_CODE
void hal_ch592_poll(void)
{
    TMOS_SystemProcess();
}

uint32_t hal_ch592_get_uid32(void)
{
    uint8_t mac[6] = { 0 };
    GetMACAddress(mac);
    uint32_t id = (uint32_t)mac[0]
                | ((uint32_t)mac[1] << 8)
                | ((uint32_t)mac[2] << 16)
                | ((uint32_t)mac[3] << 24);
    return id ? id : 0x4B4E4F42u; // "KNOB"
}

int64_t hal_ch592_uptime_ms(void)
{
    uint32_t cyc = RTC_GetCycle32k();
    uint32_t delta = (cyc >= s_rtc_last_cyc)
                         ? (cyc - s_rtc_last_cyc)
                         : ((uint32_t)RTC_MAX_COUNT - s_rtc_last_cyc + cyc);
    s_rtc_last_cyc = cyc;
    s_rtc_total_cyc += (uint64_t)delta;
    return (int64_t)((s_rtc_total_cyc * 1000ULL) / (uint64_t)CAB_LSIFQ);
}

bool hal_ch592_pop_ab(uint8_t *out_ab)
{
    if (s_ab_tail == s_ab_head) return false;
    if (out_ab) *out_ab = s_ab_ring[s_ab_tail];
    s_ab_tail = (uint8_t)((s_ab_tail + 1u) & AB_RING_MASK);
    return true;
}

uint8_t hal_ch592_read_ab(void)
{
    uint32_t port = R32_PB_PIN;
    uint8_t a = (port & EC11_A_MASK) ? 1u : 0u;
    uint8_t b = (port & EC11_B_MASK) ? 1u : 0u;
    return (uint8_t)((a << 1) | b);
}

bool hal_ch592_read_btn(void)
{
    bool raw = read_btn_raw();
    int64_t now = hal_ch592_uptime_ms();
    if (raw != s_btn_raw_last) {
        s_btn_raw_last = raw;
        s_btn_change_ms = now;
    }
    if (raw != s_btn_debounced) {
        int64_t wait_ms = raw ? BTN_DEBOUNCE_PRESS_MS : BTN_DEBOUNCE_RELEASE_MS;
        if ((now - s_btn_change_ms) >= wait_ms) {
            s_btn_debounced = raw;
        }
    }
    return s_btn_debounced;
}

void hal_ch592_ble_adv_burst(const uint8_t mfg14[14], uint16_t duration_ms)
{
    s_adv_data[0] = 15u;                              // AD Length = 1 (Type) + 14 (Payload)
    s_adv_data[1] = GAP_ADTYPE_MANUFACTURER_SPECIFIC; // 0xFF
    memcpy(&s_adv_data[2], mfg14, 14u);

    if (s_adv_active && s_gap_state == GAPROLE_ADVERTISING) {
        // 广播进行中优先原位更新净荷，避免快拧时反复启停射频
        bStatus_t rc = GAP_UpdateAdvertisingData(s_knob_task_id, TRUE,
                                                 (uint16_t)sizeof(s_adv_data), s_adv_data);
        if (rc != SUCCESS) {
            uint8_t en = FALSE;
            s_adv_pending_start = true;
            GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
            s_adv_active = false;
        }
    } else if (!s_adv_active && s_gap_state == GAPROLE_ADVERTISING) {
        // 上一次停播仍在异步收尾中，等 GAPROLE_WAITING 回调到达立即用新净荷重启
        s_adv_pending_start = true;
    } else {
        s_adv_pending_start = false;
        GAPRole_SetParameter(GAPROLE_ADVERT_DATA, sizeof(s_adv_data), s_adv_data);
        uint8_t en = TRUE;
        GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
        s_adv_active = true;
    }

    if (duration_ms < 20u) duration_ms = 20u;
    tmos_stop_task(s_knob_task_id, KNOB_EVT_STOP_ADV);
    tmos_start_task(s_knob_task_id, KNOB_EVT_STOP_ADV, MS1_TO_SYSTEM_TIME(duration_ms));

#if defined(DEBUG)
    PRINT("TX cmd=0x%02X arg=%d dur=%ums\n",
          (unsigned)mfg14[9], (int)(int8_t)mfg14[10], (unsigned)duration_ms);
#endif
}

void hal_ch592_led_pulse(uint16_t ms)
{
#if CH592_LED_ENABLE
    if (ms == 0u) return;
    led_hw_set(true);
    s_led_active = true;
    tmos_stop_task(s_knob_task_id, KNOB_EVT_LED_OFF);
    tmos_start_task(s_knob_task_id, KNOB_EVT_LED_OFF, MS1_TO_SYSTEM_TIME(ms));
#else
    (void)ms;
#endif
}

bool hal_ch592_can_sleep(void)
{
    if (s_adv_active || s_adv_pending_start || s_led_active) return false;
    if (s_ab_head != s_ab_tail) return false;
    bool raw_btn = read_btn_raw();
    if (raw_btn || s_btn_debounced || raw_btn != s_btn_raw_last) return false;
    return true;
}

__HIGH_CODE
void hal_ch592_enter_sleep(void)
{
#if defined(HAL_SLEEP) && (HAL_SLEEP == TRUE)
    if (!hal_ch592_can_sleep()) return;

    // 先停 2ms 保活定时，再在同一关中断临界区内复检缓冲、配置相反边沿并清标志，避免窗内擦除边沿
    tmos_stop_task(s_knob_task_id, KNOB_EVT_KEEP_AWAKE);

    uint32_t irq_status;
    SYS_DisableAllIrq(&irq_status);
    if (s_ab_head != s_ab_tail || read_btn_raw() || !arm_ec11_wakeup_irqs_locked()) {
        SYS_RecoverIrq(irq_status);
        tmos_start_task(s_knob_task_id, KNOB_EVT_KEEP_AWAKE, KNOB_KEEP_AWAKE_TICKS);
        return;
    }
    s_gpio_woke = 0u;
    s_awake = false;
    SYS_RecoverIrq(irq_status);

    while (!s_gpio_woke && (s_ab_head == s_ab_tail) && !read_btn_raw()) {
        TMOS_SystemProcess();
    }

    // 已被 EC11 边沿唤醒：恢复活跃态保活定时，回到主循环消费事件
    SYS_DisableAllIrq(&irq_status);
    s_awake = true;
    s_gpio_woke = 0u;
    SYS_RecoverIrq(irq_status);
    tmos_start_task(s_knob_task_id, KNOB_EVT_KEEP_AWAKE, KNOB_KEEP_AWAKE_TICKS);
#else
    TMOS_SystemProcess();
#endif
}

#else /* 宿主机纯 C11 语法检查 / 单元测试空桩 */

void hal_ch592_init(void) {}
void hal_ch592_poll(void) {}
uint32_t hal_ch592_get_uid32(void) { return 0x4B4E4F42u; }
int64_t hal_ch592_uptime_ms(void) { return 0; }
bool hal_ch592_pop_ab(uint8_t *out_ab) { (void)out_ab; return false; }
uint8_t hal_ch592_read_ab(void) { return 0x03u; }
bool hal_ch592_read_btn(void) { return false; }
void hal_ch592_ble_adv_burst(const uint8_t mfg14[14], uint16_t duration_ms)
{
    uint8_t adv[16];
    adv[0] = 15u;
    adv[1] = 0xFFu;
    memcpy(&adv[2], mfg14, 14u);
    (void)adv;
    (void)duration_ms;
}
void hal_ch592_led_pulse(uint16_t ms) { (void)ms; }
bool hal_ch592_can_sleep(void) { return true; }
void hal_ch592_enter_sleep(void) {}

#endif
