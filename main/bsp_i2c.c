/**
 * @file    bsp_i2c.c
 * @brief   I²C 总线：CST9220（屏内触摸）+ U8 TCA9538（Modbus 站地址拨码）
 *
 * ⚠ 引脚顺序陷阱：本板是 SCL=GPIO14 / SDA=GPIO15。
 *   3.49 板是 SCL=18 / SDA=17，两块板数字相邻但顺序相反，抄错总线直接起不来。
 *
 * ⚠ 触摸是 1.8V 逻辑，但那是屏侧的事：U7(PCA9306) 双向、U11/U12(LVC1T45) 单向
 *   都在板上了，MCU 这一侧看到的始终是 3.3V，软件不需要任何电平适配。
 */
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_i2c.h"
#include "user_config.h"

static const char *TAG = "i2c";

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_exp = NULL;

esp_err_t bsp_i2c_init(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port          = BSP_I2C_PORT,
        .sda_io_num        = BSP_PIN_I2C_SDA,
        .scl_io_num        = BSP_PIN_I2C_SCL,
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        /* 板上 R38/R39 已有 2.2k 上拉到 3V3，不再开内部弱上拉 */
        .flags.enable_internal_pullup = false,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus 失败: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "I²C 就绪：SCL=IO%d SDA=IO%d %d Hz",
             BSP_PIN_I2C_SCL, BSP_PIN_I2C_SDA, BSP_I2C_HZ);
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_bus(void)
{
    return s_bus;
}

void bsp_i2c_scan(void)
{
#if APP_I2C_SCAN
    if (!s_bus) {
        return;
    }
    ESP_LOGI(TAG, "I²C 扫描：");
    int found = 0;
    for (uint8_t a = 0x08; a < 0x78; a++) {
        if (i2c_master_probe(s_bus, a, 50) == ESP_OK) {
            const char *who = "";
            if (a == BSP_EXP_ADDR) {
                who = "  <-- U8 TCA9538 拨码";
            } else if (a == BSP_TP_I2C_ADDR || a == BSP_TP_I2C_ADDR_ALT) {
                who = "  <-- 触摸 IC（CST9220 应为 0x5A）";
            }
            ESP_LOGI(TAG, "  0x%02X%s", a, who);
            found++;
        }
    }
    if (found == 0) {
        ESP_LOGW(TAG, "总线上一个设备都没应答 —— 应看到 0x%02X(CST9220) 与 0x%02X(TCA9538)。"
                      "查 SCL/SDA 是不是 14/15（不是 18/17）、U7/U9/U10 是否已贴、屏是否插好",
                 BSP_TP_I2C_ADDR, BSP_EXP_ADDR);
    }
#else
    (void)s_bus;
#endif
}

static esp_err_t exp_add(void)
{
    if (s_exp || !s_bus) {
        return s_exp ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = BSP_EXP_ADDR,
        .scl_speed_hz    = BSP_I2C_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_exp);
    if (err != ESP_OK) {
        return err;
    }
    /* TCA9538 寄存器：00=输入 01=输出 02=极性 03=方向。全部设为输入 */
    uint8_t dir_all_in[2] = {0x03, 0xFF};
    uint8_t pol_normal[2] = {0x02, 0x00};
    i2c_master_transmit(s_exp, pol_normal, sizeof(pol_normal), 100);
    err = i2c_master_transmit(s_exp, dir_all_in, sizeof(dir_all_in), 100);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TCA9538 配置失败: %s（拨码功能降级，不影响显示）", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t bsp_exp_read(uint8_t *raw)
{
    if (!raw) {
        return ESP_ERR_INVALID_ARG;
    }
    if (exp_add() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t reg = 0x00;
    return i2c_master_transmit_receive(s_exp, &reg, 1, raw, 1, 100);
}

void bsp_exp_report(void)
{
    uint8_t raw = 0;
    if (bsp_exp_read(&raw) != ESP_OK) {
        ESP_LOGW(TAG, "读不到 U8(TCA9538@0x%02X)：拨码功能不可用（未贴或总线未通）", BSP_EXP_ADDR);
        return;
    }
    /* 硬件连接：DIP8→P7、DIP7→P6、P5 恒 0；DIP1~5 → P0~P4 组成站地址 */
    ESP_LOGI(TAG, "拨码 raw=0x%02X  DIP8(P7)=%d  DIP7(P6)=%d  P5=%d  站地址低5位=0x%02X",
             raw,
             (raw >> 7) & 1,
             (raw >> 6) & 1,
             (raw >> 5) & 1,
             raw & 0x1F);
}
