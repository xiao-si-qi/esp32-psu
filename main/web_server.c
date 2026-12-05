#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"

#include "app_config.h"
#include "app_state.h"
#include "auth_settings.h"
#include "wifi_manager.h"
#include "device_settings.h"
#include "fw_update.h"
#include "ota_remote.h"
#include "log_buffer.h"
#include "mqtt_manager.h"
#include "poller.h"
#include "psu.h"
#include "web_server.h"

static const char *TAG = "web";

#define AUTH_HEADER_MAX   160
#define REALM             "switchyard-psu"

/* ============================ 鉴权（HTTP Basic） ============================ */

static void send_unauthorized(httpd_req_t *req)
{
    /* 浏览器看到这条会弹原生的用户名/密码框 */
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate",
                       "Basic realm=\"" REALM "\", charset=\"UTF-8\"");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "需要登录\n");
}

/**
 * @brief 校验 Authorization: Basic ...
 *
 * 解出 "user:pass" 后与 NVS 里的凭据逐字节比较；任一步失败都返回 false，
 * 由调用方统一回 401，避免泄露"用户名对不对"这类信息。
 */
static bool basic_auth_ok(httpd_req_t *req)
{
    char header[AUTH_HEADER_MAX];
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK) {
        return false;
    }
    static const char k_prefix[] = "Basic ";
    if (strncmp(header, k_prefix, sizeof(k_prefix) - 1) != 0) {
        return false;
    }

    unsigned char decoded[96];
    size_t decoded_len = 0;
    const int rc = mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &decoded_len,
                                         (const unsigned char *)(header + sizeof(k_prefix) - 1),
                                         strlen(header + sizeof(k_prefix) - 1));
    if (rc != 0 || decoded_len == 0) {
        return false;
    }
    decoded[decoded_len] = '\0';

    const char *colon = strchr((const char *)decoded, ':');
    if (colon == NULL) {
        return false;
    }
    const size_t user_len = (size_t)(colon - (const char *)decoded);
    const char *pass = colon + 1;

    auth_settings_t saved;
    if (auth_settings_load(&saved) != ESP_OK) {
        /* 读不到凭据时退回默认 admin/admin（auth_settings 已填好默认值） */
    }

    /* 只比较 ":" 之前那一段——decoded 是 "user:pass"，
     * 直接 strcmp 拿整串去比用户名永远不相等。 */
    if (strlen(saved.username) != user_len) {
        return false;
    }
    if (memcmp(saved.username, decoded, user_len) != 0) {
        return false;
    }
    if (strcmp(saved.password, pass) != 0) {
        return false;
    }
    return true;
}

/** 需要鉴权的路由统一入口：未通过就回 401 并返回 false。 */
static bool require_auth(httpd_req_t *req)
{
    if (basic_auth_ok(req)) {
        return true;
    }
    vTaskDelay(pdMS_TO_TICKS(200));   /* 拖慢暴力尝试 */
    send_unauthorized(req);
    return false;
}

/* ============================ 响应工具 ============================ */

static void send_json(httpd_req_t *req, const char *body)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, body);
}

static void send_error(httpd_req_t *req, int code, const char *msg)
{
    char status[16];
    snprintf(status, sizeof(status), "%d %s", code,
             code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" : "Error");
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_sendstr(req, "{\"error\":\"oom\"}");
        return;
    }
    cJSON_AddStringToObject(root, "error", msg);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body != NULL) {
        httpd_resp_sendstr(req, body);
        cJSON_free(body);
    }
}

/** 读请求体，限制大小避免超大 body 打爆内存。 */
static int read_body(httpd_req_t *req, char *buf, size_t capacity)
{
    const size_t want = ((size_t)req->content_len < capacity - 1) ? (size_t)req->content_len
                                                                 : capacity - 1;
    if (want == 0) {
        buf[0] = '\0';
        return 0;
    }
    int received = 0;
    while ((size_t)received < want) {
        const int n = httpd_req_recv(req, buf + received, want - (size_t)received);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return -1;
        }
        received += n;
    }
    buf[received] = '\0';
    return received;
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ============================ 页面 ============================ */

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static esp_err_t page_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    const size_t len = (size_t)(index_html_end - index_html_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, index_html_start, (ssize_t)len);
}

