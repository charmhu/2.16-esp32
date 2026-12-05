/**
 * @file    main.c
 * @brief   ESP32-S3-AMOLED-2.16 自研驱动板 V1.0 —— 点亮 / 触摸 / 拨码 测试
 *
 * 上电顺序（按硬件风险排序）：
 *   1. 打印板卡信息 + 复位原因 + 上次停在哪一步
 *   2. I²C 初始化 + 总线扫描（应看到 CST9220 与 0x70）
 *   3. 屏初始化（QSPI + 复位 t3/t4 + init + t6 + 显示开）
 *   4. 硬件自检：纯色 / 灰阶 / 四角
 *   5. LVGL（局部刷新）+ 触摸注册
 *   6. RS485 Modbus 控制界面
 *   7. 后台心跳 + 开关状态同步 + 拨码轮询
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "bsp_i2c.h"
#include "bsp_lcd.h"
#include "bsp_touch.h"
#include "modbus_slave.h"
#include "selftest.h"
#include "user_config.h"

static const char *TAG = "app";
static lv_obj_t *s_switch;
static lv_obj_t *s_state_label;
static lv_obj_t *s_address_label;
#if APP_RS485_RX_PROBE
static lv_obj_t *s_rx_label;
#endif
static bool s_ui_switch_state;

static void update_switch_ui(bool value)
{
    s_ui_switch_state = value;
    if (value) {
        lv_obj_add_state(s_switch, LV_STATE_CHECKED);
        lv_label_set_text(s_state_label, "ON");
        lv_obj_set_style_text_color(s_state_label, lv_color_hex(0x35D07F), 0);
    } else {
        lv_obj_remove_state(s_switch, LV_STATE_CHECKED);
        lv_label_set_text(s_state_label, "OFF");
        lv_obj_set_style_text_color(s_state_label, lv_color_hex(0xF5A623), 0);
    }
}

static void switch_event_cb(lv_event_t *event)
{
    lv_obj_t *target = lv_event_get_target(event);
    bool value = lv_obj_has_state(target, LV_STATE_CHECKED);
    modbus_slave_set_coil0(value);
    update_switch_ui(value);
}

static void create_rs485_ui(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101827), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "RS485  MODBUS RTU");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 38);

    s_address_label = lv_label_create(screen);
    lv_label_set_text_fmt(s_address_label, "SLAVE ADDRESS: %u", modbus_slave_get_address());
    lv_obj_set_style_text_color(s_address_label, lv_color_hex(0xA8B3C7), 0);
    lv_obj_align(s_address_label, LV_ALIGN_TOP_MID, 0, 78);

    s_state_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_state_label, &lv_font_montserrat_24, 0);
    lv_obj_align(s_state_label, LV_ALIGN_CENTER, 0, -55);

    s_switch = lv_switch_create(screen);
    lv_obj_set_size(s_switch, 118, 62);
    lv_obj_align(s_switch, LV_ALIGN_CENTER, 0, 25);
    s_ui_switch_state = modbus_slave_get_coil0();
    if (s_ui_switch_state) {
        lv_obj_add_state(s_switch, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_switch, switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    update_switch_ui(s_ui_switch_state);

    lv_obj_t *hint = lv_label_create(screen);
    lv_label_set_text(hint, "Touch to toggle  |  Coil 00001");
    lv_obj_set_style_text_color(hint, lv_color_hex(0xA8B3C7), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -42);

#if APP_RS485_RX_PROBE
    /* 485 接收显示区：把电脑发来的原始字节按 HEX 显示在这里（调试用） */
    s_rx_label = lv_label_create(screen);
    lv_label_set_text(s_rx_label, "RX: --");
    lv_obj_set_style_text_color(s_rx_label, lv_color_hex(0x35D07F), 0);
    lv_obj_set_style_text_align(s_rx_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_rx_label, 430);
    lv_label_set_long_mode(s_rx_label, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_rx_label, LV_ALIGN_BOTTOM_MID, 0, -92);
#endif
}

#if APP_RS485_RX_PROBE
/* 485 收到数据后刷新屏幕（在 Modbus 接收任务上下文里被调用） */
static void rs485_rx_display_cb(const uint8_t *data, size_t len)
{
    char hex[3 * 16 + 8];
    size_t shown = len > 16 ? 16 : len;
    size_t pos = 0;

    for (size_t i = 0; i < shown; i++) {
        pos += (size_t)snprintf(hex + pos, sizeof(hex) - pos, "%02X ", data[i]);
    }
    hex[pos] = '\0';

    if (s_rx_label && bsp_lcd_lvgl_lock(-1)) {
        lv_label_set_text_fmt(s_rx_label, "RX %u B\n%s", (unsigned)len, hex);
        bsp_lcd_lvgl_unlock();
    }
}
#endif

