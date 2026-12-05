#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "nvs.h"

#include "app_config.h"
#include "app_state.h"
#include "device_settings.h"
#include "wifi_manager.h"
#include "fw_update.h"
#include "leds.h"
#include "log_buffer.h"
#include "mqtt_manager.h"
#include "mqtt_settings.h"
#include "poller.h"
#include "ota_remote.h"
#include "psu.h"
#include "time_sync.h"

static const char *TAG = "mqtt";

static esp_mqtt_client_handle_t s_client = NULL;
static SemaphoreHandle_t s_connect_request = NULL;

static mqtt_settings_t s_settings;
static esp_mqtt_client_config_t s_client_config;
static char s_client_id[64];

static int32_t s_last_cmd_seq = 0;
static int64_t s_last_diag_ms = 0;
static int64_t s_last_publish_ms = 0;

/* 上一次上报的数值，用于"变化才发" */
typedef struct {
    bool  valid;
    float v_out, i_out, power, v_in, t_in, t_ex;
    uint32_t ah, wh, out_s;
    bool  output_on;
    bool  cc_mode;
    uint16_t protect;
    bool  comm_fault;
} last_report_t;

static last_report_t s_last;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* ============================ 发布基础 ============================ */

static bool publish_raw(const char *topic, const char *payload, int qos, bool retain)
{
    if (s_client == NULL) {
        return false;
    }
    const int msg_id = esp_mqtt_client_publish(s_client, topic, payload,
                                               payload ? (int)strlen(payload) : 0, qos, retain);
    if (msg_id < 0) {
        return false;
    }
    leds_notify_mqtt_activity();
    return true;
}

/* ============================ 状态上报 ============================ */

/* 浮点取整：JSON 里不要出现 6.849999904632568 这种值。
 * HA 侧还有 suggested_display_precision 控制显示位数，这里先把数据弄干净。 */
static double rd(double v, int digits)
{
    double scale = 1.0;
    for (int i = 0; i < digits; i++) {
        scale *= 10.0;
    }
    return round(v * scale) / scale;
}

/* 温度合理性检查：没接的外部传感器常返回 8888（→888.8℃）这类哨兵值，
 * 直接报给 HA 会画出一条 888℃ 的曲线。超出合理区间就报 null，
 * HA 侧显示为"未知"，比显示错值好。 */
static void add_temperature(cJSON *root, const char *key, float celsius)
{
    if (celsius < -40.0f || celsius > 150.0f) {
        cJSON_AddNullToObject(root, key);
        return;
    }
    cJSON_AddNumberToObject(root, key, rd(celsius, 1));
}

/* 从 app_state 快照构造 state JSON（retained）。用 cJSON 而不是手写 snprintf：
 * 字段多，手写容易漏转义、也容易撞缓冲区。 */
static char *build_state_json(void)
{
    app_state_t st;
    app_state_snapshot(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }

    cJSON_AddStringToObject(root, "id", APP_DEVICE_ID);
    cJSON_AddStringToObject(root, "type", APP_SY_TYPE);
    cJSON_AddStringToObject(root, "agent_fw", esp_app_get_description()->version);

    cJSON_AddNumberToObject(root, "v_set", rd(st.v_set, 2));
    cJSON_AddNumberToObject(root, "i_set", rd(st.i_set, 3));
    cJSON_AddNumberToObject(root, "v_out", rd(st.v_out, 2));
    cJSON_AddNumberToObject(root, "i_out", rd(st.i_out, 3));
    cJSON_AddNumberToObject(root, "power", rd(st.power, 2));
    cJSON_AddNumberToObject(root, "v_in", rd(st.v_in, 2));

    /* mAh → Ah，mWh → Wh：HA 里用 Ah/Wh 更直观 */
    cJSON_AddNumberToObject(root, "ah", rd((double)st.ah_mah / 1000.0, 3));
    cJSON_AddNumberToObject(root, "wh", rd((double)st.wh_mwh / 1000.0, 1));
    cJSON_AddNumberToObject(root, "out_s", (double)st.out_seconds);

    add_temperature(root, "t_in", st.t_in);
    add_temperature(root, "t_ex", st.t_ex);

    cJSON_AddBoolToObject(root, "output_on", st.output_on);
    cJSON_AddStringToObject(root, "cvcc", st.cc_mode ? "CC" : "CV");
    cJSON_AddNumberToObject(root, "protect", st.protect);
    cJSON_AddStringToObject(root, "protect_text",
                            st.protect == 0 ? "正常" : psu_protect_name(st.protect));
    cJSON_AddBoolToObject(root, "comm_fault", st.comm_fail);

    cJSON_AddNumberToObject(root, "rssi", st.rssi_dbm);
    {
        wifi_link_t link;
        if (wifi_manager_get_link(&link) == ESP_OK) {
            char bssid[18];
            snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                     link.bssid[0], link.bssid[1], link.bssid[2],
                     link.bssid[3], link.bssid[4], link.bssid[5]);
            cJSON_AddStringToObject(root, "ap_bssid", bssid);
            cJSON_AddNumberToObject(root, "ap_channel", link.channel);
        }
    }
    cJSON_AddStringToObject(root, "ip", st.ip_addr);
    cJSON_AddNumberToObject(root, "uptime", (double)(now_ms() / 1000));
    cJSON_AddNumberToObject(root, "baud", (double)psu_baud());
    {
        /* 实际生效的 TX/RX：接反时固件会自动对调，这里如实上报，
         * 现场一眼就能看出"线接反了但固件已经兜住" */
        int tx = 0, rx = 0;
        psu_wiring(&tx, &rx);
        char wiring[24];
        snprintf(wiring, sizeof(wiring), "TX%d/RX%d", tx, rx);
        cJSON_AddStringToObject(root, "wiring", wiring);
        cJSON_AddBoolToObject(root, "wiring_swapped", psu_wiring_swapped());
    }
    cJSON_AddStringToObject(root, "last_event", st.last_event);
    cJSON_AddNumberToObject(root, "ts", (double)(time_sync_is_valid() ? time(NULL) : 0));

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static bool near(float a, float b, float eps) { return fabsf(a - b) <= eps; }

