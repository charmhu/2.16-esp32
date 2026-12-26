#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t modbus_slave_init(void);
uint8_t modbus_slave_get_address(void);

/** 设置从站地址（1~247），写入 NVS 掉电保存，并立即对后续收发生效。
 * 屏幕 UI 可选择车钟地址 2；函数本身接受完整 Modbus 合法范围。 */
esp_err_t modbus_slave_set_address(uint8_t addr);

bool modbus_slave_get_coil0(void);
void modbus_slave_set_coil0(bool value);

/* 获取两侧车钟百分比的同一时刻快照，范围均为 -100..100。 */
void modbus_slave_get_percentages(int16_t *left, int16_t *right);

/* 收到一帧原始数据时的回调（在 Modbus 接收任务里调用，长度可能不足 8 字节）。
 * 用于把总线上收到的字节直接显示到屏幕。回调内不要做耗时操作。 */
typedef void (*modbus_rx_cb_t)(const uint8_t *data, size_t len);
void modbus_slave_set_rx_callback(modbus_rx_cb_t cb);
