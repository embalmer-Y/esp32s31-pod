/*
 * board_pins_s31_pod.h —— 鱼鹰 OSPTEK FAKE POD NANO PRO(ESP32-S31)引脚与板级常量
 *
 * 依据: gitee/osptek devkit-fake_pod_nano_pro 的 docs/hardware_v1.md(V1 量产版)
 * + 原理图 FakePod_S31_Schematic_V1.0.pdf(2026-11-11)。编号均为芯片 GPIO 号。
 * 搬自 esp-cube 工作区(2026-11-28, 未提交的板级适配批), 改动:
 *   - 去掉 IMU(QMI8658): esp-pod 没有姿态类功能, 不初始化也不采样;
 *   - 去掉 PDM 麦: esp-pod 不做语音, drv_audio 只保留 CS43131 播放;
 *   - 去掉"两套 CO5300 初始化表"的选择宏, 只留原厂口径那张(表在 drv_display_qspi.c);
 *   - 新增触摸方向校准宏(BOARD_TP_*), 首板用 CLI `tp` 与屏上触摸页实测后回填;
 *   - DAC 空闲下电时长改由 Kconfig 给出(排查"耳机不出声"时可以本地关掉)。
 * 板级事实(2026-11-28 首板 esptool 实测): 芯片 ESP32-S31NRV16 rev v0.0, 封装内
 * Flash 16MB(宝存 0x68/0x4018) + PSRAM 16MB(AP)。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 板级能力 ---- */
#define BOARD_NAME              "OSPTEK-FakePod-NanoPro-S31"
#define BOARD_LCD_IF_QSPI       1               /* 显示走 QSPI(GP-SPI2) */
#define BOARD_FLASH_SIZE_MB     16              /* 封装内; 2026-11-28 首板实测 16MB */
#define BOARD_PSRAM_SIZE_MB     16              /* 封装内 Octal; 2026-11-28 首板实测 16MB */

#define BOARD_AUDIO_DAC         "CS43131"
#define BOARD_AUDIO_AMP         "HP-direct"     /* 板载耳放直出耳机, 无功放 */

/* AMOLED 460x460(CO5300): GRAM 窗口偏移 X=10/Y=0(厂商硬件说明 §2) */
#define BOARD_LCD_X_GAP         10
#define BOARD_LCD_Y_GAP         0
#define BOARD_LCD_H_RES         460
#define BOARD_LCD_V_RES         460

/* ===================== QSPI AMOLED(SPI2, Mode 0, 无独立 D/C 脚) =====================
 * VCI_EN = AMOLED 供电使能(排线侧 10K 上拉, 主控经 330Ω 驱动); 上电时序
 * (拉低 10ms → 拉高 → 等 120ms → 复位/初始化)在 drv_display_qspi.c。
 * 厂商 QSPI 时钟参考值 80MHz; Kconfig 像素时钟维持 40MHz 起步(同面板 IC
 * 在旧核心板上的已验证值), 点亮稳定后再提。 */
#define BOARD_LCD_HOST           SPI2_HOST
#define BOARD_PIN_LCD_VCI_EN     GPIO_NUM_44
#define BOARD_PIN_LCD_CLK        GPIO_NUM_38
#define BOARD_PIN_LCD_CS         GPIO_NUM_37
#define BOARD_PIN_LCD_D0         GPIO_NUM_39
#define BOARD_PIN_LCD_D1         GPIO_NUM_40
#define BOARD_PIN_LCD_D2         GPIO_NUM_42
#define BOARD_PIN_LCD_D3         GPIO_NUM_43
#define BOARD_PIN_LCD_RST        GPIO_NUM_36
#define BOARD_PIN_LCD_TE         GPIO_NUM_35    /* 未接 TE 同步(原厂开 35h, 本固件不发) */

/* ===================== I2C0(SDA=48/SCL=47): 触摸 + PMU + RTC =====================
 * 一条总线三个器件, 厂商要求共用一个总线实例(硬件说明 §3): 由 drv_board 持有并经
 * drv_board_i2c_bus() 导出给 drv_touch。触摸 400kHz(drv_touch.c); PMU/RTC 首板用
 * 100kHz 保守起步, 稳定后再提速。 */
#define BOARD_HAS_TP_CST820         1           /* CST820, 7位地址 0x15 */
#define BOARD_PIN_TP_SDA            GPIO_NUM_48
#define BOARD_PIN_TP_SCL            GPIO_NUM_47
#define BOARD_PIN_TP_RST            GPIO_NUM_46
#define BOARD_PIN_TP_INT            GPIO_NUM_45 /* 低有效(按下); 当前轮询读数, 不依赖它 */
/* 触摸坐标 → 屏幕坐标 的方向校准(首板未验证, 默认全不翻转):
 * CST820 上报范围与屏幕同为 460x460。实测方法: 屏上触摸页用手指按四个角,
 * 看跟随圆点是否在手指下; 不对就按"差在哪"改这三个宏(只改这一处)。
 *   SWAP_XY: 芯片的 X/Y 轴与屏幕互换(点上下、圆点出现在左右 → 置 1)
 *   MIRROR_X: 屏幕左右反了    MIRROR_Y: 屏幕上下反了 */