void mqtt_publish_status(void)
{
    char *json = build_state_json();
    if (json == NULL) {
        return;
    }
    if (publish_raw(APP_SY_TOPIC_STATE, json, 1, true)) {
        app_state_t st;
        app_state_snapshot(&st);
        s_last.valid = true;
        s_last.v_out = st.v_out;
        s_last.i_out = st.i_out;
        s_last.power = st.power;
        s_last.v_in = st.v_in;
        s_last.t_in = st.t_in;
        s_last.t_ex = st.t_ex;
        s_last.ah = st.ah_mah;
        s_last.wh = st.wh_mwh;
        s_last.out_s = st.out_seconds;
        s_last.output_on = st.output_on;
        s_last.cc_mode = st.cc_mode;
        s_last.protect = st.protect;
        s_last.comm_fault = st.comm_fail;
        s_last_publish_ms = now_ms();
    }
    cJSON_free(json);
}

void mqtt_publish_status_if_changed(void)
{
    /* 连接状态以 app_state 为准：mqtt 组件没有暴露 is_connected()，
     * 而我们在 CONNECTED/DISCONNECTED 事件里已经维护了这个标志。 */
    if (s_client == NULL || !app_state_mqtt_connected()) {
        return;
    }
    const int64_t now = now_ms();

    app_state_t st;
    app_state_snapshot(&st);

    bool changed = !s_last.valid
        || !near(st.v_out, s_last.v_out, PSU_EPS_VOLTAGE)
        || !near(st.i_out, s_last.i_out, PSU_EPS_CURRENT)
        || !near(st.power, s_last.power, PSU_EPS_POWER)
        || !near(st.v_in, s_last.v_in, PSU_EPS_VOLTAGE)
        || !near(st.t_in, s_last.t_in, PSU_EPS_TEMP)
        || !near(st.t_ex, s_last.t_ex, PSU_EPS_TEMP)
        || st.ah_mah != s_last.ah
        || st.wh_mwh != s_last.wh
        || st.out_seconds != s_last.out_s
        || st.output_on != s_last.output_on
        || st.cc_mode != s_last.cc_mode
        || st.protect != s_last.protect
        || st.comm_fail != s_last.comm_fault;

    /* 限流：变化再频繁也至少隔 PSU_PUBLISH_MIN_INTERVAL_MS；
     * 长时间无变化则每 PSU_FORCE_PUBLISH_MS 补一条，让 HA 知道设备还活着。 */
    const bool too_soon = (now - s_last_publish_ms) < PSU_PUBLISH_MIN_INTERVAL_MS;
    const bool forced = (now - s_last_publish_ms) >= PSU_FORCE_PUBLISH_MS;

    if ((changed && !too_soon) || forced) {
        mqtt_publish_status();
    }
}

/* ============================ 事件与诊断 ============================ */

void mqtt_publish_event(const char *event)
{
    if (event == NULL) {
        return;
    }
    char json[160];
    if (strchr(event, '{') != NULL) {
        snprintf(json, sizeof(json), "%s", event);
    } else {
        snprintf(json, sizeof(json), "{\"ev\":\"%s\",\"ts\":%lld}",
                 event, (long long)(time_sync_is_valid() ? time(NULL) : 0));
    }
    publish_raw(APP_SY_TOPIC_EVENT, json, 0, false);
}

void mqtt_publish_diag(const char *text)
{
    if (text == NULL) {
        return;
    }
    const int64_t now = now_ms();
    if (now - s_last_diag_ms < APP_DIAG_MIN_INTERVAL_MS) {
        return;
    }
    s_last_diag_ms = now;

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "line", text);
    cJSON_AddNumberToObject(root, "ts", (double)(time_sync_is_valid() ? time(NULL) : 0));
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL) {
        publish_raw(APP_SY_TOPIC_DIAG, json, 1, true);
        cJSON_free(json);
    }
}

void mqtt_publish_fw_update(const char *json)
{
    if (json == NULL) {
        return;
    }
    publish_raw(APP_SY_TOPIC_UPDATE, json, 1, true);
}

static void publish_ack(int64_t seq, bool ok, const char *err)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddNumberToObject(root, "seq", (double)seq);
    cJSON_AddBoolToObject(root, "ok", ok);
    if (err != NULL && err[0] != '\0') {
        cJSON_AddStringToObject(root, "err", err);
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json != NULL) {
        publish_raw(APP_SY_TOPIC_ACK, json, 0, false);
        cJSON_free(json);
    }
}

static void publish_log(void)
{
    char *dump = malloc(4096);
    if (dump == NULL) {
        return;
    }
    const size_t n = log_buffer_dump(dump, 4096, 40);
    if (n > 0) {
        cJSON *root = cJSON_CreateObject();
        if (root != NULL) {
            cJSON_AddStringToObject(root, "lines", dump);
            cJSON_AddNumberToObject(root, "ts", (double)time(NULL));
            char *json = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            if (json != NULL) {
                publish_raw(APP_SY_TOPIC_LOG, json, 0, false);
                cJSON_free(json);
            }
        }
    }
    free(dump);
}

/* ============================ HA 实体自注册 ============================ */

#define HA_PREFIX APP_SY_HA_DISCOVERY_PREFIX