/* ---------------------------------------------------------------------
 * 轻量飞行记录仪：把"跑到哪一步"存进 RTC 内存，panic/brownout 复位后仍保留。
 * 这样重启后第一行日志就能告诉我们上次死在哪，不用靠猜。
 * --------------------------------------------------------------------- */
#define STAGE_MAGIC 0x41323136u   /* 'A216' */

typedef enum {
    STAGE_BOOT = 0,
    STAGE_I2C,
    STAGE_LCD,
    STAGE_SELFTEST,
    STAGE_LVGL,
    STAGE_TOUCH,
    STAGE_UI,
    STAGE_IDLE,
    STAGE_MAX
} app_stage_t;

static const char *k_stage_name[STAGE_MAX] = {
    "0-上电", "1-I2C", "2-屏初始化", "3-自检",
    "4-LVGL", "5-触摸", "6-RS485界面", "7-主循环",
};

RTC_NOINIT_ATTR static uint32_t s_magic;
RTC_NOINIT_ATTR static uint32_t s_stage;
RTC_NOINIT_ATTR static uint32_t s_boots;

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "上电复位";
    case ESP_RST_EXT:       return "外部复位脚";
    case ESP_RST_SW:        return "软件重启";
    case ESP_RST_PANIC:     return "异常/panic";
    case ESP_RST_INT_WDT:   return "中断看门狗";
    case ESP_RST_TASK_WDT:  return "任务看门狗";
    case ESP_RST_WDT:       return "其他看门狗";
    case ESP_RST_DEEPSLEEP: return "深睡唤醒";
    case ESP_RST_BROWNOUT:  return "欠压 brownout（供电掉压！）";
    default:                return "未知";
    }
}

static void bootlog_begin(void)
{
    esp_reset_reason_t r = esp_reset_reason();

    if (s_magic == STAGE_MAGIC) {
        s_boots++;
        const char *prev = (s_stage < STAGE_MAX) ? k_stage_name[s_stage] : "未知";
        ESP_LOGW(TAG, "");
        ESP_LOGW(TAG, "=========== 重启！原因 = %s ===========", reset_reason_str(r));
        ESP_LOGW(TAG, "上一次停在：%s   累计启动 %u 次", prev, (unsigned)s_boots);
        if (r == ESP_RST_BROWNOUT) {
            ESP_LOGW(TAG, ">>> 供电掉压：量 VBAT(4.0V) 与 3V3 在全白画面时是否跌落");
        } else if (r == ESP_RST_PANIC || r == ESP_RST_TASK_WDT) {
            ESP_LOGW(TAG, ">>> 软件崩溃：向上翻 Guru Meditation / Backtrace");
        }
        ESP_LOGW(TAG, "=================================================");
        ESP_LOGW(TAG, "");
    } else {
        s_boots = 1;
        ESP_LOGI(TAG, "[BOOT] 冷启动，reset_reason=%s", reset_reason_str(r));
    }
    s_magic = STAGE_MAGIC;
    s_stage = STAGE_BOOT;
}

static void stage_set(app_stage_t st)
{
    s_stage = (uint32_t)st;
    ESP_LOGI(TAG, "---- 阶段 %s (t=%.2f s) ----",
             k_stage_name[st], (double)esp_timer_get_time() / 1000000.0);
}

