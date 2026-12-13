/**
 * @file    main.c
 * @brief   ESP32-S3-AMOLED-2.16 自研驱动板 —— Modbus RTU 从站 + 触摸设置界面
 *
 * 上电顺序（按硬件风险排序）：
 *   1. 打印板卡信息 + 复位原因 + 上次停在哪一步
 *   2. I²C 初始化 + 总线扫描 + Modbus 从站（地址从 NVS 读取）
 *   3. 屏初始化（QSPI + 复位 t3/t4 + init + t6 + 显示开）
 *   4. 硬件自检：纯色 / 灰阶 / 四角
 *   5. LVGL（局部刷新）+ 触摸注册
 *   6. WiFi STA（读取 NVS 凭据自动重连，失败不影响主功能）
 *   7. 界面：主界面 / 长按密码 / 设置（485 地址、WiFi、版本检查）
 *   8. 后台心跳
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

#include "app_ui.h"
#include "bsp_i2c.h"
#include "bsp_lcd.h"
#include "bsp_touch.h"
#include "modbus_slave.h"
#include "selftest.h"
#include "user_config.h"
#include "wifi_mgr.h"

static const char *TAG = "app";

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
    "4-LVGL", "5-触摸", "6-界面", "7-主循环",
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

    /* ---------- 6. WiFi STA（失败不影响界面与 485） ---------- */
    esp_err_t werr = wifi_mgr_init();
    if (werr != ESP_OK) {
        ESP_LOGW(TAG, "WiFi 初始化失败: %s", esp_err_to_name(werr));
    }

    /* ---------- 7. 界面 ---------- */
    stage_set(STAGE_UI);
    if (bsp_lcd_lvgl_lock(-1)) {
        app_ui_init();
        bsp_lcd_lvgl_unlock();
    }
    ESP_LOGI(TAG, "界面已加载：长按屏幕中心 %d 秒进入设置", APP_LONGPRESS_MS / 1000);

    /* ---------- 8. 主循环 ---------- */
    stage_set(STAGE_IDLE);
    int64_t next_hb = esp_timer_get_time() + 1000000;
    int64_t next_diag = esp_timer_get_time() + 5000000;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));

        if (esp_timer_get_time() >= next_hb) {
            next_hb = esp_timer_get_time() + 1000000;
            heartbeat();
        }

        /* 每 5 秒打印一次刷新计数和 LVGL 内存：如果点按钮后 flush 不再增长，
         * 说明是 LVGL 停止渲染；如果 flush 持续增长但屏幕黑，问题在面板/信号。 */
        if (esp_timer_get_time() >= next_diag) {
            next_diag += 5000000;
            uint32_t flushes = bsp_lcd_flush_count();
            if (bsp_lcd_lvgl_lock(100)) {
                lv_mem_monitor_t mon;
                lv_mem_monitor(&mon);
                bsp_lcd_lvgl_unlock();
                ESP_LOGI(TAG, "[diag] flush=%u lvgl_free=%u biggest=%u frag=%u%%",
                         (unsigned)flushes, (unsigned)mon.free_size,
                         (unsigned)mon.free_biggest_size, (unsigned)mon.frag_pct);
            } else {
                ESP_LOGW(TAG, "[diag] flush=%u（拿 LVGL 锁超时）", (unsigned)flushes);
            }
        }
    }
}