typedef struct {
    const char *component;      /* sensor / binary_sensor / switch / number */
    const char *object;         /* object_id 后缀，也是 state JSON 的 key（默认） */
    const char *name;
    const char *field;          /* state JSON 里的字段；NULL 表示由其它方式提供 */
    const char *unit;
    const char *device_class;
    const char *state_class;
    const char *icon;
    const char *cmd_topic;      /* 非 NULL 表示可控制 */
    const char *payload_on;
    const char *payload_off;
    int         precision;      /* >0 才设置 suggested_display_precision */
    bool        from_availability;
    bool        diag;           /* 归到 HA 设备的"诊断"分区 */
} ha_entity_t;

static const ha_entity_t k_entities[] = {
    /* ---- 输出实时值（主数据）---- */
    {.component = "sensor", .object = "v_out", .name = "输出电压", .field = "v_out",
     .unit = "V", .device_class = "voltage", .state_class = "measurement",
     .icon = "mdi:flash", .precision = 2},
    {.component = "sensor", .object = "i_out", .name = "输出电流", .field = "i_out",
     .unit = "A", .device_class = "current", .state_class = "measurement",
     .icon = "mdi:current-dc", .precision = 3},
    {.component = "sensor", .object = "power", .name = "输出功率", .field = "power",
     .unit = "W", .device_class = "power", .state_class = "measurement",
     .icon = "mdi:flash-outline", .precision = 2},
    {.component = "sensor", .object = "v_in", .name = "输入电压", .field = "v_in",
     .unit = "V", .device_class = "voltage", .state_class = "measurement",
     .icon = "mdi:power-plug", .precision = 2},
    {.component = "sensor", .object = "ah", .name = "累计电量", .field = "ah",
     .unit = "Ah", .state_class = "total_increasing", .icon = "mdi:battery-charging",
     .precision = 3},
    {.component = "sensor", .object = "wh", .name = "累计电能", .field = "wh",
     .unit = "Wh", .state_class = "total_increasing", .icon = "mdi:lightning-bolt",
     .precision = 1},
    {.component = "sensor", .object = "out_s", .name = "本次输出时长", .field = "out_s",
     .unit = "s", .device_class = "duration", .state_class = "measurement",
     .icon = "mdi:timer-outline", .precision = 0},
    {.component = "sensor", .object = "t_in", .name = "内部温度", .field = "t_in",
     .unit = "°C", .device_class = "temperature", .state_class = "measurement",
     .icon = "mdi:thermometer", .precision = 1},
    {.component = "sensor", .object = "t_ex", .name = "外部温度", .field = "t_ex",
     .unit = "°C", .device_class = "temperature", .state_class = "measurement",
     .icon = "mdi:thermometer-lines", .precision = 1},
    {.component = "sensor", .object = "cvcc", .name = "工作模式", .field = "cvcc",
     .icon = "mdi:tune-variant"},
    {.component = "sensor", .object = "protect_text", .name = "保护状态", .field = "protect_text",
     .icon = "mdi:shield-alert-outline"},

    /* ---- 只读诊断 ---- */
    {.component = "sensor", .object = "agent_fw", .name = "桥接固件", .field = "agent_fw",
     .icon = "mdi:chip", .diag = true},
    {.component = "sensor", .object = "rssi", .name = "WiFi 信号", .field = "rssi",
     .unit = "dBm", .device_class = "signal_strength", .state_class = "measurement",
     .icon = "mdi:wifi", .precision = 0, .diag = true},
    {.component = "sensor", .object = "uptime", .name = "运行时长", .field = "uptime",
     .unit = "s", .device_class = "duration", .state_class = "total_increasing",
     .icon = "mdi:clock-outline", .precision = 0, .diag = true},
    {.component = "sensor", .object = "ip", .name = "IP 地址", .field = "ip",
     .icon = "mdi:ip-network", .diag = true},

    /* ---- 二进制 ---- */
    {.component = "binary_sensor", .object = "online", .name = "在线",
     .device_class = "connectivity", .from_availability = true},
    {.component = "binary_sensor", .object = "comm_fault", .name = "通信故障",
     .field = "comm_fault", .device_class = "problem", .icon = "mdi:connection", .diag = true},
    {.component = "binary_sensor", .object = "protection", .name = "保护触发",
     .field = "protect", .device_class = "problem", .icon = "mdi:shield-alert"},

    /* ---- 可控制 ---- */
    {.component = "switch", .object = "output", .name = "输出", .field = "output_on",
     .icon = "mdi:power",
     .cmd_topic = APP_SY_TOPIC_HA_CMD_PREFIX "output/set",
     .payload_on = "ON", .payload_off = "OFF"},
    {.component = "number", .object = "vset", .name = "电压设定", .field = "v_set",
     .unit = "V", .device_class = "voltage", .icon = "mdi:sine-wave",
     .cmd_topic = APP_SY_TOPIC_HA_CMD_PREFIX "vset/set"},
    {.component = "number", .object = "iset", .name = "电流设定", .field = "i_set",
     .unit = "A", .device_class = "current", .icon = "mdi:current-ac",
     .cmd_topic = APP_SY_TOPIC_HA_CMD_PREFIX "iset/set"},
};
#define ENTITY_COUNT (sizeof(k_entities) / sizeof(k_entities[0]))

static bool entity_is_bool(const ha_entity_t *e)
{
    return strcmp(e->component, "binary_sensor") == 0 || strcmp(e->component, "switch") == 0;
}

static const char *entity_object(const ha_entity_t *e)
{
    return e->object;
}

static void ha_topic(char *out, size_t n, const char *component, const char *object)
{
    snprintf(out, n, "%s/%s/%s/%s/config", HA_PREFIX, component, APP_SY_HA_NODE, object);
}

