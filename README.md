# AMOLED216_Test_ESP-IDF

> 最新车钟界面、开机画面和百分比寄存器定义见 [车钟显示与485协议](车钟显示与485协议.md)。下文较早的拨码地址和触摸开关说明不代表当前车钟界面的实现。

ESP32-S3-AMOLED-2.16 **自研驱动板 V1.0** 的点亮 / 触摸 / RS485 测试工程，按微雪官方例程
`examples/esp-idf/02_lvgl_demo_v9` 的结构改写，硬件参数全部取自
`ESP32-S3-AMOLED-2.16_驱动板设计方案.html`（v1.10）。

屏：**华彩 H0216F002AMT003A V1** · CO5300 + CST9220 · 480×480 · 31P FPC · QSPI 出货

---

## 1. 为什么没有直接用微雪的 BSP

微雪例程只有 20 行，因为把一切都交给了 `waveshare/esp32_s3_touch_amoled_2_16` 这个 BSP 组件：

```c
bsp_display_start();
bsp_display_lock(-1);
lv_demo_benchmark();
bsp_display_unlock();
```

那个 BSP 是按**微雪自己的 24P / 3.3V 单电源板**写的。你的板是 31P / 多电源，
虽然 GPIO 完全一致（方案 §12.2 已逐条核对），但 BSP 里对电源域、亮度、
初始化序列的假设与你这块板不符，直接套会**把硬件差异藏起来**，出问题反而难查。

所以本工程保留了"官方驱动组件 + 自写板级层"的结构：

| 层 | 本工程 | 微雪 BSP 里对应的东西 |
|---|---|---|
| 屏驱动 | `espressif/esp_lcd_co5300` | 同一个 |
| 触摸驱动 | `espressif/esp_lcd_touch_cst9220` | 同一个 |
| 板级参数 | `main/user_config.h` | `bsp/esp32_s3_touch_amoled_2_16.h` |
| 显示/触摸封装 | `main/bsp_lcd.c` `main/bsp_touch.c` | `bsp_display_start()` 内部 |
| 应用 | `main/main.c` | `main/main.c` |

---

## 2. 引脚对照（照这张核对，错一根就黑屏或花屏）

### 显示（QSPI）

| 屏 J4 脚 | 屏厂名称 | 本板网络 | GPIO | 备注 |
|---|---|---|---|---|
| 15 | CSX | LCD_CS | **12** | 串 0/22Ω 阻尼 |
| 18 | WRX / SCL | LCD_SCLK | **38** | QSPI 必须用，不能接地 |
| 16 | SDI (data in 0) | LCD_D0 | **4** | |
| 17 | DCX (data in 1) | LCD_D1 | **5** | |
| 20 | D(0) (data in 2) | LCD_D2 | **6** | ⚠ 名字与位序相反 |
| 19 | D(1) (data in 3) | LCD_D3 | **7** | ⚠ 名字与位序相反 |
| 14 | RESET | LCD_RST | **39** | 10k↓ + 100nF，低有效 |
| 21 | TE | LCD_TE | 13 | 经 R75 0Ω，**默认不贴**，本工程不用 |

### 触摸（1.8V 逻辑，板上已转换）

| 屏 J4 脚 | 网络 | GPIO | 转换器件 |
|---|---|---|---|
| 2 | TP_INT_1V8 | **11** | U11 LVC1T45（A→B） |
| 3 | TP_RST_1V8 | **40** | U12 LVC1T45（B→A） |
| 4 | I2C_SDA_1V8 | **15** | U7 PCA9306 |
| 5 | I2C_SCL_1V8 | **14** | U7 PCA9306 |

> ⚠ **SCL=14 / SDA=15**。3.49 板是 SCL=18 / SDA=17，数字相邻但顺序相反，
> 从那个工程抄过来必错。

### RS485（Modbus RTU）

原理图 MCU 网络到 GPIO 的映射为 TX=IO17、RX=IO18、DE=IO21。固件使用 UART2 半双工，
9600 bit/s、8N1；上位机为 Modbus 主站，屏为从站。电脑须通过 USB-RS485 转换器连接 A/B，
不能将 RS232 电平接到 RS485 总线。

| 项目 | 实现 |
|---|---|
| 从站地址 | TCA9538 输入 P0~P4（DIP1~5）低 5 位；约每 2 秒更新；地址 0 保留，固件回退为 1 |
| 开关状态 | Coil 00001（协议地址 0），上电默认 OFF，不掉电保存 |
| 读取 | 功能码 `0x01`，读取 Coil 00001；电脑按需轮询，Modbus 从站不会主动上报 |
| 写入 | 功能码 `0x05`；写 `0xFF00`=ON，写 `0x0000`=OFF |
| 触摸 | 触摸屏上开关会更新同一个 Coil；电脑下一次轮询读到新状态 |

