/**
 * @file poller.c
 * @brief Modbus 轮询任务：读全部寄存器 → 更新状态中枢 → 通知 MQTT 上报。
 *
 * 只在这里碰串口。其它模块（MQTT 命令、网页）改设定值时也走 psu_* 接口，
 * 由 ttl_uart 的互斥锁保证两次收发不会交错。
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "app_state.h"
#include "mqtt_manager.h"
#include "poller.h"
#include "psu.h"

static const char *TAG = "poll";

static int64_t s_last_log_ms = 0;

static void poll_once(void)
{
    psu_status_t st;
    modbus_fault_t fault = MODBUS_FAULT_NONE;

    const esp_err_t err = psu_read_status(&st, &fault);
    if (err != ESP_OK) {
        uint16_t count = 0;
        app_state_t cur;
        app_state_snapshot(&cur);
        count = (cur.comm_fail_count < UINT16_MAX) ? (cur.comm_fail_count + 1) : UINT16_MAX;

        const bool failed = (count >= PSU_COMM_FAIL_THRESHOLD);
        app_state_set_comm_fail(failed, count);

        /* 故障时日志限流：5 分钟一条，避免刷爆 log_buffer */
        const int64_t now = esp_timer_get_time() / 1000;
        if (now - s_last_log_ms > 300000) {
            s_last_log_ms = now;
            ESP_LOGW(TAG, "读取失败(%u): %s", (unsigned)count, modbus_fault_name(fault));
            if (failed) {
                app_state_set_last_event("comm_fault");
                mqtt_publish_event("comm_fault");
                mqtt_publish_diag(modbus_fault_name(fault));
            }
        }
        mqtt_publish_status_if_changed();
        return;
    }

    app_state_t cur;
    app_state_snapshot(&cur);
    const bool was_failed = cur.comm_fail;

    app_state_set_comm_fail(false, 0);
    app_state_set_present(true);

    app_state_psu_t snap = {
        .v_set = st.v_set,
        .i_set = st.i_set,
        .v_out = st.v_out,
        .i_out = st.i_out,
        .power = st.power,
        .v_in = st.v_in,
        .ah_mah = st.ah_mah,
        .wh_mwh = st.wh_mwh,
        .out_seconds = st.out_seconds,
        .t_in = st.t_in,
        .t_ex = st.t_ex,
        .output_on = st.output_on,
        .cc_mode = st.cc_mode,
        .protect = st.protect,
    };
    app_state_set_psu(&snap);

    if (was_failed) {
        ESP_LOGI(TAG, "通信恢复正常");
        app_state_set_last_event("comm_ok");
        mqtt_publish_event("comm_ok");
    }

    /* 保护状态变化要立刻上报，并留一条事件 —— 这是最重要的告警路径 */
    if (st.protect != cur.protect) {
        if (st.protect != 0) {
            ESP_LOGE(TAG, "保护触发: %s", psu_protect_name(st.protect));
            app_state_set_last_event("protect_trip");
            mqtt_publish_event("protect_trip");
            mqtt_publish_diag(psu_protect_name(st.protect));
        } else {
            ESP_LOGI(TAG, "保护解除");
            app_state_set_last_event("protect_clear");
            mqtt_publish_event("protect_clear");
        }
    }

    /* 输出开关变化也发事件（HA 自动化常用触发条件） */
    if (st.output_on != cur.output_on) {
        ESP_LOGI(TAG, "输出%s", st.output_on ? "开启" : "关闭");
        mqtt_publish_event(st.output_on ? "output_on" : "output_off");
    }

    mqtt_publish_status_if_changed();
}

static void poller_task(void *arg)
{
    (void)arg;
    for (;;) {
        poll_once();
        vTaskDelay(pdMS_TO_TICKS(PSU_POLL_PERIOD_MS));
    }
}

esp_err_t poller_start(void)
{
    return (xTaskCreate(poller_task, "poller", TASK_STACK_POLLER, NULL,
                        TASK_PRIO_POLLER, NULL) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