static void publish_one_entity(const ha_entity_t *e)
{
    cJSON *cfg = cJSON_CreateObject();
    if (cfg == NULL) {
        return;
    }
    char unique_id[64];
    char object_id[48];
    snprintf(unique_id, sizeof(unique_id), "switchyard_%s_%s", APP_SY_DEVICE_ID, entity_object(e));
    snprintf(object_id, sizeof(object_id), "%s_%s", APP_SY_DEVICE_ID, entity_object(e));

    cJSON_AddStringToObject(cfg, "name", e->name);
    cJSON_AddStringToObject(cfg, "unique_id", unique_id);
    cJSON_AddStringToObject(cfg, "object_id", object_id);
    if (e->icon != NULL) {
        cJSON_AddStringToObject(cfg, "icon", e->icon);
    }

    if (e->from_availability) {
        cJSON_AddStringToObject(cfg, "state_topic", APP_SY_TOPIC_AVAILABILITY);
        cJSON_AddStringToObject(cfg, "payload_on", "online");
        cJSON_AddStringToObject(cfg, "payload_off", "offline");
    } else if (e->field != NULL) {
        cJSON_AddStringToObject(cfg, "state_topic", APP_SY_TOPIC_STATE);
        char tpl[96];
        if (entity_is_bool(e)) {
            /* 布尔：state 里是 true/false，HA 要 ON/OFF */
            snprintf(tpl, sizeof(tpl), "{{ 'ON' if value_json.%s else 'OFF' }}", e->field);
            cJSON_AddStringToObject(cfg, "payload_on", "ON");
            cJSON_AddStringToObject(cfg, "payload_off", "OFF");
        } else if (strcmp(e->component, "number") == 0) {
            snprintf(tpl, sizeof(tpl), "{{ value_json.%s }}", e->field);
        } else {
            snprintf(tpl, sizeof(tpl), "{{ value_json.%s }}", e->field);
        }
        /* 自检：Jinja 输出表达式必须是 {{ ... }}。
         * printf 里只有 % 需要转义成 %%，花括号是普通字符 —— 写成 {%% ... %%}
         * 会输出 {% ... %}（语句块语法），HA 会拒收整条 discovery，实体全部
         * 不可用；而坏配置是 retained 的，HA 不重启就不报错。宁可不发，也别发坏配置。 */
        {
            const size_t n = strlen(tpl);
            if (n < 4 || tpl[0] != '{' || tpl[1] != '{' ||
                tpl[n - 2] != '}' || tpl[n - 1] != '}') {
                ESP_LOGE(TAG, "模板格式错误（必须 {{ ... }}）: %s", tpl);
                cJSON_Delete(cfg);
                return;
            }
        }
        cJSON_AddStringToObject(cfg, "value_template", tpl);
    }

    if (e->unit != NULL) {
        cJSON_AddStringToObject(cfg, "unit_of_measurement", e->unit);
    }
    if (e->device_class != NULL) {
        cJSON_AddStringToObject(cfg, "device_class", e->device_class);
    }
    if (e->state_class != NULL) {
        cJSON_AddStringToObject(cfg, "state_class", e->state_class);
    }
    if (e->precision > 0) {
        cJSON_AddNumberToObject(cfg, "suggested_display_precision", e->precision);
    }
    if (e->diag) {
        cJSON_AddStringToObject(cfg, "entity_category", "diagnostic");
    }

    if (e->cmd_topic != NULL) {
        cJSON_AddStringToObject(cfg, "command_topic", e->cmd_topic);
        if (e->payload_on != NULL) {
            cJSON_AddStringToObject(cfg, "payload_on", e->payload_on);
        }
        if (e->payload_off != NULL) {
            cJSON_AddStringToObject(cfg, "payload_off", e->payload_off);
            cJSON_AddStringToObject(cfg, "state_on", "ON");
            cJSON_AddStringToObject(cfg, "state_off", "OFF");
        }
        if (strcmp(e->component, "number") == 0) {
            /* 设定值范围写进 discovery，HA 端 UI 会按这个给滑块/输入框 */
            if (strcmp(e->object, "vset") == 0) {
                cJSON_AddNumberToObject(cfg, "min", PSU_MIN_VOLTAGE);
                cJSON_AddNumberToObject(cfg, "max", PSU_MAX_VOLTAGE);
                cJSON_AddNumberToObject(cfg, "step", PSU_VOLTAGE_STEP);
            } else {
                cJSON_AddNumberToObject(cfg, "min", PSU_MIN_CURRENT);
                cJSON_AddNumberToObject(cfg, "max", PSU_MAX_CURRENT);
                cJSON_AddNumberToObject(cfg, "step", PSU_CURRENT_STEP);
            }
            cJSON_AddStringToObject(cfg, "mode", "box");
        }
    }

    /* 设备块 */
    cJSON *dev = cJSON_CreateObject();
    if (dev != NULL) {
        cJSON *ids = cJSON_AddArrayToObject(dev, "identifiers");
        if (ids != NULL) {
            cJSON_AddItemToArray(ids, cJSON_CreateString("switchyard_" APP_SY_DEVICE_ID));
        }
        cJSON_AddStringToObject(dev, "name", device_settings_name());
        cJSON_AddStringToObject(dev, "manufacturer", APP_DEVICE_MANUFACTURER);
        cJSON_AddStringToObject(dev, "model", APP_DEVICE_MODEL);
        cJSON_AddStringToObject(dev, "sw_version", esp_app_get_description()->version);
        cJSON_AddItemToObject(cfg, "device", dev);
    }
    cJSON *origin = cJSON_CreateObject();
    if (origin != NULL) {
        cJSON_AddStringToObject(origin, "name", "switchyard-psu");
        cJSON_AddItemToObject(cfg, "origin", origin);
    }

    char *payload = cJSON_PrintUnformatted(cfg);
    if (payload != NULL) {
        char topic[128];
        ha_topic(topic, sizeof(topic), e->component, entity_object(e));
        publish_raw(topic, payload, 1, true);
        cJSON_free(payload);
    }
    cJSON_Delete(cfg);
}

