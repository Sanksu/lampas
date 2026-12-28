# Lampas Knob — CH592F 无线旋钮固件 Makefile
#
# 依赖：
#   1. WCH RISC-V 工具链（MounRiver Studio 2 自带 riscv-none-embed-gcc，或 riscv-wch-elf-gcc）
#   2. 官方 CH592EVT SDK（通过 EVT=... 或环境变量 CH592_EVT 指定到 EXAM 目录）
#
# 构建示例：
#   make EVT=/path/to/CH592EVT/EXAM              # 默认启用 DCDC + HAL_SLEEP + UART1 调试日志
#   make EVT=/path/to/CH592EVT/EXAM DEBUG=0      # 关闭串口日志（CR2032 低功耗量产版）
#   make EVT=/path/to/CH592EVT/EXAM CLK_OSC32K=0 # 使用外部 32.768 kHz 晶振
#   make clean
#
# 产物：build/lampas_knob_ch592f.hex 与 .bin（直接拖入 WCHISPStudio USB 烧录）

CROSS_COMPILE ?= riscv-none-embed-
CC            := $(CROSS_COMPILE)gcc
OBJCOPY       := $(CROSS_COMPILE)objcopy
SIZE          := $(CROSS_COMPILE)size

EVT           ?= $(CH592_EVT)
EVT_LIB        = $(EVT)/BLE/LIB
EVT_PERIPH     = $(EVT)/SRC/StdPeriphDriver
EVT_HAL        = $(EVT)/BLE/HAL
COMMON_DIR     = ../common

# ---- 可选编译开关 ----
# 启用片内 DC-DC 降功耗
DCDC_ENABLE   ?= TRUE
# 启用 TMOS 自动低功耗 Sleep + GPIOB 相反边沿唤醒
HAL_SLEEP     ?= TRUE
# 1=片内 32k RC 自动校准（兼容所有无外置 32k 晶振开发板）；0=外部 32.768k 晶振
CLK_OSC32K    ?= 1
# 1=开启 PA9(TXD1) 115200 串口日志；0=关闭日志
DEBUG         ?= 1
# 0=A/B 外部已有上拉电阻（KEY 始终启用片内上拉防浮空）；1=A/B 也启用片内上拉
EC11_INT_PU   ?= 0
# 1=启用 PA8 状态指示灯脉冲；0=关闭
LED_ENABLE    ?= 1

TARGET         = lampas_knob_ch592f
BUILD          = build

APP_SRCS       = src/main.c src/knob_logic.c src/hal_ch592f.c
COMMON_SRCS    = $(COMMON_DIR)/ble_remote_proto.c
STD_SRCS       = $(wildcard $(EVT_PERIPH)/*.c)
HAL_SRCS       = $(EVT_HAL)/MCU.c $(EVT_HAL)/RTC.c $(EVT_HAL)/SLEEP.c
ASM_SRCS       = $(EVT)/SRC/Startup/startup_CH592.S $(EVT_LIB)/ble_task_scheduler.S

APP_OBJS       = $(patsubst src/%.c,$(BUILD)/app_%.o,$(APP_SRCS))
COMMON_OBJS    = $(BUILD)/common_ble_remote_proto.o
STD_OBJS       = $(patsubst $(EVT_PERIPH)/%.c,$(BUILD)/std_%.o,$(STD_SRCS))
HAL_OBJS       = $(patsubst $(EVT_HAL)/%.c,$(BUILD)/hal_%.o,$(HAL_SRCS))
ASM_OBJS       = $(BUILD)/startup_CH592.o $(BUILD)/ble_task_scheduler.o
OBJS           = $(APP_OBJS) $(COMMON_OBJS) $(STD_OBJS) $(HAL_OBJS) $(ASM_OBJS)

ARCH_FLAGS     = -march=rv32imac -mabi=ilp32 -mcmodel=medany -msmall-data-limit=8 \
                 -mno-save-restore -Os -fsigned-char -ffunction-sections -fdata-sections \
                 -fno-common -g

CFLAGS         = $(ARCH_FLAGS) -fmax-errors=20 -fmessage-length=0 -MMD -MP \
                 -DCH592 -DCH59xBLE -DCH59X_EVT_SDK \
                 -DDCDC_ENABLE=$(DCDC_ENABLE) \
                 -DHAL_SLEEP=$(HAL_SLEEP) \
                 -DCLK_OSC32K=$(CLK_OSC32K) \
                 -DBLE_SNV=FALSE -DHAL_KEY=FALSE -DHAL_LED=FALSE \
                 -DBLE_MEMHEAP_SIZE="(1024*6)" \
                 -DCH592_EC11_USE_INT_PU=$(EC11_INT_PU) \
                 -DCH592_LED_ENABLE=$(LED_ENABLE) \
                 -Isrc -I$(COMMON_DIR) \
                 -I$(EVT)/SRC/StdPeriphDriver/inc \
                 -I$(EVT_LIB) \
                 -I$(EVT)/SRC/RVMSIS \
                 -I$(EVT_HAL)/include

ifeq ($(DEBUG),1)
CFLAGS        += -DDEBUG=1
endif

LDFLAGS        = $(ARCH_FLAGS) \
                 -T$(EVT)/SRC/Ld/Link.ld -nostartfiles -Xlinker --gc-sections \
                 -L$(EVT_LIB) -L$(EVT_PERIPH) \
                 -Xlinker --print-memory-usage -Wl,-Map,$(BUILD)/$(TARGET).map \
                 --specs=nano.specs --specs=nosys.specs

LIBS           = -lISP592 -lCH59xBLE -lm

.PHONY: all check-evt clean

all: check-evt $(BUILD)/$(TARGET).hex $(BUILD)/$(TARGET).bin

check-evt:
ifeq ($(strip $(EVT)),)
	$(error 请指定 CH592EVT 的 EXAM 目录，例如: make EVT=/path/to/CH592EVT/EXAM)
endif
ifeq ($(wildcard $(EVT_LIB)/libCH59xBLE.a),)
	$(error 未找到 $(EVT_LIB)/libCH59xBLE.a，请检查 EVT 路径是否指向 CH592EVT/EXAM)
endif

PYTHON ?= python3

$(BUILD):
	$(PYTHON) -c "import os; os.makedirs('$(BUILD)', exist_ok=True)"

-include $(OBJS:.o=.d)

$(BUILD)/app_%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -Wall -Wextra -c -o $@ $<

$(BUILD)/common_ble_remote_proto.o: $(COMMON_DIR)/ble_remote_proto.c | $(BUILD)
	$(CC) $(CFLAGS) -Wall -Wextra -c -o $@ $<

$(BUILD)/std_%.o: $(EVT_PERIPH)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/hal_%.o: $(EVT_HAL)/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/startup_CH592.o: $(EVT)/SRC/Startup/startup_CH592.S | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/ble_task_scheduler.o: $(EVT_LIB)/ble_task_scheduler.S | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	$(SIZE) $@

$(BUILD)/$(TARGET).hex: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O ihex $< $@

$(BUILD)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O binary $< $@

clean:
	$(PYTHON) -c "import shutil; shutil.rmtree('$(BUILD)', ignore_errors=True)"
