#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "modbus_slave.h"
#include "user_config.h"

#define MODBUS_RTU_MAX_FRAME 256
#define MODBUS_RTU_EXCEPTION_ILLEGAL_FUNCTION 0x01
#define MODBUS_RTU_EXCEPTION_ILLEGAL_ADDRESS  0x02
#define MODBUS_RTU_EXCEPTION_ILLEGAL_VALUE    0x03

/* 从站地址掉电保存：NVS 分区里的 "modbus" 命名空间 / "slave_addr" 键 */
#define NVS_NAMESPACE        "modbus"
#define NVS_KEY_SLAVE_ADDR   "slave_addr"

static const char *TAG = "modbus";
static QueueHandle_t s_uart_queue;
static uint8_t s_slave_address = BSP_MODBUS_DEFAULT_ADDRESS;
static bool s_coil0;
static int16_t s_percentages[2];
static modbus_rx_cb_t s_rx_cb;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

void modbus_slave_set_rx_callback(modbus_rx_cb_t cb)
{
    s_rx_cb = cb;
}

static uint16_t modbus_crc16(const uint8_t *data, size_t length)
{
    uint16_t crc = 0xFFFF;

    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0xA001u) : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

static void append_crc(uint8_t *frame, size_t length_without_crc)
{
    uint16_t crc = modbus_crc16(frame, length_without_crc);
    frame[length_without_crc] = (uint8_t)(crc & 0xFFu);
    frame[length_without_crc + 1] = (uint8_t)(crc >> 8);
}

static bool check_crc(const uint8_t *frame, size_t length)
{
    uint16_t expected = modbus_crc16(frame, length - 2);
    uint16_t received = (uint16_t)frame[length - 2] | ((uint16_t)frame[length - 1] << 8);
    return expected == received;
}

uint8_t modbus_slave_get_address(void)
{
    uint8_t address;
    portENTER_CRITICAL(&s_state_mux);
    address = s_slave_address;
    portEXIT_CRITICAL(&s_state_mux);
    return address;
}

static esp_err_t nvs_load_slave_address(uint8_t *out)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    int32_t stored = 0;
    err = nvs_get_i32(handle, NVS_KEY_SLAVE_ADDR, &stored);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (stored < 1 || stored > 247) {
        return ESP_ERR_INVALID_STATE;   /* NVS 里的值非法，按"没存过"处理 */
    }
    *out = (uint8_t)stored;
    return ESP_OK;
}

static esp_err_t nvs_save_slave_address(uint8_t addr)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(handle, NVS_KEY_SLAVE_ADDR, (int32_t)addr);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t modbus_slave_set_address(uint8_t addr)
{
    if (addr < 1 || addr > 247) {
        ESP_LOGE(TAG, "Reject invalid slave address %u (valid range 1..247)", addr);
        return ESP_ERR_INVALID_ARG;
    }

    /* 先写 NVS（掉电保存），成功后再改内存里的生效地址 —— 保证"保存失败时行为不变"。 */
    esp_err_t err = nvs_save_slave_address(addr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Save slave address %u to NVS failed: %s", addr, esp_err_to_name(err));
        return err;
    }

    uint8_t previous;
    portENTER_CRITICAL(&s_state_mux);
    previous = s_slave_address;
    s_slave_address = addr;
    portEXIT_CRITICAL(&s_state_mux);

    ESP_LOGI(TAG, "Slave address saved and applied: %u -> %u (persists across reboot)",
             previous, addr);
    return ESP_OK;
}

