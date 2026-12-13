/**
 * @file    selftest.c
 * @brief   屏幕自检：纯色 / 灰阶 / 四角十字
 *
 * 为什么在 LVGL 之前跑这一遍：
 *   1) 纯色立刻暴露 D0~D3 位序或 D2/D3 接反（颜色错乱、色块错位）；
 *   2) 灰阶暴露 RGB565 字节序（渐变断成色阶、红蓝互换）；
 *   3) 四角十字暴露窗口坐标/CASET-RASET 是否被正确执行（图像偏移、镜像）。
 *
 * ⚠ 本板是 AMOLED：显示"黑"时是真的全黑（不发光），
 *   所以自检顺序里把黑色放最后并只停 500ms，避免被误当成"黑屏故障"。
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_lcd.h"
#include "selftest.h"
#include "user_config.h"

static const char *TAG = "selftest";

#define ST_BAND_H   40
#define ST_BUF_PX   (BSP_LCD_H_RES * ST_BAND_H)

#define C_BLACK     0x0000
#define C_RED       0xF800
#define C_GREEN     0x07E0
#define C_BLUE      0x001F
#define C_WHITE     0xFFFF
#define C_DARK      0x0841

static uint16_t *s_buf = NULL;

static bool buf_ensure(void)
{
    if (s_buf) {
        return true;
    }
    /* 自检图案先写到这块缓冲，再由 bsp_lcd_draw_blocking 搬进内部 DMA 缓冲，
     * 所以本身不必占内部 RAM，放 PSRAM 即可（WiFi 占用后内部 RAM 很紧张）。 */
    s_buf = heap_caps_malloc(ST_BUF_PX * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!s_buf) {
        ESP_LOGE(TAG, "自检缓冲申请失败（%u B），跳过自检", (unsigned)(ST_BUF_PX * 2));
        return false;
    }
    return true;
}

/** 整屏纯色：按 40 行一段，从 y=0 顺序刷完 */
static void st_fill(uint16_t color)
{
    if (!buf_ensure()) {
        return;
    }
    for (int i = 0; i < ST_BUF_PX; i++) {
        s_buf[i] = color;
    }
    for (int y = 0; y < BSP_LCD_V_RES; y += ST_BAND_H) {
        bsp_lcd_draw_blocking(0, y, BSP_LCD_H_RES, y + ST_BAND_H, s_buf);
    }
}

