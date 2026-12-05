/**
 * @file leds.c
 * @brief 板载 LED（GPIO8，低电平点亮）状态指示。
 *
 * 一块 Pro Mini 只有一颗灯，用它表达 Wi-Fi 与 MQTT 的连接状态：
 *
 *   ┌────────────────────────┬──────────────────────────────────┐
 *   │ 图案                    │ 含义                              │
 *   ├────────────────────────┼──────────────────────────────────┤
 *   │ 快闪 5 Hz（闪得快）      │ 没连上 Wi-Fi（正在找网络/密码错）   │
 *   │ 慢闪 1 Hz（一秒一亮）    │ Wi-Fi 好了，但 MQTT 没连上        │
 *   │ 常亮                    │ Wi-Fi + MQTT 都就绪，一切正常      │
 *   │ 双短闪（每秒两下）       │ 网络正常，但 Modbus 通信故障       │
 *   └────────────────────────┴──────────────────────────────────┘
 *
 * 之所以把 Modbus 故障也塞进来：现场最容易出的就是"网通了、电源没通"，
 * 这时候如果还常亮，人就会以为一切正常。
 */
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"

#include "esp_check.h"
#include "esp_log.h"

#include "app_config.h"
#include "app_state.h"
#include "leds.h"

static const char *TAG = "leds";

/* 所有图案的周期都能整除这个值，回绕时不会出现图案跳变 */
#define LED_PATTERN_WRAP_MS  8000

static void led_write(bool on)
{
    gpio_set_level(PIN_STATUS_LED, on ? LED_ON_LEVEL : LED_OFF_LEVEL);
}

static void update_pattern(const app_state_t *state, uint32_t *elapsed_ms)
{
    *elapsed_ms += LED_TICK_MS;
    if (*elapsed_ms >= LED_PATTERN_WRAP_MS) {
        *elapsed_ms -= LED_PATTERN_WRAP_MS;
    }
    const uint32_t t = *elapsed_ms;

    bool on;
    if (!state->wifi_connected) {
        /* 快闪：200ms 一个周期，一半亮 */
        on = ((t % 200) < 100);
    } else if (!state->mqtt_connected) {
        /* 慢闪：1s 一个周期，一半亮 */
        on = ((t % 1000) < 500);
    } else if (state->comm_fail) {
        /* 双短闪：1.6s 周期内两次 120ms 的短亮 */
        const uint32_t phase = t % 1600;
        on = (phase < 120) || (phase >= 240 && phase < 360);
    } else {
        on = true;
    }
    led_write(on);
}

static void leds_task(void *arg)
{
    (void)arg;
    uint32_t elapsed_ms = 0;
    for (;;) {
        app_state_t state;
        app_state_snapshot(&state);
        update_pattern(&state, &elapsed_ms);
        vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
    }
}

void leds_notify_mqtt_activity(void)
{
    /* 单灯方案：网络状态已经占了整颗灯，不再叠加"收发活动"闪烁。
     * 保留空实现，避免上层为了这个函数引入条件编译。 */
}

esp_err_t leds_init(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PIN_STATUS_LED,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "配置 LED 引脚失败");
    /* 上电先熄灭，等任务按实际状态接管 */
    led_write(false);
    ESP_LOGI(TAG, "板载 LED 就绪 (GPIO%d, %s电平点亮)",
             PIN_STATUS_LED, LED_ON_LEVEL == 0 ? "低" : "高");
    return ESP_OK;
}

esp_err_t leds_start(void)
{
    return (xTaskCreate(leds_task, "leds", TASK_STACK_LEDS, NULL, TASK_PRIO_LEDS, NULL) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
