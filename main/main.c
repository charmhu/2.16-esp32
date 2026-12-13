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

/* 软件设置从站地址（1~9）的 UI 状态 */
static lv_obj_t *s_pending_label;   /* "已选: N" */
static lv_obj_t *s_save_status;      /* 保存结果提示 */
static lv_obj_t *s_sel_btn;          /* 当前高亮的数字按钮 */
static uint8_t   s_pending_addr;     /* 已选但未保存的地址 */

#define DIGIT_BTN_COLOR  0x1E293B     /* 数字键默认底色 */
#define DIGIT_SEL_COLOR  0x2563EB     /* 选中高亮色 */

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

/* 点了 1~9 某个数字键：更新"已选"高亮和待保存地址（还没写 NVS） */
static void digit_event_cb(lv_event_t *event)
{
    lv_obj_t *btn = lv_event_get_target(event);
    uint8_t d = (uint8_t)(intptr_t)lv_event_get_user_data(event);
    if (d < 1 || d > 9) {
        return;
    }

    if (s_sel_btn) {
        lv_obj_set_style_bg_color(s_sel_btn, lv_color_hex(DIGIT_BTN_COLOR), 0);
    }
    s_sel_btn = btn;
    lv_obj_set_style_bg_color(btn, lv_color_hex(DIGIT_SEL_COLOR), 0);
    s_pending_addr = d;
    lv_label_set_text_fmt(s_pending_label, "已选: %u   点「保存」生效", d);
    lv_label_set_text(s_save_status, "");   /* 清掉上一次的保存结果 */
}

/* 点「保存」：把已选地址写入 NVS 并即时生效（后续收发立即用新地址） */
static void save_event_cb(lv_event_t *event)
{
    (void)event;
    esp_err_t err = modbus_slave_set_address(s_pending_addr);
    if (err == ESP_OK) {
        lv_label_set_text_fmt(s_address_label, "SLAVE ADDRESS: %u", s_pending_addr);
        lv_label_set_text(s_save_status, "已保存，掉电不丢失");
        lv_obj_set_style_text_color(s_save_status, lv_color_hex(0x35D07F), 0);
    } else {
        lv_label_set_text_fmt(s_save_status, "保存失败: %s", esp_err_to_name(err));
        lv_obj_set_style_text_color(s_save_status, lv_color_hex(0xEF4444), 0);
    }
}

static void create_rs485_ui(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101827), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    /* 标题 + 当前生效地址（来自 NVS，掉电不丢） */
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "RS485  MODBUS RTU");
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    s_address_label = lv_label_create(screen);
    lv_label_set_text_fmt(s_address_label, "SLAVE ADDRESS: %u", modbus_slave_get_address());
    lv_obj_set_style_text_color(s_address_label, lv_color_hex(0xA8B3C7), 0);
    lv_obj_align(s_address_label, LV_ALIGN_TOP_MID, 0, 56);

    /* ---- 左侧：1~9 数字小键盘（点选后再点「保存」才写入 NVS） ---- */
    lv_obj_t *cap = lv_label_create(screen);
    lv_label_set_text(cap, "从站地址 (1~9):");
    lv_obj_set_style_text_color(cap, lv_color_hex(0xA8B3C7), 0);
    lv_obj_align(cap, LV_ALIGN_TOP_LEFT, 30, 92);

    s_pending_addr = modbus_slave_get_address();
    if (s_pending_addr < 1 || s_pending_addr > 9) {
        s_pending_addr = 1;   /* 当前地址超出 1~9 时，默认高亮 1 */
    }
    s_sel_btn = NULL;
    const lv_coord_t btn_size = 52;
    const lv_coord_t gap = 10;
    const lv_coord_t kp_x0 = 30;
    const lv_coord_t kp_y0 = 120;
    for (uint8_t d = 1; d <= 9; d++) {
        uint8_t idx = d - 1;
        lv_coord_t col = idx % 3;
        lv_coord_t row = idx / 3;
        lv_coord_t x = kp_x0 + col * (btn_size + gap);
        lv_coord_t y = kp_y0 + row * (btn_size + gap);

        lv_obj_t *btn = lv_button_create(screen);
        lv_obj_set_size(btn, btn_size, btn_size);
        lv_obj_set_style_bg_color(btn, lv_color_hex(DIGIT_BTN_COLOR), 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_align(btn, LV_ALIGN_TOP_LEFT, x, y);
        lv_obj_add_event_cb(btn, digit_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)d);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text_fmt(lbl, "%u", d);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_24, 0);
        lv_obj_center(lbl);

        if (d == s_pending_addr) {
            s_sel_btn = btn;
            lv_obj_set_style_bg_color(btn, lv_color_hex(DIGIT_SEL_COLOR), 0);
        }
    }

    /* ---- 右侧：Coil 00001 触摸开关（保留原有功能） ---- */
    s_state_label = lv_label_create(screen);
    lv_obj_set_style_text_font(s_state_label, &lv_font_montserrat_24, 0);
    lv_obj_align(s_state_label, LV_ALIGN_TOP_LEFT, 312, 130);

    s_switch = lv_switch_create(screen);
    lv_obj_set_size(s_switch, 118, 62);
    lv_obj_align(s_switch, LV_ALIGN_TOP_LEFT, 305, 175);
    s_ui_switch_state = modbus_slave_get_coil0();
    if (s_ui_switch_state) {
        lv_obj_add_state(s_switch, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_switch, switch_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    update_switch_ui(s_ui_switch_state);

    lv_obj_t *hint = lv_label_create(screen);
    lv_label_set_text(hint, "Touch to toggle\nCoil 00001");
    lv_obj_set_style_text_color(hint, lv_color_hex(0xA8B3C7), 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(hint, 150);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 290, 255);

    /* ---- 底部：已选 / 保存 / 保存结果 ---- */
    s_pending_label = lv_label_create(screen);
    lv_label_set_text_fmt(s_pending_label, "已选: %u   点「保存」生效", s_pending_addr);
    lv_obj_set_style_text_color(s_pending_label, lv_color_hex(0x35D07F), 0);
    lv_obj_align(s_pending_label, LV_ALIGN_TOP_MID, 0, 316);

    lv_obj_t *save = lv_button_create(screen);
    lv_obj_set_size(save, 130, 42);
    lv_obj_set_style_radius(save, 10, 0);
    lv_obj_align(save, LV_ALIGN_TOP_MID, 0, 346);
    lv_obj_add_event_cb(save, save_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *save_lbl = lv_label_create(save);
    lv_label_set_text(save_lbl, "保 存");
    lv_obj_center(save_lbl);

    s_save_status = lv_label_create(screen);
    lv_label_set_text(s_save_status, "");
    lv_obj_set_style_text_color(s_save_status, lv_color_hex(0x35D07F), 0);
    lv_obj_align(s_save_status, LV_ALIGN_TOP_MID, 0, 398);

#if APP_RS485_RX_PROBE
    /* 485 接收显示区：把电脑发来的原始字节按 HEX 显示在这里（调试用） */
    s_rx_label = lv_label_create(screen);
    lv_label_set_text(s_rx_label, "RX: --");
    lv_obj_set_style_text_color(s_rx_label, lv_color_hex(0x35D07F), 0);
    lv_obj_set_style_text_align(s_rx_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_rx_label, 430);
    lv_label_set_long_mode(s_rx_label, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_rx_label, LV_ALIGN_TOP_MID, 0, 432);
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

        /* 从站地址改由屏幕软件设置并保存到 NVS（见 create_rs485_ui），
         * 不再轮询拨码。地址变更在 modbus_slave_set_address() 里即时生效。 */
    }
}