/**
 * @brief HA 的 update 实体（固件升级）。
 *
 * 它比通用实体表多几个键（latest_version_topic / payload_install / title），
 * 塞进表里反而更难读，所以单独发。
 */
static void publish_update_entity(void)
{
    cJSON *cfg = cJSON_CreateObject();
    if (cfg == NULL) {
        return;
    }
    cJSON_AddStringToObject(cfg, "name", "固件");
    cJSON_AddStringToObject(cfg, "unique_id", "switchyard_" APP_SY_DEVICE_ID "_update");
    cJSON_AddStringToObject(cfg, "object_id", APP_SY_DEVICE_ID "_update");
    cJSON_AddStringToObject(cfg, "device_class", "firmware");
    cJSON_AddStringToObject(cfg, "entity_category", "diagnostic");
    cJSON_AddStringToObject(cfg, "title", "固件");

    /* 已安装版本取自 state 的 agent_fw */
    cJSON_AddStringToObject(cfg, "state_topic", APP_SY_TOPIC_STATE);
    cJSON_AddStringToObject(cfg, "value_template", "{{ value_json.agent_fw }}");

    /* 最新版本与下载地址由 fw_update 发布 */
    cJSON_AddStringToObject(cfg, "latest_version_topic", APP_SY_TOPIC_UPDATE);
    cJSON_AddStringToObject(cfg, "latest_version_template", "{{ value_json.latest }}");

    cJSON_AddStringToObject(cfg, "command_topic", APP_SY_TOPIC_HA_CMD_PREFIX "update/set");
    cJSON_AddStringToObject(cfg, "payload_install", "INSTALL");
    cJSON_AddStringToObject(cfg, "release_url",
                            "https://github.com/" APP_FW_REPO "/releases");

    cJSON *dev = cJSON_CreateObject();
    if (dev != NULL) {
        cJSON *ids = cJSON_AddArrayToObject(dev, "identifiers");
        if (ids != NULL) {
            cJSON_AddItemToArray(ids, cJSON_CreateString("switchyard_" APP_SY_DEVICE_ID));
        }
        cJSON_AddStringToObject(dev, "name", device_settings_name());
        cJSON_AddStringToObject(dev, "manufacturer", APP_DEVICE_MANUFACTURER);
        cJSON_AddStringToObject(dev, "model", APP_DEVICE_MODEL);
        cJSON_AddStringToObject(dev, "sw_version", esp_app_get_description()->version);
        cJSON_AddItemToObject(cfg, "device", dev);
    }
    cJSON *origin = cJSON_CreateObject();
    if (origin != NULL) {
        cJSON_AddStringToObject(origin, "name", "switchyard-psu");
        cJSON_AddItemToObject(cfg, "origin", origin);
    }

    char *payload = cJSON_PrintUnformatted(cfg);
    if (payload != NULL) {
        char topic[128];
        ha_topic(topic, sizeof(topic), "update", "fw");
        publish_raw(topic, payload, 1, true);
        cJSON_free(payload);
    }
    cJSON_Delete(cfg);
}

static void publish_ha_discovery(void)
{
    for (size_t i = 0; i < ENTITY_COUNT; i++) {
        publish_one_entity(&k_entities[i]);
    }
    publish_update_entity();
    ESP_LOGI(TAG, "已发布 %u 个 HA 实体声明（含固件更新）", (unsigned)ENTITY_COUNT + 1);
}

/* ============================ meta（台账声明） ============================ */

static void publish_meta(void)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return;
    }
    cJSON_AddStringToObject(root, "type", APP_SY_TYPE);
    cJSON_AddStringToObject(root, "name", device_settings_name());
    cJSON_AddStringToObject(root, "model", APP_DEVICE_MODEL);
    cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);

    cJSON *caps = cJSON_AddArrayToObject(root, "caps");
    if (caps != NULL) {
        cJSON_AddItemToArray(caps, cJSON_CreateString("ota"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("log"));
    }

    /* metrics：给 Switchyard 台账界面展示，字段名与 state 一致 */
    static const struct {
        const char *key, *name, *unit;
    } k_metrics[] = {
        {"v_out", "输出电压", "V"},   {"i_out", "输出电流", "A"},
        {"power", "输出功率", "W"},   {"v_in", "输入电压", "V"},
        {"ah", "累计电量", "Ah"},     {"wh", "累计电能", "Wh"},
        {"t_in", "内部温度", "°C"},   {"t_ex", "外部温度", "°C"},
        {"out_s", "输出时长", "s"},   {"cvcc", "工作模式", NULL},
        {"protect_text", "保护状态", NULL},
    };
    cJSON *metrics = cJSON_AddArrayToObject(root, "metrics");
    for (size_t i = 0; metrics != NULL && i < sizeof(k_metrics) / sizeof(k_metrics[0]); i++) {
        cJSON *m = cJSON_CreateObject();
        if (m == NULL) {
            break;
        }
        cJSON_AddStringToObject(m, "key", k_metrics[i].key);
        cJSON_AddStringToObject(m, "name", k_metrics[i].name);
        if (k_metrics[i].unit != NULL) {
            cJSON_AddStringToObject(m, "unit", k_metrics[i].unit);
        }
        cJSON_AddItemToArray(metrics, m);
    }

    cJSON *ents = cJSON_AddArrayToObject(root, "ha_entities");
    for (size_t i = 0; ents != NULL && i < ENTITY_COUNT; i++) {
        cJSON *ent = cJSON_CreateObject();
        if (ent == NULL) {
            break;
        }
        cJSON_AddStringToObject(ent, "component", k_entities[i].component);
        cJSON_AddStringToObject(ent, "object", entity_object(&k_entities[i]));
        cJSON_AddItemToArray(ents, ent);
    }

    char *payload = cJSON_PrintUnformatted(root);
    if (payload != NULL) {
        publish_raw(APP_SY_TOPIC_META, payload, 1, true);
        cJSON_free(payload);
    }
    cJSON_Delete(root);
}

