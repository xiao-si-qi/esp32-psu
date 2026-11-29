#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "app_state.h"
#include "leds.h"

static const char *TAG = "leds";

static volatile int64_t s_mqtt_activity_until_ms = 0;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void leds_notify_mqtt_activity(void)
{
    s_mqtt_activity_until_ms = now_ms() + LED_MQTT_ACTIVITY_MS;
}

/* 状态灯含义（每 50ms 一拍）：
 *   常亮       —— 一切正常
 *   慢闪(1Hz)  —— Wi-Fi 未连接
 *   快闪(4Hz)  —— Modbus 通信故障（电源没接上/地址错/波特率错）
 */
static void update_status_led(const app_state_t *state, uint32_t *phase_ms)
{
    *phase_ms += LED_TICK_MS;
    if (*phase_ms >= 1000) {
        *phase_ms -= 1000;
    }

    bool on;
    if (!state->wifi_connected) {
        on = (*phase_ms < 500);              /* 慢闪 */
    } else if (state->comm_fail) {
        on = ((*phase_ms % 250) < 125);      /* 快闪 */
    } else {
        on = true;                           /* 常亮 */
    }
    gpio_set_level(PIN_STATUS_LED, on ? 1 : 0);
}

static void leds_task(void *arg)
{
    (void)arg;
    uint32_t phase_ms = 0;
    for (;;) {
        app_state_t state;
        app_state_snapshot(&state);

        update_status_led(&state, &phase_ms);

        const bool mqtt_active = (now_ms() < s_mqtt_activity_until_ms);
        gpio_set_level(PIN_MQTT_LED, mqtt_active ? 1 : 0);

        vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
    }
}

esp_err_t leds_init(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_STATUS_LED) | (1ULL << PIN_MQTT_LED),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "配置指示灯引脚失败");
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_STATUS_LED, 0), TAG, "初始化状态灯失败");
    ESP_RETURN_ON_ERROR(gpio_set_level(PIN_MQTT_LED, 0), TAG, "初始化 MQTT 灯失败");
    ESP_LOGI(TAG, "指示灯就绪 (状态=GPIO%d, MQTT=GPIO%d)", PIN_STATUS_LED, PIN_MQTT_LED);
    return ESP_OK;
}

esp_err_t leds_start(void)
{
    return (xTaskCreate(leds_task, "leds", TASK_STACK_LEDS, NULL, TASK_PRIO_LEDS, NULL) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
