/**
 * @file    bsp_touch.h
 * @brief   CST9220 触摸（屏内，I2C，屏侧 1.8V / 板上去耦与电平转换已完成）
 */
#pragma once

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 CST9220 并注册成 LVGL 输入设备
 * @param disp bsp_lcd_display() 返回的显示器
 */
esp_err_t bsp_touch_init(lv_display_t *disp);

/** 直接读一次触摸（诊断用，返回原始坐标） */
esp_err_t bsp_touch_read_raw(uint16_t *x, uint16_t *y, bool *pressed);

#ifdef __cplusplus
}
#endif