/* ============================ 命令下行 ============================ */

static void handle_ha_cmd(const char *object, const char *payload)
{
    modbus_fault_t fault = MODBUS_FAULT_NONE;
    esp_err_t err = ESP_OK;

    if (strcmp(object, "output") == 0) {
        const bool on = (strcasecmp(payload, "ON") == 0);
        err = psu_set_output(on, &fault);
        if (err == ESP_OK) {
            app_state_set_output(on);   /* 已回读确认，先落状态再上报 */
            app_state_set_last_event(on ? "output_on" : "output_off");
            mqtt_publish_event(on ? "output_on" : "output_off");
        } else if (err == ESP_ERR_INVALID_STATE) {
            /* 设定值超限或回读失败：明确告诉用户为什么没开 */
            mqtt_publish_diag("开启输出被拒绝：设定值超出上限或回读失败");
            mqtt_publish_event("output_refused");
        }
    } else if (strcmp(object, "vset") == 0) {
        const float v = strtof(payload, NULL);
        err = psu_set_voltage(v, &fault);
        if (err == ESP_OK) {
            app_state_t cur;
            app_state_snapshot(&cur);
            app_state_set_setpoints(cur.v_set >= 0.0f ? (v > PSU_MAX_VOLTAGE ? PSU_MAX_VOLTAGE : v) : v, cur.i_set);
            mqtt_publish_event("vset_applied");
        }
    } else if (strcmp(object, "iset") == 0) {
        const float a = strtof(payload, NULL);
        err = psu_set_current(a, &fault);
        if (err == ESP_OK) {
            app_state_t cur;
            app_state_snapshot(&cur);
            app_state_set_setpoints(cur.v_set, a > PSU_MAX_CURRENT ? PSU_MAX_CURRENT : a);
            mqtt_publish_event("iset_applied");
        }
    } else if (strcmp(object, "update") == 0) {
        /* HA 点了"安装" */
        if (strcasecmp(payload, "INSTALL") == 0) {
            if (!fw_update_available()) {
                ESP_LOGW(TAG, "收到安装指令但没有可用的新版本");
                mqtt_publish_diag("没有可用的新固件");
                return;
            }
            ESP_LOGW(TAG, "开始升级到 %s", fw_update_latest());
            mqtt_publish_event("ota_start");
            err = ota_remote_start(fw_update_url(), fw_update_latest());
        } else {
            ESP_LOGW(TAG, "未知的 update 指令: %s", payload);
            return;
        }
    } else if (strcmp(object, "reboot") == 0) {
        ESP_LOGW(TAG, "收到 HA 重启指令");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
        return;
    } else {
        ESP_LOGW(TAG, "未知的 HA 控制对象: %s", object);
        return;
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HA 控制 %s=%s 执行失败: %s (%s)", object, payload,
                 esp_err_to_name(err), modbus_fault_name(fault));
        char msg[128];
        snprintf(msg, sizeof(msg), "%s 失败: %s", object, modbus_fault_name(fault));
        mqtt_publish_diag(msg);
    } else {
        /*
         * 先把真实状态读回来，再上报。
         *
         * 直接 publish 会发出"上一轮轮询的旧状态"，HA 的开关先乐观跳到新状态、
         * 又被这条旧值拉回去、等下一次轮询才跳上来 —— 表现为"先关再开"抖一下。
         * 读一次真值（几十毫秒）就能让 HA 一步到位。
         */
        /* 状态已在上面按回读结果更新；这里再尽力刷一次其它量，失败也不影响开关 */
        poller_refresh_now();
        mqtt_publish_status();
    }
}

