/**
 * @file main.c
 * @brief 启动装配：只做初始化编排，不含业务逻辑。
 *
 * 顺序有依赖：
 *   app_state   —— 其它模块都依赖
 *   leds        —— 纯外设
 *   psu         —— 内部先初始化串口并探测波特率
 *   mqtt        —— 只创建监督任务，真正建连由 Wi-Fi 拿到 IP 后触发
 *   wifi        —— 最后启动，连上后会调 mqtt_manager_start()
 *   poller      —— 网络就绪后再轮询（未连接时上报会被静默丢弃）
 */
#include "esp_log.h"
#include "esp_ota_ops.h"

#include "app_state.h"
#include "fw_update.h"
#include "leds.h"
#include "log_buffer.h"
#include "mqtt_manager.h"
#include "poller.h"
#include "psu.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "========== ESP32-C3 可调电源桥接启动 ==========");

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running != NULL) {
        ESP_LOGI(TAG, "运行分区: %s @ 0x%05lx", running->label, (unsigned long)running->address);
    }

    /* 日志环形缓冲必须最早安装，否则后面的启动日志都抓不到 */
    log_buffer_init();

    ESP_ERROR_CHECK(app_state_init());
    app_state_set_last_event("device_boot");

    ESP_ERROR_CHECK(leds_init());
    ESP_ERROR_CHECK(leds_start());

    /* 串口 + 波特率探测。探测失败不阻断启动：
     * 电源可能稍后才上电，轮询任务会一直重试并把状态标成通信故障。 */
    const esp_err_t psu_err = psu_init();
    if (psu_err != ESP_OK) {
        ESP_LOGW(TAG, "电源未就绪 (%s)，轮询会持续重试", esp_err_to_name(psu_err));
    }

    ESP_ERROR_CHECK(mqtt_manager_init());
    /* 先起 Wi-Fi，再起轮询：轮询任务里要读 RSSI，而 Wi-Fi 驱动必须先初始化 */
    ESP_ERROR_CHECK(wifi_manager_start());
    ESP_ERROR_CHECK(poller_start());
    /* 版本检查任务：先等网络与对时，之后周期性查 GitHub releases */
    ESP_ERROR_CHECK(fw_update_start());

    /* 网页先起来：Wi-Fi 没连上也能通过 USB 串口看到的 IP 之后访问 */
    const esp_err_t web_err = web_server_start();
    if (web_err != ESP_OK) {
        /* 网页不可用不该影响抄表与 MQTT 上报 */
        ESP_LOGW(TAG, "网页服务启动失败 (%s)", esp_err_to_name(web_err));
    }

    ESP_LOGI(TAG, "初始化完成");
}
