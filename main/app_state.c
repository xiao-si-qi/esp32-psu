#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_check.h"
#include "esp_log.h"

#include "app_state.h"

static const char *TAG = "state";

static SemaphoreHandle_t s_lock = NULL;
static app_state_t s_state;

esp_err_t app_state_init(void)
{
    if (s_lock != NULL) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "创建状态锁失败");
    memset(&s_state, 0, sizeof(s_state));
    return ESP_OK;
}

void app_state_snapshot(app_state_t *out)
{
    if (out == NULL || s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}

void app_state_set_wifi(bool connected)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.wifi_connected = connected;
    xSemaphoreGive(s_lock);
}

void app_state_set_ip(const char *ip_addr)
{
    if (s_lock == NULL || ip_addr == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.ip_addr, ip_addr, sizeof(s_state.ip_addr));
    xSemaphoreGive(s_lock);
}

void app_state_set_mqtt(bool connected)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.mqtt_connected = connected;
    xSemaphoreGive(s_lock);
}

void app_state_set_rssi(int rssi_dbm)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.rssi_dbm = rssi_dbm;
    xSemaphoreGive(s_lock);
}

void app_state_set_comm_fail(bool failed, uint16_t count)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.comm_fail = failed;
    s_state.comm_fail_count = count;
    xSemaphoreGive(s_lock);
}

void app_state_set_present(bool present)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.psu_present = present;
    xSemaphoreGive(s_lock);
}

void app_state_set_last_event(const char *event)
{
    if (s_lock == NULL || event == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.last_event, event, sizeof(s_state.last_event));
    xSemaphoreGive(s_lock);
}

void app_state_set_psu(const app_state_psu_t *psu)
{
    if (s_lock == NULL || psu == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.v_set = psu->v_set;
    s_state.i_set = psu->i_set;
    s_state.v_out = psu->v_out;
    s_state.i_out = psu->i_out;
    s_state.power = psu->power;
    s_state.v_in = psu->v_in;
    s_state.ah_mah = psu->ah_mah;
    s_state.wh_mwh = psu->wh_mwh;
    s_state.out_seconds = psu->out_seconds;
    s_state.t_in = psu->t_in;
    s_state.t_ex = psu->t_ex;
    s_state.output_on = psu->output_on;
    s_state.cc_mode = psu->cc_mode;
    s_state.protect = psu->protect;
    s_state.psu_present = true;
    xSemaphoreGive(s_lock);
}

bool app_state_wifi_connected(void)
{
    bool v = false;
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_state.wifi_connected;
    xSemaphoreGive(s_lock);
    return v;
}

bool app_state_mqtt_connected(void)
{
    bool v = false;
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_state.mqtt_connected;
    xSemaphoreGive(s_lock);
    return v;
}

bool app_state_comm_failed(void)
{
    bool v = false;
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_state.comm_fail;
    xSemaphoreGive(s_lock);
    return v;
}

bool app_state_output_on(void)
{
    bool v = false;
    if (s_lock == NULL) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_state.output_on;
    xSemaphoreGive(s_lock);
    return v;
}

void app_state_set_output(bool on)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.output_on = on;
    xSemaphoreGive(s_lock);
}

void app_state_set_setpoints(float v_set, float i_set)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.v_set = v_set;
    s_state.i_set = i_set;
    xSemaphoreGive(s_lock);
}