static void handle_cmd(const char *data, int len)
{
    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);
    if (root == NULL) {
        mqtt_publish_diag("收到非 JSON 命令");
        return;
    }

    const cJSON *jseq = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (cJSON_IsNumber(jseq)) {
        const int32_t seq = (int32_t)jseq->valuedouble;
        if (seq != 0 && seq <= s_last_cmd_seq) {
            ESP_LOGI(TAG, "命令 seq=%ld 已执行过，跳过", (long)seq);
            cJSON_Delete(root);
            return;
        }
        s_last_cmd_seq = seq;
    }

    const cJSON *jcmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (!cJSON_IsString(jcmd)) {
        cJSON_Delete(root);
        return;
    }
    const char *cmd = jcmd->valuestring;
    ESP_LOGI(TAG, "收到命令: %s", cmd);

    if (strcmp(cmd, "state") == 0) {
        publish_meta();
        mqtt_publish_status();
    } else if (strcmp(cmd, "reboot") == 0) {
        ESP_LOGW(TAG, "命令重启");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else if (strcmp(cmd, "ota") == 0) {
        const cJSON *jurl = cJSON_GetObjectItemCaseSensitive(root, "url");
        const cJSON *jver = cJSON_GetObjectItemCaseSensitive(root, "version");
        if (cJSON_IsString(jurl)) {
            ota_remote_start(jurl->valuestring, cJSON_IsString(jver) ? jver->valuestring : NULL);
        } else {
            ota_remote_check_manifest();
        }
    } else if (strcmp(cmd, "fw_check") == 0) {
        /* Switchyard / HA 都能用手动触发一次版本检查 */
        ESP_LOGI(TAG, "手动触发版本检查");
        fw_update_check_now();
    } else if (strcmp(cmd, "fw_install") == 0) {
        /* 手动升级到已知的最新版本（和 HA update 实体点"安装"等价） */
        if (!fw_update_available()) {
            ESP_LOGW(TAG, "没有已知的新版本，先 fw_check 一次");
            mqtt_publish_diag("没有可用的新固件");
        } else {
            ESP_LOGW(TAG, "手动升级到 %s", fw_update_latest());
            mqtt_publish_event("ota_start");
            ota_remote_start(fw_update_url(), fw_update_latest());
        }
    } else if (strcmp(cmd, "log") == 0) {
        publish_log();
    } else if (strcmp(cmd, "set") == 0) {
        const cJSON *jk = cJSON_GetObjectItemCaseSensitive(root, "key");
        const cJSON *jv = cJSON_GetObjectItemCaseSensitive(root, "value");
        if (cJSON_IsString(jk)) {
            /* 允许插件直接设定设定值，走同一套 clamp + 回读校验 */
            const char *key = jk->valuestring;
            float num = 0.0f;
            bool have_num = false;
            if (cJSON_IsNumber(jv)) {
                num = (float)jv->valuedouble;
                have_num = true;
            } else if (cJSON_IsString(jv)) {
                num = (float)atof(jv->valuestring);
                have_num = true;
            }

            if (strcmp(key, "vset") == 0 && have_num) {
                psu_set_voltage(num, NULL);
                mqtt_publish_status();
            } else if (strcmp(key, "iset") == 0 && have_num) {
                psu_set_current(num, NULL);
                mqtt_publish_status();
            } else if (strcmp(key, "output") == 0) {
                bool on = false;
                if (cJSON_IsBool(jv)) {
                    on = cJSON_IsTrue(jv);
                } else if (cJSON_IsNumber(jv)) {
                    on = (jv->valuedouble != 0);
                } else if (cJSON_IsString(jv)) {
                    on = (strcasecmp(jv->valuestring, "on") == 0 ||
                          strcmp(jv->valuestring, "1") == 0 ||
                          strcasecmp(jv->valuestring, "true") == 0);
                }
                psu_set_output(on, NULL);
                mqtt_publish_status();
            } else {
                ESP_LOGW(TAG, "未知的 set key: %s", key);
            }
        }
    } else {
        ESP_LOGW(TAG, "未知命令: %s", cmd);
    }

    if (cJSON_IsNumber(jseq)) {
        publish_ack((int64_t)jseq->valuedouble, true, NULL);
    }
    cJSON_Delete(root);
}

/* ============================ 连接管理 ============================ */

static void configure_tls(esp_mqtt_client_config_t *config)
{
    if (!mqtt_settings_is_tls(&s_settings)) {
        return;
    }
    switch (s_settings.tls_verify) {
    case MQTT_TLS_NO_VERIFY:
        config->broker.verification.skip_cert_common_name_check = true;
        ESP_LOGW(TAG, "TLS 证书校验已关闭，仅用于调试");
        break;
    case MQTT_TLS_VERIFY_CUSTOM_CA:
        config->broker.verification.certificate = s_settings.ca_cert;
        config->broker.verification.certificate_len = strlen(s_settings.ca_cert) + 1;
        break;
    case MQTT_TLS_VERIFY_BUNDLE:
    default:
        config->broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
        break;
    }
}

static void mqtt_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id,
                               void *event_data)
{
    (void)arg;
    (void)event_base;
    const esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT 已连接（%s），设备 %s",
                 mqtt_settings_is_tls(&s_settings) ? "TLS" : "明文", APP_SY_DEVICE_ID);
        app_state_set_mqtt(true);
        leds_notify_mqtt_activity();
        publish_raw(APP_SY_TOPIC_AVAILABILITY, "online", 1, true);
        publish_meta();
        publish_ha_discovery();
        mqtt_publish_status();
        fw_update_publish_state();
        esp_mqtt_client_subscribe(s_client, APP_SY_TOPIC_CMD, 0);
        esp_mqtt_client_subscribe(s_client, APP_SY_TOPIC_HA_CMD_WILD, 0);
        esp_mqtt_client_subscribe(s_client, APP_SY_TOPIC_UPDATE_IN, 0);
        s_last.valid = false;   /* 触发下一轮变化检测时立刻发一条 */
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT 断开，等待自动重连");
        app_state_set_mqtt(false);
        break;

    case MQTT_EVENT_DATA: {
        const char *topic = event->topic;
        const int topic_len = event->topic_len;
        const size_t cmd_len = strlen(APP_SY_TOPIC_CMD);
        const size_t pre_len = strlen(APP_SY_TOPIC_HA_CMD_PREFIX);

        const size_t upd_len = strlen(APP_SY_TOPIC_UPDATE_IN);

        if ((size_t)topic_len == upd_len &&
            strncmp(topic, APP_SY_TOPIC_UPDATE_IN, upd_len) == 0) {
            /* 外部注入最新版本：{"latest":"0.2.1","url":"..."} 或纯版本号 */
            char payload[200];
            size_t pn = (size_t)event->data_len;
            if (pn >= sizeof(payload)) {
                pn = sizeof(payload) - 1;
            }
            memcpy(payload, event->data, pn);
            payload[pn] = '\0';

            cJSON *in = cJSON_ParseWithLength(payload, pn);
            if (in != NULL) {
                const cJSON *j_latest = cJSON_GetObjectItemCaseSensitive(in, "latest");
                const cJSON *j_url = cJSON_GetObjectItemCaseSensitive(in, "url");
                if (cJSON_IsString(j_latest)) {
                    fw_update_set_latest(j_latest->valuestring,
                                         cJSON_IsString(j_url) ? j_url->valuestring : NULL);
                }
                cJSON_Delete(in);
            } else {
                /* 也接受纯版本号，方便 mosquitto_pub 直接测 */
                fw_update_set_latest(payload, NULL);
            }
        } else if ((size_t)topic_len == cmd_len && strncmp(topic, APP_SY_TOPIC_CMD, cmd_len) == 0) {
            handle_cmd(event->data, event->data_len);
        } else if ((size_t)topic_len > pre_len &&
                   strncmp(topic, APP_SY_TOPIC_HA_CMD_PREFIX, pre_len) == 0) {
            /* <prefix>/ha/<object>/set */
            char object[24];
            const char *p = topic + pre_len;
            const char *slash = strchr(p, '/');
            if (slash != NULL) {
                size_t n = (size_t)(slash - p);
                if (n < sizeof(object)) {
                    memcpy(object, p, n);
                    object[n] = '\0';
                    char payload[24];
                    size_t pn = (size_t)event->data_len;
                    if (pn >= sizeof(payload)) {
                        pn = sizeof(payload) - 1;
                    }
                    memcpy(payload, event->data, pn);
                    payload[pn] = '\0';
                    /* 去掉尾部换行 */
                    while (pn > 0 && (payload[pn - 1] == '\n' || payload[pn - 1] == '\r')) {
                        payload[--pn] = '\0';
                    }
                    handle_ha_cmd(object, payload);
                }
            }
        }
        break;
    }

    default:
        break;
    }
}

