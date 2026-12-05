// hal_ch592f.c — CH592F HAL 预留实现骨架（对接 WCH CH59x EVT SDK / MounRiver Studio）
//
// 接入真实硬件时：
//   1. 将本工程目录导入 MounRiver Studio，并链接 WCH CH592 EVT 的 StdPeriphDriver + LIBCH59xBLE.a；
//   2. 取消下方 CH59X_EVT_SDK 宏并按实际 PCB 引脚补齐寄存器/TMOS 调用；
//   3. 注意启用内置 DC-DC (PWR_DCDCCfg(ENABLE)) 与相反边沿唤醒，CR2032 续航可达 1.5~3 年。
#include "hal_ch592f.h"

#ifdef CH59X_EVT_SDK
#include "CH59x_common.h"
#include "CONFIG.h"
#include "HAL.h"
#include "broadcaster.h"
#endif

void hal_ch592_init(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT):
    //   SetSysClock(CLK_SOURCE_PLL_60MHz);
    //   PWR_DCDCCfg(ENABLE);                 // 开启内部 DC-DC 降功耗
    //   GPIOA_ModeCfg(BIT(CH592_PIN_EC11_A) | BIT(CH592_PIN_EC11_B) | BIT(CH592_PIN_EC11_KEY),
    //                 GPIO_ModeIN_Floating); // 外部 100k~470k 上拉，关闭内部强上拉防漏电
    //   CH59x_BLEInit();
    //   HAL_Init();
    //   GAPRole_BroadcasterInit();           // 配置 ADV_NONCONN_IND, 0 dBm, 20ms 间隔
#endif
}

uint32_t hal_ch592_get_uid32(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT): 从片内 64-bit MAC/UID 读取低 32 位
    //   uint8_t mac[6] = {0};
    //   GetMACAddress(mac);
    //   uint32_t id = (uint32_t)mac[0] | ((uint32_t)mac[1] << 8)
    //               | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24);
    //   return id ? id : 0x4B4E4F42u; // "KNOB"
#endif
    return 0x4B4E4F42u; // 占位 ID ("KNOB")
}

int64_t hal_ch592_uptime_ms(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT): 使用 RTC_GetCycle32k() 换算为单调毫秒时间戳
#endif
    return 0;
}

uint8_t hal_ch592_read_ab(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT):
    //   uint8_t a = GPIOA_ReadPortPin(BIT(CH592_PIN_EC11_A)) ? 1u : 0u;
    //   uint8_t b = GPIOA_ReadPortPin(BIT(CH592_PIN_EC11_B)) ? 1u : 0u;
    //   return (uint8_t)((a << 1) | b);
#endif
    return 0x03u;
}

bool hal_ch592_read_btn(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT): 按键低电平有效
    //   return GPIOA_ReadPortPin(BIT(CH592_PIN_EC11_KEY)) == 0;
#endif
    return false;
}

void hal_ch592_ble_adv_burst(const uint8_t mfg14[14], uint16_t duration_ms)
{
    uint8_t adv[16];
    adv[0] = 15u;    // AD Length = 1 (Type) + 14 (Payload)
    adv[1] = 0xFFu;  // AD Type = Manufacturer Specific Data
    for (int i = 0; i < 14; i++) adv[2 + i] = mfg14[i];
    (void)adv;
    (void)duration_ms;

#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT):
    //   GAPRole_SetParameter(GAPROLE_ADVERT_DATA, sizeof(adv), adv);
    //   uint8_t en = TRUE;
    //   GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
    //   // 驱动 TMOS 运行 duration_ms（约 20ms 间隔发 3~7 帧）后关闭广播
    //   en = FALSE;
    //   GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(en), &en);
#endif
}

void hal_ch592_led_pulse(uint16_t ms)
{
    (void)ms;
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT): 驱动 CH592_PIN_LED 闪烁 ms 毫秒
#endif
}

void hal_ch592_enter_sleep(void)
{
#ifdef CH59X_EVT_SDK
    // TODO(WCH-EVT):
    //   1. 读取 A/B 当前电平，按“高电平设下降沿、低电平设上升沿”配置 GPIOA_ITModeCfg，
    //      KEY 固定下降沿唤醒；
    //   2. PWR_PeriphWakeUpCfg(ENABLE, RB_SLP_GPIO_WAKE, Long_Delay);
    //   3. LowPower_Sleep(RB_PWR_RAM2K | RB_PWR_RAM24K | RB_PWR_EXTEND);
#endif
}
