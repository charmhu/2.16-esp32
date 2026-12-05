/**
 * @file    bsp_i2c.h
 * @brief   I²C 总线（CST9220 触摸 + U8 TCA9538 拨码 共用 GPIO14/15）
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化 I²C 主机总线（GPIO14=SCL / GPIO15=SDA，400 kHz） */
esp_err_t bsp_i2c_init(void);

/** 取总线句柄，给 esp_lcd_touch 的 panel_io 用 */
i2c_master_bus_handle_t bsp_i2c_bus(void);

/** 扫描 1~0x7F，打印应答地址（诊断用：应看到触摸与 0x70） */
void bsp_i2c_scan(void);

/** 读 U8 TCA9538 输入寄存器；设备不存在时返回错误（不致命） */
esp_err_t bsp_exp_read(uint8_t *raw);

/** 把拨码按「DIP8→bit7 / DIP7→bit6 / P5 恒 0」解出来打印 */
void bsp_exp_report(void);

#ifdef __cplusplus
}
#endif