static esp_err_t mqtt_client_start(void)
{
    if (s_client != NULL) {
        return ESP_OK;
    }
    if (mqtt_settings_load(&s_settings) != ESP_OK) {
        ESP_LOGW(TAG, "未找到 NVS 配置，使用编译期默认值");
    }

    /* MQTTS 必须先对时，否则证书"尚未生效" */
    if (mqtt_settings_is_tls(&s_settings) && !time_sync_is_valid()) {
        ESP_LOGI(TAG, "等待 SNTP 对时后再建立 TLS 连接");
        time_sync_start();
        for (int i = 0; i < 60 && !time_sync_is_valid(); i++) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (!time_sync_is_valid()) {
            ESP_LOGE(TAG, "对时失败，TLS 连接可能因证书校验失败");
        }
    }

    snprintf(s_client_id, sizeof(s_client_id), "%s%02X%02X%02X",
             s_settings.client_id_prefix[0] ? s_settings.client_id_prefix : APP_MQTT_CLIENT_ID_PREFIX,
             0, 0, 0);
    /* 用 MAC 后 3 字节保证唯一，避免多台设备互踢 */
    {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_client_id, sizeof(s_client_id), "%s%02X%02X%02X",
                 s_settings.client_id_prefix[0] ? s_settings.client_id_prefix : APP_MQTT_CLIENT_ID_PREFIX,
                 mac[3], mac[4], mac[5]);
    }

    memset(&s_client_config, 0, sizeof(s_client_config));
    s_client_config.broker.address.uri = s_settings.uri;
    s_client_config.credentials.username = s_settings.username;
    s_client_config.credentials.client_id = s_client_id;
    if (s_settings.password[0] != '\0') {
        s_client_config.credentials.authentication.password = s_settings.password;
    }
    s_client_config.session.keepalive = APP_MQTT_KEEPALIVE_S;
    s_client_config.session.last_will.topic = APP_SY_TOPIC_AVAILABILITY;
    s_client_config.session.last_will.msg = "offline";
    s_client_config.session.last_will.msg_len = 7;
    s_client_config.session.last_will.qos = 1;
    s_client_config.session.last_will.retain = 1;
    s_client_config.network.reconnect_timeout_ms = 5000;
    s_client_config.network.disable_auto_reconnect = false;
    configure_tls(&s_client_config);

    s_client = esp_mqtt_client_init(&s_client_config);
    ESP_RETURN_ON_FALSE(s_client != NULL, ESP_ERR_NO_MEM, TAG, "初始化 MQTT 客户端失败");
    ESP_RETURN_ON_ERROR(esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                                       mqtt_event_handler, NULL),
                        TAG, "注册 MQTT 事件失败");
    ESP_LOGI(TAG, "MQTT 启动: %s（topic 前缀 %s）", s_settings.uri, APP_SY_TOPIC_PREFIX);
    return esp_mqtt_client_start(s_client);
}

static void mqtt_client_stop_and_destroy(void)
{
    if (s_client == NULL) {
        return;
    }
    esp_mqtt_client_stop(s_client);
    esp_mqtt_client_destroy(s_client);
    s_client = NULL;
    app_state_set_mqtt(false);
}

/* 连接监督：Wi-Fi 就绪且对时完成后才建连；失败则退避重试 */
static void mqtt_supervisor_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_connect_request, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (s_client == NULL) {
                if (mqtt_client_start() != ESP_OK) {
                    ESP_LOGW(TAG, "MQTT 启动失败，5 秒后重试");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t mqtt_manager_init(void)
{
    if (s_connect_request != NULL) {
        return ESP_OK;
    }
    s_connect_request = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_connect_request != NULL, ESP_ERR_NO_MEM, TAG, "创建信号量失败");
    ESP_RETURN_ON_FALSE(xTaskCreate(mqtt_supervisor_task, "mqtt_sup",
                                    TASK_STACK_MQTT_SUPERVISOR, NULL,
                                    TASK_PRIO_MQTT_SUPERVISOR, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "创建 MQTT 监督任务失败");
    return ESP_OK;
}

esp_err_t mqtt_manager_start(void)
{
    ESP_RETURN_ON_FALSE(s_connect_request != NULL, ESP_ERR_INVALID_STATE, TAG, "未初始化");
    xSemaphoreGive(s_connect_request);
    return ESP_OK;
}

esp_err_t mqtt_manager_restart(void)
{
    mqtt_client_stop_and_destroy();
    ESP_LOGW(TAG, "MQTT 配置已变更，重新连接");
    return mqtt_manager_start();
}