/** 16 级灰阶竖条 */
static void st_gray(void)
{
    if (!buf_ensure()) {
        return;
    }
    for (int y = 0; y < ST_BAND_H; y++) {
        for (int x = 0; x < BSP_LCD_H_RES; x++) {
            int bar = x * 16 / BSP_LCD_H_RES;
            uint8_t g = (uint8_t)(bar * 17);
            s_buf[y * BSP_LCD_H_RES + x] =
                (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
        }
    }
    for (int y = 0; y < BSP_LCD_V_RES; y += ST_BAND_H) {
        bsp_lcd_draw_blocking(0, y, BSP_LCD_H_RES, y + ST_BAND_H, s_buf);
    }
}

/** 四角白块 + 中心十字 */
static uint16_t corner_px(int x, int y)
{
    const int S  = 32;
    const int cx = BSP_LCD_H_RES / 2;
    const int cy = BSP_LCD_V_RES / 2;

    bool white = false;
    if ((x < S || x >= BSP_LCD_H_RES - S) && (y < S || y >= BSP_LCD_V_RES - S)) {
        white = true;
    }
    if (x >= cx - 3 && x < cx + 3 && y >= cy - 60 && y < cy + 60) {
        white = true;
    }
    if (x >= cx - 60 && x < cx + 60 && y >= cy - 3 && y < cy + 3) {
        white = true;
    }
    return white ? C_WHITE : C_DARK;
}

static void st_corners(void)
{
    if (!buf_ensure()) {
        return;
    }
    for (int y0 = 0; y0 < BSP_LCD_V_RES; y0 += ST_BAND_H) {
        for (int r = 0; r < ST_BAND_H; r++) {
            for (int x = 0; x < BSP_LCD_H_RES; x++) {
                s_buf[r * BSP_LCD_H_RES + x] = corner_px(x, y0 + r);
            }
        }
        bsp_lcd_draw_blocking(0, y0, BSP_LCD_H_RES, y0 + ST_BAND_H, s_buf);
    }
}

/** 1px 黑白竖线 + 4px 红边框
 *  用来判断"面板是否在缩放/插值"：
 *    - 每根线都锐利分明 → 480x480 原生显示，字体发虚是 gamma/对比度/拍摄问题；
 *    - 线被糊成灰带 / 边缘出现彩色过渡 → 面板在内部缩放或 QSPI 信号完整性不足。 */
static void st_lines(void)
{
    if (!buf_ensure()) {
        return;
    }
    for (int y0 = 0; y0 < BSP_LCD_V_RES; y0 += ST_BAND_H) {
        for (int r = 0; r < ST_BAND_H; r++) {
            int y = y0 + r;
            for (int x = 0; x < BSP_LCD_H_RES; x++) {
                uint16_t c = ((x & 1) ? C_WHITE : C_BLACK);
                if (x < 4 || x >= BSP_LCD_H_RES - 4 || y < 4 || y >= BSP_LCD_V_RES - 4) {
                    c = C_RED;
                }
                s_buf[r * BSP_LCD_H_RES + x] = c;
            }
        }
        bsp_lcd_draw_blocking(0, y0, BSP_LCD_H_RES, y0 + ST_BAND_H, s_buf);
    }
}

void selftest_run(void)
{
    if (!buf_ensure()) {
        return;
    }

    ESP_LOGI(TAG, "==== 屏幕自检开始 ====");

    const struct {
        uint16_t    color;
        const char *name;
        uint32_t    hold_ms;
    } colors[] = {
        {C_RED,   "红",       800},
        {C_GREEN, "绿",       800},
        {C_BLUE,  "蓝",       800},
        /* 纯白/灰各停 3 秒：0xFFFF 全 1，任何字节序/位序错误都不可能把它变粉，
         * 所以这两屏是判断"面板白点"还是"数据通路"的关键。 */
        {C_WHITE, "白",      3000},
        {0x8410,  "50% 灰",  3000},
    };
    for (int i = 0; i < (int)(sizeof(colors) / sizeof(colors[0])); i++) {
        ESP_LOGI(TAG, "① 纯色：%s（应整片均匀，无雪花/条纹；白/灰观察是否偏粉）",
                 colors[i].name);
        st_fill(colors[i].color);
        vTaskDelay(pdMS_TO_TICKS(colors[i].hold_ms));
    }

    ESP_LOGI(TAG, "② 16 级灰阶（由黑到白平滑过渡的 16 条竖条）");
    st_gray();
    vTaskDelay(pdMS_TO_TICKS(1000));

    ESP_LOGI(TAG, "③ 四角定位（白块在内角，中心有十字；用来看偏移/镜像）");
    st_corners();
    vTaskDelay(pdMS_TO_TICKS(1200));

    ESP_LOGI(TAG, "④ 1px 黑白竖线（线锐利=原生 480x480；糊成灰带=在缩放/信号差）");
    st_lines();
    vTaskDelay(pdMS_TO_TICKS(3000));

    /* 黑色放最后，只停很短，避免与"黑屏故障"混淆 */
    ESP_LOGI(TAG, "⑤ 黑色（AMOLED 全黑是正常显示，不是故障）");
    st_fill(C_BLACK);
    vTaskDelay(pdMS_TO_TICKS(400));

    ESP_LOGI(TAG, "==== 自检结束 ====");
    ESP_LOGI(TAG, "判定参考：");
    ESP_LOGI(TAG, "  · 颜色不对/红蓝互换        → BSP_LCD_RGB565_SWAP 翻成 0 再试");
    ESP_LOGI(TAG, "  · 花屏、竖条、色块错位      → BSP_LCD_SWAP_D2_D3 = 1 重新烧录");
    ESP_LOGI(TAG, "  · 图像整体偏移/四角不对称    → 查 J4.20/J4.19 是否接反、RST 时序是否够 t4");
    ESP_LOGI(TAG, "  · 全黑无光                  → 查 VBAT 4.0V / VCI / VCI_EN=3V3 / IM 是否为 QSPI");
    ESP_LOGI(TAG, "  · 只亮不显示                → 面板通电但没收到像素，查 CS(12)/SCLK(38)");
}