#define BOARD_TP_X_MAX              460
#define BOARD_TP_Y_MAX              460
#define BOARD_TP_SWAP_XY            0
#define BOARD_TP_MIRROR_X           0
#define BOARD_TP_MIRROR_Y           0
#define BOARD_SYS_I2C_PORT          0           /* I2C0 = 系统总线 */
#define BOARD_SYS_I2C_SPEED_HZ      100000      /* PMU/RTC 器件速率(非触摸) */

#define BOARD_HAS_PMIC_AXP2101      1           /* AXP2101, 7位地址 0x34 */
#define BOARD_PMIC_I2C_ADDR         0x34
#define BOARD_PIN_PMU_INT           GPIO_NUM_49 /* PMU IRQ: 开漏低有效(板载上拉), 下降沿 */
#define BOARD_PIN_BTN_BOTTOM        GPIO_NUM_61 /* 下方独立按键, 低电平按下 */
#define BOARD_HAS_BTN_BOTTOM        1
#define BOARD_BTN_ACTIVE_LOW        1
#define BOARD_BTN_LONG_MS           800         /* 长按判定阈值(亮屏/熄屏) */

#define BOARD_HAS_RTC_PCF85063      1           /* PCF85063, 7位地址 0x51; INT/CLKOUT 未接 */
#define BOARD_RTC_I2C_ADDR          0x51

/* ===================== TF 卡(SDMMC slot0 4-bit) =====================
 * D0/D2/D3/CMD 板载 10K 上拉; 无卡检测脚(插卡状态以挂载结果判)。
 * 走原生 SDMMC(厂商口径 40MHz, 不开 UHS)。 */
#define BOARD_PIN_TF_CLK            GPIO_NUM_24
#define BOARD_PIN_TF_CMD            GPIO_NUM_25
#define BOARD_PIN_TF_D0             GPIO_NUM_20
#define BOARD_PIN_TF_D1             GPIO_NUM_21
#define BOARD_PIN_TF_D2             GPIO_NUM_22
#define BOARD_PIN_TF_D3             GPIO_NUM_23
#define BOARD_PIN_TF_DET            (-1)
#define BOARD_SD_SDMMC_FREQ_KHZ     40000

/* ===================== 音频 DAC CS43131(I2S1 发送 + I2C1 控制) =====================
 * I2S: 标准 Philips 立体声, 24bit 有效/32bit 时隙, 主出 BCLK/WS; 无主控 MCLK
 * (DAC 用板载 24.576MHz 晶振)。控制: I2C1(7位地址 0x30, ADR 上拉), 数据与
 * 控制线均经板载电平转换接 DAC。后端实现见 drv_audio.c 与 cs43131.c。 */
#define BOARD_AUDIO_DAC_CS43131     1
#define BOARD_I2S_DAC_PORT          1           /* I2S1, 仅发送 */
#define BOARD_CODEC_I2C_PORT        1           /* I2C1(与 I2C0 系统总线分开) */
#define BOARD_PIN_CODEC_I2C_SCL     GPIO_NUM_54
#define BOARD_PIN_CODEC_I2C_SDA     GPIO_NUM_55
#define BOARD_PIN_CODEC_MCLK        (-1)
#define BOARD_PIN_CODEC_SCLK        GPIO_NUM_52 /* BCLK */
#define BOARD_PIN_CODEC_WS          GPIO_NUM_51 /* LRCLK */
#define BOARD_PIN_CODEC_DOUT        GPIO_NUM_50 /* 主控 → DAC SDIN */
#define BOARD_PIN_DAC_RST           GPIO_NUM_53
#define BOARD_PIN_AMP_EN            (-1)        /* 无功放使能脚 */

/* CS43131 控制口: I2C1 经 TXS0102 电平转换, 首板 bring-up 用 100kHz
 * (厂商参考 400kHz, 证据充分后再提速) */
#define BOARD_CODEC_I2C_SPEED_HZ    100000
/* 耳机输出档(Class H 控制 0x0B0000 / 输出控制 0x080000): 常规耳机 0.5Vrms ——
 * ADPT_PWR=111, HV_EN=0, OUT_FS=00(保守起步; 高阻/线输出档待首板后再评估) */
#define BOARD_CS43131_HP_CLASS_H    0x1C
#define BOARD_CS43131_HP_OUT_CTL    0x00

/* DAC 空闲下电: 混音输出连续静音达到此毫秒数后, 按手册 pop-free 序列关耳机放大器
 * 与串行接口(晶振保持运行, 唤醒快); 来信号自动上电。0 = 关闭(耳机常开)。
 * 取值来自 Kconfig ESP_POD_DAC_IDLE_PD_MS(默认 3000)。 */
#define BOARD_DAC_IDLE_PD_MS        CONFIG_ESP_POD_DAC_IDLE_PD_MS

/* I2S DMA 形状(TX: 6 段 × 240 帧 = 30ms; esp-cube 在 S31 上的实测口径) */
#define BOARD_AUDIO_DMA_DESC        6
#define BOARD_AUDIO_DMA_FRAMES      240
#define BOARD_AUDIO_I2S_AUTO_CLEAR  0

#ifdef __cplusplus
extern "C" {
#endif