bool modbus_slave_get_coil0(void)
{
    bool value;
    portENTER_CRITICAL(&s_state_mux);
    value = s_coil0;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

void modbus_slave_set_coil0(bool value)
{
    portENTER_CRITICAL(&s_state_mux);
    s_coil0 = value;
    portEXIT_CRITICAL(&s_state_mux);
}

void modbus_slave_get_percentages(int16_t *left, int16_t *right)
{
    portENTER_CRITICAL(&s_state_mux);
    *left = s_percentages[0];
    *right = s_percentages[1];
    portEXIT_CRITICAL(&s_state_mux);
}

static void send_frame(const uint8_t *frame, size_t length)
{
    /* DE 与 #RE 短接：拉高 DE 才允许驱动总线，发完必须立刻释放。
     * 释放不及时接收器会保持关断，下一帧请求就收不到。 */
    gpio_set_level(BSP_PIN_RS485_DE, 1);

    int written = uart_write_bytes(BSP_RS485_UART, (const char *)frame, length);
    if (written != (int)length) {
        ESP_LOGE(TAG, "UART response write failed (%d/%u)", written, (unsigned)length);
        gpio_set_level(BSP_PIN_RS485_DE, 0);
        return;
    }

    esp_err_t err = uart_wait_tx_done(BSP_RS485_UART, pdMS_TO_TICKS(1000));
    gpio_set_level(BSP_PIN_RS485_DE, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART TX did not complete: %s", esp_err_to_name(err));
    }
}

static void send_exception(uint8_t address, uint8_t function, uint8_t exception)
{
    uint8_t response[5] = {
        address,
        (uint8_t)(function | 0x80u),
        exception,
        0,
        0,
    };
    append_crc(response, 3);
    send_frame(response, sizeof(response));
}

static void process_frame(const uint8_t *request, size_t length)
{
    if (length != 8) {
        ESP_LOGW(TAG, "Discarding RTU request with unsupported length %u", (unsigned)length);
        return;
    }
    if (!check_crc(request, length)) {
        ESP_LOGW(TAG, "Discarding RTU request with invalid CRC");
        return;
    }

    uint8_t address = request[0];
    uint8_t function = request[1];
    bool broadcast = (address == 0);
    if (!broadcast && address != modbus_slave_get_address()) {
        return;
    }
    if (broadcast && function != 0x05 && function != 0x06) {
        return;
    }

    if (function == 0x03) {
        uint16_t first = (uint16_t)((request[2] << 8) | request[3]);
        uint16_t count = (uint16_t)((request[4] << 8) | request[5]);
        if (count < 1 || count > 2) {
            send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_VALUE);
            return;
        }
        if (first >= 2 || count > 2 - first) {
            send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_ADDRESS);
            return;
        }

        int16_t left, right;
        modbus_slave_get_percentages(&left, &right);
        const int16_t values[2] = {left, right};
        uint8_t response[9] = {address, function, (uint8_t)(count * 2)};
        for (uint16_t i = 0; i < count; i++) {
            uint16_t raw = (uint16_t)values[first + i];
            response[3 + i * 2] = (uint8_t)(raw >> 8);
            response[4 + i * 2] = (uint8_t)raw;
        }
        size_t response_length = 3 + count * 2;
        append_crc(response, response_length);
        send_frame(response, response_length + 2);
        return;
    }

    if (function == 0x06) {
        uint16_t reg = (uint16_t)((request[2] << 8) | request[3]);
        uint16_t raw = (uint16_t)((request[4] << 8) | request[5]);
        int32_t value = raw < 0x8000 ? (int32_t)raw : (int32_t)raw - 0x10000;
        uint8_t exception = reg >= 2 ? MODBUS_RTU_EXCEPTION_ILLEGAL_ADDRESS :
                            (value < -100 || value > 100) ? MODBUS_RTU_EXCEPTION_ILLEGAL_VALUE : 0;
        if (exception) {
            if (!broadcast) {
                send_exception(address, function, exception);
            }
            return;
        }
        portENTER_CRITICAL(&s_state_mux);
        s_percentages[reg] = (int16_t)value;
        portEXIT_CRITICAL(&s_state_mux);
        if (!broadcast) {
            send_frame(request, length);
        }
        return;
    }

    if (function == 0x01) {
        if (broadcast) {
            return;
        }

        uint16_t first_coil = (uint16_t)((request[2] << 8) | request[3]);
        uint16_t quantity = (uint16_t)((request[4] << 8) | request[5]);
        if (quantity != 1) {
            send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_VALUE);
            return;
        }
        if (first_coil != 0) {
            send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_ADDRESS);
            return;
        }

        uint8_t response[6] = {address, function, 1, modbus_slave_get_coil0() ? 1 : 0, 0, 0};
        append_crc(response, 4);
        send_frame(response, sizeof(response));
        return;
    }

    if (function == 0x05) {
        uint16_t coil = (uint16_t)((request[2] << 8) | request[3]);
        uint16_t value = (uint16_t)((request[4] << 8) | request[5]);
        if (coil != 0) {
            if (!broadcast) {
                send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_ADDRESS);
            }
            return;
        }
        if (value != 0x0000 && value != 0xFF00) {
            if (!broadcast) {
                send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_VALUE);
            }
            return;
        }

        modbus_slave_set_coil0(value == 0xFF00);
        if (!broadcast) {
            send_frame(request, length);
        }
        return;
    }

    if (!broadcast) {
        send_exception(address, function, MODBUS_RTU_EXCEPTION_ILLEGAL_FUNCTION);
    }
}

