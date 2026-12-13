/**
 * @file    bsp_lcd.c
 * @brief   CO5300 480x480 AMOLED（QSPI 4 线）+ LVGL v9 端口
 *
 * 与 3.49 板（AXS15231B）的关键差异，直接决定本文件的写法：
 *   1) **CO5300 支持 CASET + RASET**，可以按任意窗口局部刷新 → LVGL 用 PARTIAL 模式，
 *      不需要整帧 480x480 缓冲（3.49 那块屏不发 RASET，只能整帧顺序写）。
 *   2) 本板是 AMOLED，**没有背光 PWM**，亮度靠 0x51/0x53 命令。
 *   3) RST 脚 R34 是 10k 下拉 + C26 100nF：上电即复位态，软件只需再走一次 t3/t4。
 *   4) 电源 VBAT 4.0V / VCI / VCI_EN / IOVCC 全部硬件固定，软件不控制。
 *
 * 上电时序（CO5300 DS p100/p101，方案图 5b）：
 *   RESET 低 ≥10ms → 释放 → 等 ≥60ms → 首条命令 → init 完成 → 等 ≥83ms → 开显示
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_co5300.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "src/draw/sw/lv_draw_sw.h"   /* lv_draw_sw_rgb565_swap()，lvgl.h 不直接带出来 */

#include "bsp_lcd.h"
#include "user_config.h"

static const char *TAG = "bsp_lcd";

/* QSPI 命令帧格式（与驱动内部 tx_param 完全一致）：
 *   bit31..24 = 0x02（写命令操作码）
 *   bit15..8  = 命令码
 * 直接调用 esp_lcd_panel_io_tx_param() 时必须自己打包，
 * 只传裸命令码屏收到的是垃圾 —— brightness 那段原来就漏了这一层，本轮一并修正。 */
#define CO5300_CMD(c)  ((int)(((uint32_t)0x02u << 24) | (((uint32_t)(c) & 0xFFu) << 8)))

static esp_lcd_panel_handle_t s_panel    = NULL;
static esp_lcd_panel_io_handle_t s_io    = NULL;
static SemaphoreHandle_t      s_trans_sem = NULL;
static SemaphoreHandle_t      s_lvgl_mux  = NULL;
static lv_display_t          *s_disp      = NULL;
static uint8_t               *s_dma_buf   = NULL;   /* 内部 RAM，SPI DMA 只能读这里 */
static volatile uint32_t      s_flush_cnt = 0;      /* LVGL flush 次数，用于运行期诊断 */

/* =====================================================================
 * 复位
 * ===================================================================== */
static void lcd_gpio_reset(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_RST),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    /* 板上已有 10k 下拉，这里主动再拉低一次，保证低电平宽度满足 t3 */
    gpio_set_level(BSP_PIN_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(BSP_LCD_RST_LOW_MS));

    gpio_set_level(BSP_PIN_LCD_RST, 1);
    /* t4：释放复位到首条 QSPI 命令 */
    vTaskDelay(pdMS_TO_TICKS(BSP_LCD_RST_RELEASE_MS));
}

/* =====================================================================
 * 传输完成回调
 * ===================================================================== */
static bool lcd_trans_done_cb(esp_lcd_panel_io_handle_t panel_io,
                              esp_lcd_panel_io_event_data_t *edata,
                              void *user_ctx)
{
    BaseType_t woken = pdFALSE;
    if (s_trans_sem) {
        xSemaphoreGiveFromISR(s_trans_sem, &woken);
    }
    return woken == pdTRUE;
}

/* =====================================================================
 * 初始化命令表
 * ---------------------------------------------------------------------
 * 组件内置表来自通用 480x480 面板，缺少 0x58(对比度增强)、0x3A(像素格式)
 * 的显式下发，且把 0x51 写成 0xFF。华彩规格书第 7 页"初始化代码"是空的，
 * 因此这里采用已在同款板上验证过的微雪序列，只保留本板需要的方向
 * (BSP_LCD_MADCTL) 与亮度 (BSP_LCD_BRIGHTNESS_DEFAULT)。
 * ===================================================================== */