地址为 1 时的 Modbus RTU 请求/应答示例（十六进制，CRC 低字节先发）：

| 用途 | RTU 帧 |
|---|---|
| 读 Coil 00001 | 请求 `01 01 00 00 00 01 FD CA` |
| Coil 当前 OFF | 响应 `01 01 01 00 51 88` |
| Coil 当前 ON | 响应 `01 01 01 01 90 48` |
| 写 ON | 请求及正常回显 `01 05 00 00 FF 00 8C 3A` |
| 写 OFF | 请求及正常回显 `01 05 00 00 00 00 CD CA` |

注意：Modbus 主站工具有的使用从 0 开始的协议地址，有的界面显示 00001；确认所选工具的地址编号约定。
实现只支持单个线圈地址 0 的功能码 `0x01`/`0x05`，其他功能码不支持。

### 电源（全部硬件固定，软件不控制）

| 脚 | 实际电压 | 说明 |
|---|---|---|
| J4.6 TP_3.3 | **2.8V** | 脚名误导；U9 XC6206P282 供，**严禁接 3V3** |
| J4.8 IOVCC | 3.3V | 直连 +3V3 |
| J4.9 VCI | 3.3V | 经 0Ω |
| J4.10 VBAT | **4.0V** | U6 4V0，3.7~4.5V |
| J4.11 VCI_EN | 3.3V | 0Ω 默认上拉 |
| J4.13 MTP PWR | **GND** | 8V 编程脚，只许接 GND |

---

## 3. 与微雪例程的四处实质差异

1. **允许局部刷新**
   3.49 那块 AXS15231B 在 QSPI 下**不发 RASET**，只能整帧顺序写；CO5300 有完整的
   CASET + RASET，所以本工程用 `LV_DISPLAY_RENDER_MODE_PARTIAL` + 480×80 双缓冲，
   帧率和内存都远好于整帧模式（整帧要 460 KB）。

2. **没有背光**
   AMOLED 自发光，本板没有 BL_PWM。亮度只能走 CO5300 的 `0x51` + `0x53`，
   见 `BSP_LCD_BRIGHTNESS_ENABLE`（**默认关闭**，首调先别碰）。

3. **复位时序按 Datasheet 写死**
   T3（RESET 低）≥10 ms、T4（释放到首条命令）≥60 ms、T6（init 到显示开）≥83 ms，
   在 `user_config.h` 里是 `12 / 65 / 90`，都留了余量。
   本板 R34 是 10k **下拉**，上电时面板天然处于复位态，所以不会锁存乱码。

4. **SPI host 用 SPI2**
   微雪 BSP 用哪个 host 由其内部决定；本工程显式用 `SPI2_HOST`，避免与
   PSRAM / Flash 的 SPI0/1 抢资源。

---

## 4. 编译与烧录

```bash
cd AMOLED216_Test_ESP-IDF
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

首次 build 会从组件仓库拉三个依赖（需要联网）：
`esp_lcd_co5300 ^2.2.0`、`esp_lcd_touch_cst9220 ^0.1.2`、`lvgl 9.*`。

> 本机 ESP-IDF 只装了 esp32p4 target，**这份工程没有在本机编译过**。
> 代码里的结构体字段是按
> `esp_lcd_co5300 v2.2.0` 与 `esp_lcd_touch_cst9220 v0.1.2` 的官方示例逐字段核对的。
> 若 build 报字段名不存在，99% 是组件版本被升了，见 §7。

---

## 5. 上电应该看到什么

串口顺序：

```
[BOOT] 冷启动，reset_reason=上电复位
==============================================================
  ESP32-S3-AMOLED-2.16 V1.0 (CO5300 480x480 QSPI)
  屏   : CO5300 480x480 AMOLED  QSPI  CS=IO12 SCLK=IO38 D0..D3=IO4/5/6/7
  复位 : IO39（板上 10k 下拉 + 100nF；低 12ms / 释放等 65ms / t6 90ms）
  触摸 : CST9220  I²C SCL=IO14 SDA=IO15  INT=IO11  RST=IO40
  芯片 : ESP32-S3 rev v0.2  Flash 16 MB  PSRAM 8192 KB
==============================================================
I²C 扫描：
  0x5A  <-- CST9220 触摸（规格书/微雪例程地址）
  0x70  <-- U8 TCA9538 拨码