static void modbus_rx_task(void *arg)
{
    (void)arg;
    uint8_t frame[MODBUS_RTU_MAX_FRAME];
    size_t frame_length = 0;
    uart_event_t event;

    for (;;) {
        if (xQueueReceive(s_uart_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (event.type == UART_DATA) {
            while (event.size > 0) {
                if (frame_length == sizeof(frame)) {
                    ESP_LOGW(TAG, "RTU frame exceeded receive buffer; dropping it");
                    frame_length = 0;
                }

                size_t room = sizeof(frame) - frame_length;
                size_t to_read = event.size < room ? event.size : room;
                int received = uart_read_bytes(BSP_RS485_UART, frame + frame_length, to_read, 0);
                if (received <= 0) {
                    break;
                }
                frame_length += (size_t)received;
                event.size -= (size_t)received;
            }

            if (event.timeout_flag) {
                if (frame_length > 0) {
                    if (s_rx_cb) {
                        s_rx_cb(frame, frame_length);
                    }
#if APP_RS485_RX_PROBE
                    /* 诊断：把收到的原始字节打出来，判断接收链路是否通 */
                    ESP_LOGW(TAG, "RX probe: %u bytes", (unsigned)frame_length);
                    ESP_LOG_BUFFER_HEX_LEVEL(TAG, frame,
                                             frame_length > 32 ? 32 : frame_length,
                                             ESP_LOG_WARN);
                    frame_length = 0;
#else
                    process_frame(frame, frame_length);
                    frame_length = 0;
#endif
                }
            }
        } else if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            ESP_LOGW(TAG, "UART receive overflow; discarding partial frame");
            uart_flush_input(BSP_RS485_UART);
            xQueueReset(s_uart_queue);
            frame_length = 0;
        } else if (event.type == UART_PARITY_ERR || event.type == UART_FRAME_ERR) {
            ESP_LOGW(TAG, "UART framing/parity error; discarding partial frame");
            frame_length = 0;
        }
    }
}

#if APP_RS485_TX_PROBE
/* 诊断探针：持续往总线发 0x55，用来单独验证"板子能不能发出去"。
 * 每 2 ms 发 1 字节（9600 下 1 字节约 1.04 ms），占空比接近 50%，
 * 万用表能稳定读到 A/B 差分电压与 DE 电平是否在动。
 * 与 Modbus 无关，测完把 APP_RS485_TX_PROBE 改回 0。 */
static void rs485_tx_probe_task(void *arg)
{
    (void)arg;
    const char pattern = 0x55;
    ESP_LOGW(TAG, "RS485 TX probe active: continuous 0x55 stream (1 byte / 2 ms)");
    for (;;) {
        uart_write_bytes(BSP_RS485_UART, &pattern, 1);
        uart_wait_tx_done(BSP_RS485_UART, pdMS_TO_TICKS(100));
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}
#endif

esp_err_t modbus_slave_init(void)
{
    /* 从站地址来源：NVS 掉电保存（由屏幕软件设置）。
     * 首次烧录 / NVS 为空 / 值非法时，回退到默认地址 1。 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase (%s); erasing and re-initializing", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s; using default address %u",
                 esp_err_to_name(err), BSP_MODBUS_DEFAULT_ADDRESS);
        s_slave_address = BSP_MODBUS_DEFAULT_ADDRESS;
    } else {
        uint8_t stored = BSP_MODBUS_DEFAULT_ADDRESS;
        if (nvs_load_slave_address(&stored) == ESP_OK) {
            s_slave_address = stored;
            ESP_LOGI(TAG, "Loaded slave address %u from NVS", stored);
        } else {
            s_slave_address = BSP_MODBUS_DEFAULT_ADDRESS;
            ESP_LOGW(TAG, "No valid slave address in NVS; using default %u",
                     BSP_MODBUS_DEFAULT_ADDRESS);
        }
    }

    const uart_config_t uart_config = {
        .baud_rate = BSP_RS485_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    err = uart_driver_install(BSP_RS485_UART, BSP_RS485_RX_BUF_SIZE, BSP_RS485_TX_BUF_SIZE,
                              20, &s_uart_queue, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    err = uart_param_config(BSP_RS485_UART, &uart_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_param_config failed: %s", esp_err_to_name(err));
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return err;
    }
    err = uart_set_pin(BSP_RS485_UART, BSP_PIN_RS485_TX, BSP_PIN_RS485_RX,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_pin failed: %s", esp_err_to_name(err));
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return err;
    }
    /* 用普通 UART 模式，DE 完全由 GPIO 手动控制（见 send_frame）。
     * 本板 DE 与 #RE 短接，而 UART_MODE_RS485_HALF_DUPLEX 的自动 RTS 控制
     * 会让接收器长时间保持关断，实测表现为"板子一个字节都收不到"。 */
    err = uart_set_mode(BSP_RS485_UART, UART_MODE_UART);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_mode failed: %s", esp_err_to_name(err));
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return err;
    }
    err = uart_set_rx_timeout(BSP_RS485_UART, 4);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_rx_timeout failed: %s", esp_err_to_name(err));
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return err;
    }

    /* DE 作为普通 GPIO 输出，默认低电平 = 接收态（R35 10k 下拉也有同样作用） */
    gpio_config_t de_cfg = {
        .pin_bit_mask = 1ULL << BSP_PIN_RS485_DE,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&de_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "DE gpio_config failed: %s", esp_err_to_name(err));
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return err;
    }
    gpio_set_level(BSP_PIN_RS485_DE, 0);

