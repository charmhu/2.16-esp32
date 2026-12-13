/**
 * @file    bsp_lcd.h
 * @brief   CO5300 480x480 AMOLED（QSPI）+ LVGL v9 端口
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 建 QSPI 总线 → panel io → CO5300 → 手动复位 → init → 显示开 */
esp_err_t bsp_lcd_init(void);

/** 面板句柄（给自检等直接绘图的模块用） */
esp_lcd_panel_handle_t bsp_lcd_panel(void);

/** 阻塞式画一块区域：x 左闭右开、y 左闭右开（LVGL 原生 RGB565 位序，内部自动换字节序） */
void bsp_lcd_draw_blocking(int x_start, int y_start, int x_end, int y_end, const void *data);

/** 亮度 0~100（仅当 BSP_LCD_BRIGHTNESS_ENABLE=1 时生效） */
void bsp_lcd_set_brightness(uint8_t percent);

/** 初始化 LVGL（局部刷新 + PSRAM 双缓冲）并起 LVGL 任务 */
esp_err_t bsp_lcd_lvgl_init(void);

lv_display_t *bsp_lcd_display(void);
bool bsp_lcd_lvgl_lock(int32_t timeout_ms);
void bsp_lcd_lvgl_unlock(void);

/** 累计 LVGL flush 次数（运行期诊断：数值不再增长说明刷新停了） */
uint32_t bsp_lcd_flush_count(void);

#ifdef __cplusplus
}
#endif