/* ============================ API ============================ */

static esp_err_t api_status_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }

    app_state_t st;
    app_state_snapshot(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        send_error(req, 500, "内存不足");
        return ESP_OK;
    }

    cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);
    cJSON_AddStringToObject(root, "name", device_settings_name());

    cJSON_AddNumberToObject(root, "v_set", st.v_set);
    cJSON_AddNumberToObject(root, "i_set", st.i_set);
    cJSON_AddNumberToObject(root, "v_out", st.v_out);
    cJSON_AddNumberToObject(root, "i_out", st.i_out);
    cJSON_AddNumberToObject(root, "power", st.power);
    cJSON_AddNumberToObject(root, "v_in", st.v_in);

    cJSON_AddNumberToObject(root, "ah", (double)st.ah_mah / 1000.0);
    cJSON_AddNumberToObject(root, "wh", (double)st.wh_mwh / 1000.0);
    cJSON_AddNumberToObject(root, "out_s", (double)st.out_seconds);

    /* 温度越界视为哨兵值（没接外部传感器），不给数 */
    if (st.t_in > -40.0f && st.t_in < 150.0f) {
        cJSON_AddNumberToObject(root, "t_in", st.t_in);
    } else {
        cJSON_AddNullToObject(root, "t_in");
    }
    if (st.t_ex > -40.0f && st.t_ex < 150.0f) {
        cJSON_AddNumberToObject(root, "t_ex", st.t_ex);
    } else {
        cJSON_AddNullToObject(root, "t_ex");
    }

    cJSON_AddBoolToObject(root, "output_on", st.output_on);
    cJSON_AddStringToObject(root, "cvcc", st.cc_mode ? "CC" : "CV");
    cJSON_AddNumberToObject(root, "protect", st.protect);
    cJSON_AddStringToObject(root, "protect_text",
                            st.protect == 0 ? "正常" : psu_protect_name(st.protect));
    cJSON_AddBoolToObject(root, "comm_fault", st.comm_fail);

    cJSON_AddBoolToObject(root, "wifi", st.wifi_connected);
    cJSON_AddBoolToObject(root, "mqtt", st.mqtt_connected);
    cJSON_AddStringToObject(root, "ip", st.ip_addr);
    cJSON_AddNumberToObject(root, "rssi", st.rssi_dbm);
    {
        /* AP 的 BSSID/信道/瞬时 RSSI：判断信号问题时要先排除"漫游到了别的 AP" */
        wifi_link_t link;
        if (wifi_manager_get_link(&link) == ESP_OK) {
            char bssid[18];
            snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                     link.bssid[0], link.bssid[1], link.bssid[2],
                     link.bssid[3], link.bssid[4], link.bssid[5]);
            cJSON_AddStringToObject(root, "ap_bssid", bssid);
            cJSON_AddNumberToObject(root, "ap_channel", link.channel);
            cJSON_AddNumberToObject(root, "rssi_instant", link.rssi_dbm);
        }
    }

    cJSON_AddNumberToObject(root, "baud", (double)psu_baud());
    {
        int tx = 0, rx = 0;
        psu_wiring(&tx, &rx);
        char wiring[24];
        snprintf(wiring, sizeof(wiring), "TX%d/RX%d", tx, rx);
        cJSON_AddStringToObject(root, "wiring", wiring);
        cJSON_AddBoolToObject(root, "wiring_swapped", psu_wiring_swapped());
    }
    cJSON_AddNumberToObject(root, "uptime", (double)(now_ms() / 1000));

    /* 前端据此限制输入范围，避免用户输入必然被 clamp 的值 */
    cJSON_AddNumberToObject(root, "v_min", PSU_MIN_VOLTAGE);
    cJSON_AddNumberToObject(root, "v_max", PSU_MAX_VOLTAGE);
    cJSON_AddNumberToObject(root, "v_step", PSU_VOLTAGE_STEP);
    cJSON_AddNumberToObject(root, "i_min", PSU_MIN_CURRENT);
    cJSON_AddNumberToObject(root, "i_max", PSU_MAX_CURRENT);
    cJSON_AddNumberToObject(root, "i_step", PSU_CURRENT_STEP);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        send_error(req, 500, "内存不足");
        return ESP_OK;
    }
    send_json(req, body);
    cJSON_free(body);
    return ESP_OK;
}