static const uint8_t s_cmd_page0[]      = {0x00};
static const uint8_t s_cmd_spi_qspi[]   = {0x80};
static const uint8_t s_cmd_colmod[]     = {0x55};   /* 16bpp / RGB565 */
static const uint8_t s_cmd_bctrl[]      = {0x20};   /* 亮度控制开 */
static const uint8_t s_cmd_hbm[]        = {0xFF};
static const uint8_t s_cmd_contrast[]   = {0x00};   /* 对比度增强关 */
static const uint8_t s_cmd_brightness[] = {BSP_LCD_BRIGHTNESS_DEFAULT};
static const uint8_t s_cmd_madctl[]     = {BSP_LCD_MADCTL};

static const co5300_lcd_init_cmd_t s_co5300_init_cmds[] = {
    {0x11, NULL,              0, 120},   /* SLPOUT */
    {0xFE, s_cmd_page0,       1, 0},
    {0xC4, s_cmd_spi_qspi,    1, 0},      /* QSPI 写显存必须 */
    {0x3A, s_cmd_colmod,      1, 0},
    {0x53, s_cmd_bctrl,       1, 0},
    {0x63, s_cmd_hbm,         1, 0},
    {0x58, s_cmd_contrast,    1, 0},
    {0x51, s_cmd_brightness,  1, 0},
    {0x36, s_cmd_madctl,      1, 0},
    {0x29, NULL,              0, 20},    /* DISPON */
};

/* =====================================================================
 * 上电空闲电平自检
 * ---------------------------------------------------------------------
 * QSPI 的 D0~D3/SCLK/CS 在 SPI 初始化前都当输入、开内部上拉：
 *   - 读到高 = 该线没有对地短路（正常）；
 *   - 读到低 = 该线被 0Ω/ESD/连锡/虚焊硬拉到地，屏收到的位就恒为 0。
 * 单根数据线恒为 0 的典型症状：纯白 0xFFFF 被削成 0xDDDD/0xBBBB/0x7777/0xEEEE，
 * 对应偏粉 / 偏紫 / 偏绿 / 偏黄，而初始化（单线 SPI）仍然正常。
 * ===================================================================== */
static void lcd_check_bus_lines_idle(void)
{
    const struct {
        int         pin;
        const char *name;
    } lines[] = {
        {BSP_PIN_LCD_D0,   "D0  "},
        {BSP_PIN_LCD_D1,   "D1  "},
        {BSP_PIN_LCD_D2,   "D2  "},
        {BSP_PIN_LCD_D3,   "D3  "},
        {BSP_PIN_LCD_PCLK, "SCLK"},
        {BSP_PIN_LCD_CS,   "CS  "},
    };

    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << lines[i].pin,
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        gpio_config(&cfg);
    }

    /* 等上拉把线拉稳，再逐个读 */
    vTaskDelay(pdMS_TO_TICKS(2));

    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        int level = gpio_get_level(lines[i].pin);
        if (lines[i].pin == BSP_PIN_LCD_PCLK) {
            /* SCLK 上有 R71 10k 下拉（IM0 strap），低电平是正常的 */
            ESP_LOGI(TAG, "自检：LCD_SCLK (GPIO%d) 空闲=%d（R71 IM0 下拉，低正常）",
                     lines[i].pin, level);
        } else if (level == 0) {
            ESP_LOGE(TAG, "自检：LCD_%s (GPIO%d) 上拉后仍为低！该线可能对地短路/连锡/ESD 击穿",
                     lines[i].name, lines[i].pin);
        } else {
            ESP_LOGI(TAG, "自检：LCD_%s (GPIO%d) 空闲=高", lines[i].name, lines[i].pin);
        }
    }
}

/* =====================================================================
 * 初始化
 * ===================================================================== */
