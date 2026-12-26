/**
 * @file    user_config.h
 * @brief   ESP32-S3-AMOLED-2.16 自研驱动板 V1.0 —— 板级配置（唯一改板参数的入口）
 *
 * 数据来源：ESP32-S3-AMOLED-2.16_驱动板设计方案.html（v1.10）
 *   屏型号 华彩 H0216F002AMT003A V1（CO5300 + CST9220 / 480x480 / 31P FPC / QSPI 出货）
 *   方案文档 §4.1 引脚总表、§4.1.2 触摸电平、§4.6 网络命名、图 5b 上电时序
 *
 * ⚠ 与微雪原板（24P / 3.3V 单电源）的关系：
 *   两者同为 CO5300 + CST9220，**显示与触摸的 GPIO 完全一致**（方案文档已逐条核对），
 *   所以微雪 LVGL 例程的 pin_config 宏可以直接沿用；
 *   但 31P 版多了 VBAT 4.0V / VCI / VCI_EN / IOVCC / MTP PWR 与 6 根 MIPI 差分，
 *   且触摸侧是 1.8V 逻辑（板上 U7/U11/U12 已做转换）——
 *   这些全部由硬件解决，软件侧不需要任何改动，只需要保证下面这些引脚对。
 */
#pragma once

#ifndef LCD216_DESKTOP
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "driver/uart.h"
#endif

/* =====================================================================
 * 0. 板卡标识
 * ===================================================================== */
#define BSP_BOARD_NAME      "ESP32-S3-AMOLED-2.16 V1.0 (CO5300 480x480 QSPI)"

/* =====================================================================
 * 0.1 应用信息 / 版本检查（OTA 后续再做，这里只做"查版本"）
 * ---------------------------------------------------------------------
 * 服务器返回格式二选一（解析代码两种都兼容）：
 *   JSON:     {"version":"1.0.1"}      ← 默认
 *   纯文本:   1.0.1
 * 部署好服务器后只改 APP_VERSION_URL 这一行即可。
 * ===================================================================== */
#define APP_FW_VERSION          "V1.0"      /* 屏幕"固件版本"显示的就是它 */
#define APP_VERSION_URL         "http://www.thehjh.cn/firmware/version.json"
#define APP_VERSION_TIMEOUT_MS  8000

/* 设置界面：长按主界面中心多久弹出密码框，以及密码 */
#define APP_LONGPRESS_MS        5000
#define APP_SETTINGS_PASSWORD   "hjh123"

/* WiFi：STA 模式，凭据存 NVS 的 appcfg 命名空间 */
#define APP_WIFI_MAX_AP         12          /* 设置界面最多列出多少个热点 */
#define APP_WIFI_CONNECT_MS     20000       /* 单次连接超时 */

/* =====================================================================
 * 1. 屏（CO5300，480x480 AMOLED，QSPI）
 * ---------------------------------------------------------------------
 * AMOLED 是自发光，本板**没有背光 PWM**（与 3.49 的 LCD 不同）。
 * 亮度只能靠 CO5300 的 0x51(Brightness) + 0x53(Write CTRL Display) 命令，
 * 见 BSP_LCD_BRIGHTNESS_ENABLE 与 bsp_lcd_set_brightness()。
 * ===================================================================== */
#define BSP_LCD_H_RES       480
#define BSP_LCD_V_RES       480
#define BSP_LCD_BPP         16

/* RGB565 字节序：CO5300 走 QSPI 时要求高字节先出，主机侧做一次字节交换。
 * 现象判断：若整屏红蓝互换 / 偏色，先把这里翻成 0 再试一次。 */
#define BSP_LCD_RGB565_SWAP 1

/* MADCTL(0x36)：D7=MY、D6=MX、D3=BGR。
 * 0x00 = 行列递增（文字正立，本板默认值）；微雪原板用 0xA0 = 旋转 180°。
 * 画面方向不对时才在 0x00 / 0x60 / 0xA0 / 0xC0 之间试。 */
#define BSP_LCD_MADCTL      0x00

/* GAMSET(0x26)：屏幕 MTP 里保存的 4 条 gamma 曲线，参数 0~3。
 * 规格书没有给屏厂初始化表时，可以逐条试，看哪条白点/对比度最正常。
 * -1 = 不发这条命令（默认）。 */
#define BSP_LCD_GAMMA_SET   (3)

/* 软件白平衡（拿不到屏厂 gamma 表时的权宜手段）。
 * 纯白偏粉 = 面板 R/B 相对 G 偏亮；把 R/B 增益调低、G 保持 256，
 * 白色会被压成中性，但峰值亮度会略降。
 *   偏粉继续降低 R/B（如 220/220），变绿则回调（如 240/240）。
 * 置 0 时完全编译掉，不影响性能。 */