/**
 * @brief 设定电压 / 电流 / 输出。
 *
 * 与 MQTT 走完全相同的 psu_* 接口：clamp + 回读校验，
 * 所以页面显示的一定是从寄存器读回来的值。
 */
static esp_err_t api_control_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }

    char body[256];
    if (read_body(req, body, sizeof(body)) <= 0) {
        send_error(req, 400, "请求体为空");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        send_error(req, 400, "请求体不是合法 JSON");
        return ESP_OK;
    }

    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(root, "vset");
    const cJSON *ji = cJSON_GetObjectItemCaseSensitive(root, "iset");
    const cJSON *jo = cJSON_GetObjectItemCaseSensitive(root, "output");
    const bool has_output = cJSON_IsBool(jo);
    const bool output_wanted = has_output && cJSON_IsTrue(jo);

    modbus_fault_t fault = MODBUS_FAULT_NONE;
    esp_err_t err = ESP_OK;
    const char *failed = NULL;

    if (cJSON_IsNumber(jv)) {
        err = psu_set_voltage((float)jv->valuedouble, &fault);
        if (err != ESP_OK) {
            failed = "设定电压失败";
        }
    }
    if (err == ESP_OK && cJSON_IsNumber(ji)) {
        err = psu_set_current((float)ji->valuedouble, &fault);
        if (err != ESP_OK) {
            failed = "设定电流失败";
        }
    }
    if (err == ESP_OK && cJSON_IsBool(jo)) {
        err = psu_set_output(cJSON_IsTrue(jo), &fault);
        if (err != ESP_OK) {
            failed = cJSON_IsTrue(jo) ? "开启输出被拒绝（设定值超限或回读失败）" : "关闭输出失败";
        }
    }
    cJSON_Delete(root);

    if (err != ESP_OK) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%s：%s", failed ? failed : "操作失败",
                 modbus_fault_name(fault));
        ESP_LOGE(TAG, "%s", msg);
        send_error(req, 400, msg);
        return ESP_OK;
    }

    /* 状态先落定再回响应：客户端紧接着的 GET /api/status 就能看到新值 */
    if (has_output) {
        app_state_set_output(output_wanted);
    }
    poller_refresh_now();
    mqtt_publish_status();
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t api_password_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[256];
    if (read_body(req, body, sizeof(body)) <= 0) {
        send_error(req, 400, "请求体为空");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    const cJSON *juser = root ? cJSON_GetObjectItemCaseSensitive(root, "username") : NULL;
    const cJSON *jpass = root ? cJSON_GetObjectItemCaseSensitive(root, "password") : NULL;
    if (!cJSON_IsString(juser) || !cJSON_IsString(jpass)) {
        cJSON_Delete(root);
        send_error(req, 400, "需要 username 和 password");
        return ESP_OK;
    }
    if (strlen(juser->valuestring) >= AUTH_SETTINGS_USER_MAX ||
        strlen(jpass->valuestring) >= AUTH_SETTINGS_PASS_MAX) {
        cJSON_Delete(root);
        send_error(req, 400, "用户名或密码过长");
        return ESP_OK;
    }

    auth_settings_t cfg;
    auth_settings_load(&cfg);
    strlcpy(cfg.username, juser->valuestring, sizeof(cfg.username));
    strlcpy(cfg.password, jpass->valuestring, sizeof(cfg.password));
    cJSON_Delete(root);

    const esp_err_t err = auth_settings_save(&cfg);
    if (err != ESP_OK) {
        send_error(req, 500, "保存凭据失败");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "网页凭据已更新，用户名 %s", cfg.username);
    send_json(req, "{\"ok\":true}");
    return ESP_OK;
}

