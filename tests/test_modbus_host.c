#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Minimal host substitutes for hardware APIs; the protocol implementation is
 * included unchanged below so requests exercise the production frame handler. */
#define LCD216_DESKTOP 1
typedef int esp_err_t;
typedef int nvs_handle_t;
typedef void *QueueHandle_t;
typedef int portMUX_TYPE;
typedef int BaseType_t;
typedef struct { int type; size_t size; bool timeout_flag; } uart_event_t;
typedef struct {
    int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk;
} uart_config_t;
typedef struct {
    uint64_t pin_bit_mask;
    int mode, pull_up_en, pull_down_en, intr_type;
} gpio_config_t;

#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 1
#define ESP_ERR_INVALID_ARG 2
#define ESP_ERR_NVS_NO_FREE_PAGES 3
#define ESP_ERR_NVS_NEW_VERSION_FOUND 4
#define ESP_ERR_NO_MEM 5
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define UART_NUM_2 2
#define GPIO_NUM_17 17
#define GPIO_NUM_18 18
#define GPIO_NUM_21 21
#define UART_DATA 1
#define UART_FIFO_OVF 2
#define UART_BUFFER_FULL 3
#define UART_PARITY_ERR 4
#define UART_FRAME_ERR 5
#define UART_DATA_8_BITS 0
#define UART_PARITY_DISABLE 0
#define UART_STOP_BITS_1 0
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT 0
#define UART_PIN_NO_CHANGE (-1)
#define UART_MODE_UART 0
#define GPIO_MODE_OUTPUT 0
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_DISABLE 0
#define GPIO_INTR_DISABLE 0
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(...) ((void)0)
#define portEXIT_CRITICAL(...) ((void)0)
#define pdMS_TO_TICKS(x) (x)
#define portMAX_DELAY 0
#define pdTRUE 1
#define pdPASS 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define nvs_open(...) ESP_OK
#define nvs_get_i32(...) ESP_OK
#define nvs_set_i32(...) ESP_OK
#define nvs_commit(...) ESP_OK
#define nvs_close(...) ((void)0)
#define nvs_flash_init(...) ESP_OK
#define nvs_flash_erase(...) ESP_OK
#define gpio_set_level(...) ESP_OK
#define gpio_config(...) ESP_OK
#define uart_wait_tx_done(...) ESP_OK
#define uart_driver_install(...) ESP_OK
#define uart_driver_delete(...) ESP_OK
#define uart_param_config(...) ESP_OK
#define uart_set_pin(...) ESP_OK
#define uart_set_mode(...) ESP_OK
#define uart_set_rx_timeout(...) ESP_OK
#define uart_read_bytes(...) 0
#define uart_flush_input(...) ESP_OK
#define xQueueReset(...) ((void)0)
#define xQueueReceive(...) 0
#define xTaskCreate(...) pdPASS

static uint8_t sent[256];
static size_t sent_length;

static int uart_write_bytes(int port, const char *data, size_t length)
{
    (void)port;
    assert(length <= sizeof(sent));
    memcpy(sent, data, length);
    sent_length = length;
    return (int)length;
}

#include "../main/modbus_slave.c"

static void request(uint8_t addr, uint8_t function, uint16_t reg, uint16_t value)
{
    uint8_t frame[8] = {
        addr, function, (uint8_t)(reg >> 8), (uint8_t)reg,
        (uint8_t)(value >> 8), (uint8_t)value, 0, 0,
    };
    append_crc(frame, 6);
    sent_length = 0;
    process_frame(frame, sizeof(frame));
}

static void expect_exception(uint8_t function, uint8_t code)
{
    assert(sent_length == 5);
    assert(sent[0] == 2 && sent[1] == (uint8_t)(function | 0x80));
    assert(sent[2] == code && check_crc(sent, sent_length));
}

int main(void)
{
    int16_t left, right;
    s_slave_address = 2;
    modbus_slave_get_percentages(&left, &right);
    assert(left == 0 && right == 0);

    request(2, 0x06, 0, 80);
    assert(sent_length == 8 && check_crc(sent, sent_length));
    request(2, 0x06, 1, (uint16_t)-50);
    assert(sent_length == 8 && check_crc(sent, sent_length));
    modbus_slave_get_percentages(&left, &right);
    assert(left == 80 && right == -50);

    request(2, 0x03, 0, 2);
    const uint8_t expected[] = {2, 3, 4, 0, 80, 0xFF, 0xCE, 0x09, 0x46};
    assert(sent_length == sizeof(expected) && memcmp(sent, expected, sizeof(expected)) == 0);
    request(2, 0x03, 1, 1);
    assert(sent_length == 7 && sent[3] == 0xFF && sent[4] == 0xCE && check_crc(sent, sent_length));

    request(2, 0x06, 0, 100);
    request(2, 0x06, 1, (uint16_t)-100);
    modbus_slave_get_percentages(&left, &right);
    assert(left == 100 && right == -100);
    request(2, 0x06, 0, 101);
    expect_exception(0x06, 3);
    request(2, 0x06, 1, (uint16_t)-101);
    expect_exception(0x06, 3);
    request(2, 0x06, 2, 0);
    expect_exception(0x06, 2);
    request(2, 0x03, 1, 2);
    expect_exception(0x03, 2);
    request(2, 0x03, 0, 0);
    expect_exception(0x03, 3);
    modbus_slave_get_percentages(&left, &right);
    assert(left == 100 && right == -100);

    request(0, 0x06, 0, 0);
    assert(sent_length == 0);
    modbus_slave_get_percentages(&left, &right);
    assert(left == 0 && right == -100);
    request(3, 0x06, 1, 0);
    assert(sent_length == 0);
    modbus_slave_get_percentages(&left, &right);
    assert(right == -100);

    request(2, 0x05, 0, 0xFF00);
    assert(sent_length == 8 && modbus_slave_get_coil0());
    request(2, 0x01, 0, 1);
    assert(sent_length == 6 && sent[3] == 1 && check_crc(sent, sent_length));

    uint8_t invalid_crc[] = {2, 6, 0, 0, 0, 1, 0, 0};
    sent_length = 0;
    process_frame(invalid_crc, sizeof(invalid_crc));
    assert(sent_length == 0);
    modbus_slave_get_percentages(&left, &right);
    assert(left == 0);
    puts("Modbus frame tests passed");
    return 0;
}