#define BSP_LCD_WB_ENABLE   0
#define BSP_LCD_WB_R        256     /* 0~256 */
#define BSP_LCD_WB_G        256
#define BSP_LCD_WB_B        256

/* QSPI 数据线 D2/D3 软件对调（花屏救命开关，不必改板）
 * J4.19 = 屏的 data input 3 → 本板 LCD_D3 → GPIO7
 * J4.20 = 屏的 data input 2 → 本板 LCD_D2 → GPIO6
 * ⚠ 屏厂命名与位序相反（19 是 input3、20 是 input2），是本板最容易接错的两根。
 * 若点亮后整屏花屏/色块错位，先把它改成 1 重新烧录验证，不要先动硬件。 */
#define BSP_LCD_SWAP_D2_D3  0

/* QSPI 时钟
 * CO5300 DS §6.4 与 p107 Note3：SCLK 上限 50 MHz。
 * 40 MHz 下整帧 480x480x16b ≈ 23 ms（≈43 fps），本工程用局部刷新所以远高于此。
 * 首调建议 40 MHz；若花屏先降到 20 MHz 判断是不是信号完整性问题。 */
#define BSP_LCD_PCLK_HZ     (40 * 1000 * 1000)

/* SPI 传输队列深度由 CO5300_PANEL_IO_QSPI_CONFIG 宏内部给出（10），这里不再单独配置 */

/* =====================================================================
 * 2. 屏接口引脚（QSPI + 复位 + TE）
 * ---------------------------------------------------------------------
 * 全部取自方案 §4.1 的「31P 屏 SYMBOL / 本板网络 / GPIO」表：
 *
 *   J4.15 CSX              → LCD_CS   → GPIO12   （串 0/22Ω 阻尼）
 *   J4.18 WRX/SCL          → LCD_SCLK → GPIO38
 *   J4.16 SDI (data in 0)  → LCD_D0   → GPIO4
 *   J4.17 DCX (data in 1)  → LCD_D1   → GPIO5
 *   J4.20 D(0)(data in 2)  → LCD_D2   → GPIO6
 *   J4.19 D(1)(data in 3)  → LCD_D3   → GPIO7
 *   J4.14 RESET            → LCD_RST  → GPIO39   （R34 10k↓ + C26 100nF，上电即复位态）
 *   J4.21 TE               → LCD_TE   → GPIO13   （经 R75 0Ω，**默认不贴**）
 *
 * 电源类脚全部由硬件固定，软件不控制：
 *   J4.6  TP_3.3 = 2.8V（U9 XC6206P282，严禁 3.3V）
 *   J4.8  IOVCC  = +3V3 直连
 *   J4.9  VCI    = +3V3 经 0Ω
 *   J4.10 VBAT   = 4.0V（U6 4V0）
 *   J4.11 VCI_EN = 0Ω 默认上拉 3V3
 *   J4.13 MTP PWR= 0Ω 接 GND（8V 编程脚，绝不能接电源）
 * ===================================================================== */
#define BSP_LCD_HOST        SPI2_HOST

#define BSP_PIN_LCD_CS      GPIO_NUM_12
#define BSP_PIN_LCD_PCLK    GPIO_NUM_38
#define BSP_PIN_LCD_D0      GPIO_NUM_4
#define BSP_PIN_LCD_D1      GPIO_NUM_5
#define BSP_PIN_LCD_D2      GPIO_NUM_6
#define BSP_PIN_LCD_D3      GPIO_NUM_7
#define BSP_PIN_LCD_RST     GPIO_NUM_39
#define BSP_PIN_LCD_TE      GPIO_NUM_13      /* 板上 R75 默认不贴；本工程不用 TE */

/* =====================================================================
 * 3. 上电 / 复位时序（CO5300 DS p100/p101 实测值，方案图 5b B 节）
 * ---------------------------------------------------------------------
 *   T2 ≥ 10 ms   VDDI 上电到 VCI 上电（本板 3V3 与 VCI 同时上，约束极松）
 *   T3 ≥ 10 ms   RESET 低电平宽度
 *   T4 ≥ 60 ms   RESET 释放到首条 QSPI 命令
 *   T6 ≥ 83 ms   初始化完成到显示开
 *
 * 本板 R34 是 10k **下拉** + C26 100nF：上电时 RSTN 天然被拉低，
 * MCU 还没起来时面板就处于复位态，不会锁存乱码 —— 这是设计上的刻意安排，
 * 所以软件复位只需要「再拉低一次 → 按 t3 拉高 → 等 t4」，不需要额外的上电等待。
 * ===================================================================== */