/**
 * @brief 网页里手动检查/安装固件。
 *
 * 与 HA 的 update 实体、MQTT 的 fw_check/fw_install 是同一套底层：
 *   check   -> fw_update_check_now()（设备自己查一次 GitHub）
 *   install -> ota_remote_start() 下载写入非活动分区
 *
 * check 会阻塞到查询结束（受 HTTP 超时约束，最长十几秒），
 * 所以前端要显示"检查中"。局域网内点这个按钮的人是主动触发的，能接受。
 */
static esp_err_t api_update_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char body[128];
    if (read_body(req, body, sizeof(body)) <= 0) {
        send_error(req, 400, "请求体为空");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    const cJSON *jact = root ? cJSON_GetObjectItemCaseSensitive(root, "action") : NULL;
    if (!cJSON_IsString(jact)) {
        cJSON_Delete(root);
        send_error(req, 400, "需要 action: check / install");
        return ESP_OK;
    }
    const bool want_install = (strcmp(jact->valuestring, "install") == 0);
    cJSON_Delete(root);

    if (want_install) {
        if (!fw_update_available()) {
            send_error(req, 400, "没有已知的新版本，请先检查更新");
            return ESP_OK;
        }
        const esp_err_t err = ota_remote_start(fw_update_url(), fw_update_latest());
        if (err != ESP_OK) {
            send_error(req, 400, err == ESP_ERR_INVALID_STATE ? "已有升级在进行" : "启动升级失败");
            return ESP_OK;
        }
        ESP_LOGW(TAG, "网页触发升级到 %s", fw_update_latest());
        send_json(req, "{\"ok\":true,\"started\":true}");
        return ESP_OK;
    }

    /* check */
    fw_update_check_now();
    cJSON *out = cJSON_CreateObject();
    if (out == NULL) {
        send_error(req, 500, "内存不足");
        return ESP_OK;
    }
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddStringToObject(out, "installed", esp_app_get_description()->version);
    cJSON_AddStringToObject(out, "latest", fw_update_latest());
    cJSON_AddBoolToObject(out, "available", fw_update_available());
    char *json = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (json != NULL) {
        send_json(req, json);
        cJSON_free(json);
    }
    return ESP_OK;
}

/** 诊断信息：排障时最有用的一屏。 */
static esp_err_t api_diag_handler(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        send_error(req, 500, "内存不足");
        return ESP_OK;
    }
    cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);
    cJSON_AddNumberToObject(root, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "min_heap", (double)esp_get_minimum_free_heap_size());

    char *logs = malloc(3072);
    if (logs != NULL) {
        log_buffer_dump(logs, 3072, 25);
        cJSON_AddStringToObject(root, "logs", logs);
        free(logs);
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == NULL) {
        send_error(req, 500, "内存不足");
        return ESP_OK;
    }
    send_json(req, body);
    cJSON_free(body);
    return ESP_OK;
}

/* ============================ 启动 ============================ */

esp_err_t web_server_start(void)
{
    auth_settings_t cfg;
    if (auth_settings_load(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "使用默认网页凭据 %s/%s —— 请尽快在网页里修改",
                 cfg.username, cfg.password);
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 12;
    config.stack_size = 8192;
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "启动 HTTP 服务失败");

    static const httpd_uri_t routes[] = {
        {.uri = "/",             .method = HTTP_GET,  .handler = page_handler},
        {.uri = "/api/status",   .method = HTTP_GET,  .handler = api_status_handler},
        {.uri = "/api/control",  .method = HTTP_POST, .handler = api_control_handler},
        {.uri = "/api/password", .method = HTTP_POST, .handler = api_password_handler},
        {.uri = "/api/diag",     .method = HTTP_GET,  .handler = api_diag_handler},
        {.uri = "/api/update",   .method = HTTP_POST, .handler = api_update_handler},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &routes[i]),
                            TAG, "注册路由 %s 失败", routes[i].uri);
    }

    ESP_LOGI(TAG, "网页已启动: http://<设备IP>/ （HTTP Basic，用户名 %s）", cfg.username);
    return ESP_OK;
}