---- 阶段 2-屏初始化 ----
CO5300 就绪：480x480  ...  40 MHz  swap_D2D3=0
---- 阶段 3-自检 ----
==== 屏幕自检开始 ====
① 纯色：红 / 绿 / 蓝 / 白
② 16 级灰阶
③ 四角定位
④ 黑色
---- 阶段 4-LVGL ----
LVGL v9 端口就绪：PARTIAL 局部刷新，缓冲 76800 B x2
---- 阶段 5-触摸 ----
CST9220 就绪：...
Modbus RTU slave ready: addr=1, UART2 TX=IO17 RX=IO18 DE=IO21, 9600 8N1
Coil 00001: writable/readable switch state (FC01/FC05)
---- 阶段 6-RS485界面 ----
RS485 测试界面已加载：触摸开关可改变 Modbus Coil 00001
---- 阶段 7-主循环 ----
[心跳] t=8.3 s  内部RAM剩余=xxx KB  PSRAM剩余=xxxx KB
```

RS485 就绪日志会显示从站地址、UART2、IO17/IO18/IO21 和 9600 8N1。屏幕表现：红 → 绿 → 蓝 → 白
（各 0.5 s）→ 灰阶 1 s → 四角十字 1.2 s → 全黑 0.4 s → RS485 开关界面。

---

## 6. 故障判据

| 现象 | 原因 | 处理 |
|---|---|---|
| 全黑无光，串口正常 | 面板没通电/没初始化 | 量 J4.10 VBAT=4.0V、J4.9 VCI=3.3V、J4.11 VCI_EN=3.3V；确认 IM=QSPI（R70/R71 10k） |
| 全黑但 I²C 扫不到 0x1A | 触摸侧 2.8V 或 1.8V 缺失 | 量 J4.6=2.8V、U10 VOUT=1.80V；未贴 R47 时先量 J4.6 是否自带 2.8V |
| 花屏 / 竖条 / 色块 | D0~D3 位序，或 D2/D3 接反 | 先 `BSP_LCD_SWAP_D2_D3 1`，仍花则降 `BSP_LCD_PCLK_HZ` 到 20 MHz |
| 红蓝互换 / 偏色 | RGB565 字节序 | `BSP_LCD_RGB565_SWAP` 翻成 0 |
| 图像整体偏移 / 四角不对称 | J4.20 与 J4.19 接反，或 t4 不足 | 核对接线；把 `BSP_LCD_RST_RELEASE_MS` 加到 100 |
| 触摸没反应但显示正常 | I²C 没通或坐标映射反 | 先看扫描有没有 0x5A；再调 `BSP_TP_SWAP_XY / FLIP_X / FLIP_Y` |
| RS485 无响应 | A/B 接线、站地址、串口参数或 DE 方向不匹配 | 检查为 9600 8N1，确认 A/B、IO17/18/21 和拨码地址；查启动日志 |
| RS485 地址错误/重复 | TCA9538 不可读或多个从站地址相同 | 确认 I²C 扫描看到 0x70；检查 DIP1~5，避免全 OFF 地址回退 1 时与其他从站冲突 |
| 跑几秒黑屏 / 重启 | 见串口 `重启！原因 = ...` | `brownout` → 量全白时 3V3 与 VBAT 跌落；`panic` → 翻 Backtrace |

### 关于"黑屏"

AMOLED 显示黑色时是**真的不发光**，和"没点亮"肉眼无法区分。本工程的做法：
自检顺序里黑色放最后、只停 400 ms，之后立刻进 LVGL 界面。
如果你看到黑屏**之后串口还在每秒打心跳**，说明 MCU 活着、面板在工作，
大概率只是画面本来就是黑的。

---

## 7. 已知限制与待办

1. **初始化码不是屏厂版**
   当前用的是 `esp_lcd_co5300` 内置的 480×480 表（方案 §9 允许"先用微雪表点亮"）。
   gamma / VCOM / 电压档是屏厂调校值，**若整体偏暗、发灰、色偏，先换屏厂那版表**，
   不要改硬件。改法：在 `bsp_lcd.c` 里按 `co5300_lcd_init_cmd_t` 数组填
   `vendor_cfg.init_cmds` 与 `init_cmds_size`。

2. **触摸 API 可能随组件版本变化**
   本工程用的是 `esp_lcd_touch_cst9220 v0.1.2` 文档给的
   `esp_lcd_touch_read_data()` + `esp_lcd_touch_get_data()` + `esp_lcd_touch_point_data_t`。
   如果 build 报这几个符号找不到，说明依赖被解析到了 v1.x，把 `bsp_touch.c` 的
   `bsp_touch_read_raw()` 换成旧 API：
   ```c
   esp_lcd_touch_point_data_t *p = NULL;
   uint8_t n = 0;
   esp_lcd_touch_get_coordinates(s_tp, &p, NULL, &n, 1);
   ```

3. **亮度接口未验证**
   `0x51`/`0x53` 的写法与微雪 BSP 一致，但本工程默认关闭
   （`BSP_LCD_BRIGHTNESS_ENABLE 0`）。确认点亮后再置 1 试，若变黑屏就改回 0。

4. **TE 未启用**
   板上 R75 默认不贴。需要撕裂同步时贴 R75，并在 `bsp_lcd.c` 里把 TE 接进
   VSYNC 回调（`lv_display_set_...`），当前不需要。
