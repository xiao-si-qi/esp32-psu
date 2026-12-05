#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

#include "app_config.h"
#include "app_state.h"
#include "fw_update.h"
#include "mqtt_manager.h"
#include "time_sync.h"

static const char *TAG = "fw";

#define FW_CHECK_TASK_STACK   6144
#define FW_CHECK_TASK_PRIO    3
#define FW_CHECK_FIRST_DELAY_MS  (20 * 1000)   /* 开机先让网络/对时稳定下来 */
#define FW_CHECK_HTTP_TIMEOUT_MS 12000

static char s_latest[32];
static char s_url[192];
static bool s_available;

/* ---------------------- 版本比较 ---------------------- */

/** 把 "v1.2.3" / "1.2.3" 解析成三段数字，缺省为 0。 */
static void parse_version(const char *text, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    if (text == NULL) {
        return;
    }
    if (*text == 'v' || *text == 'V') {
        text++;
    }
    (void)sscanf(text, "%d.%d.%d", &out[0], &out[1], &out[2]);
}

/** a > b 返回 1，相等 0，小于 -1。 */
static int compare_version(const char *a, const char *b)
{
    int va[3], vb[3];
    parse_version(a, va);
    parse_version(b, vb);
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i]) {
            return (va[i] > vb[i]) ? 1 : -1;
        }
    }
    return 0;
}

/* ---------------------- 版本发现 ---------------------- */

/**
 * @brief 从 release 重定向的 Location 里取 tag。
 *
 * Location 形如 .../releases/tag/v0.1.6，取最后一段并去掉前缀 v。
 */
static bool tag_from_location(const char *location, char *out, size_t out_len)
{
    if (location == NULL || location[0] == '\0') {
        return false;
    }
    const char *slash = strrchr(location, '/');
    if (slash == NULL || slash[1] == '\0') {
        return false;
    }
    const char *tag = slash + 1;
    if (*tag == 'v' || *tag == 'V') {
        tag++;
    }
    strlcpy(out, tag, out_len);
    return out[0] != '\0';
}

static bool fetch_latest_tag(char *out, size_t out_len)
{
    esp_http_client_config_t config = {
        .url = APP_FW_RELEASES_URL,
        .timeout_ms = FW_CHECK_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        /* 不跟跳转：我们要的就是 302 的 Location 头 */
        .disable_auto_redirect = true,
        .buffer_size = 1024,
        /* GitHub 对空 UA 的请求不友好，给个明确的 */
        .user_agent = "esp32-psu",
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return false;
    }

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status >= 300 && status < 400) {
            char *location = NULL;
            if (esp_http_client_get_header(client, "Location", &location) == ESP_OK &&
                location != NULL) {
                ok = tag_from_location(location, out, out_len);
                if (!ok) {
                    ESP_LOGW(TAG, "Location 里取不到 tag: %s", location);
                }
            } else {
                ESP_LOGW(TAG, "重定向缺少 Location 头");
            }
        } else {
            ESP_LOGW(TAG, "release 查询返回 %d（期望 3xx 重定向）", status);
        }
    } else {
        ESP_LOGW(TAG, "连不上 " APP_FW_RELEASES_URL);
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

/* ---------------------- 上报 ---------------------- */

void fw_update_publish_state(void);   /* 前置声明，供本文件内部复用 */

static void publish_update_state(void)
{
    const char *installed = esp_app_get_description()->version;

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "installed", installed);
    /* HA 的 update 实体靠 latest 判断"是否有更新"：
     * 没有新版本时 latest 必须等于 installed，否则会一直提示可升级。 */
    cJSON_AddStringToObject(root, "latest", s_available ? s_latest : installed);
    if (s_available) {
        cJSON_AddStringToObject(root, "url", s_url);
    }
    cJSON_AddBoolToObject(root, "available", s_available);
    cJSON_AddNumberToObject(root, "checked_at", (double)(time_sync_is_valid() ? time(NULL) : 0));

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL) {
        mqtt_publish_fw_update(json);
        cJSON_free(json);
    }
}