static void heartbeat(void)
{
    ESP_LOGI(TAG, "[心跳] t=%.1f s  内部RAM剩余=%u KB  PSRAM剩余=%u KB",
             (double)esp_timer_get_time() / 1000000.0,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

static void print_banner(void)
{
    esp_chip_info_t chip = {0};
    esp_chip_info(&chip);

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        flash_size = 0;
    }
    size_t psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "==============================================================");
    ESP_LOGI(TAG, "  %s", BSP_BOARD_NAME);
    ESP_LOGI(TAG, "  屏   : CO5300 %dx%d AMOLED  QSPI  CS=IO%d SCLK=IO%d D0..D3=IO%d/%d/%d/%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES,
             BSP_PIN_LCD_CS, BSP_PIN_LCD_PCLK,
             BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3);
    ESP_LOGI(TAG, "  复位 : IO%d（板上 10k 下拉 + 100nF；低 %dms / 释放等 %dms / t6 %dms）",
             BSP_PIN_LCD_RST, BSP_LCD_RST_LOW_MS, BSP_LCD_RST_RELEASE_MS, BSP_LCD_T6_MS);
    ESP_LOGI(TAG, "  触摸 : CST9220  I²C SCL=IO%d SDA=IO%d  INT=IO%d  RST=IO%d",
             BSP_PIN_I2C_SCL, BSP_PIN_I2C_SDA, BSP_PIN_TP_INT, BSP_PIN_TP_RST);
    ESP_LOGI(TAG, "  芯片 : %s rev v%d.%d  Flash %u MB  PSRAM %u KB",
             (chip.model == CHIP_ESP32S3) ? "ESP32-S3" : "unknown",
             chip.revision / 100, chip.revision % 100,
             (unsigned)(flash_size / (1024 * 1024)), (unsigned)(psram / 1024));
    ESP_LOGI(TAG, "==============================================================");

    if (psram == 0) {
        ESP_LOGW(TAG, "PSRAM 未初始化！LVGL 缓冲申请会失败，先确认模组是 N16R8 且 sdkconfig 已开 Octal PSRAM");
    }
}

void app_main(void)
{
    bootlog_begin();
    print_banner();

    /* ---------- 1. I²C ---------- */
    stage_set(STAGE_I2C);
    ESP_ERROR_CHECK(bsp_i2c_init());
    bsp_i2c_scan();
    bsp_exp_report();
    ESP_ERROR_CHECK(modbus_slave_init());

    /* ---------- 2. 屏 ---------- */
    stage_set(STAGE_LCD);
    esp_err_t err = bsp_lcd_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[FATAL] bsp_lcd_init 失败: %s", esp_err_to_name(err));
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            heartbeat();
        }
    }

    /* ---------- 3. 自检 ---------- */
    stage_set(STAGE_SELFTEST);
#if APP_RUN_SELFTEST
    selftest_run();
#endif

    /* ---------- 4. LVGL ---------- */
    stage_set(STAGE_LVGL);
    err = bsp_lcd_lvgl_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[FATAL] LVGL 初始化失败: %s（屏仍是自检的最后画面）", esp_err_to_name(err));
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            heartbeat();
        }
    }

    /* ---------- 5. 触摸 ---------- */
    stage_set(STAGE_TOUCH);
    if (bsp_touch_init(bsp_lcd_display()) != ESP_OK) {
        ESP_LOGW(TAG, "触摸初始化失败（不影响显示，继续）");
    }

    /* ---------- 6. RS485 控制界面 ---------- */
    stage_set(STAGE_UI);
    if (bsp_lcd_lvgl_lock(-1)) {
        create_rs485_ui();
        bsp_lcd_lvgl_unlock();
    }
#if APP_RS485_RX_PROBE
    modbus_slave_set_rx_callback(rs485_rx_display_cb);
#endif
    ESP_LOGI(TAG, "RS485 测试界面已加载：触摸开关可改变 Modbus Coil 00001");

    /* ---------- 7. 主循环 ---------- */
    stage_set(STAGE_IDLE);
    uint8_t  last_raw = 0;
    bool     has_last = false;
    int64_t  next_hb  = esp_timer_get_time() + 1000000;
    bool     last_switch_state = modbus_slave_get_coil0();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));

        bool switch_state = modbus_slave_get_coil0();
        if (switch_state != last_switch_state) {
            last_switch_state = switch_state;
            if (bsp_lcd_lvgl_lock(-1)) {
                update_switch_ui(switch_state);
                bsp_lcd_lvgl_unlock();
            }
        }

        if (esp_timer_get_time() >= next_hb) {
            next_hb = esp_timer_get_time() + 1000000;
            heartbeat();
        }

#if APP_DIP_MONITOR_MS > 0
        static int64_t next_dip = 0;
        if (esp_timer_get_time() >= next_dip) {
            next_dip = esp_timer_get_time() + (int64_t)APP_DIP_MONITOR_MS * 1000;
            uint8_t raw = 0;
            if (bsp_exp_read(&raw) == ESP_OK && (!has_last || raw != last_raw)) {
                last_raw = raw;
                has_last = true;
                modbus_slave_update_dip_address(raw);
                bsp_exp_report();
                if (bsp_lcd_lvgl_lock(-1)) {
                    lv_label_set_text_fmt(s_address_label, "SLAVE ADDRESS: %u",
                                          modbus_slave_get_address());
                    bsp_lcd_lvgl_unlock();
                }
            }
        }
#endif
    }
}
