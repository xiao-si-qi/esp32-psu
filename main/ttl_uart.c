#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/uart.h"

#include "esp_check.h"
#include "esp_log.h"

#include "app_config.h"
#include "ttl_uart.h"

static const char *TAG = "ttl";

static SemaphoreHandle_t s_bus_lock = NULL;
static uint32_t s_baud = PSU_BAUD_RATE;

static esp_err_t apply_baud(uint32_t baud)
{
    const uart_config_t cfg = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_param_config(PSU_UART_PORT, &cfg), TAG, "配置串口参数失败");
    s_baud = baud;
    return ESP_OK;
}

esp_err_t ttl_uart_init(void)
{
    if (s_bus_lock != NULL) {
        return ESP_OK;
    }

    s_bus_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_bus_lock != NULL, ESP_ERR_NO_MEM, TAG, "创建串口锁失败");

    ESP_RETURN_ON_ERROR(uart_driver_install(PSU_UART_PORT, PSU_UART_RX_RING,
                                            PSU_UART_TX_RING, 0, NULL, 0),
                        TAG, "安装串口驱动失败");
    ESP_RETURN_ON_ERROR(apply_baud(PSU_BAUD_RATE), TAG, "初始波特率设置失败");
    ESP_RETURN_ON_ERROR(uart_set_pin(PSU_UART_PORT, PSU_PIN_TX, PSU_PIN_RX,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "绑定串口引脚失败");

    /*
     * 接收脚上拉：没接设备时线是悬空的，噪声会被当成字节，日志里刷一堆
     * CRC/长度错误，看起来像"对面在乱回"，实际什么都没接。
     */
    gpio_set_pull_mode(PSU_PIN_RX, GPIO_PULLUP_ONLY);

    /*
     * 打印 RX 空闲电平，用来一眼判断接线对不对：
     *   1 —— 高电平，TTL 空闲态正常
     *   0 —— 被拉低：TX/RX 接反、对面是 RS485(A/B) 而不是 TTL，或没共地
     */
    ESP_LOGI(TAG, "TTL 串口就绪 (UART%d, TX=%d, RX=%d, %d bps, 8N1)，RX 空闲电平=%d",
             PSU_UART_PORT, PSU_PIN_TX, PSU_PIN_RX, (int)s_baud,
             gpio_get_level(PSU_PIN_RX));
    return ESP_OK;
}

esp_err_t ttl_uart_set_pins(int tx_gpio, int rx_gpio)
{
    ESP_RETURN_ON_FALSE(s_bus_lock != NULL, ESP_ERR_INVALID_STATE, TAG, "串口尚未初始化");
    if (xSemaphoreTake(s_bus_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = uart_set_pin(PSU_UART_PORT, tx_gpio, rx_gpio,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err == ESP_OK) {
        /* 换了接收脚，新脚的悬空噪声要按同样的方式压住 */
        gpio_set_pull_mode(rx_gpio, GPIO_PULLUP_ONLY);
        uart_flush_input(PSU_UART_PORT);
    }
    xSemaphoreGive(s_bus_lock);
    return err;
}

esp_err_t ttl_uart_set_baud(uint32_t baud)
{
    ESP_RETURN_ON_FALSE(s_bus_lock != NULL, ESP_ERR_INVALID_STATE, TAG, "串口尚未初始化");
    if (baud == 0 || baud == s_baud) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(apply_baud(baud), TAG, "切换波特率失败");
    uart_flush_input(PSU_UART_PORT);
    ESP_LOGW(TAG, "波特率切换为 %u", (unsigned)baud);
    return ESP_OK;
}

uint32_t ttl_uart_baud(void)
{
    return s_baud;
}

void ttl_uart_flush(void)
{
    if (s_bus_lock != NULL) {
        uart_flush_input(PSU_UART_PORT);
    }
}

esp_err_t ttl_uart_exchange(const uint8_t *tx, size_t tx_len,
                            uint8_t *rx, size_t rx_capacity, size_t *rx_len,
                            uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(tx != NULL && tx_len > 0, ESP_ERR_INVALID_ARG, TAG, "发送参数非法");
    ESP_RETURN_ON_FALSE(rx != NULL && rx_capacity > 0 && rx_len != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "接收参数非法");
    ESP_RETURN_ON_FALSE(s_bus_lock != NULL, ESP_ERR_INVALID_STATE, TAG, "串口尚未初始化");

    *rx_len = 0;

    if (xSemaphoreTake(s_bus_lock, pdMS_TO_TICKS(timeout_ms + 1000)) != pdTRUE) {
        ESP_LOGW(TAG, "串口被长时间占用，放弃本次收发");
        return ESP_ERR_TIMEOUT;
    }

    /* 丢掉上一轮残留字节，否则会被当成应答首字节 */
    uart_flush_input(PSU_UART_PORT);

    esp_err_t result = ESP_OK;
    const int written = uart_write_bytes(PSU_UART_PORT, tx, tx_len);
    if (written != (int)tx_len) {
        ESP_LOGE(TAG, "串口发送失败: 期望 %u 字节, 实际 %d", (unsigned)tx_len, written);
        result = ESP_FAIL;
        goto done;
    }
    uart_wait_tx_done(PSU_UART_PORT, pdMS_TO_TICKS(100));

    {
        int n = uart_read_bytes(PSU_UART_PORT, rx, 1, pdMS_TO_TICKS(timeout_ms));
        if (n != 1) {
            result = ESP_ERR_TIMEOUT;
            goto done;
        }
        size_t received = 1;
        while (received < rx_capacity) {
            n = uart_read_bytes(PSU_UART_PORT, rx + received, rx_capacity - received,
                                pdMS_TO_TICKS(PSU_UART_INTER_BYTE_MS));
            if (n <= 0) {
                break;
            }
            received += (size_t)n;
        }
        *rx_len = received;
    }

done:
    xSemaphoreGive(s_bus_lock);
    return result;
}
