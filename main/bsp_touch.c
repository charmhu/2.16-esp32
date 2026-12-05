/**
 * @file    bsp_touch.c
 * @brief   CST9220 触摸驱动接入 + LVGL v9 输入设备
 *
 * 本板触摸链路（方案 §4.1.2 定案，全部是硬件完成的，软件不感知）：
 *   J4.2  TP_INT 1.8V → U11 SN74LVC1T45 → GPIO11
 *   J4.3  TP_RST 1.8V → U12 SN74LVC1T45 ← GPIO40
 *   J4.4  TP_SDA 1.8V → U7  PCA9306     ↔ GPIO15
 *   J4.5  TP_SCL 1.8V → U7  PCA9306     ↔ GPIO14
 *   J4.6  TP_3.3 = 2.8V（U9 XC6206P282，严禁接 3V3）
 *
 * ⚠ 复位极性：屏侧 TP_RST 是低有效，经 U12 反相？不是反相 —— LVC1T45 是缓冲器
 *   （DIR 只决定方向，不反相），所以 GPIO40 输出低 = 屏侧 TP_RST 低 = 复位。
 *   因此 .levels.reset = 0。
 */
#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_cst9220.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "bsp_i2c.h"
#include "bsp_touch.h"
#include "user_config.h"

static const char *TAG = "touch";

static esp_lcd_touch_handle_t s_tp = NULL;

esp_err_t bsp_touch_read_raw(uint16_t *x, uint16_t *y, bool *pressed)
{
    if (!s_tp) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_lcd_touch_point_data_t pts[CONFIG_ESP_LCD_TOUCH_MAX_POINTS];
    uint8_t n = 0;

    /* CST9220 偶尔会在一次 I2C 读取里拿不到完整报头，直接判为松开就会
     * 出现"摸一下没反应"。连续重试 3 次再放弃，肉眼就稳定了。 */
    esp_err_t err = ESP_ERR_NOT_FINISHED;
    for (int i = 0; i < 3; i++) {
        err = esp_lcd_touch_read_data(s_tp);
        if (err == ESP_OK) {
            break;
        }
        if (err != ESP_ERR_NOT_FINISHED) {
            return err;
        }
    }
    if (err != ESP_OK) {
        if (pressed) {
            *pressed = false;
        }
        return ESP_OK;
    }
    err = esp_lcd_touch_get_data(s_tp, pts, &n, CONFIG_ESP_LCD_TOUCH_MAX_POINTS);
    if (err != ESP_OK || n == 0) {
        if (pressed) {
            *pressed = false;
        }
        return ESP_OK;
    }
    if (x) {
        *x = pts[0].x;
    }
    if (y) {
        *y = pts[0].y;
    }
    if (pressed) {
        *pressed = true;
    }
    return ESP_OK;
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    uint16_t rx = 0, ry = 0;
    bool pressed = false;
    if (bsp_touch_read_raw(&rx, &ry, &pressed) != ESP_OK || !pressed) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

#if BSP_TP_DEBUG
    /* 触摸排查用：只要按住不放，每 ~0.3 s 打一行原始坐标。
     * 判据：
     *   按住时完全没日志 → I²C 根本没读到数据（供电/复位/地址/上拉）
     *   有日志但坐标不动或超范围 → 触摸 IC 在响应但协议/映射不对
     * 定位完成后改回 0。 */
    static uint32_t s_dbg_n;
    if ((s_dbg_n++ % 15u) == 0u) {
        ESP_LOGI(TAG, "raw x=%u y=%u", (unsigned)rx, (unsigned)ry);
    }
#endif

    int16_t x = (int16_t)rx;
    int16_t y = (int16_t)ry;

#if BSP_TP_SWAP_XY
    int16_t t = x;
    x = y;
    y = t;
#endif
#if BSP_TP_FLIP_X
    x = (int16_t)(BSP_LCD_H_RES - 1 - x);
#endif
#if BSP_TP_FLIP_Y
    y = (int16_t)(BSP_LCD_V_RES - 1 - y);
#endif

    data->point.x = x;
    data->point.y = y;
    data->state   = LV_INDEV_STATE_PRESSED;
}

esp_err_t bsp_touch_init(lv_display_t *disp)
{
    i2c_master_bus_handle_t bus = bsp_i2c_bus();
    ESP_RETURN_ON_FALSE(bus, ESP_ERR_INVALID_STATE, TAG, "call bsp_i2c_init() first");

    esp_lcd_touch_config_t tp_cfg = {
        .x_max        = BSP_LCD_H_RES,
        .y_max        = BSP_LCD_V_RES,
        .rst_gpio_num = BSP_PIN_TP_RST,
#if BSP_TP_USE_INT
        .int_gpio_num = BSP_PIN_TP_INT,
#else
        /* 本板 R46(INT 上拉)默认不贴，INT 经 U11 电平转换后未必可靠；
         * 组件本身也不注册 ISR，纯轮询最稳。 */
        .int_gpio_num = -1,
#endif
        .levels = {
            .reset     = 0,   /* 低有效 */
            .interrupt = 0,
        },
    };

    /* 先试规格书/微雪例程的 0x5A，再试 CST816 系列常见的 0x15 */
    const uint8_t addrs[] = {BSP_TP_I2C_ADDR, BSP_TP_I2C_ADDR_ALT};
    uint8_t used_addr = BSP_TP_I2C_ADDR;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < sizeof(addrs); i++) {
        esp_lcd_panel_io_handle_t io = NULL;
        esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_CST9220_CONFIG();
        io_cfg.dev_addr     = addrs[i];
        io_cfg.scl_speed_hz = BSP_I2C_HZ;
        err = esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io);
        if (err != ESP_OK) {
            continue;
        }
        err = esp_lcd_touch_new_i2c_cst9220(io, &tp_cfg, &s_tp);
        if (err == ESP_OK) {
            used_addr = addrs[i];
            break;
        }
        esp_lcd_panel_io_del(io);
    }
    ESP_RETURN_ON_ERROR(err, TAG, "CST9220 init failed（试过 0x%02X/0x%02X）",
                        BSP_TP_I2C_ADDR, BSP_TP_I2C_ADDR_ALT);

    if (disp) {
        lv_indev_t *indev = lv_indev_create();
        ESP_RETURN_ON_FALSE(indev, ESP_ERR_NO_MEM, TAG, "lv_indev_create failed");
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, touch_read_cb);
        lv_indev_set_display(indev, disp);
    }

    ESP_LOGI(TAG, "CST9220 就绪：addr=0x%02X SCL=IO%d SDA=IO%d %dHz RST=IO%d INT=%s",
             used_addr, BSP_PIN_I2C_SCL, BSP_PIN_I2C_SDA, (int)BSP_I2C_HZ, BSP_PIN_TP_RST,
             BSP_TP_USE_INT ? "启用" : "不使用（纯轮询）");
    return ESP_OK;
}