#define BSP_LCD_RST_LOW_MS      12      /* > T3(10ms) */
#define BSP_LCD_RST_RELEASE_MS  65      /* > T4(60ms) */
#define BSP_LCD_T6_MS           90      /* > T6(83ms) */

/* =====================================================================
 * 4. 触摸（CST9220，I2C，屏侧 1.8V / 板上已电平转换）
 * ---------------------------------------------------------------------
 *   J4.2 TP_INT → U11 SN74LVC1T45 → GPIO11
 *   J4.3 TP_RST → U12 SN74LVC1T45 ← GPIO40
 *   J4.4 TP_SDA → U7  PCA9306     ↔ GPIO15
 *   J4.5 TP_SCL → U7  PCA9306     ↔ GPIO14
 *
 * ⚠ 与 3.49 板的差别：那块是 SCL=18/SDA=17，本板是 **SCL=14 / SDA=15**，
 *   数字相邻但顺序相反，抄错就是总线根本起不来。
 * ⚠ 触摸 1.8V 是屏侧的事：MCU 这一侧看到的始终是 3.3V，软件按 3.3V 处理即可。
 * ===================================================================== */
#define BSP_I2C_PORT        I2C_NUM_0
#define BSP_PIN_I2C_SCL     GPIO_NUM_14
#define BSP_PIN_I2C_SDA     GPIO_NUM_15
#define BSP_PIN_TP_INT      GPIO_NUM_11
#define BSP_PIN_TP_RST      GPIO_NUM_40

/* RS485：原理图 MCU 网络映射为 TX=IO17、RX=IO18、DE=IO21。 */
#define BSP_RS485_UART       UART_NUM_2
#define BSP_PIN_RS485_TX     GPIO_NUM_17
#define BSP_PIN_RS485_RX     GPIO_NUM_18
#define BSP_PIN_RS485_DE     GPIO_NUM_21
#define BSP_RS485_BAUDRATE   9600
#define BSP_RS485_RX_BUF_SIZE 256
#define BSP_RS485_TX_BUF_SIZE 256

/* RS485 发送探针（仅诊断用）
 * 1 = 主循环之外每隔 2 ms 在总线上主动发一个 0x55 字节。
 * 判据：电脑端连 0x55 都收不到 → TX 链路或接线断；能收到 → 板子发送正常，
 *       问题在接收方向（U9 的 RO、A/B 极性、共地）。
 * 正式使用必须改回 0，否则会持续占用总线。 */
#define APP_RS485_TX_PROBE   0

/* RS485 接收探针（仅诊断用）
 * 1 = UART 退出 RS485 半双工模式、DE 不驱动（R35 下拉即接收态），
 *     收到任何字节都按 HEX 打印，不做 Modbus 解析。
 * 判据：电脑发数据后板子日志出现 "RX probe" → 接收链路（U9 的 RO → IO18）正常；
 *       仍无输出 → U9 未贴片/无供电/RO 断路。
 * 与 TX 探针互斥，诊断时同时只开一个。 */
#define APP_RS485_RX_PROBE   0

/* DIP1~5 对应 TCA9538 P0~P4；全 OFF 得到非法 Modbus 地址 0，按地址 1 启动。 */
#define BSP_MODBUS_DEFAULT_ADDRESS 1
/* 400 kHz 在飞线 + PCA9306 电平转换链路上余量不足，容易出现偶发 NACK，
 * 表现就是"触摸时灵时不灵"。100 kHz 对触摸足够快，先保证稳定。 */
#define BSP_I2C_HZ          (100 * 1000)

/* CST9220 的 7 位地址。微雪 SensorLib / 本屏规格书均为 0x5A；
 * 0x15 为 CST816 系列常见值，留作兼容探测。 */
#define BSP_TP_I2C_ADDR     0x5A
#define BSP_TP_I2C_ADDR_ALT 0x15

/* 触摸坐标映射（竖屏原生 480x480，一般不需要翻转） */
#define BSP_TP_SWAP_XY      0
#define BSP_TP_FLIP_X       0
#define BSP_TP_FLIP_Y       0

/* 触摸原始坐标打印：按住屏幕时每 ~0.3 s 打一行 raw x/y。
 * 用来区分「I²C 完全没读到数据」和「读到了但坐标映射不对」。定位后改回 0。 */
#define BSP_TP_DEBUG        0

/* 是否使用 INT 脚。默认 0 = 纯轮询。
 * ⚠ 置 1 时 esp_lcd_touch_read_data() 会先读 INT 电平，电平不对就直接返回无数据，
 *   连 I²C 都不读。本板 INT 经 U11(LVC1T45) 转换，方向未验证前不要开。 */
#define BSP_TP_USE_INT      0