#if APP_RS485_TX_PROBE
    /* 探针模式：DE 常高，芯片始终处于发送态，用来单独验证发送通路 */
    gpio_set_level(BSP_PIN_RS485_DE, 1);
#endif

    BaseType_t task_created = xTaskCreate(modbus_rx_task, "modbus_rx", 4096, NULL, 8, NULL);
    if (task_created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create Modbus RX task");
        uart_driver_delete(BSP_RS485_UART);
        s_uart_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Modbus RTU slave ready: addr=%u, UART%u TX=IO%d RX=IO%d DE=IO%d, %d 8N1",
             s_slave_address, (unsigned)BSP_RS485_UART,
             BSP_PIN_RS485_TX, BSP_PIN_RS485_RX, BSP_PIN_RS485_DE,
             BSP_RS485_BAUDRATE);
    ESP_LOGI(TAG, "Coil 00001: writable/readable switch state (FC01/FC05)");
    ESP_LOGI(TAG, "Holding registers 0/1: left/right percentage (FC03/FC06)");
    ESP_LOGI(TAG, "DE(IO%d) 由 GPIO 手动控制：发送拉高、发完立即拉低", BSP_PIN_RS485_DE);

#if APP_RS485_TX_PROBE
    if (xTaskCreate(rs485_tx_probe_task, "rs485_probe", 2048, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create RS485 TX probe task");
    }
#endif

    return ESP_OK;
}
