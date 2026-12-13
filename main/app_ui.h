#pragma once

/* 建好全部界面（主界面 / 密码弹窗 / 设置界面）并启动界面定时器。
 * 必须在 LVGL 已经初始化、并且持有 bsp_lcd_lvgl_lock() 的情况下调用。 */
void app_ui_init(void);