/* =====================================================================
 * 5. Modbus 站地址拨码（U8 TCA9538，与触摸共用 I2C）
 * ---------------------------------------------------------------------
 * 方案 §4.5：U8 挂 GPIO14/15，A0=A1=0 → 0x70。
 * 位定义按硬件：bit7 = DIP8 → P7，bit6 = DIP7 → P6，bit5 = P5（恒 0）。
 * 不装 U8 时读不到，拨码功能自动降级，不影响显示。
 * ===================================================================== */
#define BSP_EXP_ADDR        0x70
#define APP_DIP_MONITOR_MS  2000    /* 0 = 关闭拨码轮询 */

/* =====================================================================
 * 6. LVGL 显示缓冲
 * ---------------------------------------------------------------------
 * CO5300 支持 CASET/RASET 窗口，**可以局部刷新**（这点和 3.49 的 AXS15231B 完全不同，
 * 那块屏不发 RASET，只能整帧顺序写）。
 * 因此这里用 LV_DISPLAY_RENDER_MODE_PARTIAL + 双缓冲，刷新区域小、帧率高。
 *
 * 缓冲大小 = 480 x 80 x 2 = 76800 B，两块共 150 KB，放 PSRAM。
 * flush 时再 memcpy 到内部 RAM 的 DMA 缓冲（S3 的 SPI DMA 不能直接读 PSRAM）。
 * ===================================================================== */
#define BSP_LCD_BUF_LINES   80
#define BSP_LCD_BUF_BYTES   (BSP_LCD_H_RES * BSP_LCD_BUF_LINES * 2)

/* 内部 RAM 的 DMA 搬运缓冲（每次 SPI 实际发送多高）。
 * 必须足够小：链接 WiFi/HTTP 后内部 RAM 连续块只剩几十 KB，
 * 80 行(76800 B)会分配失败导致 bsp_lcd_init 返回 ESP_ERR_NO_MEM、黑屏。
 * 20 行 = 19200 B，只影响每次传输的切段次数，不影响 LVGL 画布大小。 */
#define BSP_LCD_DMA_LINES   20
#define BSP_LCD_DMA_BYTES   (BSP_LCD_H_RES * BSP_LCD_DMA_LINES * 2)

/* 整帧刷新诊断开关。
 * 0 = PARTIAL 局部刷新（默认，帧率高）；
 * 1 = FULL 整帧刷新（每帧都重写 480x480，彻底覆盖 GRAM 残留）。
 * 如果局部刷新下看到"重影/残影"，把它改成 1 再烧录：
 *   - 重影消失 → 确认是局部刷新的 GRAM 残留，可长期用 FULL，或回头查失效区域；
 *   - 重影仍在 → 与刷新方式无关，去查 gamma / 信号完整性 / 拍摄摩尔纹。 */
#define BSP_LCD_FULL_REFRESH    0

/* =====================================================================
 * 7. AMOLED 亮度（0x51 / 0x53）
 * ---------------------------------------------------------------------
 * 置 0 时完全不发亮度命令，用驱动默认值 —— 首调建议先 0，
 * 确认能正常点亮后再改 1 调亮度，避免一上来就被一条不合适的命令搞黑屏。
 * ===================================================================== */
#define BSP_LCD_BRIGHTNESS_ENABLE   1
/* 组件内置表把 0x51 直接写成 0xFF，全亮下白底会发灰发紫、对比度下降；
 * 按微雪例程的 0xD0 作为默认，画面更干净。 */
#define BSP_LCD_BRIGHTNESS_DEFAULT  0xD0    /* 0x00~0xFF */

/* =====================================================================
 * 7b. 命令通路探针（纯白屏定位用）
 * ---------------------------------------------------------------------
 * 置 1 时，上电会在 init 之前先：
 *   等 1.5 s（此刻应为上电默认白）→ 发 DISPOFF(0x28) 停 3 s → 发 DISPON(0x29)
 *
 * 判据（只需要盯着屏幕）：
 *   DISPOFF 那 3 秒【变黑】  → 命令通路正常，纯白是「GRAM 写不进去」→ 查数据/位序
 *   DISPOFF 那 3 秒【仍纯白】→ 命令压根没被接收 → 查 D0~D3 位序、CS、时钟
 * 定位完成后改回 0，恢复正常上电流程。
 * ===================================================================== */
#define BSP_LCD_DIAG_CMD_PROBE      0

/* =====================================================================
 * 8. 应用行为
 * ===================================================================== */
#define APP_RUN_SELFTEST    0       /* 1 = 上电先跑纯色/灰阶/栅格自检，再进 LVGL */
#define APP_I2C_SCAN        1       /* 1 = 上电扫 I2C 总线（诊断 CST9220 / TCA9538） */