static void check_once(void)
{
    const char *installed = esp_app_get_description()->version;

    char tag[32] = {0};
    if (!fetch_latest_tag(tag, sizeof(tag))) {
        ESP_LOGW(TAG, "版本检查失败，下轮再试");
        return;
    }

    const int cmp = compare_version(tag, installed);
    if (cmp > 0) {
        snprintf(s_url, sizeof(s_url), APP_FW_ASSET_URL_FMT, tag, tag);
        strlcpy(s_latest, tag, sizeof(s_latest));
        s_available = true;
        ESP_LOGI(TAG, "发现新固件 %s（当前 %s）: %s", s_latest, installed, s_url);
    } else {
        strlcpy(s_latest, installed, sizeof(s_latest));
        s_url[0] = '\0';
        s_available = false;
        ESP_LOGI(TAG, "已是最新版本 %s（远端 %s）", installed, tag);
    }
    publish_update_state();
}

/* ---------------------- 任务 ---------------------- */

static void fw_task(void *arg)
{
    (void)arg;

    /* 开机先等 Wi-Fi 与 SNTP：没有正确时间，TLS 握手必失败 */
    vTaskDelay(pdMS_TO_TICKS(FW_CHECK_FIRST_DELAY_MS));

    for (;;) {
        if (app_state_wifi_connected() && time_sync_is_valid()) {
            check_once();
        } else {
            ESP_LOGD(TAG, "网络或对时未就绪，跳过本轮检查");
        }
        vTaskDelay(pdMS_TO_TICKS((uint32_t)APP_FW_CHECK_INTERVAL_S * 1000U));
    }
}

esp_err_t fw_update_start(void)
{
    strlcpy(s_latest, esp_app_get_description()->version, sizeof(s_latest));
    s_url[0] = '\0';
    s_available = false;

#if !APP_FW_SELF_CHECK
    ESP_LOGI(TAG, "版本检查交给 HA（RESTful sensor + 自动化），设备不访问 GitHub");
    publish_update_state();
    return ESP_OK;
#else
    return (xTaskCreate(fw_task, "fw_check", FW_CHECK_TASK_STACK, NULL,
                        FW_CHECK_TASK_PRIO, NULL) == pdPASS)
               ? ESP_OK
               : ESP_ERR_NO_MEM;
#endif
}

void fw_update_check_now(void)
{
    if (!time_sync_is_valid()) {
        ESP_LOGW(TAG, "尚未对时，跳过检查");
        return;
    }
    check_once();
}

void fw_update_publish_state(void)
{
    publish_update_state();
}

void fw_update_set_latest(const char *latest, const char *url)
{
    if (latest == NULL || latest[0] == '\0') {
        return;
    }
    const char *installed = esp_app_get_description()->version;
    const int cmp = compare_version(latest, installed);

    if (cmp > 0) {
        strlcpy(s_latest, latest, sizeof(s_latest));
        if (url != NULL && url[0] != '\0') {
            strlcpy(s_url, url, sizeof(s_url));
        } else {
            snprintf(s_url, sizeof(s_url), APP_FW_ASSET_URL_FMT, latest, latest);
        }
        s_available = true;
        ESP_LOGI(TAG, "外部告知有新版本 %s（当前 %s）: %s", s_latest, installed, s_url);
    } else {
        strlcpy(s_latest, installed, sizeof(s_latest));
        s_url[0] = '\0';
        s_available = false;
        ESP_LOGI(TAG, "外部告知最新版本 %s，不高于当前 %s", latest, installed);
    }
    publish_update_state();
}

const char *fw_update_latest(void) { return s_latest; }
const char *fw_update_url(void) { return s_url; }
bool fw_update_available(void) { return s_available; }