esp_err_t bsp_lcd_init(void)
{
    lcd_check_bus_lines_idle();

    s_trans_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_trans_sem, ESP_ERR_NO_MEM, TAG, "create sem failed");

    /* DMA 缓冲必须在初始化阶段就准备好：自检（bsp_lcd_draw_blocking）跑在 LVGL 之前，
     * 而 S3 的 SPI DMA 只能读内部 RAM，不能直接读 PSRAM。
     * 这里用 BSP_LCD_DMA_BYTES（20 行）而不是整块 80 行：接入 WiFi 后
     * 内部 RAM 连续块不足以放下 76800 B，会直接导致黑屏。 */
    s_dma_buf = heap_caps_malloc(BSP_LCD_DMA_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(s_dma_buf, ESP_ERR_NO_MEM, TAG,
                        "DMA 缓冲申请失败（需 %u B 内部 RAM）", (unsigned)BSP_LCD_DMA_BYTES);

    /* ---------- QSPI 总线 ----------
     * 宏参数顺序：pclk, d0, d1, d2, d3, max_transfer_sz
     * D2/D3 的顺序由 BSP_LCD_SWAP_D2_D3 控制（屏厂 19=input3 / 20=input2 易接反） */
#if BSP_LCD_SWAP_D2_D3
    const spi_bus_config_t bus_cfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BSP_PIN_LCD_PCLK, BSP_PIN_LCD_D0, BSP_PIN_LCD_D1,
        BSP_PIN_LCD_D3,   BSP_PIN_LCD_D2,     BSP_LCD_BUF_BYTES);
#else
    const spi_bus_config_t bus_cfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BSP_PIN_LCD_PCLK, BSP_PIN_LCD_D0, BSP_PIN_LCD_D1,
        BSP_PIN_LCD_D2,   BSP_PIN_LCD_D3,     BSP_LCD_BUF_BYTES);
#endif
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BSP_LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO),
                        TAG, "spi bus init failed");

    /* ---------- panel IO（QSPI） ---------- */
    esp_lcd_panel_io_spi_config_t io_cfg =
        CO5300_PANEL_IO_QSPI_CONFIG(BSP_PIN_LCD_CS, lcd_trans_done_cb, NULL);
    /* 宏内部把 pclk_hz 写死成驱动默认值（40 MHz），会盖掉 user_config 的设置。
     * 必须在这里覆盖，否则改 BSP_LCD_PCLK_HZ 完全不生效 —— 降频排查时会白折腾。 */
    io_cfg.pclk_hz = BSP_LCD_PCLK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_HOST,
                                                &io_cfg, &s_io),
                        TAG, "new panel io failed");

    /* ---------- CO5300 ----------
     * 用上面那张微雪序列替换驱动内置表。规格书第 7 页初始化代码为空，
     * gamma / VCOM 仍是缺省值；拿到屏厂表后只需替换 s_co5300_init_cmds。 */
    co5300_vendor_config_t vendor_cfg = {
        .init_cmds      = s_co5300_init_cmds,
        .init_cmds_size = sizeof(s_co5300_init_cmds) / sizeof(s_co5300_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,          /* 复位由本文件按 t3/t4 手动做 */
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BPP,
        .vendor_config  = &vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_co5300(s_io, &panel_cfg, &s_panel),
                        TAG, "new panel failed");

    /* 复位放在总线与 panel 建好之后：此时 CS 已被驱动拉高，
     * 复位释放窗口里引线不会浮空，面板不会被噪声锁进随机状态 */
    lcd_gpio_reset();

#if BSP_LCD_DIAG_CMD_PROBE
    /* ================= 命令通路探针（肉眼判据，不需要示波器） =================
     * 纯白屏只有两种可能，这一步把它们彻底分开：
     *   A 命令根本没被屏接收  → 位序 / CS / 时钟 / IM 配置问题
     *   B 命令收到了，但 GRAM 写不进 → 数据阶段问题
     *
     * 屏幕现象对照：
     *   DIAG-B 时屏【变黑】，DIAG-C 时【重新亮】→ 命令通路正常 → 走 B，查数据
     *   DIAG-B 时屏【仍纯白】                    → 命令没收到   → 走 A，查位序/时钟
     * ========================================================================= */
    ESP_LOGW(TAG, "[DIAG-A] 已复位、尚未发送任何命令 —— 请记住此刻屏幕是白还是黑");
    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGW(TAG, "[DIAG-B] 发送 DISPOFF(0x28) —— 屏幕若变黑 = 命令通路正常");
    esp_lcd_panel_io_tx_param(s_io, CO5300_CMD(0x28), NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(3000));

    ESP_LOGW(TAG, "[DIAG-C] 发送 DISPON(0x29)  —— 屏幕应重新亮起");
    esp_lcd_panel_io_tx_param(s_io, CO5300_CMD(0x29), NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(800));
#endif

    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init failed");

#if BSP_LCD_GAMMA_SET >= 0
    /* 屏厂 gamma 表缺失时的低成本试探：0~3 选 MTP 里的四条曲线 */
    uint8_t gset = (uint8_t)BSP_LCD_GAMMA_SET;
    esp_lcd_panel_io_tx_param(s_io, CO5300_CMD(0x26), &gset, 1);
    ESP_LOGW(TAG, "GAMSET(0x26)=%d", gset);
#endif

    /* t6：初始化完成到显示开 */
    vTaskDelay(pdMS_TO_TICKS(BSP_LCD_T6_MS));
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "disp on failed");

#if BSP_LCD_BRIGHTNESS_ENABLE
    /* 0x53=0x20 打开亮度控制（只需一次），随后才能用 0x51 调亮度 */
    uint8_t bctrl = 0x20;
    esp_lcd_panel_io_tx_param(s_io, CO5300_CMD(0x53), &bctrl, 1);
    bsp_lcd_set_brightness(BSP_LCD_BRIGHTNESS_DEFAULT * 100 / 255);
#endif

    ESP_LOGI(TAG, "CO5300 就绪：%dx%d  CS=IO%d SCLK=IO%d D0..D3=IO%d/%d/%d/%d  %u MHz  swap_D2D3=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES,
             BSP_PIN_LCD_CS, BSP_PIN_LCD_PCLK,
             BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3,
             (unsigned)(BSP_LCD_PCLK_HZ / 1000000), BSP_LCD_SWAP_D2_D3);
    return ESP_OK;
}

esp_lcd_panel_handle_t bsp_lcd_panel(void)
{
    return s_panel;
}

void bsp_lcd_set_brightness(uint8_t percent)
{
#if BSP_LCD_BRIGHTNESS_ENABLE
    if (!s_io) {
        return;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint8_t v = (uint8_t)((uint32_t)percent * 255u / 100u);
    esp_lcd_panel_io_tx_param(s_io, CO5300_CMD(0x51), &v, 1);
#else
    (void)percent;
#endif
}

/* =====================================================================
 * 区域发送（自检与 LVGL 共用）
 * ---------------------------------------------------------------------
 * s_dma_buf 只有 BSP_LCD_DMA_LINES 行那么大，而调用方可能一次给出整屏。
 * 所以这里一律按「最多 BSP_LCD_DMA_LINES 行」切段发送，
 * **任何尺寸都不会溢出** —— 这是唯一的入口，不要绕开它直接 memcpy。
 * ===================================================================== */
#if BSP_LCD_WB_ENABLE
/* 逐像素白光平衡：只改 RGB565 各通道的数字增益，不改变数据长度。
 * 放在字节交换之前，直接操作 LVGL 原生 RGB565 位序。 */
static void lcd_apply_wb(uint16_t *px, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        uint16_t c = px[i];
        uint32_t r = (((c >> 11) & 0x1Fu) * BSP_LCD_WB_R) >> 8;
        uint32_t g = (((c >> 5) & 0x3Fu) * BSP_LCD_WB_G) >> 8;
        uint32_t b = ((c & 0x1Fu) * BSP_LCD_WB_B) >> 8;
        if (r > 31u) r = 31u;
        if (g > 63u) g = 63u;
        if (b > 31u) b = 31u;
        px[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}
#endif

static void lcd_send_region(int x0, int y0, int x1, int y1, const uint8_t *src)
{
    if (!s_panel || !s_trans_sem || !s_dma_buf) {
        return;
    }
    const int w = x1 - x0;
    if (w <= 0 || y1 <= y0) {
        return;
    }
    const size_t stride = (size_t)w * 2u;

    for (int y = y0; y < y1; y += BSP_LCD_DMA_LINES) {
        int rows = y1 - y;
        if (rows > BSP_LCD_DMA_LINES) {
            rows = BSP_LCD_DMA_LINES;
        }
        size_t bytes = stride * (size_t)rows;

        /* 源数据可能在 PSRAM：S3 的 SPI DMA 读不了 PSRAM，必须先搬进内部 RAM */
        memcpy(s_dma_buf, src + (size_t)(y - y0) * stride, bytes);
#if BSP_LCD_WB_ENABLE
        lcd_apply_wb((uint16_t *)s_dma_buf, bytes / 2u);
#endif
#if BSP_LCD_RGB565_SWAP
        lv_draw_sw_rgb565_swap(s_dma_buf, (uint32_t)(bytes / 2u));
#endif

        xSemaphoreTake(s_trans_sem, 0);
        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x0, y, x1, y + rows, s_dma_buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "draw(%d,%d)-(%d,%d) 失败：%s",
                     x0, y, x1, y + rows, esp_err_to_name(err));
            return;
        }
        if (xSemaphoreTake(s_trans_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGW(TAG, "等待传输完成超时（y=%d）", y);
        }
    }
}

/* 整屏写黑，把 GRAM 里的上电残影/前一画面彻底清掉。
 * LVGL 用 PARTIAL 模式时只刷新失效区域，没被覆盖到的地方会保留旧像素。 */
static void lcd_clear_gram(void)
{
    if (!s_panel || !s_trans_sem || !s_dma_buf) {
        return;
    }
    memset(s_dma_buf, 0, BSP_LCD_DMA_BYTES);   /* RGB565 黑色 0x0000，字节交换后不变 */
    for (int y = 0; y < BSP_LCD_V_RES; y += BSP_LCD_DMA_LINES) {
        int rows = BSP_LCD_DMA_LINES;
        if (y + rows > BSP_LCD_V_RES) {
            rows = BSP_LCD_V_RES - y;
        }
        xSemaphoreTake(s_trans_sem, 0);
        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, y, BSP_LCD_H_RES,
                                                  y + rows, s_dma_buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "清屏 draw(y=%d) 失败：%s", y, esp_err_to_name(err));
            return;
        }
        if (xSemaphoreTake(s_trans_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGW(TAG, "清屏等待传输超时（y=%d）", y);
        }
    }
}

/* =====================================================================
 * 直接绘图（自检用），源数据是 LVGL 原生 RGB565 位序
 * ===================================================================== */
void bsp_lcd_draw_blocking(int x_start, int y_start, int x_end, int y_end, const void *data)
{
    lcd_send_region(x_start, y_start, x_end, y_end, (const uint8_t *)data);
}

/* =====================================================================
 * LVGL
 * ===================================================================== */
/* ---------------------------------------------------------------------
 * CO5300 的 GRAM 窗口对齐约束：起点必须为偶数、终点必须为奇数（2N+1）。
 * LVGL 在 PARTIAL 模式下给出的失效区域是任意矩形，起点常常是奇数；
 * 若不修正，面板会把这一块整体平移一/两列，与相邻块拼不上 ——
 * 肉眼看到的就是文字边缘发虚、整屏"糊"、有重影。
 * 微雪官方 Arduino 例程 x/y 两个方向都做了同样对齐，这里保持一致。
 * --------------------------------------------------------------------- */
static void lvgl_rounder_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    if (area->x1 & 1) {
        area->x1--;
    }
    if (area->y1 & 1) {
        area->y1--;
    }
    if ((area->x2 & 1) == 0) {
        area->x2++;
    }
    if ((area->y2 & 1) == 0) {
        area->y2++;
    }
}

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    s_flush_cnt++;
    lcd_send_region(area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);

    /* 同步实现：lcd_send_region 返回时所有分段都已传完，可以直接放行 */
    lv_display_flush_ready(disp);
}

uint32_t bsp_lcd_flush_count(void)
{
    return s_flush_cnt;
}

static uint32_t lvgl_tick_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    uint32_t delay_ms = 5;
    for (;;) {
        if (bsp_lcd_lvgl_lock(-1)) {
            delay_ms = lv_timer_handler();
            bsp_lcd_lvgl_unlock();
        }
        if (delay_ms > 500) {
            delay_ms = 500;
        } else if (delay_ms < 5) {
            delay_ms = 5;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

bool bsp_lcd_lvgl_lock(int32_t timeout_ms)
{
    if (!s_lvgl_mux) {
        return false;
    }
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_lvgl_mux, ticks) == pdTRUE;
}

void bsp_lcd_lvgl_unlock(void)
{
    if (s_lvgl_mux) {
        xSemaphoreGive(s_lvgl_mux);
    }
}

esp_err_t bsp_lcd_lvgl_init(void)
{
    ESP_RETURN_ON_FALSE(s_panel && s_trans_sem && s_dma_buf, ESP_ERR_INVALID_STATE, TAG,
                        "call bsp_lcd_init() first");

    /* 先把 GRAM 全写黑，避免 LVGL 只刷新局部时露出上电残影 */
    lcd_clear_gram();

    lv_init();

    s_disp = lv_display_create(BSP_LCD_H_RES, BSP_LCD_V_RES);
    ESP_RETURN_ON_FALSE(s_disp, ESP_ERR_NO_MEM, TAG, "lv_display_create failed");

#if BSP_LCD_FULL_REFRESH
    /* 整帧模式：每帧重写整个 GRAM，用来验证"重影是否来自局部刷新残留" */
    const size_t buf_bytes = (size_t)BSP_LCD_H_RES * BSP_LCD_V_RES * 2u;
    void *buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(buf1, ESP_ERR_NO_MEM, TAG,
                        "整帧缓冲申请失败（需 %u B PSRAM）", (unsigned)buf_bytes);
    lv_display_set_buffers(s_disp, buf1, NULL, buf_bytes, LV_DISPLAY_RENDER_MODE_FULL);
#else
    /* 局部刷新双缓冲：各 76800 B，放 PSRAM */
    void *buf1 = heap_caps_malloc(BSP_LCD_BUF_BYTES, MALLOC_CAP_SPIRAM);
    void *buf2 = heap_caps_malloc(BSP_LCD_BUF_BYTES, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(buf1, ESP_ERR_NO_MEM, TAG,
                        "LVGL 缓冲申请失败（需 %u B PSRAM），确认模组是 N16R8 且 PSRAM 已启用",
                        (unsigned)BSP_LCD_BUF_BYTES);
    if (!buf2) {
        ESP_LOGW(TAG, "第二块缓冲申请失败，退回单缓冲（仍可正常显示，只是少了渲染/传输重叠）");
    }
    /* 清一次，避免带 alpha 的图层在首帧读到 PSRAM 里的随机内容 */
    memset(buf1, 0, BSP_LCD_BUF_BYTES);
    if (buf2) {
        memset(buf2, 0, BSP_LCD_BUF_BYTES);
    }
    lv_display_set_buffers(s_disp, buf1, buf2, BSP_LCD_BUF_BYTES,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    /* 必须在 flush 之前注册：让每一个失效区域都先被对齐到 2N+1 */
    lv_display_add_event_cb(s_disp, lvgl_rounder_cb, LV_EVENT_INVALIDATE_AREA, NULL);
#endif
    lv_display_set_flush_cb(s_disp, lvgl_flush_cb);
    lv_display_set_user_data(s_disp, s_panel);

    lv_tick_set_cb(lvgl_tick_cb);

    s_lvgl_mux = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lvgl_mux, ESP_ERR_NO_MEM, TAG, "mutex create failed");

    /* 优先级给到 4：LVGL 的渲染/flush 不能被低优先级任务或日志阻塞，
     * 否则肉眼就是"卡顿"。 */
    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl", 16 * 1024, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "lvgl task create failed");

#if BSP_LCD_FULL_REFRESH
    ESP_LOGI(TAG, "LVGL v9 端口就绪：FULL 整帧刷新，缓冲 %u B", (unsigned)buf_bytes);
#else
    ESP_LOGI(TAG, "LVGL v9 端口就绪：PARTIAL 局部刷新，缓冲 %u B x%d",
             (unsigned)BSP_LCD_BUF_BYTES, buf2 ? 2 : 1);
#endif
    return ESP_OK;
}

lv_display_t *bsp_lcd_display(void)
{
    return s_disp;
}
